"""Regression coverage for temporary UE state and project material paths."""
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'Content/Python'))
from test_suit_import import module


class SuitDependencyTests(unittest.TestCase):
    def test_index_avoids_project_walk_and_checks_dirty_duplicate_and_stale_tags(self):
        registry, eal = Mock(), Mock()
        key = 'suit:staticMesh:Head'
        paths = ['/Game/Head.Head', '/Game/Copy.Copy', '/Game/Stale.Stale', '/Game/New.New']
        objects = {path: SimpleNamespace(get_path_name=lambda p=path: p) for path in paths}
        eal.get_metadata_tag.side_effect = lambda obj, tag: 'other' if obj is objects[paths[2]] else key
        query = Mock(return_value=json.dumps({'assets': [{'key': key, 'path': p} for p in paths[:3]]}))
        engine = SimpleNamespace(AssetRegistryHelpers=SimpleNamespace(get_asset_registry=lambda: registry),
                                 AssetHiveModelCatalogLibrary=SimpleNamespace(query_character_status_assets=query),
                                 EditorLoadingAndSavingUtils=SimpleNamespace(get_dirty_content_packages=lambda: [
                                     SimpleNamespace(get_path_name=lambda: '/Game/New')]))
        registry.get_assets_by_package_name.return_value = [
            SimpleNamespace(get_tag_value=lambda tag: key, is_redirector=lambda: False,
                            get_asset=lambda p=p: objects[p]) for p in (paths[0], paths[3])]
        with patch.object(module, 'unreal', engine), patch.object(module, 'EAL', eal), \
                patch.object(module, 'load', side_effect=objects.get):
            self.assertEqual([obj.get_path_name() for obj in module.owned_objects([key])[key]], paths[:2] + paths[3:])
            query.assert_called_once_with([key], [])
            registry.get_assets_by_package_name.assert_called_once_with('/Game/New')
            query.return_value = json.dumps({'error': '正在加载', 'assets': []})
            with self.assertRaisesRegex(RuntimeError, '正在加载'):
                module.owned_objects([key])
            registry.get_assets_by_path.assert_not_called()

    def test_initial_registry_gather_is_not_missing_materials(self):
        engine, eal = Mock(), Mock()
        engine.get_editor_subsystem.return_value.is_in_play_in_editor.return_value = False
        engine.AssetRegistryHelpers.get_asset_registry.return_value.is_loading_assets.return_value = True
        with patch.object(module, 'unreal', engine), patch.object(module, 'EAL', eal):
            self.assertIn('加载资源列表', module.asset_query_issue())
            eal.does_asset_exist.assert_not_called()

    def test_play_does_not_report_missing_assets_or_allow_apply(self):
        levels = SimpleNamespace(is_in_play_in_editor=lambda: True)
        engine = SimpleNamespace(LevelEditorSubsystem=object, get_editor_subsystem=lambda cls: levels)
        with tempfile.TemporaryDirectory() as temp, patch.object(module, 'unreal', engine), \
                patch.object(module, 'inspect') as inspect, patch.object(module, 'apply_job') as apply:
            source, dest = Path(temp) / 'input', Path(temp) / 'output'
            for phase in ('inspect', 'apply', 'status', 'publicMaterials'):
                source.write_text(json.dumps({'version': 1, 'phase': phase}))
                module.run_job_file(str(source), str(dest))
                result = json.loads(dest.read_text(encoding='utf8'))
                self.assertIn('停止播放', result['error'])
                self.assertEqual(result['entries'], [])
            inspect.assert_not_called()
            apply.assert_not_called()

    def test_temporary_query_failure_is_not_cached(self):
        levels = SimpleNamespace(is_in_play_in_editor=lambda: False)
        engine = SimpleNamespace(LevelEditorSubsystem=object, get_editor_subsystem=lambda cls: levels)
        eal = Mock()
        eal.does_asset_exist.side_effect = [False, True]
        with patch.object(module, 'unreal', engine), patch.object(module, 'EAL', eal):
            self.assertIn('默认材质', module.asset_query_issue())
            self.assertFalse(module.asset_query_issue())

    def test_only_template_paths_change_and_out_of_project_targets_are_refused(self):
        origin = module.SUIT_VT_PARENTS[0]
        target = '/Game/Custom/MI_VT'
        rule = {origin: target}
        cfg = {'parentPath': origin, 'family': 'suit'}
        mesh = {'kind': 'skeletalMesh', 'config': dict(cfg)}
        module.apply_template_path(mesh, rule)
        self.assertEqual(mesh['config'], cfg)
        material = {'kind': 'material', 'config': dict(cfg)}
        with self.assertRaises(RuntimeError):
            module.apply_template_path(material, {origin: '/Game/../Other'})
        module.apply_template_path(material, rule)
        self.assertEqual(material['config']['parentPath'], target)
        self.assertEqual(module.template_source(material), origin)

    def test_template_probe_does_not_require_any_asset(self):
        result = module.suit_status({'capabilityProbe': True})
        self.assertIn('characterMaterialTemplatesV1', result['capabilities'])
