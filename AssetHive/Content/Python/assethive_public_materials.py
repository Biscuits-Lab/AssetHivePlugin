"""Project public-material settings: inspect references, then explicitly replace them.

No FBX import, geometry, skeleton, LOD, material parameters or texture edits.
"""
import copy
import hashlib
import json
import re
import unreal


MODEL_ROOTS = ('/game/characters/', '/game/items/itemresource/')


def package(value):
    return str(value or '').split('.', 1)[0]


def valid_path(value):
    return bool(re.fullmatch(r'/Game/(?:[A-Za-z0-9_]+/)*[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)?', value or '', re.I))


def remap_entry(entry, rules, api=None):
    """Apply after live SM handoff and hero-role resolution, preserving explicit choices."""
    excluded = set(entry.get('publicMaterialExclusions', []))
    replacements = {package(row['from']).lower(): row['to'] for row in rules}
    if api:
        for row in rules:
            old = api.load(row['from'])
            if isinstance(old, unreal.MaterialInterface):
                replacements[package(api.object_path(old)).lower()] = row['to']
    changed = set(entry.get('publicMaterialChangedSlots', []))
    for slot, current in list(entry.get('externalMaterials', {}).items()):
        replacement = replacements.get(package(current).lower())
        if replacement and slot not in excluded:
            entry['externalMaterials'][slot] = replacement
            if package(current).lower() != package(replacement).lower():
                changed.add(slot)
            for binding in entry.get('materialBindings', []):
                if binding.get('slot') == slot:
                    binding.update(path=replacement, origin='shared')
    entry['publicMaterialChangedSlots'] = sorted(changed)


def run(job, api):
    eal = api.EAL
    rows = []
    if hasattr(api, 'rescan_local_suit_files'):
        api.rescan_local_suit_files([row['path'] for row in job.get('rows', []) if valid_path(row.get('path'))], configured=True)
    for row in job.get('rows', []):
        obj = api.load(row.get('path')) if valid_path(row.get('path')) else None
        valid = isinstance(obj, unreal.MaterialInterface)
        if valid and row.get('id', '').startswith('Templates:'):
            if row['id'] in ('Templates:suit', 'Templates:suitMasked'):
                valid = isinstance(obj, unreal.MaterialInstanceConstant) and bool(api.MEL.get_material_instance_static_switch_parameter_value(obj, 'Use VT'))
                if valid and row['id'] == 'Templates:suitMasked':
                    valid = bool(api.MEL.get_material_instance_static_switch_parameter_value(obj, 'Use OpacityMasked'))
            else:
                valid = isinstance(obj, unreal.Material)
        rows.append({**row, 'valid': valid, 'resolvedPath': api.object_path(obj) if valid else '',
                     'message': '' if valid else '这里没有可用的材质，请选择已有材质或粘贴正确路径。'})
    result = {'publicMaterialsVersion': 1, 'rows': rows, 'entries': []}
    if job.get('action') == 'list':
        suggestions = set()
        for folder in {package(row['path']).rsplit('/', 1)[0] for row in rows if valid_path(row.get('path'))}:
            if not eal.does_directory_exist(folder):
                continue
            for candidate in eal.list_assets(folder, recursive=False, include_folder=False):
                # Registry class lookup avoids loading every material graph.
                data = eal.find_asset_data(candidate)
                if str(data.asset_class_path.asset_name) in ('Material', 'MaterialInstanceConstant'):
                    suggestions.add(candidate)
        result['candidates'] = sorted(suggestions)
        return result
    if any(not row['valid'] for row in rows):
        return result
    mapping = {}
    targets = {}
    for rule in job.get('rules', []):
        if not valid_path(rule.get('from')) or not valid_path(rule.get('to')):
            raise RuntimeError('公共材质路径格式不正确。')
        target = api.load(rule['to'])
        if not isinstance(target, unreal.MaterialInterface):
            raise RuntimeError('目标材质不存在：' + rule['to'])
        old = api.load(rule['from'])
        sources = {package(rule['from']).lower()}
        if isinstance(old, unreal.MaterialInterface):
            sources.add(package(api.object_path(old)).lower())
        for source in sources:
            final = api.object_path(target)
            if source in mapping and mapping[source] != final:
                raise RuntimeError('同一份公共材质被指定了不同目标，请重新检查设置。')
            mapping[source] = final
        targets[api.object_path(target)] = target

    records = api.read_registry()
    linked = {package(value.get('path') or value.get('targetPath')).lower(): {**value, 'key': key}
              for key, value in records.items() if value.get('kind') in ('staticMesh', 'skeletalMesh')}
    candidates = set()
    for source in mapping:
        for candidate in eal.find_package_referencers_for_asset(source, load_assets_to_confirm=False):
            if package(candidate).lower().startswith(MODEL_ROOTS):
                candidates.add(package(candidate))
    # Also covers newly linked, unsaved in-memory references not yet in the registry index.
    candidates.update(path for path, record in linked.items()
                      if path.startswith(MODEL_ROOTS) and any(package(value).lower() in mapping
                      for value in record.get('externalMaterials', {}).values()))
    changes = []
    meshes = {}
    unique_candidates = {package(candidate).lower(): candidate for candidate in candidates}
    for candidate in sorted(unique_candidates.values()):
        obj = api.load(candidate)
        if not isinstance(obj, (unreal.StaticMesh, unreal.SkeletalMesh)):
            continue
        previous = linked.get(package(candidate).lower(), {})
        key = str(eal.get_metadata_tag(obj, api.KEY) or previous.get('key') or '')
        if not key:
            continue
        saved = api.receipt(obj, previous)
        prop = 'materials' if isinstance(obj, unreal.SkeletalMesh) else 'static_materials'
        slots = obj.get_editor_property(prop)
        snapshot = [(api.slot_name(slot), api.object_path(slot.material_interface)) for slot in slots]
        for index, slot in enumerate(slots):
            name = api.slot_name(slot)
            before = api.object_path(slot.material_interface)
            after = mapping.get(package(before).lower())
            if not after or after == before or name in saved.get('publicMaterialExclusions', []):
                continue
            changes.append({'key': key, 'path': api.object_path(obj), 'slot': name, 'index': index, 'before': before, 'after': after, 'status': 'ready'})
            meshes[api.object_path(obj)] = (obj, prop, saved, snapshot)
    changes.sort(key=lambda row: (row['path'], row['index']))
    state = {'changes': changes, 'slots': {path: value[3] for path, value in sorted(meshes.items())}, 'rules': job.get('rules', [])}
    token = hashlib.sha256(json.dumps(state, sort_keys=True).encode('utf-8')).hexdigest()
    result.update(entries=changes, inspectToken=token, modelCount=len(meshes))
    if job.get('action') == 'inspect':
        return result
    if job.get('action') != 'apply' or token != job.get('inspectToken'):
        raise RuntimeError('模型的材质对应已变化，请重新检查影响范围。')
    dirty = {package(p.get_path_name()).lower() for p in unreal.EditorLoadingAndSavingUtils.get_dirty_content_packages()}
    for path, (obj, prop, saved, _) in meshes.items():
        affected = [row for row in changes if row['path'] == path]
        original_slots = obj.get_editor_property(prop)
        slots = obj.get_editor_property(prop)
        try:
            if package(path).lower() in dirty:
                raise RuntimeError('这个模型有未保存的修改，请先保存模型，再重新检查。')
            if not eal.checkout_loaded_asset(obj):
                raise RuntimeError('无法签出这个模型，请检查 P4 登录和文件锁定状态。')
            entry = copy.deepcopy(saved)
            entry.setdefault('key', affected[0]['key'])
            for row in affected:
                slot = slots[row['index']]
                slot.material_interface = targets[row['after']]
                slots[row['index']] = slot
                entry.setdefault('externalMaterials', {})[row['slot']] = row['after']
                entry.get('materials', {}).pop(row['slot'], None)
            obj.set_editor_property(prop, slots)
            api.save(obj, entry)
            actual = obj.get_editor_property(prop)
            if any(api.object_path(actual[row['index']].material_interface) != row['after'] for row in affected):
                raise RuntimeError('保存后的材质对应不一致，请重新检查。')
            records[entry['key']] = {**entry, 'path': path}
            for row in affected:
                row['status'] = 'success'
        except Exception as error:
            obj.set_editor_property(prop, original_slots)
            for row in affected:
                row.update(status='failed', message=str(error))
    if any(row['status'] == 'success' for row in changes):
        api.write_registry(records)
    return result
