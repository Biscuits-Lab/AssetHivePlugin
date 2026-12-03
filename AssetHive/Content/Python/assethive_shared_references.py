"""Unify proven shared references on explicit send, without deleting old assets."""
import os
import unreal


def package(path):
    return str(path or '').split('.', 1)[0]


def bindings(obj, source, destination, api):
    kind = obj.get_class().get_name()
    result = []
    if kind in ('StaticMesh', 'SkeletalMesh'):
        prop = 'static_materials' if kind == 'StaticMesh' else 'materials'
        for index, slot in enumerate(obj.get_editor_property(prop)):
            if package(api.object_path(slot.material_interface)) == source:
                result.append({'property': prop, 'index': index, 'slot': str(slot.material_slot_name), 'from': source, 'to': destination})
    elif kind == 'MaterialInstanceConstant':
        for index, value in enumerate(obj.get_editor_property('texture_parameter_values')):
            if package(api.object_path(value.parameter_value)) == source:
                result.append({'property': 'texture_parameter_values', 'index': index,
                               'slot': str(value.parameter_info.name), 'from': source, 'to': destination})
        if package(api.object_path(obj.get_editor_property('parent'))) == source:
            result.append({'property': 'parent', 'from': source, 'to': destination})
    return result


def plan(entry, previous, records, api):
    if entry['kind'] not in ('texture', 'material'):
        return []
    keys = set(entry.get('sharedReferenceKeys', [])) | set(entry.get('associationReferenceKeys', [])) | {entry['key']}
    proven = set(previous.get('associationReferencePaths', [])) | set(entry.get('associationReferencePaths', []))
    sources = {package(path) for path in proven}
    for key in keys:
        saved = records.get(key, {})
        if saved.get('path'):
            sources.add(package(saved['path']))
            # Each shared alias can have its own location-only association.
            # That explicit association is evidence even if its UObject has no
            # AssetHive metadata (linking deliberately does not save UObjects).
            if saved.get('pathOnly') and saved.get('kind') == entry['kind']:
                proven.add(saved['path'])
            proven.update(saved.get('associationReferencePaths', []))
    if len(keys) > 1:
        for objects in api.owned_objects(list(keys)).values():
            sources.update(package(api.object_path(obj)) for obj in objects)
    destination = package(entry['targetPath'])
    sources.discard(destination)
    sources.discard(package(previous.get('path')))
    sources.discard('')
    updates = {}
    expected_class = 'Texture2D' if entry['kind'] == 'texture' else 'MaterialInstanceConstant'
    for source in sorted(sources):
        obj = api.load(source)
        if not obj:
            continue
        owner = str(api.EAL.get_metadata_tag(obj, api.KEY))
        if obj.get_class().get_name() != expected_class or (owner and owner not in keys):
            raise RuntimeError('共享资源旧位置的归属已变化，请重新关联：' + source)
        if not owner and source not in {package(path) for path in proven}:
            raise RuntimeError('共享资源旧位置尚未确认，请先关联：' + source)
        candidates = set(api.EAL.find_package_referencers_for_asset(source, load_assets_to_confirm=True))
        # Asset Registry dependencies can lag a save in the current editor
        # frame. Include real loaded users so an immediate send cannot miss them.
        if not hasattr(api, '_shared_loaded_user_paths'):
            iterator = getattr(unreal, 'ObjectIterator', None)
            api._shared_loaded_user_paths = set()
            if iterator:
                for cls in (unreal.StaticMesh, unreal.SkeletalMesh, unreal.MaterialInstanceConstant):
                    for loaded in iterator(cls):
                        try:
                            path = package(api.object_path(loaded))
                        except RuntimeError:
                            # A package reload may invalidate old Python wrappers.
                            continue
                        if path.startswith('/Game/'):
                            api._shared_loaded_user_paths.add(path)
        # Cache paths, never UObject wrappers that become invalid after reload.
        candidates.update(api._shared_loaded_user_paths)
        for path in sorted(candidates):
            user = api.load(path)
            if not user:
                continue
            changes = bindings(user, source, destination, api)
            if changes:
                key = package(api.object_path(user))
                row = updates.setdefault(key, {'path': key, 'kind': user.get_class().get_name(), 'bindings': []})
                row['bindings'].extend(changes)
    return [updates[key] for key in sorted(updates)]


def filename(path):
    if not path.startswith('/Game/'):
        raise RuntimeError('共享引用位于工程内容目录之外，请联系 TA：' + path)
    return os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()), path[len('/Game/'):] + '.uasset')


def preflight(updates, api):
    """Check out every existing user before changing the shared source."""
    if not updates:
        return
    control = getattr(unreal, 'SourceControl', None)
    if control and control.is_enabled():
        if not control.is_available():
            raise RuntimeError('UE 版本控制未连接，请登录后重新发送；共享引用尚未修改')
        states = control.query_file_states([filename(row['path']) for row in updates], silent=True, use_source_control_state_cache=False)
        for state in states:
            if getattr(state, 'is_checked_out_other', False):
                raise RuntimeError('共享引用文件被其他人占用：' + state.filename + '；占用者：' + str(getattr(state, 'checked_out_other', '') or '其他同事') + '。请让对方提交并解锁，再更新文件并重新检查。')
            if getattr(state, 'is_conflicted', False) or getattr(state, 'is_deleted', False):
                raise RuntimeError('共享引用文件存在版本冲突或待删除：' + state.filename + '；请联系 TA 核对 P4 状态后重新发送。')
            if getattr(state, 'is_source_controlled', False) and not getattr(state, 'is_added', False) and not state.is_current:
                raise RuntimeError('共享引用文件不是最新版本：' + state.filename + '；请在 P4 更新这个文件，再回到 AssetHive 重新检查。')
    for row in updates:
        obj = api.load(row['path'])
        if not obj:
            raise RuntimeError('共享引用文件已变化，请重新检查：' + row['path'])
        file = filename(row['path'])
        if os.path.isfile(file) and not os.access(file, os.W_OK):
            if not api.EAL.checkout_loaded_asset(obj):
                raise RuntimeError('无法签出共享引用文件：' + row['path'] + '；请确认 P4 已连接且文件未被占用，再重新发送。')


def apply(updates, target, entry, records, api):
    for row in updates:
        obj = api.load(row['path'])
        if not obj:
            raise RuntimeError('共享引用文件已变化，请重新检查：' + row['path'])
        # Verify every old binding before writing any property on this object.
        arrays = {}
        for change in row['bindings']:
            prop = change['property']
            if prop == 'parent':
                current = api.object_path(obj.get_editor_property(prop))
            else:
                values = arrays.setdefault(prop, obj.get_editor_property(prop))
                index = change['index']
                if index >= len(values):
                    raise RuntimeError('共享引用槽位已变化，请重新检查：' + row['path'])
                value = values[index]
                name = str(value.parameter_info.name) if prop == 'texture_parameter_values' else str(value.material_slot_name)
                if name != change['slot']:
                    raise RuntimeError('共享引用槽位已变化，请重新检查：' + row['path'])
                current = api.object_path(value.parameter_value if prop == 'texture_parameter_values' else value.material_interface)
            if package(current) not in (change['from'], change['to']):
                raise RuntimeError('共享引用在检查后已变化，请重新检查：' + row['path'])
        original = []
        for change in row['bindings']:
            prop = change['property']
            if prop == 'parent': value = obj.get_editor_property(prop)
            else:
                slot = arrays[prop][change['index']]
                value = slot.parameter_value if prop == 'texture_parameter_values' else slot.material_interface
            original.append((change, value))
        stamp = api.EAL.get_metadata_tag(obj, api.STAMP) if hasattr(api, 'STAMP') else None
        try:
            for change in row['bindings']:
                prop = change['property']
                if prop == 'parent':
                    api.MEL.set_material_instance_parent(obj, target)
                else:
                    value = arrays[prop][change['index']]
                    if prop == 'texture_parameter_values':
                        value.parameter_value = target
                    else:
                        value.material_interface = target
                    arrays[prop][change['index']] = value
            for prop, values in arrays.items():
                obj.set_editor_property(prop, values)
            for change in row['bindings']:
                # Actual object readback, not only a successful save return code.
                if bindings(obj, change['from'], change['to'], api):
                    raise RuntimeError('共享引用未生效，请重新检查：' + row['path'])
            old = api.receipt(obj)
            if old.get('key'):
                paths = {change['from']: change['to'] for change in row['bindings']}
                keys = set(entry.get('sharedReferenceKeys', [])) | set(entry.get('associationReferenceKeys', []))
                def replace(value):
                    if isinstance(value, dict):return {key: replace(item) for key, item in value.items()}
                    if isinstance(value, list):return [replace(item) for item in value]
                    if isinstance(value, str):
                        if value in keys:return entry['key']
                        if package(value) in paths:
                            path = paths[package(value)]
                            return path + '.' + path.rsplit('/', 1)[-1] if '.' in value else path
                    return value
                saved = replace(old)
                saved['key'] = old['key']
                if saved.get('kind') == 'material':
                    saved['appliedMaterial'] = api.current_material_values(obj, saved)
                api.save(obj, saved)
                records[saved['key']] = {**records.get(saved['key'], {}), **saved, 'path': api.object_path(obj)}
            elif not api.EAL.save_loaded_asset(obj, only_if_is_dirty=False):
                raise RuntimeError('共享引用保存失败：' + row['path'] + '；请检查该文件的 P4 状态，再重新发送。')
        except Exception:
            # A failed save must not leave a successful-looking unsaved binding
            # in memory; otherwise a retry would incorrectly report no changes.
            for change, value in original:
                prop = change['property']
                if prop == 'parent': api.MEL.set_material_instance_parent(obj, value)
                else:
                    slot = arrays[prop][change['index']]
                    if prop == 'texture_parameter_values': slot.parameter_value = value
                    else: slot.material_interface = value
                    arrays[prop][change['index']] = slot
            for prop, values in arrays.items(): obj.set_editor_property(prop, values)
            if stamp is not None:
                if stamp: api.EAL.set_metadata_tag(obj, api.STAMP, stamp)
                else: api.EAL.remove_metadata_tag(obj, api.STAMP)
            raise
