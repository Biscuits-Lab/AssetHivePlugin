import json
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from test_suit_import import module
import assethive_sk_inventory as inventory


class Mesh:
    def get_path_name(self):
        return '/Game/SK_Upper.SK_Upper'


def native(bindings, sections):
    def read(obj):
        return json.dumps(dict(path=obj.get_path_name(), bindings=bindings, levels=[dict(sections=sections)]))
    return SimpleNamespace(inspect_character_sk=read)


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
