def inspect(job, api):
    records = api.read_registry()
    keys = {entry['key'].removesuffix(':blockout') for suit in job.get('suits', [])
            for entry in suit.get('entries', []) if entry.get('kind') == 'staticMesh'
            and entry['key'].startswith(suit['assetId'] + ':staticMesh:')}
    indexed = api.owned_objects(list(keys | {key + suffix for key in keys
                                          for suffix in (':blockout', 'blockout', 'blockout:blockout')}))
    rows = []
    for suit in job.get('suits', []):
        for entry in suit.get('entries', []):
            if entry.get('kind') != 'staticMesh':
                continue
            base_key = entry['key'].removesuffix(':blockout')
            if not base_key.startswith(suit['assetId'] + ':staticMesh:'):
                continue
            candidates = []
            for key in (base_key, base_key + ':blockout', base_key + 'blockout', base_key + 'blockout:blockout'):
                previous = records.get(key, {})
                obj = api.load(previous.get('path'))
                matches = indexed.get(key, [])
                confirmed = obj and previous.get('linkOnly') and not str(api.EAL.get_metadata_tag(obj, api.KEY) or '')
                if len(matches) > 1 and not confirmed:
                    raise RuntimeError('模型对应多个 UE 对象，请在管理 UE 资源中确认位置：' + entry['name'])
                if matches and not confirmed:
                    obj = matches[0]
                if not obj or obj.get_class().get_name() != 'StaticMesh':
                    continue
                owner = str(api.EAL.get_metadata_tag(obj, api.KEY) or '')
                if owner != key and not (not owner and previous.get('linkOnly')):
                    continue
                saved = api.receipt(obj, previous)
                if saved.get('kind') != 'staticMesh' or not saved.get('sourceHash'):
                    continue
                mode = 'blockout' if saved.get('config', {}).get('materialMode') == 'blockout' or key.endswith(':blockout') else 'formal'
                canonical_key = key
                if key not in (base_key, base_key + ':blockout'):
                    candidate = {**saved, 'key': base_key + ':blockout'}
                    if not api.legacy_blockout_mesh_key_matches(candidate, key, saved):
                        continue
                    canonical_key = candidate['key']
                bindings = {api.slot_name(slot): api.object_path(slot.material_interface)
                            for slot in obj.get_editor_property('static_materials') if slot.material_interface}
                candidates.append({'baseKey': base_key, 'key': canonical_key, 'path': api.object_path(obj),
                                   'sourceHash': saved['sourceHash'], 'materialMode': mode, 'materialBindings': bindings})
            matching = [row for row in candidates if row['sourceHash'] == entry.get('sourceHash')]
            requested = entry.get('materialSourceMode') or entry.get('config', {}).get('materialMode') or 'formal'
            available = matching or candidates
            preferred = [row for row in available if row['materialMode'] == requested]
            selected = preferred or available
            # Both old unsuffixed and newer stage-specific objects may exist.
            # Prefer the current stage identity without deleting the old object.
            exact = [row for row in selected if row['key'] == base_key + (':blockout' if requested == 'blockout' else '')]
            if len(exact) == 1:
                selected = exact
            if len(selected) == 1:
                rows.append(selected[0])
    return {'entries': rows}
