import importlib.util
import pathlib
import sys
import types
import unittest

spec = importlib.util.spec_from_file_location('association_sync_tested', pathlib.Path(__file__).parents[1] / 'Content/Python/assethive_association_sync.py')
module = importlib.util.module_from_spec(spec)
sys.modules.setdefault('unreal', types.ModuleType('unreal'))
spec.loader.exec_module(module)


class AssociationSyncTests(unittest.TestCase):
    def prepare(self, entries, objects, records=None, path_only=False, search_path=''):
        rows = [types.SimpleNamespace(asset_class_path=types.SimpleNamespace(asset_name=obj.get_class().get_name()),
                                      asset_name=path.rsplit('/', 1)[-1], package_name=path,
                                      get_tag_value=lambda key, obj=obj: obj.owner) for path, obj in objects.items()]
        module.unreal.AssetRegistryHelpers = types.SimpleNamespace(get_asset_registry=lambda: types.SimpleNamespace(get_assets_by_path=lambda root, **kwargs: [row for row in rows if str(row.package_name).startswith(root + '/')]))
        api = types.SimpleNamespace(read_registry=lambda: records or {}, KEY='owner', load=objects.get,
                                    EAL=types.SimpleNamespace(get_metadata_tag=lambda obj, key: obj.owner),
                                    legacy_blockout_key_matches=lambda *args: False, receipt=lambda obj: {}, object_path=lambda obj: obj.get_path_name())
        job = {'associationSync': True, 'pathOnly': path_only, 'associationSearchPath': search_path, 'suits': [{'entries': entries}]}
        module.prepare(job, api)
        return job

    def entry(self, key='one:D', name='T_Current_D'):
        return {'key': key, 'kind': 'texture', 'name': name, 'targetPath': '/Game/Characters/New/' + name, 'config': {}}

    def obj(self, owner=''):
        return types.SimpleNamespace(owner=owner, get_class=lambda: types.SimpleNamespace(get_name=lambda: 'Texture2D'))

    def test_old_name_and_directory_found_without_content_equality(self):
        entry = self.entry()
        entry['associationNames'] = ['T_Old_D.png']
        self.prepare([entry], {'/Game/Old/T_Old_D': self.obj()})
        self.assertEqual(entry['targetPath'], '/Game/Old/T_Old_D')
        self.assertEqual(entry['associationCanonicalPath'], '/Game/Characters/New/T_Current_D')

    def test_historical_blockout_suffix_is_identity_not_a_different_asset(self):
        self.assertEqual(module.unique_candidates(['SM_Test_Head.fbx'], [('SM_Test_Head_Blockout', '/Game/Old/SM_Test_Head_Blockout')]), ['/Game/Old/SM_Test_Head_Blockout'])
        self.assertEqual(module.unique_candidates(['SM_Test_Head.fbx'], [('SM_Test_Head_Backup', '/Game/Old/SM_Test_Head_Backup')]), [])

    def test_model_only_association_keeps_unique_existing_material_bindings(self):
        material = types.SimpleNamespace(get_name=lambda: 'MI_Test_Head', get_path_name=lambda: '/Game/Old/MI_Test_Head.MI_Test_Head')
        mesh = types.SimpleNamespace(owner='', get_class=lambda: types.SimpleNamespace(get_name=lambda: 'StaticMesh'),
                                     get_editor_property=lambda name: [types.SimpleNamespace(material_slot_name='MI_Test_Head', material_interface=material)])
        entry = {'key':'one:mesh', 'kind':'staticMesh', 'name':'SM_Test_Head', 'targetPath':'/Game/New/SM_Test_Head', 'config':{},
                 'unresolvedMaterials':['MI_Test_Head', 'MI_Unknown'], 'externalMaterials':{}}
        self.prepare([entry], {'/Game/Old/SM_Test_Head_Blockout':mesh})
        self.assertEqual(entry['targetPath'], '/Game/Old/SM_Test_Head_Blockout')
        self.assertEqual(entry['externalMaterials'], {'MI_Test_Head':'/Game/Old/MI_Test_Head.MI_Test_Head'})
        self.assertEqual(entry['unresolvedMaterials'], ['MI_Unknown'])

    def test_ambiguous_names_do_not_choose_arbitrary_asset(self):
        entry = self.entry()
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj(), '/Game/B/T_Current_D': self.obj()})
        self.assertIn('多个', entry['validationError'])

    def test_registered_identity_wins_over_unrelated_same_name(self):
        entry = self.entry()
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj('one:D'), '/Game/B/T_Current_D': self.obj()})
        self.assertEqual(entry['targetPath'], '/Game/A/T_Current_D')

    def test_other_owner_not_overwritten(self):
        entry = self.entry()
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj('another:D')})
        self.assertIn('另一个', entry['validationError'])

    def test_two_independent_sources_cannot_adopt_same_object(self):
        first, second = self.entry(), self.entry('two:D')
        self.prepare([first, second], {'/Game/A/T_Current_D': self.obj()})
        self.assertIn('共享关系', first['validationError'])
        self.assertIn('共享关系', second['validationError'])

    def test_location_only_can_record_existing_shared_target_without_merging_content(self):
        first, second = self.entry(), self.entry('two:D')
        self.prepare([first, second], {'/Game/A/T_Current_D': self.obj()}, path_only=True)
        for entry in (first, second):
            self.assertNotIn('validationError', entry)
            self.assertEqual(entry['associationExistingPath'], '/Game/A/T_Current_D')
        self.assertNotEqual(first['key'], second['key'])

    def test_unknown_object_is_new_and_no_fuzzy_name_match(self):
        entry = self.entry()
        self.prepare([entry], {'/Game/A/T_Current_D_Other': self.obj()})
        self.assertNotIn('associationExistingPath', entry)

    def test_only_explicit_shared_identities_are_merged(self):
        entry = self.entry()
        entry['associationReferenceKeys'] = ['one:D', 'two:D']
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj('one:D'), '/Game/B/T_Old_D': self.obj('two:D'), '/Game/C/T_Current_D': self.obj()})
        self.assertEqual(entry['targetPath'], '/Game/A/T_Current_D')
        self.assertEqual(entry['associationMergePaths'], ['/Game/B/T_Old_D'])

    def test_foreign_shared_receipt_is_not_merged(self):
        entry = self.entry()
        entry['associationReferenceKeys'] = ['one:D', 'two:D']
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj('one:D'), '/Game/B/T_Old_D': self.obj('foreign:D')}, {'two:D': {'path':'/Game/B/T_Old_D'}})
        self.assertIn('归属', entry['validationError'])

    def referenced_objects(self, parameter='VT_DiffuseColor'):
        texture = self.obj()
        texture.get_path_name = lambda: '/Game/Old/T_First_BaseColor.T_First_BaseColor'
        material = types.SimpleNamespace(owner='', get_name=lambda: 'MI_First',
            get_class=lambda: types.SimpleNamespace(get_name=lambda: 'MaterialInstanceConstant'),
            get_path_name=lambda: '/Game/Old/MI_First.MI_First',
            get_editor_property=lambda name: [types.SimpleNamespace(parameter_info=types.SimpleNamespace(name=parameter), parameter_value=texture)])
        mesh = types.SimpleNamespace(owner='', get_class=lambda: types.SimpleNamespace(get_name=lambda: 'StaticMesh'),
            get_editor_property=lambda name: [types.SimpleNamespace(material_slot_name='OriginalSlot', material_interface=material)])
        entries = [dict(self.entry(), channel='D'),
            {'key':'material','kind':'material','name':'MI_Second','targetPath':'/Game/New/MI_Second','textures':{'D':'one:D'},'config':{}},
            {'key':'mesh','kind':'staticMesh','name':'SM_Second','targetPath':'/Game/New/SM_Second','materials':{'OriginalSlot':'material'},'config':{}}]
        return entries, {'/Game/Old/T_First_BaseColor':texture,'/Game/Old/MI_First':material,'/Game/Old/SM_Second':mesh}

    def test_shared_references_resolve_mesh_then_material_then_texture(self):
        for parameter in ['VT_DiffuseColor','Diffuse_VT','BaseColor']:
            entries, objects = self.referenced_objects(parameter)
            self.prepare(entries, objects)
            self.assertEqual(entries[0]['targetPath'], '/Game/Old/T_First_BaseColor')
            self.assertEqual(entries[1]['targetPath'], '/Game/Old/MI_First')

    def test_unrelated_slot_and_parameter_never_guessed(self):
        entries, objects = self.referenced_objects('UnrelatedDetailColor')
        self.prepare(entries, objects)
        self.assertNotIn('associationExistingPath', entries[0])
        entries, objects = self.referenced_objects()
        entries[2]['materials'] = {'DifferentSlot':'material'}
        self.prepare(entries, objects)
        self.assertNotIn('associationExistingPath', entries[1])

    def test_reference_does_not_bypass_foreign_owner(self):
        entries, objects = self.referenced_objects()
        objects['/Game/Old/T_First_BaseColor'].owner = 'foreign'
        self.prepare(entries, objects)
        self.assertIn('另一个', entries[0]['associationError'])


class ScopedAssociationTests(unittest.TestCase):
    prepare = AssociationSyncTests.prepare
    entry = AssociationSyncTests.entry
    obj = AssociationSyncTests.obj
    referenced_objects = AssociationSyncTests.referenced_objects

    def test_scope_disambiguates_names_and_ignores_old_receipt_outside_folder(self):
        entry = self.entry()
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj(), '/Game/B/T_Current_D': self.obj('one:D')},
                     {'one:D': {'path': '/Game/B/T_Current_D'}}, path_only=True, search_path='/Game/A')
        self.assertEqual(entry['associationExistingPath'], '/Game/A/T_Current_D')

    def test_empty_folder_does_not_fall_back_to_planned_destination_or_shared_receipt(self):
        entry = self.entry()
        entry['associationReferenceKeys'] = ['one:D', 'two:D']
        job = self.prepare([entry], {entry['targetPath']: self.obj(), '/Game/Else/T': self.obj('two:D')},
                           {'two:D': {'path': '/Game/Else/T'}}, path_only=True, search_path='/Game/Empty')
        self.assertNotIn('associationExistingPath', entry)
        self.assertIn('没有找到 UE 资源', job['associationSearchMessage'])

    def test_recursive_scope_follows_actual_shared_references_outside_folder(self):
        entries, objects = self.referenced_objects()
        objects['/Game/Selected/Mesh/SM_Second'] = objects.pop('/Game/Old/SM_Second')
        self.prepare(entries, objects, path_only=True, search_path='/Game/Selected')
        self.assertEqual(entries[2]['associationExistingPath'], '/Game/Selected/Mesh/SM_Second')
        self.assertEqual(entries[1]['associationExistingPath'], '/Game/Old/MI_First')
        self.assertEqual(entries[0]['associationExistingPath'], '/Game/Old/T_First_BaseColor')

    def test_invalid_scope_is_not_treated_as_full_project_lookup(self):
        for path in ['/', 'D:/Project/Content', '/Game/../Other', '/Game/A.Asset']:
            with self.assertRaisesRegex(RuntimeError, '/Game'):
                self.prepare([self.entry()], {}, path_only=True, search_path=path)


if __name__ == '__main__':
    unittest.main()
