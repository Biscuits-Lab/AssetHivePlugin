import copy
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'Content/Python'))
from assethive_material_handoff import prepare, complete_imported_rig_bindings, recover_empty_bindings


class RigHandoffTests(unittest.TestCase):
    def test_multiple_new_slots_reuse_one_existing_material_without_creating_copies(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff']['slots'] = ['MI_Body', 'M_BodySG']
        self.run_plan(job, sm)
        self.assertEqual(sk['externalMaterials'], {'MI_Body':'/Game/Test/MI_Body.MI_Body', 'M_BodySG':'/Game/Test/MI_Body.MI_Body'})
        self.assertEqual(sk['materials'], {})
        self.assertEqual(len(job['suits'][0]['entries']), 1)
        additions = complete_imported_rig_bindings(sk, {'NewClothSection':'/Game/Test/MI_Body.MI_Body', 'NewTrimSection':'/Game/Test/MI_Body.MI_Body'})
        self.assertEqual(additions, [])
        self.assertEqual(sk['externalMaterials']['NewClothSection'], sk['externalMaterials']['NewTrimSection'])

    def test_blockout_rig_selects_separate_static_identity_without_changing_sk_identity(self):
        sk, sm, job = self.fixture()
        original = (sk['key'], sk['targetPath'])
        sk['materialHandoff'].update(slots=['MI_Body'], materialMode='blockout', staticKey='a:staticMesh:main:blockout')
        blockout = {'config': {'materialMode': 'blockout'}, 'externalMaterials': {'MI_Body': '/Game/Test/Material/Blockout/MI_BO_Body'}}
        lookups = []
        def saved(key, target):
            lookups.append(key)
            return blockout if key == 'a:staticMesh:main:blockout' else sm if key == 'a:staticMesh:main' else None
        prepare(job, saved, lambda key: None, lambda *args: self.fail('No geometry restriction'))
        self.assertIn('a:staticMesh:main:blockout', lookups)
        self.assertEqual(sk['externalMaterials'], blockout['externalMaterials'])
        self.assertEqual((sk['key'], sk['targetPath']), original)

    def test_unchanged_blockout_rig_does_not_follow_formal_sm_or_texture_update(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff']['slots'] = ['MI_Body']
        sk['materialHandoff']['materialMode'] = 'formal'
        sk['materials'] = {'MI_Body': 'formal-mi'}
        old = {'sourceHash': sk['sourceHash'], 'config': {'materialMode': 'blockout'},
               'externalMaterials': {'MI_Body': '/Game/Test/Material/Blockout/MI_BO_Body'}}
        self.run_plan(job, sm, old)
        self.assertEqual(sk['externalMaterials'], old['externalMaterials'])
        self.assertEqual(sk['materialSourceMode'], 'blockout')
        self.assertEqual(sk['materials'], {})
        self.assertEqual(sk['config']['materialMode'], 'blockout')

    def test_formal_rig_never_borrows_blockout_sm_even_when_names_match(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff']['slots'] = ['MI_Body']
        sk['materialHandoff']['materialMode'] = 'formal'
        sk['externalMaterials'] = {'MI_Body': '/Game/Test/Material/MI_Body'}
        sm.update(config={'materialMode': 'blockout'}, externalMaterials={'MI_Body': '/Game/Test/Material/Blockout/MI_BO_Body'})
        self.run_plan(job, sm)
        self.assertEqual(sk['externalMaterials']['MI_Body'], '/Game/Test/Material/MI_Body')
        self.assertEqual(sk['materialSourceMode'], 'formal')

    def test_blockout_rig_never_borrows_formal_sm_and_reuses_shared_blockout_mi(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff'].update(slots=['MI_Body'], materialMode='blockout')
        sk['materials'] = {'MI_Body': 'a:blockout:body:mi'}
        job['suits'][0]['entries'].append({'key':'a:blockout:body:mi','kind':'material',
            'targetPath':'/Game/Test/Material/Blockout/MI_BO_Body','config':{'blockoutMaterial':{}}})
        self.run_plan(job, sm)
        self.assertEqual(sk['materials'], {'MI_Body': 'a:blockout:body:mi'})
        self.assertEqual(sk['externalMaterials'], {})

    def test_explicit_rig_source_switch_is_independent_of_unchanged_geometry(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff'].update(slots=['MI_Body'], materialMode='formal', modeExplicit=True)
        old = {'sourceHash': sk['sourceHash'], 'config': {'materialMode': 'blockout'},
               'externalMaterials': {'MI_Body': '/Game/Test/Material/Blockout/MI_BO_Body'}}
        self.run_plan(job, sm, old)
        self.assertEqual(sk['materialSourceMode'], 'formal')
        self.assertEqual(sk['externalMaterials']['MI_Body'], '/Game/Test/MI_Body.MI_Body')

    def test_old_blockout_bindings_do_not_create_a_config_only_sk_update(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff'].update(slots=['MI_Body'], materialMode='formal')
        old = {'sourceHash':sk['sourceHash'], 'config':dict(sk['config']),
               'externalMaterials':{'MI_Body':'/Game/Test/Material/Blockout/MI_BO_Body'}}
        self.run_plan(job, sm, old)
        self.assertEqual(sk['materialSourceMode'],'blockout')
        self.assertEqual(sk['config'],old['config'])
        self.assertEqual(sk['externalMaterials'],old['externalMaterials'])

    def fixture(self):
        sk = {'key': 'a:skeletalMesh:main', 'kind': 'skeletalMesh', 'name': 'SK_Any_01', 'sourceHash': 'new',
              'targetPath': '/Game/Test/SK_Any_01', 'config': {'family': 'monster'}, 'materials': {},
              'materialHandoff': {'version': 2, 'slots': ['MI_Body', 'lambert17', 'unused'],
                                  'sourceMaterialRoot': '/Game/Test/Material/Rig',
                                  'appearances': {'lambert17': {'color': [.2, .3, .4], 'opacity': .6}}, 'explicitSlots': []}}
        sm = {'externalMaterials': {'renamed_slot': '/Game/Test/MI_Body.MI_Body'}, 'slotNames': ['renamed_slot']}
        return sk, sm, {'suits': [{'entries': [sk]}]}

    def run_plan(self, job, sm=None, saved=None):
        def path(key):
            return next((e['targetPath'] for e in job['suits'][0]['entries'] if e['key'] == key), None)
        prepare(job, lambda key, target: sm if ':staticMesh:' in key else saved, path,
                lambda *args: self.fail('V2 must not inspect geometry'))

    def test_untextured_black_keeps_static_binding_and_generates_stable_black_instance(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff']['untexturedBlack'] = True
        self.run_plan(job, sm)
        self.assertEqual(sk['externalMaterials']['MI_Body'], '/Game/Test/MI_Body.MI_Body')
        material = next(e for e in job['suits'][0]['entries'] if e['key'] == sk['materials']['lambert17'])
        self.assertEqual(material['config']['blockoutMaterial']['color'], [0, 0, 0])
        self.assertEqual(material['config']['blockoutMaterial']['opacity'], 1)
        self.assertTrue(material['config']['untexturedBlack'])
        self.assertEqual(material['textures'], {})
        fingerprint = material['fingerprint']
        self.run_plan(job, sm)
        again = next(e for e in job['suits'][0]['entries'] if e['key'] == sk['materials']['lambert17'])
        self.assertEqual(again['fingerprint'], fingerprint)

    def test_changed_topology_count_and_order_reuse_same_named_material_only(self):
        sk, sm, job = self.fixture()
        before = copy.deepcopy(sm)
        self.run_plan(job, sm)
        self.assertEqual(sk['externalMaterials'], {'MI_Body': '/Game/Test/MI_Body.MI_Body'})
        self.assertEqual(set(sk['materials']), {'lambert17', 'unused'})
        self.assertEqual(sk['unresolvedMaterials'], [])
        self.assertEqual(sm, before)
        extra = next(e for e in job['suits'][0]['entries'] if e['key'] == sk['materials']['lambert17'])
        self.assertEqual(extra['config']['blockoutMaterial']['opacity'], .6)
        self.assertEqual(extra['textures'], {})
        self.assertEqual(sk['materialBindings'][1]['path'], extra['targetPath'])

    def test_no_sm_unknown_names_and_repeat_send_are_stable(self):
        sk, sm, job = self.fixture()
        self.run_plan(job)
        paths = [(e['key'], e.get('targetPath')) for e in job['suits'][0]['entries']]
        self.run_plan(job)
        self.assertEqual(paths, [(e['key'], e.get('targetPath')) for e in job['suits'][0]['entries']])
        self.assertEqual(set(sk['materials']), set(sk['materialHandoff']['slots']))

    def test_explicit_selection_and_source_override_static(self):
        sk, sm, job = self.fixture()
        sk['materialHandoff']['explicitSlots'] = ['MI_Body', 'lambert17']
        sk['externalMaterials'] = {'lambert17': '/Game/Chosen/MI_Extra'}
        self.run_plan(job, sm)
        self.assertIn('MI_Body', sk['materials'])
        self.assertEqual(sk['externalMaterials'], {'lambert17': '/Game/Chosen/MI_Extra'})

    def test_same_source_keeps_actual_ue_only_slots_new_delivery_can_remove_them(self):
        for source_hash in ['new', 'old']:
            sk, sm, job = self.fixture()
            saved = {'sourceHash': source_hash, 'slotNames': ['ue_only', 'empty_slot'], 'externalMaterials': {'ue_only': '/Game/Own/MI_Rig'}}
            self.run_plan(job, sm, saved)
            self.assertEqual('ue_only' in sk['externalMaterials'], source_hash == 'new')
            self.assertEqual('empty_slot' in sk['materials'], source_hash == 'new')

    def test_saved_source_material_remains_managed_and_accepts_new_fbx_parameters(self):
        sk, sm, job = self.fixture()
        self.run_plan(job, sm)
        materials = {e['key']: e for e in job['suits'][0]['entries'] if e['kind'] == 'material'}
        saved = {'sourceHash': sk['sourceHash'], 'externalMaterials': {
            slot: materials[key]['targetPath'] + '.' + materials[key]['name'] for slot, key in sk['materials'].items()}}
        fresh, sm, fresh_job = self.fixture()
        self.run_plan(fresh_job, sm, saved)
        self.assertEqual(fresh['materials'], sk['materials'])
        self.assertEqual([e for e in fresh_job['suits'][0]['entries'] if e['kind'] == 'material'], list(materials.values()))
        changed, sm, changed_job = self.fixture()
        changed['materialHandoff']['appearances']['lambert17']['opacity'] = .3
        self.run_plan(changed_job, sm, saved)
        material = next(e for e in changed_job['suits'][0]['entries'] if e['key'] == changed['materials']['lambert17'])
        self.assertEqual(material['config']['blockoutMaterial']['opacity'], .3)

    def test_empty_slot_recovers_confirmed_material_instead_of_creating_grey_fallback(self):
        saved = {'externalMaterials': {'rig_custom_name': '/Game/Shared/MI_Bell'}}
        actual = recover_empty_bindings({}, saved, ['rig_custom_name'], lambda key: None, lambda path: path)
        self.assertEqual(actual, saved['externalMaterials'])
        sk, sm, job = self.fixture()
        sk['materialHandoff']['slots'] = ['rig_custom_name']
        self.run_plan(job, sm, {'externalMaterials': actual})
        self.assertEqual(sk['materials'], {})
        self.assertEqual(sk['externalMaterials'], saved['externalMaterials'])

    def test_recovery_keeps_actual_override_and_does_not_restore_removed_slots(self):
        saved = {'externalMaterials': {'used': '/Game/Old', 'removed': '/Game/Removed'}}
        actual = recover_empty_bindings({'used': '/Game/Manual'}, saved, ['used'], lambda key: None, lambda path: self.fail('must keep actual binding'))
        self.assertEqual(actual, {'used': '/Game/Manual'})

    def test_recovery_resolves_managed_receipt_and_ignores_missing_or_wrong_type(self):
        saved = {'materials': {'managed': 'mi-key'}, 'externalMaterials': {'missing': '/Game/Missing', 'wrong': '/Game/NotAMaterial'}}
        actual = recover_empty_bindings({}, saved, ['managed', 'missing', 'wrong'],
                                        lambda key: '/Game/Shared/MI_Body', lambda path: path if path.endswith('MI_Body') else '')
        self.assertEqual(actual, {'managed': '/Game/Shared/MI_Body'})

    def test_reimport_keeps_real_section_bindings_without_guessing_suffixes(self):
        sk, sm, job = self.fixture()
        self.run_plan(job, sm)
        added = complete_imported_rig_bindings(sk, {
            'MI_Body': '/Game/Old/MI_Body',
            'MI_Body_Section1': '/Game/Existing/MI_Rig',
            'renamed_extra': '/Game/Existing/MI_Other'})
        self.assertEqual(added, [])
        self.assertEqual(sk['externalMaterials']['MI_Body'], '/Game/Test/MI_Body.MI_Body')
        self.assertEqual(sk['externalMaterials']['MI_Body_Section1'], '/Game/Existing/MI_Rig')
        self.assertEqual(sk['externalMaterials']['renamed_extra'], '/Game/Existing/MI_Other')
        self.assertEqual(complete_imported_rig_bindings(sk, {'MI_Body_Section1': '/Game/Changed'}), [])
        self.assertEqual(sk['externalMaterials']['MI_Body_Section1'], '/Game/Existing/MI_Rig')

    def test_empty_imported_slot_gets_independent_material_and_repeat_plan_is_stable(self):
        sk, sm, job = self.fixture()
        self.run_plan(job, sm)
        added = complete_imported_rig_bindings(sk, {'new_ue_slot': ''})
        self.assertEqual(len(added), 1)
        self.assertEqual(added[0]['textures'], {})
        self.assertEqual(sk['materials']['new_ue_slot'], added[0]['key'])
        saved = {'sourceHash': sk['sourceHash'], 'slotNames': ['new_ue_slot'],
                 'externalMaterials': {'new_ue_slot': added[0]['targetPath']}}
        fresh, sm, fresh_job = self.fixture()
        self.run_plan(fresh_job, sm, saved)
        material = next(e for e in fresh_job['suits'][0]['entries'] if e['key'] == added[0]['key'])
        self.assertEqual(material, added[0])

    def test_actual_slot_completion_does_not_change_legacy_sm_policy(self):
        entry = {'materialHandoff': {'version': 1}, 'materials': {}}
        self.assertEqual(complete_imported_rig_bindings(entry, {'UE_slot': ''}), [])
        self.assertEqual(entry, {'materialHandoff': {'version': 1}, 'materials': {}})

    def test_ambiguous_material_name_does_not_guess_by_index(self):
        sk, sm, job = self.fixture()
        sm['externalMaterials']['another_slot'] = '/Game/Other/MI_Body.MI_Body'
        self.run_plan(job, sm)
        self.assertIn('MI_Body', sk['materials'])
        self.assertEqual(sk['externalMaterials'], {})


class MaterialHandoffTests(unittest.TestCase):
    def test_existing_desktop_blockout_identity_and_colour_survive_inspection(self):
        sk, sm, job = self.fixture()
        material = {'key': 'desktop-stable-key', 'kind': 'material', 'name': 'MI_Desktop',
                    'config': {'blockoutMaterial': {'color': [0.1, 0.2, 0.3]}}}
        sk['materials']['lambert2'] = material['key']
        job['suits'][0]['entries'].append(material)
        for _ in range(2):
            prepare(job, lambda key, target: sm if ':staticMesh:' in key else None,
                    lambda key: '/Game/ExistingMI', lambda entry, static: {})
        self.assertEqual(sk['materials']['lambert2'], material['key'])
        self.assertEqual([item for item in job['suits'][0]['entries'] if item['key'] == material['key']], [material])

    def test_explicit_blockout_with_old_formal_sm_allows_unmatched_slots(self):
        sk, sm, job = self.fixture()
        sk['config']['materialMode'] = 'blockout'
        sm['config'] = {}
        prepare(job, lambda key, target: sm if ':staticMesh:' in key else None,
                lambda key: '/Game/FormalMI', lambda entry, static: {})
        self.assertEqual(sk['unresolvedMaterials'], [])
        self.assertEqual(len(sk['materials']), 2)
        self.assertEqual(sk['config']['materialMode'], 'blockout')

    def test_explicit_blockout_does_not_restore_stale_formal_failure(self):
        sk, sm, job = self.fixture()
        saved = copy.deepcopy(sk)
        sk['config']['materialMode'] = 'blockout'
        sm['config'] = {}
        prepare(job, lambda key, target: saved if ':skeletalMesh:' in key else sm,
                lambda key: '/Game/FormalMI', lambda entry, static: {})
        self.assertEqual(sk['unresolvedMaterials'], [])
        self.assertEqual(len(sk['materials']), 2)

    def fixture(self):
        sk = {'key': 'owner:skeletalMesh:head', 'kind': 'skeletalMesh', 'name': 'SK_Head',
              'sourceHash': 'new', 'targetPath': '/Game/Test/SK_Head', 'config': {'family': 'suit'},
              'materials': {}, 'unresolvedMaterials': ['MI_Rig_head_01', 'lambert2'],
              'materialHandoff': {'slots': ['MI_Rig_head_01', 'lambert2'],
                                  'blockoutRoot': '/Game/Test/Material/Blockout',
                                  'appearances': {'lambert2': {'color': [1, 0, 0]}}}}
        sm = {'key': 'owner:staticMesh:head', 'config': {'materialMode': 'blockout'},
              'materials': {'MI_Art_head_01': 'existing-mi'}}
        return sk, sm, {'suits': [{'entries': [sk]}]}

    def test_new_rig_consumes_sent_blockout_not_global_formal_mode(self):
        sk, sm, job = self.fixture()
        prepare(job, lambda key, target: sm if ':staticMesh:' in key else None, lambda key: '/Game/ExistingMI', lambda entry, static: {'MI_Rig_head_01': ['MI_Art_head_01']})
        self.assertEqual(sk['externalMaterials'], {'MI_Rig_head_01': '/Game/ExistingMI'})
        self.assertEqual(sk['unresolvedMaterials'], [])
        self.assertEqual(sk['config']['materialMode'], 'blockout')
        self.assertEqual(job['suits'][0]['entries'][0]['config']['blockoutMaterial']['color'], [1, 0, 0])

    def test_sm_upgrade_updates_unchanged_sk_appearance(self):
        sk, sm, job = self.fixture()
        saved = copy.deepcopy(sk)
        saved['materials'] = {'MI_Rig_head_01': 'old-mi'}
        saved['unresolvedMaterials'] = []
        saved['config']['materialMode'] = 'blockout'
        sm['config'] = {}
        prepare(job, lambda key, target: saved if ':skeletalMesh:' in key else sm, lambda key: '/Game/FormalMI', lambda entry, static: {'MI_Rig_head_01': ['MI_Art_head_01']})
        self.assertEqual(sk['materials'], {})
        self.assertNotIn('materialMode', sk['config'])
        self.assertTrue(sk['adoptStaticMaterials'])
        self.assertEqual(sk['sourceHash'], saved['sourceHash'])
        self.assertEqual(sk['externalMaterials'], {'MI_Rig_head_01': '/Game/FormalMI'})
        self.assertEqual(sk['unresolvedMaterials'], ['lambert2'])

    def test_same_send_uses_new_sm_mapping_and_tracks_its_dependencies(self):
        sk, sm, job = self.fixture()
        sm['sourceHash'] = 'geometry'
        planned = {**copy.deepcopy(sm), 'kind': 'staticMesh', 'config': {},
                   'materials': {'MI_Art_head_01': 'new-mi'}}
        job['suits'][0]['entries'].insert(0, planned)
        prepare(job, lambda key, target: sm if ':staticMesh:' in key else None,
                lambda key: '/Game/' + key, lambda entry, static: {'MI_Rig_head_01': ['MI_Art_head_01']})
        self.assertEqual(sk['materials'], {'MI_Rig_head_01': 'new-mi'})
        self.assertNotIn('materialMode', sk['config'])
        self.assertEqual(sm['materials'], {'MI_Art_head_01': 'existing-mi'})

    def test_first_send_uses_verified_source_geometry_without_existing_sm(self):
        sk, sm, job = self.fixture()
        sm.update(kind='staticMesh', sourcePath='/source/SM.fbx', sourceHash='new')
        sm['config'] = {}
        job['suits'][0]['entries'].insert(0, sm)
        seen = []
        def geometry(entry, reference):
            seen.append(reference)
            return {'MI_Rig_head_01': ['MI_Art_head_01']}
        prepare(job, lambda key, target: None, lambda key: '/Game/MI_New', geometry)
        self.assertEqual(seen, [sm])
        self.assertEqual(sk['materials'], {'MI_Rig_head_01': 'existing-mi'})
        self.assertEqual(sk['unresolvedMaterials'], ['lambert2'])

    def test_formal_requires_matching_slot_not_arbitrary_order(self):
        sk, sm, job = self.fixture()
        sm['config'] = {}
        prepare(job, lambda key, target: sm if ':staticMesh:' in key else None, lambda key: '/Game/FormalMI', lambda entry, static: {'MI_Rig_head_01': ['MI_Art_head_01']})
        self.assertEqual(sk['externalMaterials']['MI_Rig_head_01'], '/Game/FormalMI')
        self.assertEqual(sk['unresolvedMaterials'], ['lambert2'])
        self.assertEqual(len(job['suits'][0]['entries']), 1)

    def test_verified_desktop_material_mapping_is_not_erased_by_static_geometry_mismatch(self):
        sk, sm, job = self.fixture()
        sm['config'] = {}
        sk['materials'] = {'MI_Rig_head_01': 'explicit-material'}
        sk['externalMaterials'] = {'lambert2': '/Game/Shared/Body'}
        prepare(job, lambda key, target: sm, lambda key: '/Game/FormalMI', lambda entry, static: {})
        self.assertEqual(sk['materials'], {'MI_Rig_head_01': 'explicit-material'})
        self.assertEqual(sk['externalMaterials'], {'lambert2': '/Game/Shared/Body'})
        self.assertEqual(sk['unresolvedMaterials'], [])

    def test_inspection_is_repeatable_and_never_mutates_receipt(self):
        sk, sm, job = self.fixture()
        before = copy.deepcopy(sm)
        for _ in range(2):
            prepare(job, lambda key, target: sm if ':staticMesh:' in key else None, lambda key: '/Game/ExistingMI', lambda entry, static: {'MI_Rig_head_01': ['MI_Art_head_01']})
        self.assertEqual(sm, before)
        self.assertEqual(len(job['suits'][0]['entries']), 2)

    def test_matching_names_without_matching_geometry_do_not_borrow_materials(self):
        sk, sm, job = self.fixture()
        sm['config'] = {}
        prepare(job, lambda key, target: sm if ':staticMesh:' in key else None,
                lambda key: '/Game/FormalMI', lambda entry, static: {})
        self.assertEqual(sk['externalMaterials'], {})
        self.assertEqual(sk['unresolvedMaterials'], sk['materialHandoff']['slots'])

    def test_blockout_geometry_mismatch_keeps_own_fbx_colours(self):
        sk, sm, job = self.fixture()
        prepare(job, lambda key, target: sm if ':staticMesh:' in key else None,
                lambda key: '/Game/ExistingMI', lambda entry, static: {})
        self.assertEqual(sk['externalMaterials'], {})
        self.assertEqual(len(sk['materials']), 2)
        self.assertEqual(sk['unresolvedMaterials'], [])
