import importlib.util
import pathlib
import types
import unittest

spec = importlib.util.spec_from_file_location('content_compare', pathlib.Path(__file__).parents[1] / 'Content/Python/assethive_content_compare.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class ContentCompareTests(unittest.TestCase):
    def setUp(self):
        self.objects = {'/Game/Old/T': '/Game/Old/T.T', '/Game/Old/M': '/Game/Old/M.M'}
        self.records = {'texture': {'path': '/Game/Old/T'}, 'material': {'path': '/Game/Old/M'}}
        self.values = {'parent': '/Game/Parent.Parent', 'textures': {'D': '/Game/Old/T.T'}}
        self.api = types.SimpleNamespace(load=self.objects.get, object_path=lambda obj: obj or '',
            same_ue_package=lambda a, b: bool(a and b) and a.split('.')[0].lower() == b.split('.')[0].lower(),
            current_material_values=lambda obj, entry: self.values,
            MEL=types.SimpleNamespace(get_static_switch_parameter_names=lambda obj: ['Use VT'],
                get_material_instance_static_switch_parameter_value=lambda obj, name: True),
            imported_source_matches=lambda obj, entry: True, slot_name=lambda slot: slot.name,
            mapped_slot_name=lambda name, entry: name)

    def test_material_compares_actual_parent_references_and_switches(self):
        entry = {'kind': 'material', 'config': {'parentPath': '/Game/Parent', 'virtualTexture': True}, 'textures': {'D': 'texture'}}
        row = {'action': 'updated'}
        module.describe('material', entry, self.records, {}, row, self.api)
        self.assertEqual(row['action'], 'unchanged')
        self.values['textures']['D'] = '/Game/Other.Other'
        module.describe('material', entry, self.records, {}, row, self.api)
        self.assertEqual(row['action'], 'updated')
        self.assertIn('D 贴图引用', row['message'])
        self.assertEqual(row['repair'], ['D'])
        self.values['textures']['D'] = '/Game/Old/T.T'
        entry['config']['virtualTexture'] = False
        module.describe('material', entry, self.records, {}, row, self.api)
        self.assertIn('Use VT', row['message'])
        self.assertTrue(row['repairSettings'])
        self.values['parent'] = '/Game/OldParent'
        module.describe('material', entry, self.records, {}, row, self.api)
        self.assertTrue(row['repairParent'])
        self.assertEqual(row['repair'], ['D'])

    def mesh(self):
        props = {'convert_scene': True, 'force_front_x_axis': False, 'import_uniform_scale': 1.0,
            'import_translation': types.SimpleNamespace(x=0.0,y=0.0,z=0.0),
            'import_rotation': types.SimpleNamespace(pitch=0.0,yaw=0.0,roll=0.0)}
        self.mesh_props = props
        slots = [types.SimpleNamespace(name='Body', material_interface='/Game/Old/M.M'),
                 types.SimpleNamespace(name='RigExtra', material_interface='/Game/Rig.M')]
        data = {'asset_import_data': types.SimpleNamespace(get_editor_property=props.__getitem__), 'static_materials': slots}
        return types.SimpleNamespace(get_editor_property=data.__getitem__)

    def test_mesh_requires_source_bytes_settings_and_slot_references_not_slot_count(self):
        entry = {'kind': 'staticMesh', 'materials': {'Body': 'material'}}
        obj = self.mesh()
        self.assertEqual(module.mesh_changes(obj, entry, self.records, {}, self.api), [])
        self.mesh_props['import_uniform_scale'] = 2.0
        self.assertIn('模型导入设置', module.mesh_changes(obj, entry, self.records, {}, self.api))
        row = {}
        module.describe(obj, entry, self.records, {}, row, self.api)
        self.assertTrue(row['repairImportSettings'])
        self.api.imported_source_matches = lambda *args: False
        self.assertIsNone(module.mesh_changes(obj, entry, self.records, {}, self.api))

    def test_skeletal_t0_reference_pose_is_valid_either_way(self):
        obj = self.mesh()
        self.mesh_props.update(import_morph_targets=True, use_t0_as_ref_pose=False)
        data = obj.get_editor_property('asset_import_data')
        skeletal = types.SimpleNamespace(get_editor_property=lambda name: {'asset_import_data': data, 'skeleton': '/Game/S.S',
            'materials': obj.get_editor_property('static_materials')}[name])
        entry = {'kind': 'skeletalMesh', 'skeletonPath': '/Game/S', 'materials': {'Body': 'material'}}
        self.assertEqual(module.mesh_changes(skeletal, entry, self.records, {}, self.api), [])
        self.assertEqual(module.mesh_changes(skeletal, {**entry, 'useT0AsRefPose': True}, self.records, {}, self.api), [])
        self.mesh_props['use_t0_as_ref_pose'] = True
        self.assertEqual(module.mesh_changes(skeletal, {**entry, 'useT0AsRefPose': True}, self.records, {}, self.api), [])
        self.assertEqual(module.mesh_changes(skeletal, entry, self.records, {}, self.api), [])

    def test_missing_dependency_or_unknown_settings_never_claims_equality(self):
        entry = {'kind': 'staticMesh', 'materials': {'Body': 'missing'}}
        row = {'action': 'updated'}
        module.describe(self.mesh(), entry, {}, {}, row, self.api)
        self.assertEqual(row['action'], 'updated')
        self.assertIn('材质槽 Body', row['message'])
        self.assertEqual(row['repair'], ['Body'])


if __name__ == '__main__':
    unittest.main()
