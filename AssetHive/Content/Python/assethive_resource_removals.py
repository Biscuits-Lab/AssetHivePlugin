"""Explicit, receipt-bound removals. A missing import entry is never a delete."""
import copy
import os
import re


CLASSES = {'staticMesh': ('StaticMesh',), 'skeletalMesh': ('SkeletalMesh',),
           'groom': ('GroomAsset',), 'material': ('MaterialInstanceConstant', 'Material'),
           'texture': ('Texture2D',)}


def package(path):
    return str(path or '').split('.', 1)[0].casefold()


def dirty_packages(api):
    return {package(p.get_path_name()) for p in api.unreal.EditorLoadingAndSavingUtils.get_dirty_content_packages()}


def within_root(path, root):
    root = (root or '').rstrip('/')
    return (re.fullmatch(r'/Game/(?:Characters|Items/ItemResource)/[\w/-]+', root)
            and re.fullmatch(r'/Game/(?:Characters|Items/ItemResource)/[\w/-]+(?:\.\w+)?', path)
            and package(path).startswith(root.casefold() + '/') and '//' not in path)


def owned(item, records, api, dirty):
    key, path, owner, kind = (item[field] for field in ('key', 'path', 'assetId', 'kind'))
    target = package(path)
    if item.get('shared'):
        raise RuntimeError('资源仍被共用或库内归属无法确认')
    if (not owner or not key.startswith(owner + ':') or kind not in CLASSES
            or not within_root(path, item.get('root'))):
        raise RuntimeError('不在该资产已确认的 UE 目录内')
    record = records.get(key, {})
    if (record.get('assetId') != owner or record.get('kind') != kind or record.get('key') != key
            or package(record.get('path')) != target
            or any(k != key and package(v.get('path')) == target for k, v in records.items())):
        raise RuntimeError('UE 关联不唯一或路径已变化')
    if target in dirty:
        raise RuntimeError('UE 中有未保存的修改')
    obj = api.EAL.load_asset(path) if api.EAL.does_asset_exist(path) else None
    if not obj or package(api.object_path(obj)) != target or obj.get_class().get_name() not in CLASSES[kind]:
        raise RuntimeError('UE 资产已缺失、移动或类型改变')
    stamp = api.receipt(obj)
    if (str(api.EAL.get_metadata_tag(obj, api.KEY)) != key or stamp.get('key') != key
            or stamp.get('kind') != kind or stamp.get('assetId', owner) != owner):
        raise RuntimeError('UE 资产没有匹配的 AssetHive 归属标记')
    for saved in (record, stamp):
        if (set(saved.get('sharedReferenceKeys', [])) - {key} or saved.get('preservedMaterialOwner')
                or saved.get('sharedMeshOwner')):
            raise RuntimeError('仍有共享归属')
        if kind == 'texture' and (not item.get('sourceHash') or item['sourceHash'] != saved.get('sourceHash')
                                  or item.get('channel') != saved.get('channel')):
            raise RuntimeError('贴图内容或通道与删除记录不一致')
        if kind in ('staticMesh', 'skeletalMesh', 'groom') and item.get('sourceHash') and item['sourceHash'] != saved.get('sourceHash'):
            raise RuntimeError('模型来源已变化，请核对发送记录')
        if item.get('sourceName') and item['sourceName'].casefold() != str(saved.get('sourcePath', '')).replace('\\', '/').rsplit('/', 1)[-1].casefold():
            raise RuntimeError('资源来源已变化')
    return obj, stamp


def loaded_users(api):
    # The asset registry can lag a save by a frame. Also check live overrides
    # and mesh slots, including unsaved references in another editor tab.
    users = {}
    iterator = getattr(api.unreal, 'ObjectIterator', None)
    if not iterator:
        return users
    for kind, prop in (('MaterialInstanceConstant', 'texture_parameter_values'),
                       ('StaticMesh', 'static_materials'), ('SkeletalMesh', 'materials')):
        for obj in iterator(getattr(api.unreal, kind)):
            path = package(api.object_path(obj))
            if not path.startswith('/game/'):
                continue
            targets = ([obj.get_editor_property('parent')] if kind == 'MaterialInstanceConstant' else [])
            targets.extend(v.parameter_value if kind == 'MaterialInstanceConstant' else v.material_interface
                           for v in obj.get_editor_property(prop))
            for target in targets:
                if target:
                    users.setdefault(package(api.object_path(target)), set()).add(path)
    return users


def references(path, api, records=None, loaded=None):
    # Include soft references and previous bindings. A stale registry must
    # never turn a known material dependency into a force delete.
    registry = api.unreal.AssetRegistryHelpers.get_asset_registry()
    if registry.is_loading_assets():
        raise RuntimeError('UE 资产索引仍在加载，请稍后重新检查')
    found = api.EAL.find_package_referencers_for_asset(path, load_assets_to_confirm=False)
    target = package(path)
    users = {package(p) for p in found} | (loaded or {}).get(target, set())
    if records:
        keys = {key for key, value in records.items() if package(value.get('path')) == target}
        for value in records.values():
            if (keys.intersection((value.get('materials') or {}).values())
                    or keys.intersection((value.get('textures') or {}).values())
                    or target in {package(v) for v in (value.get('appliedMaterial') or {}).get('textures', {}).values()}):
                users.add(package(value.get('path')))
    return users - {target}


def owned_helpers(item, mesh, stamp, records, api, dirty, loaded):
    # Only helpers actually attached to this mesh and individually stamped
    # by this importer. Public skeletons and user-assigned assets stay put.
    if item['kind'] != 'skeletalMesh':
        return []
    verified = []
    for prop, suffix, kind, cls, expected in (
            ('skeleton', 'skeleton', 'weaponSkeleton', 'Skeleton', stamp.get('skeletonPath')),
            ('physics_asset', 'physics', 'weaponPhysics', 'PhysicsAsset', stamp.get('config', {}).get('physicsAssetPath'))):
        if not expected:
            continue
        helper = mesh.get_editor_property(prop)
        key = item['key'] + ':' + suffix
        if not helper or str(api.EAL.get_metadata_tag(helper, api.KEY)) != key:
            continue
        path = api.object_path(helper)
        saved = api.receipt(helper)
        if (not within_root(path, item.get('root')) or package(path) != package(expected)
                or helper.get_class().get_name() != cls or saved.get('key') != key or saved.get('kind') != kind
                or any(package(v.get('path')) == package(path) for v in records.values())):
            raise RuntimeError('模型附属资源的路径或归属发生变化 ' + path)
        if package(path) in dirty:
            raise RuntimeError('模型附属资源有未保存的修改 ' + path)
        verified.append(dict(key=key, path=path, kind=cls))
    # Helpers with independent users remain in UE. Compute the closed set
    # again if one of those helpers itself uses another helper.
    while verified:
        group = {package(item['path'])} | {package(h['path']) for h in verified}
        selected = [h for h in verified if not (references(h['path'], api, records, loaded) - group)]
        if len(selected) == len(verified):
            break
        verified = selected
    return verified


def binding(item, material, records, api, dirty):
    key = material['key']
    record = records[key]
    channels = [slot for slot, target in record.get('textures', {}).items() if target == item['key']]
    if len(channels) != 1:
        raise RuntimeError('材质贴图通道无法唯一核实')
    channel = channels[0]
    instance, stamp = owned(dict(assetId=item['assetId'], root=item['root'], key=key,
                                 kind='material', path=record['path']), records, api, dirty)
    if instance.get_class().get_name() != 'MaterialInstanceConstant':
        raise RuntimeError('引用者不是材质实例')
    for saved in (record, stamp):
        if (saved.get('textures', {}).get(channel) != item['key']
                or package(saved.get('appliedMaterial', {}).get('textures', {}).get(channel)) != package(item['path'])):
            raise RuntimeError('材质绑定与上次发送不一致')
    param = api.material_parameters(instance, stamp).get(channel)
    matches = [str(v.parameter_info.name) for v in instance.get_editor_property('texture_parameter_values')
               if package(api.object_path(v.parameter_value)) == package(item['path'])]
    if not param or matches != [param]:
        raise RuntimeError('材质参数已改动或有额外引用')
    switch = ''
    if channel == 'E':
        switch = ('EyeEmissive_UseEmissive' if stamp.get('config', {}).get('materialRole') == 'hero_eye'
                  else 'UseEmissive' if api.item_material_entry(stamp) else 'Use Emissive')
        names = {str(n) for n in api.MEL.get_static_switch_parameter_names(instance)}
        if switch not in names:
            matches = names.intersection({'Use Emissive', 'UseEmissive', 'EyeEmissive_UseEmissive'})
            if len(matches) > 1:
                raise RuntimeError('发光开关无法唯一核实')
            switch = next(iter(matches), '')
    return dict(key=key, path=record['path'], parameter=param, channel=channel, switch=switch)


def inspect_blockout_replacement(job, rows, records, api, replacing):
	# The allow-list comes from the editor's live slots, never from the desktop.
	active = {e['key'] for suit in job['suits'] for e in suit['entries']}
	planned = {item['key'] for item in job.get('removals', [])}
	for key, (item, _) in sorted(replacing.items()):
		if key not in active and key not in planned:
			job.setdefault('removals', []).append(item)
	if not job.get('removals'):
		return {'entries': rows, 'inspectToken': api.digest(rows)}
	if any(key not in records for key in replacing):
		confirmed = api.registry_for_send(job, replacing)
		for key in replacing:
			if key in confirmed:
				records.setdefault(key, confirmed[key])
	return inspect(job, rows, records, api, replacing)


def inspect(job, rows, records, api, replacing=None):
    items = job['removals']
    keys = {item['key'] for item in items}
    current = {row['key']: row for row in rows if row['action'] != 'retained'}
    active = {entry['key']: entry for suit in job['suits'] for entry in suit['entries']}
    if (len(keys) != len(items) or keys.intersection(active) or job.get('associationSync')
            or bool(job.get('removalOnly')) == bool(job['suits'])):
        raise RuntimeError('删除与发送范围冲突，请重新检查')
    allowed = {suit['assetId'] for suit in job['suits'] if not suit.get('selectedSlot')}
    rows = [row for row in rows if row['key'] not in keys]
    dirty = dirty_packages(api)
    loaded = loaded_users(api)
    ready = {}
    # Users precede their dependencies. A protected or unknown user protects
    # everything it still references.
    for item in sorted(items, key=lambda i: ({'material': 1, 'texture': 2}.get(i['kind'], 0), i['key'])):
        key, path = item['key'], item['path']
        row = dict(key=key, name=item.get('name') or key, assetId=item['assetId'], path=path,
                   kind='resourceRemoval', removedKind=item['kind'], action='removeUE',
                   status='ready', message='', removalBindings=[], removalAfter=[])
        rows.append(row)
        try:
            if not job.get('removalOnly') and (item['assetId'] not in allowed or not item.get('eventId')):
                raise RuntimeError('缺少本次资产的删减记录')
            obj, stamp = owned(item, records, api, dirty)
            row['receiptDigest'] = api.digest([stamp, records[key]])
            if replacing and key in replacing:
                _, mesh_keys = replacing[key]
                if any(current.get(k, {}).get('status') != 'ready' or current[k]['action'] not in ('updated','updatedRenamed','repair')
                       or current[k]['assetId'] != item['assetId'] for k in mesh_keys):
                    raise RuntimeError('原色模型尚未全部确认替换')
                row['replacementMeshes'] = sorted(mesh_keys)
                row['message'] = 'AITex 模型保存成功且无其他引用后删除原色实例'
            if any(key in (entry.get(field) or {}).values() for entry in active.values() for field in ('materials', 'textures')):
                raise RuntimeError('当前发送内容仍在使用')
            row['removalHelpers'] = owned_helpers(item, obj, stamp, records, api, dirty, loaded)
            users = references(path, api, records, loaded) - {package(h['path']) for h in row['removalHelpers']}
            for user in sorted(users):
                if any(package(current[k].get('path')) == user for k in row.get('replacementMeshes', [])):
                    continue
                if user in ready:
                    row['removalAfter'].append(ready[user])
                    continue
                material = next((r for r in current.values() if r.get('preserveExistingMaterial')
                                 and r.get('status') == 'ready' and r['action'] in ('unchanged', 'updated')
                                 and package(r.get('path')) == user and r.get('assetId') == item['assetId']), None)
                if (item['kind'] != 'texture' or not material or material.get('preservedMaterialOwner')
                        or set(active[material['key']].get('sharedReferenceKeys', [])) - {material['key']}):
                    raise RuntimeError('仍被引用 ' + user)
                other_owners = {package(v.get('path')) for v in records.values()
                                if v.get('assetId') and v['assetId'] != item['assetId']}
                if other_owners.intersection(references(material['path'], api, records, loaded)):
                    raise RuntimeError('其他资产仍在使用该材质 ' + user)
                change = binding(item, material, records, api, dirty)
                if change['channel'] in active[material['key']].get('textures', {}):
                    raise RuntimeError('当前材质通道仍有贴图')
                row['removalBindings'].append(change)
            ready[package(path)] = key
        except Exception as error:
            row.update(status='protected', message=str(error), removalBindings=[], removalAfter=[], removalHelpers=[])
    return {'entries': rows, 'inspectToken': api.digest([rows, items, bool(job.get('removalOnly'))])}


def unbind(item, change, records, links, api):
    key, channel = change['key'], change['channel']
    if change != binding(item, change, records, api, dirty_packages(api)):
        raise RuntimeError('材质参数已变化，请重新检查')
    obj = api.EAL.load_asset(change['path'])
    old = list(obj.get_editor_property('texture_parameter_values'))
    keep = [v for v in old if not (str(v.parameter_info.name) == change['parameter']
            and package(api.object_path(v.parameter_value)) == package(item['path']))]
    switch = change['switch']
    previous = switch and api.MEL.get_material_instance_static_switch_parameter_value(obj, switch)
    def without_channel(saved):
        result = copy.deepcopy(saved)
        result.get('textures', {}).pop(channel, None)
        result.get('appliedMaterial', {}).get('textures', {}).pop(channel, None)
        if isinstance(result.get('confirmedTextureAdditions'), dict):
            result['confirmedTextureAdditions'].pop(channel, None)
        return result
    try:
        obj.set_editor_property('texture_parameter_values', keep)
        if switch and previous:
            api.MEL.set_material_instance_static_switch_parameter_value(obj, switch, False)
        api.MEL.update_material_instance(obj)
        if (switch and api.MEL.get_material_instance_static_switch_parameter_value(obj, switch)
                or any(package(api.object_path(v.parameter_value)) == package(item['path'])
                       for v in obj.get_editor_property('texture_parameter_values'))):
            raise RuntimeError('材质参数未能解除')
        api.save(obj, without_channel(api.receipt(obj)))
    except Exception:
        obj.set_editor_property('texture_parameter_values', old)
        if switch and previous:
            api.MEL.set_material_instance_static_switch_parameter_value(obj, switch, True)
        api.MEL.update_material_instance(obj)
        raise
    records[key] = without_channel(records[key])
    if key in links:
        links[key] = without_channel(links[key])


def apply(job, rows, records, api):
    import assethive_link_only as store
    import assethive_shared_references as shared
    items = {item['key']: item for item in job['removals']}
    pending = [row for row in rows if row['action'] == 'removeUE' and row['status'] == 'ready']
    completed = set()
    by_key = {row['key']:row for row in rows}
    for row in pending:
        if job['decisions'][row['key']] == 'skip':
            row.update(status='skipped', message='本次跳过')
        elif any(by_key.get(k, {}).get('status') != 'success' for k in row.get('replacementMeshes', [])):
            row.update(status='skipped', message='模型未完成替换，已保留原色材质')
        elif any(r['action'] != 'removeUE' and (r['status'] in ('failed', 'blocked')
                 or r['status'] == 'skipped' and any(b['key'] == r['key'] for b in row['removalBindings'])) for r in rows):
            row.update(status='skipped', message='其他资源未全部发送或保存，已暂停删除')
    pending = [row for row in pending if row['status'] == 'ready']
    if not pending:
        return
    links = store.read_links()
    original_links = copy.deepcopy(links)
    paths = {v['path'].split('.')[0] for row in pending for v in [row] + row['removalBindings'] + row['removalHelpers']}
    shared.preflight([{'path': p} for p in sorted(paths)], api)
    affected = {v['key'] for row in pending for v in [row] + row['removalBindings']}
    if affected.intersection(links):
        # Fail before touching UObjects if the shared store cannot be checked out.
        store.write_links(links)
    # A just-loaded disk asset can still be held by the async loader. In UE
    # 5.8 the editor can report success while such a package remains on disk.
    api.unreal.collect_garbage()
    replaced = {by_key[k]['path'].split('.')[0] for row in pending for k in row.get('replacementMeshes', [])}
    if replaced:
        api.unreal.AssetRegistryHelpers.get_asset_registry().scan_modified_asset_files(
            [shared.filename(path).replace('\\','/') for path in sorted(replaced)])
    loaded = loaded_users(api)
    for row in pending:
        key = row['key']
        item = items[key]
        try:
            if set(row['removalAfter']) - completed:
                raise RuntimeError('上游资源未删除')
            obj, stamp = owned(item, records, api, dirty_packages(api))
            if row['receiptDigest'] != api.digest([stamp, records[key]]):
                raise RuntimeError('删除前归属发生变化')
            helpers = owned_helpers(item, obj, stamp, records, api, dirty_packages(api), loaded)
            if helpers != row['removalHelpers']:
                raise RuntimeError('附属资源的引用发生变化，请重新检查')
            helper_paths = {package(h['path']) for h in helpers}
            allowed = {package(b['path']) for b in row['removalBindings']}
            if references(item['path'], api, records, loaded) - allowed - helper_paths:
                raise RuntimeError('删除前发现额外引用')
            for change in row['removalBindings']:
                unbind(item, change, records, links, api)
            if allowed:
                # Refresh the just-saved packages before testing soft and hard
                # dependencies again. Otherwise UE can return the old disk edge.
                api.unreal.AssetRegistryHelpers.get_asset_registry().scan_modified_asset_files(
                    [shared.filename(change['path'].split('.')[0]).replace('\\', '/') for change in row['removalBindings']])
            if (references(item['path'], api, records) - helper_paths) or allowed.intersection(dirty_packages(api)):
                raise RuntimeError('UE 仍有引用或材质尚未保存，请重新检查')
            deleted = (api.EAL.delete_loaded_assets([obj] + [api.EAL.load_asset(h['path']) for h in helpers])
                       if helpers else api.EAL.delete_loaded_asset(obj))
            if not deleted or any(api.EAL.does_asset_exist(v['path']) or os.path.isfile(shared.filename(v['path'].split('.')[0]))
                                  for v in [item] + helpers):
                raise RuntimeError('UE 未能删除资产，请检查版本控制和文件占用')
            records.pop(key, None)
            links.pop(key, None)
            for users in loaded.values():
                users.difference_update(helper_paths | {package(item['path'])})
            completed.add(key)
            row.update(status='success', message='已从 UE 删除')
        except Exception as error:
            row.update(status='failed', message=str(error))
    if links != original_links:
        store.write_links(links)
    api.write_registry(records)
