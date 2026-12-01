"""One-send approval for explicit changes to an existing Skeleton hierarchy."""
import hashlib
import json
import re


def engine_name(value):
    return re.sub(r'[.,/`%]', '_', value.rsplit(':', 1)[-1]).strip().replace(' ', '-')


def conflict(entry, incoming, target, conflicts):
    source_names = {engine_name(bone['name']).lower(): bone['name'] for bone in entry.get('bones', [])}
    target_names = {bone['name'].lower(): bone['name'] for bone in entry.get('targetBones', [])}
    changes = sorted(({'bone': source_names.get(bone['name'], bone['name']),
                       'oldParent': target_names.get(target[bone['name']], target[bone['name']]),
                       'newParent': source_names.get(bone['parent'], bone['parent']),
                       'engineBone': engine_name(source_names.get(bone['name'], bone['name'])),
                       'engineNewParent': engine_name(source_names.get(bone['parent'], bone['parent']))} for bone in conflicts), key=lambda item: item['bone'].lower())
    signature = {'key': entry['key'], 'path': entry.get('skeletonPath'), 'sourceHash': entry.get('sourceHash'),
                 'source': incoming, 'target': sorted(target.items()), 'changes': changes}
    token = hashlib.sha256(json.dumps(signature, sort_keys=True, ensure_ascii=False).encode()).hexdigest()
    return {'token': token, 'path': entry.get('skeletonPath', ''), 'changes': changes,
            'confirmed': entry.get('skeletonHierarchyApproval') == token}


def validate_batch(entries):
    """Two deliveries cannot set the same shared bone to different parents."""
    claims = {}
    for entry in entries:
        if entry.get('kind') != 'skeletalMesh':
            continue
        path = entry.get('skeletonPath', '').split('.')[0].casefold()
        for bone in entry.get('bones', []):
            identity = (path, engine_name(bone['name']).casefold())
            parent = engine_name(bone['parent']).casefold()
            prior = claims.get(identity)
            if prior and prior[0] != parent:
                raise RuntimeError('本次两个模型对同一根骨的要求不同：' + bone['name'] + '。'
                                   + prior[1] + ' 接在 ' + (prior[0] or '根节点') + '；'
                                   + entry['name'] + ' 接在 ' + (parent or '根节点') + '。请分别选择骨架后发送。')
            claims[identity] = (parent, entry['name'])
