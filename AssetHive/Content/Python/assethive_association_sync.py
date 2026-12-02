"""Resolve existing character objects before the normal inspect/apply pipeline."""
import os
import re
import json
import unreal


def identity(value):
    name = str(value or '').replace('\\', '/').rsplit('/', 1)[-1]
    name = name.split('.', 1)[0]
    return re.sub(r'(?:(?:_lod0)|(?:_blockout))+$', '', name, flags=re.I).casefold()


def unique_candidates(names, candidates):
    """Only exact known names are evidence; never fuzzy-match a different character."""
    expected = {identity(name) for name in names if name}
    return sorted({path for name, path in candidates if identity(name) in expected})


def slot_identity(value):
    return re.sub(r'[\s_]+', '_', str(value or '')).casefold()


def referenced_candidates(entry, entries, api):
    """Follow an exact source slot/parameter on an already located parent.

    Never infer relationships from slot order, character number or a project-wide
    suffix match. Only explicit texture overrides are evidence, not master defaults.
    """
    paths = set()
    for parent in entries:
        field = 'materials' if entry['kind'] == 'material' else 'textures'
        slots = [slot for slot, key in parent.get(field, {}).items() if key == entry['key']]
        if not slots or parent.get('associationError'):
            continue
        obj = api.load(parent.get('associationExistingPath'))
        if not obj:
            continue
        if entry['kind'] == 'material':
            actual = obj.get_editor_property('static_materials' if parent['kind'] == 'staticMesh' else 'materials')
            expected = {slot_identity(value) for value in slots + entry.get('associationNames', [])}
            for slot in actual:
                material = slot.material_interface
                if material and expected.intersection({slot_identity(slot.material_slot_name), slot_identity(material.get_name())}):
                    paths.add(api.object_path(material).split('.', 1)[0])
        elif entry['kind'] == 'texture':
            # Actual parameter spellings may predate VT, or use a different
            # monster/hero master than the next send. Match semantic channels.
            aliases = {'D': ['D', 'Diffuse', 'DiffuseColor', 'BaseColor', 'IrisColorTex'],
                       'N': ['N', 'Normal', 'ScleraNormal'], 'ORM': ['ORM'],
                       'A': ['A', 'Alpha', 'Opacity', 'OpacityMasked', 'OpacityMask'],
                       'Opacity': ['A', 'Alpha', 'Opacity', 'OpacityMasked', 'OpacityMask'],
                       'Height': ['Height', 'Depth', 'IrisHeight'], 'Root': ['Root'],
                       'ID': ['ID', 'Unique_Hair_ID'], 'Tangent': ['Tangent', 'FlowMap'],
                       'E': ['E', 'Emissive', 'Emissive_Tex', 'IrisEmissiveColorTex'],
                       'Scatter': ['Scatter', 'SSS'], 'ShadingMask': ['ShadingMask']}
            def parameter_identity(value):
                return re.sub(r'[^a-z0-9]', '', re.sub(r'^VT_|_VT$', '', str(value), flags=re.I).lower())
            expected = {parameter_identity(value) for channel in slots for value in aliases.get(channel, [channel])}
            for parameter in obj.get_editor_property('texture_parameter_values'):
                texture = parameter.parameter_value
                if texture and parameter_identity(parameter.parameter_info.name) in expected:
                    target = api.object_path(texture).split('.', 1)[0]
                    if target.startswith('/Game/'):
                        paths.add(target)
    return sorted(paths)


def prepare(job, api):
    if not job.get('associationSync') or job.get('_associationPrepared'):
        return
    search_root = str(job.get('associationSearchPath') or '').strip().rstrip('/')
    if str(job.get('associationSearchPath') or '').strip() and (not search_root or not job.get('pathOnly') or not re.fullmatch(r"""/Game(?:/[^\s.:"'<>|?*\\/]+)*""", search_root)):
        raise RuntimeError('请填写 /Game 开头的 UE 文件夹路径，再重新查找。')
    def in_scope(path):
        package = str(path or '').split('.', 1)[0].casefold()
        return not search_root or package.startswith(search_root.casefold() + '/')
    records = api.read_registry()
    entries = [entry for suit in job['suits'] for entry in suit['entries']]
    classes = {'texture': 'Texture2D', 'material': 'MaterialInstanceConstant',
               'staticMesh': 'StaticMesh', 'skeletalMesh': 'SkeletalMesh', 'groom': 'GroomAsset'}
    # One registry scan; do not load every mesh in the project to search names.
    index = {}
    identities = {}
    registry = unreal.AssetRegistryHelpers.get_asset_registry()
    candidates = registry.get_assets_by_path(search_root or '/Game', recursive=True)
    if search_root:
        job['associationSearchMessage'] = ('已查找文件夹及子文件夹：' + search_root if candidates else
            '这个路径下没有找到 UE 资源，请检查路径；如果尚未导入，请使用“发送到 UE”。')
    for data in candidates:
        kind = str(data.asset_class_path.asset_name)
        index.setdefault(kind, []).append((str(data.asset_name), str(data.package_name)))
        owner = str(data.get_tag_value(api.KEY) or '')
        if owner:
            identities.setdefault(owner, []).append(str(data.package_name))
    remapped = {}
    used = {}
    # Resolve parents first, independent of the import ordering (textures first).
    for entry in sorted(entries, key=lambda item: {'staticMesh': 0, 'skeletalMesh': 0, 'material': 1, 'texture': 2}.get(item['kind'], 0)):
        try:
            old_path = entry['targetPath']
            known = records.get(entry['key'], {}).get('path')
            authoritative = set(identities.get(entry['key'], []))
            shared_keys = set(entry.get('associationReferenceKeys', [])) if entry['kind'] in ('material', 'texture') else set()
            shared_paths = set()
            for shared_key in shared_keys:
                shared_paths.update(identities.get(shared_key, []))
                shared_path = records.get(shared_key, {}).get('path')
                if shared_path and in_scope(shared_path) and api.load(shared_path):
                    shared_paths.add(shared_path.split('.', 1)[0])
            if known and in_scope(known) and api.load(known):
                authoritative.add(known.split('.', 1)[0])
            if len(authoritative) > 1 and not shared_keys:
                raise RuntimeError('同一资产存在多个已关联对象，请联系 TA 核对重复记录')
            names = [entry['name'], os.path.basename(entry.get('sourcePath', '')), *entry.get('associationNames', [])]
            matches = sorted(authoritative) if authoritative else unique_candidates(names, index.get(classes[entry['kind']], []))
            references = referenced_candidates(entry, entries, api) if entry['kind'] in ('material', 'texture') else []
            if len(shared_keys) > 1:
                entry['associationReferencePaths'] = sorted(set(references) | shared_paths | authoritative
                    | set(records.get(entry['key'], {}).get('associationReferencePaths', [])))
            if references and not authoritative:
                matches = references
            # Include the exact planned destination, even when its name is historical.
            if not authoritative and in_scope(old_path) and api.load(old_path) and old_path not in matches:
                matches.append(old_path)
            if shared_paths:
                # Explicit shared membership is the proof, never equal names.
                matches = sorted(authoritative or shared_paths)
            if len(matches) > 1 and references and len(shared_keys) > 1 and not authoritative:
                # A registered shared resource can still have old per-owner MI
                # copies. Keep its canonical name when uniquely present; do not
                # merge/delete those copies during a location-only association.
                canonical = [path for path in matches if identity(path) == identity(old_path)]
                if len(canonical) == 1:
                    entry['associationReferencePaths'] = matches
                    matches = canonical
            if len(matches) > 1 and not shared_paths:
                raise RuntimeError('找到多个可能对应的 UE 对象，未自动覆盖；请 TA 核对：' + '、'.join(matches))
            if not matches:
                continue
            target = old_path if old_path in matches else matches[0]
            obj = api.load(target)
            if not obj or obj.get_class().get_name() != classes[entry['kind']]:
                raise RuntimeError('找到的 UE 对象类型不匹配，未覆盖：' + target)
            owner = str(api.EAL.get_metadata_tag(obj, api.KEY))
            if owner and owner != entry['key'] and owner not in shared_keys and not api.legacy_blockout_key_matches(entry, owner, api.receipt(obj)):
                raise RuntimeError('该 UE 对象已属于另一个库资产，请 TA 核对归属：' + target)
            if (target.casefold() in used and used[target.casefold()] != entry['key']
                    and not (job.get('pathOnly') and entry['kind'] in ('material', 'texture'))):
                message = '两个库资源指向同一个 UE 对象，请先核对共享关系：' + target
                prior = next(value for value in entries if value['key'] == used[target.casefold()])
                prior['validationError'] = prior['associationError'] = message
                raise RuntimeError(message)
            used[target.casefold()] = entry['key']
            entry['targetPath'] = target
            entry['associationExistingPath'] = target
            entry['associationCanonicalPath'] = old_path
            if entry['kind'] in ('staticMesh', 'skeletalMesh') and entry.get('unresolvedMaterials'):
                # A model-only package does not request replacing its existing
                # appearance. Resolve exact slot/material names on this mesh.
                slots = obj.get_editor_property('static_materials' if entry['kind'] == 'staticMesh' else 'materials')
                def slot_identity(value):
                    return re.sub(r'[\s_]+', '_', str(value or '')).casefold()
                unresolved = []
                for original in entry['unresolvedMaterials']:
                    matches = set()
                    for slot in slots:
                        material = slot.material_interface
                        if material and slot_identity(original) in {slot_identity(slot.material_slot_name), slot_identity(material.get_name())}:
                            matches.add(api.object_path(material))
                    if len(matches) == 1:
                        entry.setdefault('externalMaterials', {})[original] = next(iter(matches))
                    else:
                        unresolved.append(original)
                entry['unresolvedMaterials'] = unresolved
            duplicates = sorted((shared_paths | authoritative) - {target})
            for path in duplicates:
                duplicate = api.load(path)
                if not duplicate or duplicate.get_class().get_name() != classes[entry['kind']] or str(api.EAL.get_metadata_tag(duplicate, api.KEY)) not in shared_keys | {entry['key']}:
                    raise RuntimeError('旧共享副本归属发生变化，请重新检查：' + path)
            entry['associationMergePaths'] = duplicates
            remapped[old_path] = target
            if entry['kind'] == 'skeletalMesh':
                skeleton = obj.get_editor_property('skeleton')
                if skeleton and not entry['config'].get('skeletonOverride'):
                    entry['linkedCanonicalSkeletonPath'] = entry.get('skeletonPath', '')
                    entry['skeletonPath'] = api.object_path(skeleton).split('.', 1)[0]
                    entry['linkedSkeletonPath'] = entry['skeletonPath']
                    if not job.get('pathOnly'):
                        entry['targetBones'] = json.loads(unreal.AssetHiveModelCatalogLibrary.get_link_skeleton_bones(skeleton))
                    entry['config'] = {**entry['config'], 'ownSkeleton': False, 'createPhysicsAsset': False}
                    physics = obj.get_editor_property('physics_asset')
                    if physics:
                        entry['config']['physicsAssetPath'] = api.object_path(physics).split('.', 1)[0]
        except Exception as error:
            entry['validationError'] = str(error)
            entry['associationError'] = str(error)
    # Preserve explicit material references, including SM-to-SK LOD mappings.
    def replace(value):
        if isinstance(value, dict):
            return {key: replace(item) for key, item in value.items()}
        if isinstance(value, list):
            return [replace(item) for item in value]
        return remapped.get(value, value) if isinstance(value, str) else value
    for entry in entries:
        for field in ['config', 'externalMaterials', 'linkMaterialPaths']:
            if field in entry:
                entry[field] = replace(entry[field])
    job['_associationPrepared'] = True
