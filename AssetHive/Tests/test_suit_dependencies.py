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
