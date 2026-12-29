"""Monster gameplay bones must be present on the mesh, not just its Skeleton."""
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch
from test_suit_import import module
import assethive_monster_bones as bones


def body(**overrides):
    return dict({'kind': 'skeletalMesh', 'name': 'SK_Sample_01', 'config': {'family': 'monster'},
                 'targetPath': '/Game/Characters/Monster/1_Boss/Sample/Mesh/SkeletalMesh/SK_Sample_01',
                 'bones': [{'name': 'Root'}]}, **overrides)


class MonsterBoneTests(unittest.TestCase):
    def test_scope(self):
        self.assertTrue(bones.is_body({}, body()))
        for job in ({'linkOnly': True}, {'associationSync': True}):
            self.assertFalse(bones.is_body(job, body()))
        for family in ('npc', 'item', 'suit', 'weapon'):
            self.assertFalse(bones.is_body({}, body(config={'family': family})))
        for name in ('SK_WP_Sample_01', 'SK_Sample_01_Mount', 'SK_Sample_01_Aux_Cape', 'SK_Sample_01_WP_01'):
            self.assertFalse(bones.is_body({}, body(name=name)))
        self.assertFalse(bones.is_body({}, body(kind='staticMesh')))

    def test_complete_import_needs_no_repair_or_checkout(self):
        row = {'action': 'updated'}
        entry = body(bones=[{'name': n.lower()} for n in bones.REQUIRED])
        bones.plan(entry, row, None, object(), self.fail)
        self.assertEqual(row, {'action': 'updated'})
        with patch.object(bones, 'mesh_joints', return_value=dict.fromkeys(bones.REQUIRED)):
            self.assertEqual(bones.restore(object(), entry, {}, self.fail), [])

    def test_missing_source_bones_use_existing_skeleton_without_extending_it(self):
        row = {'action': 'updated'}
        entry = body(bones=[{'name': 'Attach_Bone_02'}])
        with patch.object(bones, 'hierarchy', return_value={n.lower(): 'Root' for n in bones.REQUIRED}):
            bones.plan(entry, row, object(), object(), self.fail)
        self.assertEqual(row['gameplayBones'], ['Attach_Bone_01', 'Attach_Bone_03', 'Lock_Camera_Bone'])
        self.assertNotIn('gameplaySkeletonAdditions', row)
        self.assertEqual(row['action'], 'updated')

    def test_same_source_can_repair_the_mesh_without_reimport(self):
        row = {'action': 'unchanged', 'message': '无需发送'}
        check = Mock()
        with patch.object(bones, 'mesh_joints', return_value={'Attach_Bone_02': object()}), \
                patch.object(bones, 'hierarchy', return_value={n.lower(): 'Root' for n in bones.REQUIRED[:3]}):
            bones.plan(body(skeletonImportRequired=False), row, object(), object(), check)
        self.assertEqual(row['action'], 'repair')
        self.assertTrue(row['repairGameplayBonesOnly'])
        self.assertNotIn('无需发送', row['message'])
        self.assertEqual(check.call_args.args[0]['skeletonAddedBones'], ['Lock_Camera_Bone'])

    def test_pose_priority_is_old_mesh_then_target_then_project_template(self):
        target = Mock()
        target.get_reference_pose.return_value.get_ref_bone_pose.return_value = 'original'
        common = Mock()
        common.get_reference_pose.return_value.get_bone_names.return_value = bones.REQUIRED
        common.get_reference_pose.return_value.get_ref_bone_pose.return_value = 'template'
        a, b, _, camera = bones.REQUIRED
        with patch.object(bones, 'hierarchy', return_value={a.lower(): 'Root', b.lower(): 'Spine'}), \
                patch.object(module.EAL, 'load_asset', return_value=common, create=True):
            expected = {a: ('Root', 'before'), b: ('Spine', 'original'), camera: ('Root', 'template')}
            self.assertEqual(bones.joint_poses([a,b,camera], {a: ('Root','before')}, target, 'Root'), expected)

    def test_failed_modifier_restores_the_real_skeleton_and_releases_private_parse(self):
        skeleton = Mock()
        mesh = SimpleNamespace(skeleton=skeleton, get_editor_property=lambda field: skeleton)
        clone = Mock()
        clone.get_path_name.return_value = '/Engine/Transient.Skeleton_1'
        parsed = SimpleNamespace(get_editor_property=lambda field: clone)
        catalog, modifier = Mock(), Mock()
        catalog.parse_link_mesh_source.return_value = parsed
        modifier.get_all_bone_names.return_value = ['Root']
        modifier.commit_skeleton_to_skeletal_mesh.side_effect = RuntimeError('commit failed')
        with patch.object(bones, 'mesh_joints', return_value={}), \
                patch.object(bones, 'hierarchy', return_value={n.lower(): 'Root' for n in bones.REQUIRED}), \
                patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', catalog, create=True), \
                patch.object(module.unreal, 'SkeletonModifier', return_value=modifier, create=True):
            with self.assertRaisesRegex(RuntimeError, 'commit failed'):
                bones.restore(mesh, body(sourcePath='Rig.fbx'), {}, self.fail)
        self.assertIs(mesh.skeleton, skeleton)
        catalog.release_link_mesh_source.assert_called_once_with(parsed)
        catalog.assign_existing_skeleton.assert_not_called()

    def test_never_reload_dirty_mesh(self):
        mesh, utility = Mock(), Mock()
        mesh.get_outer.return_value.get_path_name.return_value = '/Game/SK_Sample'
        utility.get_dirty_content_packages.return_value = [mesh.get_outer()]
        with patch.object(bones, 'virtual_bones', return_value=set()), \
                patch.object(module.unreal, 'EditorLoadingAndSavingUtils', utility, create=True):
            with self.assertRaisesRegex(RuntimeError, '未保存'):
                bones.refresh_virtual_bones(mesh, {'VB FL_Target'})
        utility.reload_packages.assert_not_called()
