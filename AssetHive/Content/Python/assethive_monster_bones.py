"""Restore gameplay joints on monster bodies, never on weapons or secondary meshes."""
import json
import re

import unreal

REQUIRED = ('Attach_Bone_01', 'Attach_Bone_02', 'Attach_Bone_03', 'Lock_Camera_Bone')
COMMON = '/Game/Characters/Monster/0_Common/Mesh/SKEL_Monster_Biped'


def is_body(job, entry):
    if (entry.get('kind') != 'skeletalMesh' or entry.get('config', {}).get('family') != 'monster'
            or job.get('associationSync') or job.get('linkOnly')):
        return False
    path = entry.get('targetPath', '').split('.')[0]
    return (not re.search(r'/(Weapon|Auxiliary)/', path, re.I)
            and bool(re.fullmatch(r'SK_(?!WP_).+_\d{2}(?:_(?:Body|Main))?(?:_Blockout)?',
                                  entry.get('name', ''), re.I))
            and not re.search(r'_(?:WP|Aux|Proxy|Mount|Weapon)_', entry['name'], re.I))


def mesh_joints(mesh):
    """Skeleton assets can list joints the actual component cannot resolve."""
    if not mesh:
        return {}
    component = unreal.SkeletalMeshComponent()
    try:
        component.set_skeletal_mesh_asset(mesh)
        result = {}
        for name in REQUIRED:
            index = component.get_bone_index(name)
            if index >= 0:
                result[name] = (str(component.get_parent_bone(name)), component.get_ref_pose_transform(index))
        return result
    finally:
        component.set_skeletal_mesh_asset(None)


def hierarchy(skeleton):
    rows = json.loads(unreal.AssetHiveModelCatalogLibrary.get_link_skeleton_bones(skeleton))
    return {row['name'].casefold(): row['parent'] for row in rows}


def plan(entry, row, mesh, skeleton, check_writable):
    # A pure repair does not reimport geometry, even when the FBX is still missing these joints.
    if mesh and (entry.get('skeletonImportRequired') is False or row['action'] in ('unchanged', 'repair')):
        existing = mesh_joints(mesh)
        missing = [name for name in REQUIRED if name not in existing]
    else:
        incoming = {bone['name'].casefold() for bone in entry['bones']}
        missing = [name for name in REQUIRED if name.casefold() not in incoming]
    if not missing:
        return
    if skeleton:
        target = hierarchy(skeleton)
        additions = [name for name in missing if name.casefold() not in target]
        if additions:
            check_writable(dict(entry, skeletonAddedBones=additions))
            row['gameplaySkeletonAdditions'] = additions
    if row['action'] == 'unchanged':
        row.update(action='repair', repairGameplayBonesOnly=True, message='')
    row['gameplayBones'] = missing
    row['message'] = (row.get('message', '') + ' 将自动补齐游戏挂点 ' + '、'.join(missing)).strip()


def joint_poses(missing, previous, skeleton, root):
    # Restore the local pose, not the animated pose. Never change a bone already
    # supplied by the new mesh. A first delivery can use the project rig defaults.
    target = hierarchy(skeleton)
    reference = skeleton.get_reference_pose()
    common_pose = None
    result = {}
    for name in missing:
        if name in previous:
            result[name] = previous[name]
        elif name.casefold() in target:
            result[name] = (target[name.casefold()], reference.get_ref_bone_pose(name))
        else:
            if common_pose is None:
                common = unreal.EditorAssetLibrary.load_asset(COMMON)
                if not common:
                    raise RuntimeError('无法读取怪物公共挂点参考骨架：' + COMMON)
                common_pose = common.get_reference_pose()
            if name.casefold() not in {str(b).casefold() for b in common_pose.get_bone_names()}:
                raise RuntimeError('怪物公共参考骨架缺少 ' + name)
            result[name] = (root, common_pose.get_ref_bone_pose(name))
    return result


def restore(mesh, entry, previous, checkout):
    present = mesh_joints(mesh)
    missing = [name for name in REQUIRED if name not in present]
    if not missing:
        return []
    skeleton = mesh.get_editor_property('skeleton')
    target = hierarchy(skeleton)
    extend = any(name.casefold() not in target for name in missing)
    if extend and checkout(entry) != skeleton:
        raise RuntimeError('实际骨架与待扩展骨架不一致，请重新检查。')
    catalog = unreal.AssetHiveModelCatalogLibrary
    # SkeletonModifier normally edits its assigned Skeleton too. Use the importer's
    # private clone, then merge only genuinely new joints into the actual target.
    parsed = catalog.parse_link_mesh_source(mesh, entry['sourcePath'])
    if not parsed:
        raise RuntimeError('无法创建补齐挂点所需的临时骨架。')
    try:
        private = parsed.get_editor_property('skeleton')
        if not private or private == skeleton or not private.get_path_name().startswith('/Engine/Transient.'):
            raise RuntimeError('无法隔离临时骨架，已保留原骨架。')
        modifier = unreal.SkeletonModifier()
        if not modifier.set_skeletal_mesh(mesh):
            raise RuntimeError('无法读取模型的参考骨骼。')
        bones = {str(b).casefold(): str(b) for b in modifier.get_all_bone_names()}
        poses = joint_poses(missing, previous, skeleton, next(iter(bones.values())))
        for name, (parent, pose) in poses.items():
            if parent.casefold() not in bones or target.get(name.casefold(), parent).casefold() != parent.casefold():
                raise RuntimeError('不能改变已有挂点的父骨，请核对 ' + name + ' / ' + parent)
            if not modifier.add_bone(name, bones[parent.casefold()], pose):
                raise RuntimeError('未能补齐游戏挂点：' + name)
        mesh.skeleton = private
        try:
            if not modifier.commit_skeleton_to_skeletal_mesh():
                raise RuntimeError('未能写回游戏挂点。')
        finally:
            mesh.skeleton = skeleton
        if not catalog.assign_existing_skeleton(mesh, skeleton, extend):
            raise RuntimeError('补齐挂点后未能恢复原骨架关联。')
    finally:
        catalog.release_link_mesh_source(parsed)
    if set(mesh_joints(mesh)) != set(REQUIRED) or mesh.get_editor_property('skeleton') != skeleton:
        raise RuntimeError('补齐后模型上的游戏挂点或骨架关联不完整。')
    if extend:
        merged = hierarchy(skeleton)
        if not all(name.casefold() in merged for name in missing):
            raise RuntimeError('新增游戏挂点未完整登记到目标骨架。')
        if not unreal.EditorAssetLibrary.save_loaded_asset(skeleton, only_if_is_dirty=True):
            raise RuntimeError('无法保存扩展后的怪物骨架。')
    return missing


def virtual_bones(mesh):
    component = unreal.SkeletalMeshComponent()
    try:
        component.set_skeletal_mesh_asset(mesh)
        return {name for name in (str(component.get_bone_name(i)) for i in range(component.get_num_bones()))
                if name.startswith('VB ')}
    finally:
        component.set_skeletal_mesh_asset(None)


def refresh_virtual_bones(mesh, expected):
    # SkeletonModifier recreates the raw reference tree. PostLoad derives the
    # virtual bones from the assigned Skeleton. Only reload this saved mesh.
    if not expected or expected.issubset(virtual_bones(mesh)):
        return mesh
    package = mesh.get_outer()
    path = package.get_path_name()
    utility = unreal.EditorLoadingAndSavingUtils
    if package in utility.get_dirty_content_packages():
        raise RuntimeError('模型仍有未保存的修改，不能刷新虚拟骨：' + path)
    ok, reason = utility.reload_packages([package], unreal.ReloadPackagesInteractionMode.ASSUME_POSITIVE)
    if not ok:
        raise RuntimeError(str(reason) or '无法刷新模型虚拟骨：' + path)
    mesh = unreal.EditorAssetLibrary.load_asset(path)
    if not mesh or not expected.issubset(virtual_bones(mesh)) or set(mesh_joints(mesh)) != set(REQUIRED):
        raise RuntimeError('保存后模型上的虚拟骨或游戏挂点不完整：' + path)
    return mesh
