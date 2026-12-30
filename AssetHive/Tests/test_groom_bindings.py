"""Groom preloading must not force a rebuild or scan unrelated packages."""
import unittest
from unittest.mock import Mock, patch
from test_suit_import import module  # Installs the standalone Unreal stub.
import assethive_groom_bindings as groom


class GroomPreloadTests(unittest.TestCase):
    def setUp(self):
        self.ue = Mock()
        self.registry = self.ue.AssetRegistryHelpers.get_asset_registry.return_value
        self.registry.get_referencers.return_value = ['/Game/Main', '/Game/Small']
        self.mesh = Mock()
        self.mesh.get_path_name.return_value = '/Game/Boss.Boss'
        self.ue.find_object.return_value = self.mesh
        self.values = {'Editor.AsyncGroomBindingCompilation': 1, 'r.HairStrands.Streaming': 0}
        self.ue.SystemLibrary.get_console_variable_int_value.side_effect = self.values.get
        self.assets = [Mock(package_name=p) for p in self.registry.get_referencers.return_value]
        for data in self.assets:
            values = {'target_skeletal_mesh': self.mesh, 'groom': object()}
            data.get_asset.return_value.get_editor_property.side_effect = values.get
        self.registry.get_assets.return_value = self.assets
        patches = patch.multiple(groom, unreal=self.ue, _pending={}, _tick_handle=None)
        patches.start()
        self.addCleanup(patches.stop)

    def test_targeted_deferred_and_deduplicated(self):
        def load_with_nested_tick():
            groom._tick(0)
            return self.assets[0].get_asset.return_value
        self.assets[0].get_asset.side_effect = load_with_nested_tick
        for _ in range(2):
            self.assertEqual(groom.queue_for_mesh(self.mesh), 2)
        self.assertEqual(self.registry.get_referencers.call_args.args[0], '/Game/Boss')
        self.assertEqual(self.ue.ARFilter.call_args.kwargs['package_names'], ['/Game/Main', '/Game/Small'])
        self.assertTrue(self.ue.ARFilter.call_args.kwargs['include_only_on_disk_assets'])
        self.ue.TopLevelAssetPath.assert_called_with('/Script/HairStrandsCore', 'GroomBindingAsset')
        self.ue.register_slate_post_tick_callback.assert_called_once_with(groom._tick)
        self.assets[0].get_asset.assert_not_called()
        groom._tick(0)
        self.assets[0].get_asset.assert_called_once_with()
        self.assets[1].get_asset.assert_not_called()
        groom._tick(0)
        self.assertEqual(self.ue.log.call_count, 2)
        self.assertIsNone(groom._tick_handle)
        self.ue.unregister_slate_post_tick_callback.assert_called_once()
        for data in self.assets:
            data.get_asset.return_value.build.assert_not_called()

    def test_no_references_never_queries_all_bindings(self):
        self.registry.get_referencers.return_value = []
        self.assertEqual(groom.queue_for_mesh(self.mesh), 0)
        self.registry.get_assets.assert_not_called()
        self.ue.register_slate_post_tick_callback.assert_not_called()

    def test_avoid_synchronous_compilation(self):
        self.values['Editor.AsyncGroomBindingCompilation'] = 0
        self.assertEqual(groom.queue_for_mesh(self.mesh), 0)
        self.values.update({'Editor.AsyncGroomBindingCompilation': 1, 'r.HairStrands.Streaming': 1})
        self.assertEqual(groom.queue_for_mesh(self.mesh), 0)
        self.ue.register_slate_post_tick_callback.assert_not_called()

    def test_invalid_binding_does_not_block_the_next(self):
        self.assets[0].get_asset.side_effect = RuntimeError('missing')
        groom.queue_for_mesh(self.mesh)
        groom._tick(0)
        groom._tick(0)
        self.ue.log_warning.assert_called_once()
        self.ue.log.assert_called_once()
        self.assertIsNone(groom._tick_handle)

    def test_source_only_or_unloaded_mesh(self):
        self.assets[0].get_asset.return_value.get_editor_property.side_effect = {'target_skeletal_mesh': Mock()}.get
        groom.queue_for_mesh(self.mesh)
        groom._tick(0)
        self.ue.find_object.return_value = None
        groom._tick(0)
        self.assets[1].get_asset.assert_not_called()
        self.ue.log.assert_not_called()
        self.assertIsNone(groom._tick_handle)
