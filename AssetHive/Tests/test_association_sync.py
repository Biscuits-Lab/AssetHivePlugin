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
    def test_only_same_owned_legacy_unpartitioned_static_can_upgrade_to_formal(self):
        for family in ('suit', 'face', 'hair', 'monster', 'npc', 'weapon', 'gameplayItem'):
            for part in ('body', 'weapon'):
                key = family + ':staticMesh:' + part
                target = '/Game/Test/SM_' + family + '_' + part
                entry = {'key':key, 'kind':'staticMesh', 'targetPath':target, 'config':{'materialMode':'formal'}}
                saved = {**entry, 'config':{'materialMode':'blockout'}}
                obj = types.SimpleNamespace(owner=key, path=target, saved=saved)
                api = types.SimpleNamespace(KEY='key', EAL=types.SimpleNamespace(get_metadata_tag=lambda obj,key:obj.owner),
                    object_path=lambda obj:obj.path, receipt=lambda obj:obj.saved)
                with self.subTest(family=family, part=part):
                    self.assertTrue(module.legacy_static_stage_upgrade(entry,obj,api))
                    self.assertTrue(module.legacy_static_stage_upgrade({**entry,'config':{}},obj,api))
                    self.assertTrue(module.material_stage_matches(entry,obj,api))
                    for owner in ('', 'foreign:staticMesh:'+part, key+':blockout'):
                        obj.owner=owner
                        self.assertFalse(module.material_stage_matches(entry,obj,api))
                    obj.owner=key
                    for bad in ({**entry,'key':key+':blockout'}, {**entry,'targetPath':target+'_Other'},
                                {**entry,'kind':'skeletalMesh'}, {**entry,'config':{'materialMode':'blockout'}}):
                        self.assertFalse(module.legacy_static_stage_upgrade(bad,obj,api))
                    obj.path=target+'_Blockout'
                    self.assertFalse(module.material_stage_matches({**entry,'targetPath':obj.path},obj,api))
                    obj.path=target
                    for stamp in ({}, {**saved,'key':'other'}, {**saved,'kind':'material'}):
                        obj.saved=stamp
                        self.assertFalse(module.legacy_static_stage_upgrade(entry,obj,api))
                    obj.saved={**saved,'config':{'materialMode':'formal'}}
                    self.assertFalse(module.material_stage_matches({**entry,'config':{'materialMode':'blockout'}},obj,api))

    def test_formal_and_blockout_static_meshes_with_the_same_base_name_remain_separate(self):
        formal = self.weapon_entry('SM_WP_Test_Beast_02_Bow')
        blockout = dict(formal, key='two:bow:blockout', name=formal['name']+'_Blockout', config={'materialMode':'blockout'})
        for row, suffix in [(formal,''),(blockout,'_Blockout')]:
            objects = {}
            for stage in ['', '_Blockout']:
                target = '/Game/Old/SM_WP_Test_Beast_02_Bow'+stage
                obj = self.weapon_obj(target)
                obj.owner = ''
                objects[target] = obj
            self.prepare([row],objects)
            self.assertEqual(row['associationExistingPath'], '/Game/Old/SM_WP_Test_Beast_02_Bow'+suffix)

    def test_blockout_and_formal_materials_cannot_be_associated_across_stages(self):
        from unittest.mock import patch
        obj = object()
        api = types.SimpleNamespace(KEY='owner', EAL=types.SimpleNamespace(get_metadata_tag=lambda *args:'a:staticMesh:head:blockout:abc:mi'),
            receipt=lambda obj:{'config':{'blockoutMaterial':{'color':[1,0,0]}}},
            object_path=lambda obj:'/Game/Test/Material/Blockout/MI_BO_Body')
        formal = {'key':'a:material:body','kind':'material','config':{}}
        blockout = {'key':'a:blockout:abc:mi','kind':'material','config':{'blockoutMaterial':{'color':[1,0,0]}}}
        self.assertFalse(module.material_stage_matches(formal,obj,api))
        self.assertTrue(module.material_stage_matches(blockout,obj,api))
        with patch.object(module,'material_slot_reference',return_value=True):
            self.assertFalse(module.blockout_slot_transition(formal,obj,[],api))
            self.assertTrue(module.blockout_slot_transition(blockout,obj,[],api))

    def test_repeated_outfit_prefix_is_canonical_but_other_variants_are_distinct(self):
        self.assertEqual(module.identity('T_M01_Medium005_M01_Medium005_Example_Head_D'), module.identity('T_M01_Medium005_Example_Head_D'))
        self.assertNotEqual(module.identity('T_M01_Medium005_M01_Medium006_Example_Head_D'), module.identity('T_M01_Medium005_Example_Head_D'))
        self.assertNotEqual(module.identity('T_Example_01_D'), module.identity('T_Example_02_D'))
    def prepare(self, entries, objects, records=None, path_only=False, search_path='', confirmed=None):
        rows = [types.SimpleNamespace(asset_class_path=types.SimpleNamespace(asset_name=obj.get_class().get_name()),
                                      asset_name=path.rsplit('/', 1)[-1], package_name=path,
                                      get_tag_value=lambda key, obj=obj: obj.owner) for path, obj in objects.items()]
        module.unreal.AssetRegistryHelpers = types.SimpleNamespace(get_asset_registry=lambda: types.SimpleNamespace(get_assets_by_path=lambda root, **kwargs: [row for row in rows if str(row.package_name).startswith(root + '/')]))
        api = types.SimpleNamespace(read_registry=lambda: records or {}, KEY='owner', load=objects.get,
                                    EAL=types.SimpleNamespace(get_metadata_tag=lambda obj, key: obj.owner),
                                    legacy_blockout_key_matches=lambda *args: False, receipt=lambda obj: {}, object_path=lambda obj: obj.get_path_name() if hasattr(obj, 'get_path_name') else next(path for path, value in objects.items() if value is obj),
                                    imported_source_matches=lambda obj, entry, receipt: bool(entry.get('sourceHash') and entry['sourceHash'] == getattr(obj, 'source_hash', None)))
        api.confirmed_identity_target = lambda entry, previous: confirmed
        job = {'associationSync': True, 'pathOnly': path_only, 'associationSearchPath': search_path, 'suits': [{'entries': entries}]}
        module.prepare(job, api)
        return job

    def entry(self, key='one:D', name='T_Current_D'):
        return {'key': key, 'kind': 'texture', 'name': name, 'targetPath': '/Game/Characters/New/' + name, 'config': {}}

    def obj(self, owner=''):
        return types.SimpleNamespace(owner=owner, get_class=lambda: types.SimpleNamespace(get_name=lambda: 'Texture2D'))


    def weapon_entry(self, name='SM_WP_Test_Beast_02_Bow'):
        return dict(self.entry('two:bow', name), kind='staticMesh', sourceHash='same')

    def weapon_obj(self, path, source_hash='same'):
        return types.SimpleNamespace(owner='one:bow', source_hash=source_hash,
            get_class=lambda: types.SimpleNamespace(get_name=lambda: 'StaticMesh'),
            get_path_name=lambda: path + '.' + path.rsplit('/', 1)[-1])

    def test_weapon_number_is_preserved_and_legacy_names_have_same_identity(self):
        self.assertEqual(module.weapon_identity('SM_Test_Beast_02_WP_Bow'), ('sm','test_beast','bow'))
        self.assertEqual(module.weapon_identity('SM_WP_Test_Beast_01_Bow'), ('sm','test_beast','bow'))
        self.assertNotEqual(module.identity('SM_WP_Test_Beast_01_Bow'), module.identity('SM_WP_Test_Beast_02_Bow'))

    def test_identical_weapon_can_link_existing_numbered_location_and_recheck(self):
        path='/Game/Characters/Old/SM_WP_Test_Beast_01_Bow'
        for path_only in (True, False):
            for records in (None, {'two:bow': {'path': path}}):
                entry=self.weapon_entry()
                self.prepare([entry], {path:self.weapon_obj(path)}, records, path_only=path_only)
                self.assertNotIn('associationError',entry)
                self.assertEqual(entry['associationExistingPath'],path)
                self.assertEqual(entry['associationReferenceKeys'],['one:bow'])
                self.assertEqual(entry['associationMergePaths'],[])

    def test_different_weapon_content_does_not_reuse_another_form(self):
        path='/Game/Characters/Old/SM_WP_Test_Beast_01_Bow'
        for records in (None, {'two:bow': {'path':path}}):
            entry=self.weapon_entry()
            self.prepare([entry],{path:self.weapon_obj(path,'different')},records)
            self.assertNotIn('associationExistingPath',entry)
            self.assertNotIn('associationReferenceKeys',entry)

    def test_same_bytes_do_not_match_another_character_or_weapon(self):
        for name in ('SM_WP_Other_01_Bow','SM_WP_Test_Beast_01_Sword'):
            path='/Game/Characters/Old/'+name
            entry=self.weapon_entry()
            self.prepare([entry],{path:self.weapon_obj(path)})
            self.assertNotIn('associationExistingPath',entry)

    def test_equal_weapon_copies_remain_ambiguous(self):
        paths=['/Game/A/SM_WP_Test_Beast_01_Bow','/Game/B/SM_WP_Test_Beast_03_Bow']
        entry=self.weapon_entry()
        self.prepare([entry],{path:self.weapon_obj(path) for path in paths})
        self.assertIn('多个',entry['associationError'])

    def test_case_variants_are_one_package_but_different_folders_remain_distinct(self):
        canonical = '/Game/Characters/DiXinSoldier/T_Test_D'
        obj = self.obj()
        obj.get_path_name = lambda: canonical + '.T_Test_D'
        api = types.SimpleNamespace(load=lambda path: obj if path.split('.', 1)[0].casefold() == canonical.casefold() else None,
                                    object_path=lambda value: value.get_path_name())
        self.assertEqual(module.resolved_packages([canonical, canonical.lower(), canonical + '.T_Test_D'], api), {canonical})
        self.assertEqual(len(module.resolved_packages([canonical, '/Game/Other/T_Test_D'], api)), 2)

    def test_planned_case_variant_does_not_block_association_or_merge_itself(self):
        for path_only in (False, True):
            entry = self.entry()
            canonical = '/Game/Characters/Old/T_Current_D'
            entry['targetPath'] = canonical.lower()
            obj = self.obj()
            obj.get_path_name = lambda: canonical + '.T_Current_D'
            self.prepare([entry], {canonical: obj, canonical.lower(): obj}, path_only=path_only)
            self.assertNotIn('associationError', entry)
            self.assertEqual(entry['associationExistingPath'], canonical)
            self.assertEqual(entry['associationMergePaths'], [])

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
        entry = {'key':'one:mesh', 'kind':'staticMesh', 'name':'SM_Test_Head', 'targetPath':'/Game/New/SM_Test_Head', 'config':{'materialMode':'blockout'},
                 'unresolvedMaterials':['MI_Test_Head', 'MI_Unknown'], 'externalMaterials':{}}
        self.prepare([entry], {'/Game/Old/SM_Test_Head_Blockout':mesh})
        self.assertEqual(entry['targetPath'], '/Game/Old/SM_Test_Head_Blockout')
        self.assertEqual(entry['externalMaterials'], {'MI_Test_Head':'/Game/Old/MI_Test_Head.MI_Test_Head'})
        self.assertEqual(entry['unresolvedMaterials'], ['MI_Unknown'])

    def test_ambiguous_names_do_not_choose_arbitrary_asset(self):
        entry = self.entry()
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj(), '/Game/B/T_Current_D': self.obj()})
        self.assertIn('多个', entry['validationError'])

    def test_location_only_preserves_unowned_shared_aliases_without_merging(self):
        entry=self.entry()
        entry['associationReferenceKeys']=['one:D','two:D']
        old='/Game/Old/T_A';other='/Game/Other/T_B'
        self.prepare([entry],{old:self.obj(),other:self.obj()},
                     {'one:D':{'path':old},'two:D':{'path':other}},path_only=True)
        self.assertNotIn('associationError',entry)
        self.assertEqual(set(entry['associationReferencePaths']),{old,other})
        self.assertEqual(entry['associationMergePaths'],[])

    def test_manage_resources_keeps_confirmed_location_with_tagged_copies(self):
        for owner in ('', 'one:D'):
            entry = self.entry()
            old = '/Game/Original/T_Current_D'
            selected, duplicate = self.obj(owner), self.obj('one:D')
            self.prepare([entry], {old:selected, '/Game/Copy/T_Copy_D':duplicate},
                         {'one:D':{'path':old}}, path_only=True, confirmed=selected)
            self.assertNotIn('associationError', entry)
            self.assertEqual(entry['associationExistingPath'], old)
            self.assertEqual(entry['associationMergePaths'], [])

    def test_explicit_search_folder_does_not_select_a_confirmation_outside_scope(self):
        entry = self.entry()
        old, new = '/Game/Original/T_Current_D', '/Game/Copy/T_Current_D'
        selected, candidate = self.obj('one:D'), self.obj('one:D')
        self.prepare([entry], {old:selected, new:candidate}, {'one:D':{'path':old}},
                     path_only=True, search_path='/Game/Copy', confirmed=selected)
        self.assertNotIn('associationError', entry)
        self.assertEqual(entry['associationExistingPath'], new)

    def test_registered_identity_wins_over_unrelated_same_name(self):
        entry = self.entry()
        self.prepare([entry], {'/Game/A/T_Current_D': self.obj('one:D'), '/Game/B/T_Current_D': self.obj()})
        self.assertEqual(entry['targetPath'], '/Game/A/T_Current_D')

    def test_stale_registry_does_not_override_distinct_exact_object(self):
        entry = self.entry()
        wrong = '/Game/Old/T_Other_D'
        correct = '/Game/Old/T_Current_D'
        entry['associationReferenceKeys'] = ['one:D']
        self.prepare([entry], {wrong: self.obj('another:D'), correct: self.obj()},
                     {'one:D': {'path': wrong}}, path_only=True)
        self.assertNotIn('associationError', entry)
        self.assertEqual(entry['associationExistingPath'], correct)

    def test_exact_texture_wins_over_stale_material_reference(self):
        entries, objects = self.referenced_objects()
        correct = '/Game/Old/T_Current_D'
        objects[correct] = self.obj()
        self.prepare(entries, objects, path_only=True)
        self.assertEqual(entries[0]['associationExistingPath'], correct)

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
