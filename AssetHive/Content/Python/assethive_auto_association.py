"""Recover verified locations without importing, moving or saving UE assets."""
import copy
import uuid


def prepare(job, api):
    import assethive_association_sync as resolver
    import assethive_link_only as store
    candidate = copy.deepcopy(job)
    candidate.update(associationSync=True, pathOnly=True)
    candidate.pop('_associationPrepared', None)
    resolver.prepare(candidate, api)
    records, links = api.read_registry(), store.read_links()
    changed = False
    for suit in candidate['suits']:
        for entry in suit['entries']:
            path = entry.get('associationExistingPath')
            if not path or entry.get('associationError'):
                continue
            obj = api.load(path)
            if not obj:
                continue
            old = records.get(entry['key'], {})
            linked = links.get(entry['key'], {})
            canonical = entry.get('associationCanonicalPath', entry['targetPath'])
            if (linked.get('linkRevision') and api.same_ue_package(linked.get('path'), path)
                    and api.same_ue_package(linked.get('associationCanonicalPath'), canonical)):
                continue
            # A location match never claims that incoming content was imported.
            baseline = old if api.same_ue_package(old.get('path'), path) else {}
            links[entry['key']] = {**baseline, 'key': entry['key'], 'kind': entry['kind'],
                'assetId': suit['assetId'], 'name': entry['name'], 'path': api.object_path(obj),
                'targetPath': path, 'associationExistingPath': path, 'associationCanonicalPath': canonical,
                'linkOnly': True, 'pathOnly': True, 'linkRevision': uuid.uuid4().hex}
            owner = str(api.EAL.get_metadata_tag(obj, api.KEY) or '')
            if entry['kind'] == 'material' and owner and owner != entry['key']:
                links[entry['key']]['preservedMaterialOwner'] = owner
            changed = True
    if changed:
        store.write_links(links)
    return changed


def recover_status(records, snapshot, api):
    """Lightweight startup repair, using native identity/path evidence only."""
    import assethive_link_only as store
    links = store.read_links()
    selected, changed = {}, False
    for key, value in records.items():
        matches = [row for row in snapshot['assets'] if row['key'] == key]
        known = next((row for row in snapshot['assets'] if api.same_ue_package(row['path'], value.get('path'))
                      and (row['key'] == key or value.get('linkOnly') and
                           (not row['key'] or value.get('preservedMaterialOwner') == row['key']))), None)
        chosen = known or (matches[0] if len(matches) == 1 else None)
        if not chosen:
            continue
        selected[key] = chosen['path']
        linked = links.get(key, {})
        if linked.get('linkRevision') and api.same_ue_package(linked.get('path'), chosen['path']):
            continue
        path = chosen['path'].split('.', 1)[0]
        links[key] = {**value, 'key': key, 'path': chosen['path'], 'targetPath': path,
                      'associationExistingPath': path,
                      'associationCanonicalPath': value.get('associationCanonicalPath') or value.get('targetPath') or path,
                      'linkOnly': True, 'pathOnly': True, 'linkRevision': uuid.uuid4().hex}
        changed = True
    if changed:
        store.write_links(links)
    return selected
