import copy
import importlib
import pathlib
import sys
import types
import unittest
from unittest.mock import patch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'Content' / 'Python'))
import test_suit_import as harness
module = importlib.import_module('assethive_public_materials')


class Material:
    def __init__(self, path): self.path = path
    def get_path_name(self): return self.path


class Mesh(Material):
    def __init__(self, path, material, key='a:staticMesh:main'):
        super().__init__(path)
        self.slots = [types.SimpleNamespace(material_slot_name='Body', material_interface=material)]
        self.key = key
    def get_editor_property(self, prop):
        return [copy.copy(slot) for slot in self.slots]
    def set_editor_property(self, prop, slots): self.slots = slots


class SkMesh(Mesh): pass


class PublicMaterialSettings(unittest.TestCase):
    def test_explicit_protection_change_is_saved_without_reimporting_geometry(self):
        saved = {'key': 'a', 'kind': 'skeletalMesh', 'sourceHash': 'unchanged'}
        entry = {**saved, 'publicMaterialExclusions': ['Body']}
        self.assertFalse(harness.module.same_entry_content(saved, entry))
        self.assertTrue(harness.module.same_mesh_source(saved, entry))

    def setUp(self):
        self.old = Material('/Game/Materials/Old.Old')
        self.new = Material('/Game/Materials/New.New')
        self.mesh = Mesh('/Game/Characters/Test/SM_Test.SM_Test', self.old)
        self.sk = SkMesh('/Game/Characters/Test/SK_Test.SK_Test', self.old, 'a:skeletalMesh:main')
        self.manual = Mesh('/Game/Characters/Test/SM_Manual.SM_Manual', self.old, '')
        self.assets = {module.package(obj.path).lower(): obj for obj in [self.old, self.new, self.mesh, self.sk, self.manual]}
        self.saved = []
        self.dirty = []
        self.fail = False
        self.records = {obj.key: {'key': obj.key, 'path': obj.path, 'kind': 'skeletalMesh' if obj is self.sk else 'staticMesh', 'sourceHash': 'unchanged', 'externalMaterials': {'Body': self.old.path}}
                        for obj in [self.mesh, self.sk]}
        def save(obj, entry):
            if self.fail: raise RuntimeError('save failed')
            self.saved.append((obj.path, copy.deepcopy(entry)))
        self.api = types.SimpleNamespace(
            EAL=types.SimpleNamespace(find_package_referencers_for_asset=lambda *a, **k: [obj.path for obj in [self.mesh, self.sk, self.manual]],
                get_metadata_tag=lambda obj, tag: obj.key, checkout_loaded_asset=lambda obj: True),
            KEY='AssetHive.SuitKey', load=lambda path: self.assets.get(module.package(path).lower()),
            object_path=lambda obj: obj.path if obj else '', read_registry=lambda: copy.deepcopy(self.records),
            write_registry=lambda records: setattr(self, 'records', records), receipt=lambda obj, previous: previous,
            slot_name=lambda slot: slot.material_slot_name, save=save)
        self.patches = [patch.object(module.unreal, 'MaterialInterface', Material, create=True),
                        patch.object(module.unreal, 'StaticMesh', Mesh, create=True),
                        patch.object(module.unreal, 'SkeletalMesh', SkMesh, create=True),
                        patch.object(module.unreal, 'EditorLoadingAndSavingUtils', types.SimpleNamespace(get_dirty_content_packages=lambda: self.dirty), create=True)]
        for item in self.patches: item.start(); self.addCleanup(item.stop)
        self.job = {'action': 'inspect', 'rows': [{'id': 'Female:01:body', 'path': self.new.path}], 'rules': [{'from': self.old.path, 'to': self.new.path}]}

    def test_inspect_is_readonly_and_only_includes_linked_models(self):
        result = module.run(self.job, self.api)
        self.assertEqual(result['modelCount'], 2)
        self.assertEqual(len(result['entries']), 2)
        self.assertEqual(self.saved, [])
        self.assertIs(self.mesh.slots[0].material_interface, self.old)

    def test_item_mesh_references_include_only_the_item_resource_subtree(self):
        for folder, expected in [('ItemResource', 2), ('ItemResourceExtra', 1)]:
            self.mesh.path = f'/Game/Items/{folder}/Eat_001/Mesh/StaticMesh/SM_Test.SM_Test'
            self.assets[module.package(self.mesh.path).lower()] = self.mesh
            self.records[self.mesh.key]['path'] = self.mesh.path
            self.assertEqual(module.run(self.job, self.api)['modelCount'], expected)
            with patch.object(self.api.EAL, 'find_package_referencers_for_asset', return_value=[]):
                self.assertEqual(module.run(self.job, self.api)['modelCount'], expected)

    def test_sync_saves_both_mesh_types_and_repeat_has_no_changes(self):
        checked = module.run(self.job, self.api)
        result = module.run({**self.job, 'action': 'apply', 'inspectToken': checked['inspectToken']}, self.api)
        self.assertTrue(all(row['status'] == 'success' for row in result['entries']))
        self.assertIs(self.mesh.slots[0].material_interface, self.new)
        self.assertIs(self.sk.slots[0].material_interface, self.new)
        self.assertIs(self.manual.slots[0].material_interface, self.old)
        self.assertTrue(all(entry['sourceHash'] == 'unchanged' for _, entry in self.saved))
        self.assertEqual(module.run(self.job, self.api)['entries'], [])

    def test_link_record_key_is_enough_without_mesh_metadata(self):
        key = self.mesh.key
        self.mesh.key = ''
        self.records[key].pop('key')
        result = module.run(self.job, self.api)
        self.assertEqual(result['modelCount'], 2)
        self.assertEqual(next(row['key'] for row in result['entries'] if row['path'] == self.mesh.path), key)

    def test_changed_slot_invalidates_confirmation(self):
        checked = module.run(self.job, self.api)
        self.mesh.slots[0].material_slot_name = 'Changed'
        with self.assertRaisesRegex(RuntimeError, '重新检查'):
            module.run({**self.job, 'action': 'apply', 'inspectToken': checked['inspectToken']}, self.api)
        self.assertEqual(self.saved, [])

    def test_failed_save_restores_assignments_and_never_reports_success(self):
        checked = module.run(self.job, self.api)
        self.fail = True
        result = module.run({**self.job, 'action': 'apply', 'inspectToken': checked['inspectToken']}, self.api)
        self.assertTrue(all(row['status'] == 'failed' for row in result['entries']))
        self.assertIs(self.mesh.slots[0].material_interface, self.old)
        self.assertEqual(self.records[self.mesh.key]['externalMaterials']['Body'], self.old.path)

    def test_dirty_model_is_not_saved_while_other_model_can_succeed(self):
        checked = module.run(self.job, self.api)
        self.dirty = [self.mesh]
        result = module.run({**self.job, 'action': 'apply', 'inspectToken': checked['inspectToken']}, self.api)
        self.assertEqual({row['status'] for row in result['entries']}, {'success', 'failed'})
        self.assertIs(self.mesh.slots[0].material_interface, self.old)

    def test_invalid_target_and_explicit_slot(self):
        result = module.run({**self.job, 'rows': [{'path': '/Game/Missing'}]}, self.api)
        self.assertFalse(result['rows'][0]['valid'])
        self.records[self.mesh.key]['publicMaterialExclusions'] = ['Body']
        self.assertEqual(module.run(self.job, self.api)['modelCount'], 1)

    def test_send_remaps_old_and_resolved_paths_but_preserves_explicit_choices(self):
        self.assets['/game/legacy'] = self.old
        entry = {'externalMaterials': {'Body': self.old.path, 'Manual': self.old.path}, 'publicMaterialExclusions': ['Manual']}
        module.remap_entry(entry, [{'from': '/Game/Legacy', 'to': self.new.path}], self.api)
        self.assertEqual(entry['externalMaterials']['Body'], self.new.path)
        self.assertEqual(entry['externalMaterials']['Manual'], self.old.path)
        self.assertEqual(entry['publicMaterialChangedSlots'], ['Body'])

if __name__ == '__main__': unittest.main()
