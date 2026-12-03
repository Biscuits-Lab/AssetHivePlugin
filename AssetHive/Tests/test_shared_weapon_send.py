import copy
import json
import types
from unittest.mock import patch
from test_suit_import import SuitImportTests, Asset, module

class SharedWeaponSendTests(SuitImportTests):
    # Inherit the engine stub and inspect harness, not its unrelated tests.
    def setUp(self):
        path = '/Game/Characters/Monster/4_NormalMonster/Example/Mesh/Weapon/StaticMesh/SM_WP_Example_01_Bow'
        self.entry = {'key': 'second:staticMesh:02wpbow', 'name': 'SM_WP_Example_01_Bow',
            'kind': 'staticMesh', 'targetPath': path, 'sourceHash': 'identical-bytes', 'fingerprint': 'consumer',
            'materials': {'Bow': 'material'}, 'externalMaterials': {}, 'config': {'family': 'monster'}}
        self.owner = {**copy.deepcopy(self.entry), 'key': 'first:staticMesh:01wpbow', 'fingerprint': 'owner'}
        self.material = Asset('material', '/Game/MI_Bow.MI_Bow', {})
        self.mesh = Asset(self.owner['key'], path, self.owner)
        self.slot = types.SimpleNamespace(material_interface=self.material, material_slot_name='Bow',
            get_editor_property=lambda prop: 'Bow')
        self.mesh.get_editor_property = lambda prop: [self.slot] if prop == 'static_materials' else None
        self.objects = {path: self.mesh, self.material.path: self.material}
        self.records = {self.owner['key']: {**self.owner, 'path': path, 'assetId': 'first'},
                        'material': {'path': self.material.path}}
        self.job = {'suits': [{'assetId': 'second', 'entries': [self.entry]}]}
        self.addCleanup(patch.stopall)
        patch.object(module, 'lod_policy_report', return_value=None).start()
        patch.object(module, 'lod_reset_pending', return_value=False).start()

    def test_normal_send_reuses_identical_weapon_without_adoption(self):
        row = self.inspect(self.objects)['entries'][0]
        self.assertEqual((row['status'], row['action']), ('ready', 'unchanged'), row)
        self.assertEqual(row['sharedMeshOwner'], self.owner['key'])
        self.assertNotIn('oldKey', row)

    def test_changed_source_bindings_or_settings_do_not_reuse_foreign_weapon(self):
        for field, value in [('sourceHash', 'changed'), ('materials', {'Bow': 'missing'}),
                             ('config', {'family': 'monster', 'lodReset': True}), ('name', 'SM_WP_Other_01_Bow')]:
            with self.subTest(field=field):
                old = self.entry[field]
                self.entry[field] = value
                row = self.inspect(self.objects)['entries'][0]
                self.assertEqual(row['status'], 'blocked', row)
                self.assertNotIn('sharedMeshOwner', row)
                self.entry[field] = old
        self.slot.material_interface = None
        self.assertEqual(self.inspect(self.objects)['entries'][0]['status'], 'blocked')

    def test_apply_persists_alias_without_saving_or_restamping_owner_and_repeats(self):
        checked = self.inspect(self.objects)
        self.job['inspectToken'] = checked['inspectToken']
        before = copy.deepcopy(self.records[self.owner['key']])
        with patch.object(module, 'inspect', return_value=checked), patch.object(module, 'read_registry', return_value=self.records), \
             patch.object(module, 'load', side_effect=self.objects.get), patch.object(module, 'write_registry'), \
             patch.object(module, 'save') as save, patch.object(module, 'import_file') as importer:
            result = module.apply_job(self.job)
        self.assertEqual(result['entries'][0]['status'], 'unchanged', result)
        save.assert_not_called()
        importer.assert_not_called()
        self.assertEqual(self.records[self.owner['key']], before)
        self.assertEqual(self.mesh.tags[module.KEY], self.owner['key'])
        self.assertEqual(self.records[self.entry['key']]['sharedMeshOwner'], self.owner['key'])
        self.assertEqual(self.inspect(self.objects)['entries'][0]['action'], 'unchanged')
        # Persisted aliases still find a manually moved canonical object.
        moved = '/Game/Moved/SM_WP_Example_01_Bow'
        self.objects[moved] = self.objects.pop(self.mesh.path)
        self.mesh.path = moved
        self.records[self.entry['key']]['path'] = moved
        row = self.inspect(self.objects)['entries'][0]
        self.assertEqual(row['path'], moved)
        self.assertEqual(row['action'], 'unchanged')

    def test_status_accepts_verified_shared_alias_but_not_foreign_replacement(self):
        self.records[self.entry['key']] = {**self.entry, 'assetId': 'second', 'path': self.mesh.path,
            'linkOnly': True, 'sharedMeshOwner': self.owner['key']}
        snapshot = {'assets': [{'key': self.owner['key'], 'path': self.mesh.path}]}
        catalog = types.SimpleNamespace(query_character_status_assets=lambda *args: json.dumps(snapshot))
        with patch.object(module, 'read_registry', return_value=self.records), \
             patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', catalog, create=True):
            row = module.suit_status(self.job)['entries'][0]
            self.assertTrue(row['present'])
            self.assertFalse(row['associationPending'])
            snapshot['assets'][0]['key'] = 'unrelated:staticMesh:bow'
            self.assertTrue(module.suit_status(self.job)['entries'][0]['associationPending'])

# Avoid rerunning the inherited suite with a different fixture.
for name in dir(SuitImportTests):
    if name.startswith('test_') and name not in SharedWeaponSendTests.__dict__:
        setattr(SharedWeaponSendTests, name, None)
