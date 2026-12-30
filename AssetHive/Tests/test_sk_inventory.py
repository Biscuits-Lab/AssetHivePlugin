import json
import sys
import unittest
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'Content/Python'))
from test_suit_import import module
import assethive_sk_inventory as inventory


class Mesh:
    def get_path_name(self):
        return '/Game/SK_Upper.SK_Upper'


def native(bindings, sections):
    def read(obj):
        return json.dumps(dict(path=obj.get_path_name(), bindings=bindings, levels=[dict(sections=sections)]))
    return SimpleNamespace(inspect_character_sk=read)


class EmbeddedClothTests(unittest.TestCase):
    def setUp(self):
        self.mesh = Mesh()
        self.package = SimpleNamespace(get_path_name=lambda: '/Game/SK_Upper')
        self.mesh.get_outer = lambda: self.package
        self.properties = dict(mesh_clothing_assets=[
            SimpleNamespace(get_class=lambda: SimpleNamespace(get_name=lambda: 'ClothingAssetCommon'))],
            physics_asset=None, skeleton=SimpleNamespace(get_path_name=lambda: '/Game/Rig.Rig'))
        self.mesh.get_editor_property = self.properties.__getitem__
        self.report = dict(path=self.mesh.get_path_name(), sameLod=True, bindings=[
            dict(guid='old', binding=self.mesh.get_path_name() + ':OldCloth', ca='', phys='/Game/Phys.Phys')],
            levels=[dict(index=i, sections=[dict(index=0, vertices=200),
                dict(index=2, vertices=100, guid='old', clothLod=i, mappingCount=100, totalMappings=100)])
                for i in range(6)])
        self.library = SimpleNamespace(inspect_character_sk=lambda _: json.dumps(self.report))
        self.dirty = []
        self.utility = SimpleNamespace(get_dirty_content_packages=lambda: self.dirty)
        self.api = SimpleNamespace(unreal=SimpleNamespace(AssetHiveModelCatalogLibrary=self.library,
            EditorLoadingAndSavingUtils=self.utility, ReloadPackagesInteractionMode=SimpleNamespace(ASSUME_POSITIVE=1)),
            same_mesh_source=lambda *_: False, EAL=SimpleNamespace(load_asset=lambda _: self.mesh))
        self.row = dict(action='updated')

    def protect(self, **entry):
        return inventory.protect_reimport(self.mesh, entry, self.row, {}, self.api)

    def unbound_legacy(self):
        self.properties['mesh_clothing_assets'] *= 2
        self.api.same_ue_package = module.same_ue_package
        self.report['bindings'] = [
            dict(guid=char * 32, binding=self.mesh.get_path_name() + ':' + char, ca='', phys='/Game/Phys.Phys')
            for char in 'AB']
        self.report['levels'] = [dict(index=0, sections=[
            dict(index=i, vertices=100, mappingCount=0, totalMappings=0) for i in range(2)])]

    def test_unbound_embedded_objects_survive_new_material_sections(self):
        self.unbound_legacy()
        before = self.protect(skeletonPath='/Game/Rig')
        self.assertEqual(before['sections'], [])
        self.assertEqual(len(before['bindings']), 2)
        self.assertIn('未绑定', self.row['message'])
        self.report['levels'][0]['sections'] = [
            dict(index=i, vertices=50, mappingCount=0, totalMappings=0) for i in range(6)]
        inventory.verify_preserved_cloth(self.mesh, self.library, before)
        self.report['bindings'][0]['phys'] = ''
        with self.assertRaises(RuntimeError):
            inventory.verify_preserved_cloth(self.mesh, self.library, before)

    def test_no_unbound_exception_for_partial_unknown_or_external_cloth(self):
        self.unbound_legacy()
        level = self.report['levels'][0]
        original = deepcopy(level['sections'])
        for sections in ([], [dict(index=0, vertices=100)], [original[1]], [dict(original[0], totalMappings=10)],
                         [dict(original[0], clothLod=0)],
                         [dict(original[0], guid='A' * 32, clothLod=0, totalMappings=100, mappingCount=100)]):
            with self.subTest(sections=sections), self.assertRaises(RuntimeError):
                level['sections'] = sections
                self.protect()
        level['sections'] = original
        self.report['bindings'][1]['guid'] = 'A' * 32
        with self.assertRaises(RuntimeError):
            self.protect()
        self.external()
        self.report['levels'] = [dict(index=0, sections=original)]
        with self.assertRaises(RuntimeError):
            self.protect()

    def test_unbound_embedded_cloth_requires_the_same_rig_and_all_lods(self):
        self.unbound_legacy()
        with self.assertRaisesRegex(RuntimeError, '骨架'):
            self.protect(skeletonPath='/Game/Other')
        second = deepcopy(self.report['levels'][0])
        second['index'] = 1
        self.report['levels'].append(second)
        before = self.protect()
        del second['sections'][1]['totalMappings']
        with self.assertRaises(RuntimeError):
            self.protect()
        self.report['levels'].pop()
        with self.assertRaises(RuntimeError):
            inventory.verify_preserved_cloth(self.mesh, self.library, before)

    def test_unbound_embedded_cloth_rejects_invalid_identity_and_changed_bindings(self):
        self.unbound_legacy()
        before = self.protect()
        ref = self.report['bindings'][0]
        for bad in ('', '0' * 32, 'unknown'):
            ref['guid'] = bad
            with self.assertRaises(RuntimeError):
                self.protect()
        ref['guid'] = 'C' * 32
        with self.assertRaises(RuntimeError):
            inventory.verify_preserved_cloth(self.mesh, self.library, before)
        ref['binding'] = '/Game/Other.Other:Cloth'
        with self.assertRaises(RuntimeError):
            self.protect()

    def test_weight_update_needs_no_delivery_and_preserves_cloth_only_physics(self):
        before = self.protect()
        self.assertEqual(len(before['sections']), 6)
        self.assertEqual(before['physics'], '')
        self.assertEqual(before['bindings'][0]['phys'], '/Game/Phys.Phys')
        self.assertEqual(json.loads(json.dumps(self.row))['preservedCloth'], before)
        self.report['sourceMd5'] = 'new-fbx'
        inventory.verify_preserved_cloth(self.mesh, self.library, before)

    def external(self):
        self.properties['mesh_clothing_assets'] = [
            SimpleNamespace(get_class=lambda: SimpleNamespace(get_name=lambda: 'ChaosClothAssetSKMClothingAsset'))
            for _ in range(2)]
        self.report['bindings'] = [
            dict(guid=name, binding=self.mesh.get_path_name() + ':' + name, ca='/Game/CA_' + name,
                 phys='/Game/PHYS_' + name, sim0=True, sim1=True, sourceMd5='previous')
            for name in ('Cape', 'Skirt')]
        for level in self.report['levels']:
            level['sections'] = [dict(index=i, vertices=100, guid=ref['guid'], clothLod=level['index'],
                                      mappingCount=100, totalMappings=100)
                                 for i, ref in enumerate(self.report['bindings'])] if level['index'] < 2 else []
        self.library.reimport_character_skin_weights = lambda *_: ''
        self.api.same_ue_package = module.same_ue_package

    def test_external_ca_without_usd_snapshots_existing_lods_and_both_physics(self):
        self.external()
        before = self.protect(skeletonPath='/Game/Rig')
        self.assertEqual([b['phys'] for b in before['bindings']], ['/Game/PHYS_Cape', '/Game/PHYS_Skirt'])
        self.assertEqual([level for level, _ in before['sections']], [0, 0, 1, 1])
        self.assertIn('权重', self.row['message'])
        self.report['sourceMd5'] = 'changed'
        inventory.verify_preserved_cloth(self.mesh, self.library, before)
        for field, value in [('phys', ''), ('ca', '/Game/Other'), ('sim1', False), ('sourceMd5', 'changed')]:
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                self.report['bindings'] = deepcopy(before['bindings'])
                self.report['bindings'][1][field] = value
                inventory.verify_preserved_cloth(self.mesh, self.library, before)

    def test_external_ca_weights_only_cannot_claim_a_reference_pose_repair(self):
        self.external()
        self.row.update(repairImportSettings=True, poseMismatchBone='pelvis')
        with self.assertRaisesRegex(RuntimeError, '参考姿势'):
            self.protect(skeletonPath='/Game/Rig')
        self.assertNotIn('preservedCloth', self.row)

    def test_external_ca_cannot_fall_back_to_destructive_geometry_import(self):
        self.external()
        with self.assertRaisesRegex(RuntimeError, '骨架'):
            self.protect(skeletonPath='/Game/Wrong')
        del self.library.reimport_character_skin_weights
        with self.assertRaisesRegex(RuntimeError, '更新 UE 插件'):
            self.protect()
        self.report['bindings'][0]['ca'] = ''
        with self.assertRaisesRegex(RuntimeError, '不完整'):
            self.protect()
        self.assertNotIn('preservedCloth', self.row)

    def test_partial_cloth_delivery_does_not_silently_switch_to_weights(self):
        self.external()
        with self.assertRaisesRegex(RuntimeError, '已保护'):
            inventory.protect_reimport(self.mesh, {}, self.row, {}, self.api,
                                       dict(sources=[dict(name='CA_Cape.usd')]))
        self.assertNotIn('preservedCloth', self.row)

    def test_changed_binding_physics_or_single_lod_cannot_pass_verification(self):
        before = self.protect()
        original = deepcopy(self.report)
        for change in (dict(guid=''), dict(mappingCount=0), dict(mappingCount=99),
                       dict(totalMappings=0), dict(clothLod=0), dict(index=1), dict(guid='another')):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                self.report = deepcopy(original)
                self.report['levels'][4]['sections'][1].update(change)
                inventory.verify_preserved_cloth(self.mesh, self.library, before)
        self.report = deepcopy(original)
        self.report['bindings'][0]['phys'] = ''
        with self.assertRaises(RuntimeError):
            inventory.verify_preserved_cloth(self.mesh, self.library, before)
        self.report = original
        self.properties['physics_asset'] = SimpleNamespace(get_path_name=lambda: '/Game/Other.Other')
        with self.assertRaises(RuntimeError):
            inventory.verify_preserved_cloth(self.mesh, self.library, before)

    def test_cannot_replace_dirty_mesh_or_change_rig_or_external_ca(self):
        self.dirty.append(self.package)
        with self.assertRaisesRegex(RuntimeError, '未保存'):
            self.protect()
        self.dirty.clear()
        with self.assertRaisesRegex(RuntimeError, '骨架'):
            self.protect(skeletonParentChanges=['arm'])
        with self.assertRaisesRegex(RuntimeError, '骨架'):
            self.protect(skeletonAddedBones=['extra'])
        self.report['bindings'][0]['ca'] = '/Game/CA.CA'
        with self.assertRaises(RuntimeError):
            self.protect()
        self.assertNotIn('preservedCloth', self.row)

    def test_restore_reloads_only_original_mesh_and_rechecks_bindings(self):
        before = self.protect()
        calls = []
        def reload(packages, mode):
            calls.append((packages, mode))
            return True, ''
        self.utility.reload_packages = reload
        inventory.restore_clothed_mesh(self.package, before, self.api)
        self.assertEqual(calls, [([self.package], 1)])
        self.report['levels'].pop()
        with self.assertRaises(RuntimeError):
            inventory.restore_clothed_mesh(self.package, before, self.api)
        self.utility.reload_packages = lambda *_: (False, 'reload error')
        with self.assertRaisesRegex(RuntimeError, 'reload error'):
            inventory.restore_clothed_mesh(self.package, before, self.api)


class SkInventoryTests(unittest.TestCase):
    def test_inventory_is_explicit_no_registry_writes_no_redirects(self):
        library = native([dict(guid='cape')], [dict(guid='cape')])
        with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', library, create=True), \
                patch.object(module.unreal, 'SkeletalMesh', Mesh, create=True), \
                patch.object(module.EAL, 'does_asset_exist', return_value=True, create=True), \
                patch.object(module.EAL, 'load_asset', return_value=Mesh(), create=True), \
                patch.object(module, 'read_registry', side_effect=AssertionError('explicit query has no registry dependency')):
            self.assertIn('characterSkInventoryV1', module.suit_status({'capabilityProbe': True})['capabilities'])
            entries = [dict(key='body', path='/Game/SK_Upper'), dict(key='old', path='/Game/Old'), dict(key='disk', path='D:/Wrong')]
            job = dict(skInventory=True, suits=[dict(assetId='hero', entries=entries)])
            rows = module.suit_status(job)['entries']
            self.assertEqual(rows[0]['skInventory']['bindings'][0]['guid'], 'cape')
            self.assertIn('重定向', rows[1]['error'])
            self.assertIn('请选择', rows[2]['error'])

    def test_reimport_only_with_every_ca_and_marker(self):
        wrapper = dict(guid='cape', ca='/Game/Cloth/CA_Cape.CA_Cape')
        library = native([wrapper], [dict(guid='cape')])
        library.process_character_cloth = lambda *_: None
        api = SimpleNamespace(unreal=SimpleNamespace(AssetHiveModelCatalogLibrary=library),
                              same_mesh_source=lambda *_: False)
        delivery = dict(sk='SK_Upper', sources=[dict(name='CA_Cape.usd')])
        row = dict(action='updated')
        model = dict(name='SK_Upper')
        with self.assertRaisesRegex(RuntimeError, '已保护'):
            inventory.protect_reimport(Mesh(), model, row, {}, api, delivery)
        delivery['pointSource'] = dict(name='SK_Upper.fbx')
        inventory.protect_reimport(Mesh(), model, row, {}, api, delivery)
        self.assertEqual(row['skInventory']['bindings'], [wrapper])
        delivery['sources'] = [dict(name='CA_Other.usd')]
        with self.assertRaisesRegex(RuntimeError, '已保护'):
            inventory.protect_reimport(Mesh(), model, row, {}, api, delivery)

    def test_known_reference_without_markers_never_waits_for_render_build(self):
        model = Mesh()
        model.get_editor_property = lambda key: [object()] if key == 'mesh_clothing_assets' else []
        api = SimpleNamespace(unreal=SimpleNamespace(AssetHiveModelCatalogLibrary=native([], [{}])),
                              same_mesh_source=lambda *_: False)
        with patch.object(inventory, 'read_mesh', side_effect=AssertionError('unexpected full inventory')):
            for delivery in (None, {'sources': [{'name': 'CA_Cape.usd'}]}):
                with self.assertRaisesRegex(RuntimeError, '已保护现有布料引用'):
                    inventory.protect_reimport(model, {}, dict(action='updated'), {}, api, delivery)

    def test_empty_references_still_protect_orphan_section_mappings(self):
        model = Mesh()
        model.get_editor_property = lambda key: []
        api = SimpleNamespace(unreal=SimpleNamespace(AssetHiveModelCatalogLibrary=native([], [dict(totalMappings=1)])),
                              same_mesh_source=lambda *_: False)
        with self.assertRaisesRegex(RuntimeError, '已阻止'):
            inventory.protect_reimport(model, {}, dict(action='updated'), {}, api)

    def test_reimport_protected_even_if_reference_has_no_sections(self):
        for bindings, sections in [([dict(guid='cape')], [{}]), ([], [dict(guid='missing')]),
                                   ([], [dict(totalMappings=1)])]:
            api = SimpleNamespace(unreal=SimpleNamespace(AssetHiveModelCatalogLibrary=native(bindings, sections)),
                                  same_mesh_source=lambda *_: False)
            row = dict(action='updated')
            with self.assertRaisesRegex(RuntimeError, '已保护|已阻止'):
                inventory.protect_reimport(Mesh(), {}, row, {}, api)
            self.assertIn('skInventory', row)

    def test_appearance_only_bypasses_reimport_guard_but_rig_change_does_not(self):
        api = SimpleNamespace(unreal=SimpleNamespace(AssetHiveModelCatalogLibrary=native([dict(guid='cape')], [{}])),
                              same_mesh_source=lambda *_: True)
        inventory.protect_reimport(Mesh(), {}, dict(action='updated'), {}, api)
        with self.assertRaisesRegex(RuntimeError, '已阻止'):
            inventory.protect_reimport(Mesh(), dict(skeletonParentChanges=['root']), dict(action='updated'), {}, api)
        api.same_mesh_source = lambda *_: False
        api.unreal.AssetHiveModelCatalogLibrary = native([], [{}])
        inventory.protect_reimport(Mesh(), {}, dict(action='updated'), {}, api)

    def test_old_dll_reports_no_support_and_protects_existing_clothing(self):
        with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', SimpleNamespace(), create=True):
            self.assertNotIn('characterSkInventoryV1', module.suit_status({'capabilityProbe': True})['capabilities'])
            obj = SimpleNamespace(get_editor_property=lambda _: [object()])
            with self.assertRaisesRegex(RuntimeError, '更新插件'):
                inventory.protect_reimport(obj, {}, dict(action='updated'), {}, module)
