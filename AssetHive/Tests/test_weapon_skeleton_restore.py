"""Private weapon rigs can be recreated without taking over a shared skeleton."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

# The project copy of test_suit_import loads its script without adding the sibling modules.
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'Content/Python'))
from test_suit_import import module


class WeaponRigRestoreTests(unittest.TestCase):
    def setUp(self):
        folder = '/Game/Monsters/Sample/Mesh/Weapon/SkeletalMesh/'
        self.path = folder + 'SKEL_WP_Sample_01_weapon'
        self.entry = {
            'name': 'SK_WP_Sample_01_weapon', 'kind': 'skeletalMesh',
            'targetPath': folder + 'SK_WP_Sample_01_weapon', 'skeletonPath': self.path,
            'config': {'family': 'monster', 'ownSkeleton': True, 'createPhysicsAsset': True},
        }
        self.link = {'linkedSkeletonPath': self.path, 'associationExistingPath': self.entry['targetPath'],
                     'associationCanonicalPath': self.entry['targetPath']}

    def test_missing_private_link_keeps_native_creation(self):
        with patch.object(module.EAL, 'does_asset_exist', return_value=False, create=True):
            module.preserve_existing_character_layout(self.entry, self.link)
        self.assertTrue(module.owned_skeleton_entry(self.entry))
        self.assertTrue(module.weapon_physics_enabled(self.entry))
        self.assertEqual(self.entry['skeletonPath'], self.path)

    def test_existing_or_shared_links_are_preserved(self):
        for linked in (self.path, '/Game/Shared/SKEL', self.path + '_Custom'):
            with self.subTest(linked=linked), patch.object(
                    module.EAL, 'does_asset_exist', return_value=linked == self.path, create=True):
                entry = {**self.entry}
                with patch.object(module, 'load', return_value=None):
                    module.preserve_existing_character_layout(entry, dict(self.link, linkedSkeletonPath=linked))
                self.assertFalse(module.owned_skeleton_entry(entry))
                self.assertEqual(entry['skeletonPath'], linked)

    def test_unrelated_models_and_manual_choices_are_untouched(self):
        for config in ({'family': 'suit'}, {'ownSkeleton': False}, {'skeletonOverride': 'existing'}):
            entry = dict(self.entry, config={**self.entry['config'], **config})
            self.assertFalse(module.missing_owned_weapon_rig(entry, self.path, None))
        body = dict(self.entry, targetPath='/Game/Monster/Mesh/SK_Sample_01')
        self.assertFalse(module.missing_owned_weapon_rig(body, self.path, None))
        with patch.object(module.unreal, 'SkeletalMesh', create=True, new=type('Mesh', (), {
                'get_editor_property': lambda self, name: object()})):
            self.assertFalse(module.missing_owned_weapon_rig(self.entry, self.path, module.unreal.SkeletalMesh()))
