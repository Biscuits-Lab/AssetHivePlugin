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


def _unbound_embedded_cloth(report):
    # 旧 SK 可保留未启用的内嵌布料。只接受每级都明确报告零映射的情况。
    for ref in report['bindings']:
        guid = ref.get('guid', '')
        if ref.get('ca') != '' or not re.fullmatch('[0-9a-fA-F]{32}', guid or '') or not int(guid, 16):
            return False
    for index, level in enumerate(report['levels']):
        if level.get('index') != index or not level.get('sections'):
            return False
        for slot, section in enumerate(level['sections']):
            if (section.get('index') != slot or section.get('vertices', 0) <= 0
                    or 'guid' in section or 'clothLod' in section
                    or section.get('mappingCount') != 0 or section.get('totalMappings') != 0):
                return False
    return True


def preserved_cloth_state(obj, library):
    """保留 SK 的布料对象和原有绑定状态，不从磁盘重导外部 CA 或 PHYS。"""
    report = read_mesh(obj, library)
    refs = report['bindings']
    wrappers = obj.get_editor_property('mesh_clothing_assets')
    if not refs or len(refs) != len(wrappers):
        raise RuntimeError('布料对象和分区引用不一致。')
    for wrapper, ref in zip(wrappers, refs):
        kind = wrapper.get_class().get_name()
        if kind == 'ClothingAssetCommon' and not ref.get('ca'):
            continue
        if kind == 'ChaosClothAssetSKMClothingAsset' and ref.get('ca') and ref.get('sim0'):
            continue
        raise RuntimeError('布料引用或模拟数据不完整，无法安全保留原绑定。')
    bound = []
    for level in report['levels']:
        for section in level['sections']:
            count = section.get('mappingCount', 0)
            total = section.get('totalMappings', 0)
            vertices = section.get('vertices', 0)
            if section.get('guid') or count or total:
                # 同一个顶点可能有多个映射。
                if (not section.get('guid') or section.get('clothLod', -1) < 0 or
                        not 0 < vertices <= count <= total or count % vertices):
                    raise RuntimeError('布料分区映射不完整。')
                bound.append([level['index'], section])
    guids = {ref.get('guid', '') for ref in refs}
    matched = guids == {s['guid'] for _, s in bound} if bound else _unbound_embedded_cloth(report)
    if (not matched or len(guids) != len(refs)
            or any(not ref['binding'].startswith(report['path'] + ':') for ref in refs)):
        raise RuntimeError('布料引用与分区不一致。')
    physics = obj.get_editor_property('physics_asset')
    return dict(bindings=refs, levels=len(report['levels']), sections=bound, skeleton=obj.get_editor_property('skeleton').get_path_name(),
                physics=physics.get_path_name() if physics else '', sameLod=report.get('sameLod'))


def verify_preserved_cloth(obj, library, before):
    # FBX 工厂返回成功时仍可能缺失分区，必须在保存前复核所有已有绑定。
    if preserved_cloth_state(obj, library) != before:
        raise RuntimeError('重导后布料的分区、骨架或碰撞关联发生变化。')


def restore_clothed_mesh(package, before, api):
    """只重载本次操作开始前没有未保存修改的目标模型包。"""
    path = package.get_path_name()
    utility = api.unreal.EditorLoadingAndSavingUtils
    restored, reason = utility.reload_packages([package], api.unreal.ReloadPackagesInteractionMode.ASSUME_POSITIVE)
    if not restored:
        raise RuntimeError(str(reason) or 'UE 无法重新加载模型。')
    verify_preserved_cloth(api.EAL.load_asset(path), api.unreal.AssetHiveModelCatalogLibrary, before)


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
    # 仅更新模型时沿用 UE 的布料。显式交付布料源时仍走配套源文件检查。
    if not delivery or not delivery.get('pointSource'):
        try:
            references = obj.get_editor_property('mesh_clothing_assets')
        except Exception:
            references = None
        if references:
            supported = ('ClothingAssetCommon', 'ChaosClothAssetSKMClothingAsset')
            if not delivery and all(hasattr(ref, 'get_class') and ref.get_class().get_name() in supported
                                    for ref in references):
                if entry.get('skeletonParentChanges') or entry.get('skeletonAddedBones'):
                    raise RuntimeError('骨架结构有变，请先核对原有布料与骨骼。')
                if obj.get_outer() in api.unreal.EditorLoadingAndSavingUtils.get_dirty_content_packages():
                    raise RuntimeError('当前模型有未保存的修改，请先保存该模型再重导。')
                state = preserved_cloth_state(obj, library)
                if not state['sections']:
                    if entry.get('skeletonPath') and not api.same_ue_package(entry['skeletonPath'], state['skeleton']):
                        raise RuntimeError('所选骨架与原模型不一致，无法保留内嵌布料。')
                    row['message'] = '保留未绑定的内嵌布料，更新模型。不会自动绑定布料。'
                elif any(ref.get('ca') for ref in state['bindings']):
                    if row.get('poseMismatchBone'):
                        raise RuntimeError('参考姿势需要重导模型，当前外部 CA 只能保留布料并更新权重。请先核对配套布料，未改动模型。')
                    if not hasattr(library, 'reimport_character_skin_weights'):
                        raise RuntimeError('请更新 UE 插件并重启编辑器，当前版本不支持保留外部 CA 更新权重。')
                    if entry.get('skeletonPath') and not api.same_ue_package(entry['skeletonPath'], state['skeleton']):
                        raise RuntimeError('所选骨架与原布料模型不一致，无法只更新权重。')
                    row['message'] = '仅同步蒙皮权重，沿用已有外部 CA、分区映射和 PHYS。'
                row['preservedCloth'] = state
                return state
            raise RuntimeError('已保护现有布料引用，未重导模型。请在布料页补齐与新版 SK 匹配的同名标记 FBX 和配套 USD。')
    report = read_mesh(obj, library)
    sections = [s for level in report['levels'] for s in level['sections']]
    bound = [s for s in sections if s.get('guid')]
    if report['bindings'] or bound or any(s.get('totalMappings') for s in sections):
        row['skInventory'] = report
        # 没有可验证的布料对象时，不放行孤立映射。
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
