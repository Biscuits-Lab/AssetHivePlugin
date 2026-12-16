import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from test_suit_import import Asset

spec = importlib.util.spec_from_file_location('link_only', Path(__file__).resolve().parents[1] / 'Content/Python/assethive_link_only.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class LinkOnlyTests(unittest.TestCase):
    def test_gray_export_preserves_u8_and_does_not_downconvert_sixteen_bit(self):
        import types
        with tempfile.TemporaryDirectory() as temp:
            png = Path(temp) / 'texture.png'
            def header(depth, color):
                return b'\x89PNG\r\n\x1a\n' + b'\x00\x00\x00\x0dIHDR' + b'\x00\x00\x00\x01' * 2 + bytes([depth, color])
            calls = []
            def export(task):
                calls.append(task.filename)
                self.assertIsNone(task.exporter)
                Path(task.filename).write_bytes(b'tga')
                return True
            task = types.SimpleNamespace(filename=str(png), exporter=object())
            with patch.object(module.unreal, 'Exporter', types.SimpleNamespace(run_asset_export_task=export), create=True):
                for depth, color in [(16, 0), (16, 6), (8, 6)]:
                    png.write_bytes(header(depth, color))
                    self.assertEqual(module.preserve_texture_export_pixels(task, png), png)
                self.assertEqual(calls, [])
                png.write_bytes(header(8, 0))
                self.assertEqual(module.preserve_texture_export_pixels(task, png), png.with_suffix('.tga'))
                self.assertEqual(len(calls), 1)
            with patch.object(module.unreal, 'Exporter', types.SimpleNamespace(run_asset_export_task=lambda task: False), create=True):
                with self.assertRaisesRegex(RuntimeError, '无法无损'):
                    module.preserve_texture_export_pixels(task, png)

    def test_write_links_never_checks_out_or_modifies_readonly_shared_links(self):
        import types
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            shared = root / 'Config/AssetHive/Links.json'
            shared.parent.mkdir(parents=True)
            shared.write_text('{"shared":{"path":"/Game/Shared.Shared"}}', encoding='utf-8')
            shared.chmod(0o444)
            local = root / 'Saved/AssetHive/Links.local.json'
            calls = []
            control = types.SimpleNamespace(
                is_enabled=lambda: True,
                is_available=lambda: False,
                check_out_or_add_file=lambda *args: calls.append(args) or True,
            )
            try:
                with patch.object(module, 'shared_store_path', return_value=shared), \
                     patch.object(module, 'store_path', return_value=local), \
                     patch.object(module.unreal, 'SourceControl', control, create=True):
                    module.write_links({
                        'shared': {'path': '/Game/Shared.Shared'},
                        'local': {'path': '/Game/Local.Local'},
                    })
                    merged = module.read_links()
                self.assertEqual(calls, [])
                self.assertEqual(json.loads(shared.read_text(encoding='utf-8')), {'shared': {'path': '/Game/Shared.Shared'}})
                self.assertTrue(local.is_file())
                self.assertEqual(merged, {
                    'shared': {'path': '/Game/Shared.Shared'},
                    'local': {'path': '/Game/Local.Local'},
                })
            finally:
                shared.chmod(0o666)

    def test_local_overlay_preserves_new_shared_entries_and_supports_override_and_delete(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            shared = root / 'Config/AssetHive/Links.json'
            shared.parent.mkdir(parents=True)
            shared.write_text(json.dumps({
                'keep': {'path': '/Game/Keep.Keep'},
                'override': {'path': '/Game/Old.Old'},
                'remove': {'path': '/Game/Remove.Remove'},
            }), encoding='utf-8')
            local = root / 'Saved/AssetHive/Links.local.json'
            with patch.object(module, 'shared_store_path', return_value=shared), \
                 patch.object(module, 'store_path', return_value=local), \
                 patch.object(module.unreal, 'SourceControl', None, create=True):
                module.write_links({
                    'keep': {'path': '/Game/Keep.Keep'},
                    'override': {'path': '/Game/New.New'},
                    'added': {'path': '/Game/Added.Added'},
                })
                # Simulate another teammate syncing a new shared entry into Config/AssetHive/Links.json
                shared.write_text(json.dumps({
                    'keep': {'path': '/Game/Keep.Keep'},
                    'override': {'path': '/Game/Old.Old'},
                    'remove': {'path': '/Game/Remove.Remove'},
                    'from_p4': {'path': '/Game/FromP4.FromP4'},
                }), encoding='utf-8')
                merged = module.read_links()
            self.assertEqual(merged, {
                'keep': {'path': '/Game/Keep.Keep'},
                'override': {'path': '/Game/New.New'},
                'added': {'path': '/Game/Added.Added'},
                'from_p4': {'path': '/Game/FromP4.FromP4'},
            })
            self.assertEqual(list(local.parent.glob('*.tmp')), [])

    def test_store_paths_resolve_shared_config_and_local_saved(self):
        import types
        with tempfile.TemporaryDirectory() as temp:
            paths = types.SimpleNamespace(
                project_dir=lambda: temp,
                project_saved_dir=lambda: str(Path(temp) / 'Saved'),
                convert_relative_path_to_full=lambda value: value,
            )
            with patch.object(module.unreal, 'Paths', paths, create=True):
                self.assertEqual(module.shared_store_path(), Path(temp) / 'Config/AssetHive/Links.json')
                self.assertEqual(module.store_path(), Path(temp) / 'Saved/AssetHive/Links.local.json')

    def test_repeated_material_binding_uses_exact_export_slot_aliases(self):
        class Material:
            def get_name(self): return 'Shared'
            def get_path_name(self): return '/Game/Shared.Shared'
        class Slot:
            def get_editor_property(self, name): return Material()
        class Mesh:
            def get_editor_property(self, name): return [Slot(), Slot(), Slot()]
        with patch.object(module.unreal, 'StaticMesh', Mesh, create=True):
            source, exported = module.material_evidence(Mesh(), {'kind':'staticMesh', 'externalMaterials':{'OldSlot':'/Game/Shared'}}, {})
        self.assertEqual(source, {'OldSlot':'/Game/Shared'})
        self.assertEqual(exported, {'Shared':'/Game/Shared','Shared_1':'/Game/Shared','Shared_2':'/Game/Shared'})

    def test_changed_package_or_dependencies_cannot_be_linked_and_writes_nothing(self):
        row = {'key':'test:staticMesh:main','assetId':'test','status':'checking','kind':'staticMesh','path':'/Game/Test.SM',
               'sourceHash':'source', 'sourcePath':'source.fbx','exportedPath':'export.fbx','exportedHash':'export',
               'state':{'hash':'original'}, 'dependencies':{'material':'original'}}
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            (folder/'check.json').write_text(json.dumps({'entries':[row],'projectPath':'D:/Test.uproject'}),encoding='utf-8')
            obj = Asset('', row['path'], {})
            for state, deps in [({'hash':'changed'},row['dependencies']), (row['state'],{'material':'changed'})]:
                with patch.object(module, 'check_dir', return_value=folder), patch.object(module, 'read_links', return_value={}), \
                     patch.object(module.unreal.EditorAssetLibrary, 'load_asset', return_value=obj, create=True), \
                     patch.object(module, 'snapshot', return_value=state), patch.object(module, 'dependencies', return_value=deps), \
                     patch.object(module, 'atomic_json') as write:
                    result = module.apply({'inspectToken':'token','verifiedKeys':[row['key']]})
                    self.assertEqual(result['entries'][0]['status'],'failed')
                    write.assert_not_called()

    def test_token_cannot_escape_saved_check_directory(self):
        with self.assertRaises(RuntimeError):
            module.check_dir('../other/check')
