"""Explicit SK inspection. Keep the lightweight presence query asset-load free."""
import hashlib
import json
import os
import re


def read_mesh(obj, library):
    report = json.loads(library.inspect_character_sk(obj))
    if report.get('error') or not report.get('levels') or not isinstance(report.get('bindings'), list):
        raise RuntimeError(report.get('error') or 'UE 未返回完整的 SK 分区信息')
    if report.get('path') != obj.get_path_name():
        raise RuntimeError('SK 已移动，请重新检查路径')
    return report


def read_sim_only(path):
    """Read an explicit, self-contained SimOnly layer. No Dataflow import."""
    from pxr import Usd
    if not os.path.isabs(path) or os.path.splitext(path)[1].lower() not in ('.usd', '.usdc', '.usda'):
        raise RuntimeError('请选择完整路径的模拟 USD')
    def digest():
        md5 = hashlib.md5()
        with open(path, 'rb') as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b''):
                md5.update(chunk)
        return md5.hexdigest()
    before = digest()
    # Anonymous layer avoids stale content in the editor layer cache.
    from pxr import Sdf
    layer = Sdf.Layer.OpenAsAnonymous(path)
    if not layer or layer.subLayerPaths or layer.GetExternalReferences():
        raise RuntimeError('USD 有外部依赖或无法读取，请核对完整交付')
    stage = Usd.Stage.Open(layer, load=Usd.Stage.LoadNone)
    roots = stage.GetPseudoRoot().GetChildren()
    meshes = [p for p in stage.Traverse() if p.GetTypeName() == 'Mesh']
    if (len(roots) != 1 or roots[0].GetAttribute('zion:clothMode').Get() != 'SimOnly'
            or len(meshes) != 1 or not meshes[0].GetAttribute('points').Get()):
        raise RuntimeError('需要只有一个有效模拟网格的 SimOnly USD')
    root = roots[0]
    block = root.GetChild('ClothBindings')
    if not block or not block.GetChildren():
        raise RuntimeError('USD 缺少 ClothBindings')
    sets = {}
    for prim in block.GetChildren():
        rel = prim.GetRelationship('chaos:simTarget')
        if not rel or not rel.HasAuthoredTargets():
            raise RuntimeError('面集缺少明确的模拟目标或空关系 ' + prim.GetName())
        targets = rel.GetTargets()
        if any(not t.HasPrefix(meshes[0].GetPath()) or not stage.GetPrimAtPath(t) for t in targets):
            raise RuntimeError('面集引用了无效模拟目标 ' + prim.GetName())
        rigid = prim.GetAttribute('zion:rigidPoints')
        points = rigid.Get() if rigid else None
        if points is not None and len(points) != 3:
            raise RuntimeError('刚性挂饰的三点关系异常 ' + prim.GetName())
        sets[prim.GetName()] = {'active': bool(targets), 'rigid': bool(targets and points is not None)}
    if before != digest():
        raise RuntimeError('检查期间 USD 已变化，请重试')
    return {'name': root.GetName(), 'md5': before, 'sets': sets}


def inspect_targets(job, api):
    library = api.unreal.AssetHiveModelCatalogLibrary
    if not hasattr(library, 'inspect_character_sk'):
        raise RuntimeError('请更新 AssetHive 插件并重启 UE，再检查 SK 布料')
    rows = []
    for suit in job.get('suits', []):
        asset_id = suit['assetId']
        targets = suit.get('entries', [])
        if not targets:
            targets = [dict(key=k, path=v.get('path')) for k, v in api.read_registry(status_only=True).items()
                       if v.get('kind') == 'skeletalMesh' and v.get('assetId') == asset_id]
        for entry in targets:
            path = entry.get('path') or ''
            row = dict(key=entry['key'], assetId=asset_id, path=path)
            try:
                if not re.fullmatch(r'/Game/(?:[^/.:\\]+/)*[^/.:\\]+(?:\.[^/.:\\]+)?', path):
                    raise RuntimeError('请选择 /Game 下的骨骼模型')
                obj = api.EAL.load_asset(path) if api.EAL.does_asset_exist(path) else None
                if not isinstance(obj, api.unreal.SkeletalMesh):
                    raise RuntimeError('未找到目标 SK，请核对工程与路径')
                actual = obj.get_path_name()
                if path.lower() not in (actual.lower(), actual.split('.')[0].lower()):
                    raise RuntimeError('目标已重定向，请核实真实路径')
                row['skInventory'] = read_mesh(obj, library)
                if job.get('skSourceUsd'):
                    row['usd'] = [read_sim_only(file) for file in job['skSourceUsd']]
            except Exception as exc:
                row['error'] = str(exc)
            rows.append(row)
    return {'entries': rows}


def protect_reimport(obj, entry, row, prior, api, delivery=None):
    """Match the apply branch. A material-only update does not reimport the SK."""
    if not obj or row['action'] in ('unchanged', 'retained', 'repair', 'renamed', 'relinked'):
        return
    if api.same_mesh_source(prior, entry) and not entry.get('skeletonParentChanges') and not row.get('repairImportSettings'):
        return
    library = getattr(api.unreal, 'AssetHiveModelCatalogLibrary', None)
    if not hasattr(library, 'inspect_character_sk'):
        # Older DLLs can identify references, but cannot prove that a section is bound.
        if obj.get_editor_property('mesh_clothing_assets'):
            raise RuntimeError('当前 SK 有布料引用，请更新插件并核对布料后再重导')
        return
    # A clothing reference alone already rules out an unprotected FBX
    # replacement. Do not wait for a render build just to reach that decision.
    # Empty or unreadable references prove nothing: still check orphan mappings.
    if not delivery or not delivery.get('pointSource'):
        try:
            references = obj.get_editor_property('mesh_clothing_assets')
        except Exception:
            references = None
        if references:
            raise RuntimeError('已保护现有布料引用，未重导模型。请在布料页补齐与新版 SK 匹配的同名标记 FBX 和配套 USD。')
    report = read_mesh(obj, library)
    sections = [s for level in report['levels'] for s in level['sections']]
    bound = [s for s in sections if s.get('guid')]
    if report['bindings'] or bound or any(s.get('totalMappings') for s in sections):
        row['skInventory'] = report
        # Only relax the old guard for a complete managed delivery. A legacy FBX
        # reimport can lose every section while keeping the original wrappers.
        if (delivery and delivery.get('pointSource') and hasattr(library, 'process_character_cloth')
                and delivery.get('sk', '').casefold() == entry.get('name', '').casefold() and report['bindings']):
            names = {os.path.splitext(f['name'])[0].casefold() for f in delivery['sources']}
            linked = [(b.get('ca') or '').split('/')[-1].split('.')[0].casefold() for b in report['bindings']]
            if (len(set(linked)) == len(linked) and set(linked) <= names
                    and {s['guid'] for s in bound} <= {b['guid'] for b in report['bindings']}):
                return
        if not bound:
            raise RuntimeError('SK 有布料引用但未绑定分区，已阻止重导。请在布料页补齐同名标记 FBX 和配套 USD。')
        raise RuntimeError('已保护现有布料绑定。重导模型前请在布料页补齐同名标记 FBX 和配套 USD。')
