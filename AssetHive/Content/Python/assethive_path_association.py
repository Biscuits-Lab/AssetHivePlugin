"""Associate existing package locations without importing or saving assets."""
import time
import uuid
import json
from pathlib import Path
import assethive_suit_import as api
import assethive_association_sync as resolver
import assethive_link_only as store


def inspect(job):
    job['associationSync'] = True
    job['pathOnly'] = True
    resolver.prepare(job, api)
    previous = api.read_registry()
    rows = []
    for suit in job['suits']:
        for entry in suit['entries']:
            obj = api.load(entry.get('associationExistingPath'))
            row = {key: entry[key] for key in ('key', 'name', 'kind', 'targetPath')}
            row.update(assetId=suit['assetId'], status='ready', action='linked', path=api.object_path(obj),
                       effectiveExternalMaterials=entry.get('externalMaterials', {}))
            if entry.get('associationError'):
                row.update(status='blocked', message=entry['associationError'])
            elif not obj:
                row.update(status='missing', action='missing', message='未找到对应 UE 资源；可先关联已找到的项目，缺少的资源以后发送。')
            else:
                old = previous.get(entry['key'], {})
                row['owner'] = str(api.EAL.get_metadata_tag(obj, api.KEY))
                row['canonicalPath'] = entry.get('associationCanonicalPath', entry['targetPath'])
                row['message'] = '只关联这个 UE 位置，不修改模型、材质或贴图。需要更新时再点击发送到 UE。'
                if old.get('sourceHash') and entry.get('sourceHash') and old['sourceHash'] != entry['sourceHash']:
                    row['message'] = '已记录的源文件版本不同；仍可关联此位置，之后发送时按 AssetHive 更新。'
                elif old and api.same_ue_package(old.get('path'), row['path']):
                    row.update(action='unchanged', message='已关联此 UE 位置。')
                row['skeletonPath'] = entry.get('skeletonPath', '')
                row['physicsAssetPath'] = entry.get('config', {}).get('physicsAssetPath', '')
                row['referencePaths'] = entry.get('associationReferencePaths', [])
    # Each entry must have a row even when one destination was not found.
            rows.append(row)
    token = uuid.uuid4().hex
    store.atomic_json(store.check_dir(token) / 'locations.json', {'at': time.time(), 'entries': rows, 'associationSearchMessage': job.get('associationSearchMessage', '')})
    return {'entries': rows, 'inspectToken': token, 'associationSearchMessage': job.get('associationSearchMessage', '')}


def apply(job):
    file = store.check_dir(job['inspectToken']) / 'locations.json'
    state = json.loads(file.read_text(encoding='utf8'))
    if time.time() - state['at'] > 1800:
        raise RuntimeError('检查已失效，请重新查找 UE 位置')
    rows = state['entries']
    if any(row['status'] == 'blocked' for row in rows):
        raise RuntimeError('存在多个候选或归属冲突，请先确认对应位置')
    links = store.read_links()
    records = api.read_registry()
    changed = False
    for row in rows:
        if row['status'] == 'missing':
            continue
        obj = api.load(row['path'])
        if not obj or str(api.EAL.get_metadata_tag(obj, api.KEY)) != row['owner']:
            raise RuntimeError('UE 位置或归属已变化，请重新查找：' + row['name'])
        old = records.get(row['key'], {})
        if old and api.same_ue_package(old.get('path'), row['path']):
            references = sorted(set(old.get('associationReferencePaths', [])) | set(row.get('referencePaths', [])))
            linked = links.get(row['key'], {})
            confirmed = (linked.get('key') == row['key'] and linked.get('kind') == row['kind']
                         and linked.get('linkRevision')
                         and api.same_ue_package(linked.get('path'), row['path'])
                         and api.same_ue_package(linked.get('associationExistingPath'), row['path'])
                         and api.same_ue_package(linked.get('associationCanonicalPath'), row['canonicalPath']))
            if not confirmed or references != sorted(linked.get('associationReferencePaths', [])):
                # A local send receipt is not a project-shared location choice.
                # Persist this confirmation while preserving the actual baseline.
                links[row['key']] = {**old, 'key': row['key'], 'kind': row['kind'], 'assetId': row['assetId'],
                                     'path': row['path'], 'targetPath': row['path'].split('.', 1)[0],
                                     'associationExistingPath': row['path'].split('.', 1)[0],
                                     'associationCanonicalPath': row['canonicalPath'],
                                     'linkOnly': True, 'pathOnly': True,
                                     'associationReferencePaths': references, 'linkRevision': uuid.uuid4().hex}
                changed = True
            row.update(status='unchanged', action='unchanged', message='已关联此 UE 位置，资源内容未修改。')
            continue
        # No source fingerprint/baseline is claimed: a destination association
        # does not prove that UE and library contents are equal.
        links[row['key']] = {'key': row['key'], 'assetId': row['assetId'], 'kind': row['kind'],
                             'path': row['path'], 'targetPath': row['path'].split('.', 1)[0],
                             'associationCanonicalPath': row['canonicalPath'],
                             'associationExistingPath': row['path'].split('.', 1)[0],
                             'linkOnly': True, 'pathOnly': True, 'linkRevision': uuid.uuid4().hex,
                             'externalMaterials': row['effectiveExternalMaterials']}
        links[row['key']]['associationReferencePaths'] = row.get('referencePaths', [])
        if row.get('skeletonPath'):
            links[row['key']]['linkedSkeletonPath'] = row['skeletonPath']
            links[row['key']]['skeletonPath'] = row['skeletonPath']
            links[row['key']]['config'] = {'physicsAssetPath': row.get('physicsAssetPath', '')}
        row.update(status='success', action='linked', message='已关联此 UE 位置，资源内容未修改。')
        changed = True
    if changed:
        store.write_links(links)
    return {'entries': rows, 'inspectToken': job['inspectToken'], 'associationSearchMessage': state.get('associationSearchMessage', '')}


def run(job):
    return inspect(job) if job['phase'] == 'pathInspect' else apply(job)
