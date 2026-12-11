"""验证 NF 导入期间物理资产生成选项的隔离和失败恢复。"""
import importlib.util
from pathlib import Path
from types import SimpleNamespace
from unittest import TestCase,main
from unittest.mock import Mock,patch

spec=importlib.util.spec_from_file_location('nf_no_physics',Path(__file__).parents[1]/'Content/Python/zion_assethive_nanite_foliage.py')
nf=importlib.util.module_from_spec(spec)
spec.loader.exec_module(nf)

class NaniteFoliagePhysicsTests(TestCase):
	def test_native_import_scopes_physics_cvar_on_success_and_failure(self):
		for previous in (0,1):
			for fail in (False,True):
				with self.subTest(previous=previous,fail=fail):
					state={'value':previous}
					system=Mock()
					system.get_console_variable_int_value.side_effect=lambda flag:state['value']
					system.execute_console_command.side_effect=lambda world,cmd:state.update(value=int(cmd.rsplit(' ',1)[1]))
					asset_tools=Mock();task=object()
					def execute(tasks):
						self.assertEqual(state['value'],0)
						self.assertEqual(tasks,[task])
						if fail:raise RuntimeError('native import failed')
					asset_tools.import_asset_tasks.side_effect=execute
					api=SimpleNamespace(SystemLibrary=system,AssetToolsHelpers=SimpleNamespace(get_asset_tools=lambda:asset_tools))
					with patch.dict('sys.modules',{'unreal':api}):
						if fail:
							with self.assertRaisesRegex(RuntimeError,'native import failed'):nf.import_usd_without_physics(task)
						else:nf.import_usd_without_physics(task)
					self.assertEqual(state['value'],previous)
					asset_tools.import_asset_tasks.assert_called_once()

if __name__=='__main__':main()
