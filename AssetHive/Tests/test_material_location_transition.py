import copy
import types
import unittest
from contextlib import ExitStack
from unittest.mock import patch
from test_suit_import import module, Asset
import assethive_association_sync as rules


class MaterialLocationTests(unittest.TestCase):
    def setUp(self):
        self.entry = {'key': 'owner:material:head', 'name': 'MI_Test', 'kind': 'material',
                      'targetPath': '/Game/Characters/Monster/Test/Mesh/Material/MI_Test',
                      'config': {'untexturedBlack': True, 'family': 'monster'}}
        self.mesh_entry = {'key': 'owner:staticMesh:main', 'kind': 'staticMesh',
                           'targetPath': '/Game/Test/SM_Test', 'materials': {'MI_Head': self.entry['key']}}
        self.material = Asset('', '/Game/Public/MI_Head', {})
        self.material.get_class = lambda: types.SimpleNamespace(get_name=lambda: 'MaterialInstanceConstant')
        self.slot = types.SimpleNamespace(material_slot_name='MI_Head', material_interface=self.material)
        self.mesh = Asset(self.mesh_entry['key'], self.mesh_entry['targetPath'], {})
        self.mesh.get_editor_property = lambda name: [self.slot]
        self.objects = {self.mesh_entry['targetPath']: self.mesh, self.material.path: self.material}
        self.records = {}
        self.api = types.SimpleNamespace(EAL=module.EAL, KEY=module.KEY, receipt=module.receipt,
                                        read_registry=lambda: self.records, load=self.objects.get)

    def test_blockout_reuse_requires_same_stage_asset_and_exact_slot(self):
        self.material.tags[module.KEY] = 'owner:staticMesh:main:blockout:hash:mi'
        self.api.receipt = lambda obj: {'config': {'blockoutMaterial': {'color': [1, 1, 1]}}}
        entries = [self.entry, self.mesh_entry]
        self.assertFalse(rules.blockout_slot_transition(self.entry, self.material, entries, self.api))
        self.entry['config']['blockoutMaterial'] = {'color':[1,1,1]}
        self.assertTrue(rules.blockout_slot_transition(self.entry, self.material, entries, self.api))
        self.slot.material_slot_name = 'Different'
        self.assertFalse(rules.blockout_slot_transition(self.entry, self.material, entries, self.api))
        self.slot.material_slot_name = 'MI_Head'
        self.material.tags[module.KEY] = 'other:staticMesh:main:blockout:hash:mi'
        self.assertFalse(rules.blockout_slot_transition(self.entry, self.material, entries, self.api))

    def test_public_material_requires_explicit_link_or_owned_mesh_slot(self):
        self.assertTrue(rules.reuse_slot_material(self.entry, self.material, [self.mesh_entry], self.api))
        self.assertFalse(rules.reuse_slot_material(self.entry, self.material, [], self.api))
        self.records[self.entry['key']] = {'linkOnly': True, 'path': self.material.path}
        self.assertTrue(rules.reuse_slot_material(self.entry, self.material, [], self.api))
        self.material.get_class = lambda: types.SimpleNamespace(get_name=lambda: 'Texture2D')
        self.assertFalse(rules.reuse_slot_material(self.entry, self.material, [], self.api))

    def test_public_directory_does_not_relocate_material_siblings(self):
        canonical = self.entry['targetPath']
        self.assertFalse(module.associated_directory_is_local(canonical, '/Game/Characters/Hero/Asset_PJZ/Male_01/Mesh/SK_Male01/Materials/MI_Head'))
        self.assertTrue(module.associated_directory_is_local(canonical, '/Game/Characters/Monster/Test/Materials/MI_Old'))
        hero = '/Game/Characters/Hero/Asset_PJZ/Male_01/Mesh/Outfit/Material/MI_Test'
        self.assertFalse(module.associated_directory_is_local(hero, hero.replace('/Outfit/', '/Other/')))
        self.assertTrue(module.associated_directory_is_local(canonical.replace('MI_Test', 'T_Test_D'), '/Game/Legacy/T_Test_D'))

    def test_apply_reuses_public_material_without_modifying_it(self):
        records = {self.entry['key']: {'path': self.material.path, 'linkOnly': True}}
        row = {'key': self.entry['key'], 'name': 'MI_Test', 'status': 'ready', 'action': 'unchanged',
               'path': self.material.path, 'reuseSlotMaterial': True}
        job = {'inspectToken': 'token', 'suits': [{'assetId': 'owner', 'entries': [copy.deepcopy(self.entry)]}]}
        with ExitStack() as stack:
            stack.enter_context(patch.object(module, 'inspect', return_value={'inspectToken': 'token', 'entries': [row]}))
            stack.enter_context(patch.object(module, 'read_registry', return_value=records))
            stack.enter_context(patch.object(module, 'load', side_effect=self.objects.get))
            stack.enter_context(patch.object(module, 'write_registry'))
            save = stack.enter_context(patch.object(module, 'save'))
            importer = stack.enter_context(patch.object(module, 'import_file'))
            before = dict(self.material.tags)
            result = module.apply_job(job)
        self.assertEqual(result['entries'][0]['status'], 'unchanged')
        self.assertEqual(before, self.material.tags)
        save.assert_not_called()
        importer.assert_not_called()


if __name__ == '__main__':
    unittest.main()
