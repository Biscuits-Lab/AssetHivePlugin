"""状态协议回归；不启动 Unreal，不触碰正式资源。"""
import json
from pathlib import Path
import tempfile
import types
import unittest
from unittest.mock import patch
from test_suit_import import module


class CharacterStatusTests(unittest.TestCase):
    def query(self, suits, registered=None, assets=None, error=None):
        def native(keys, paths):
            self.calls.append((keys, paths))
            return json.dumps({'assets': assets or [], **({'error': error} if error else {})})
        self.calls = []
        library = types.SimpleNamespace(query_character_status_assets=native)
        with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', library, create=True), \
                patch.object(module, 'read_registry', return_value=registered or {}), \
                patch.object(module, 'load', side_effect=AssertionError('status must not load assets')), \
                patch.object(module, 'owned_objects', side_effect=AssertionError('status must not scan /Game')):
            return module.suit_status({'suits': suits})['entries']

    def test_status_registry_cache_tracks_shared_overlay_and_imports(self):
        import assethive_link_only as links
        with tempfile.TemporaryDirectory() as folder:
            shared, local, imports = [Path(folder) / name for name in ('Links.json', 'Links.local.json', 'SuitImports.json')]
            shared.write_text(json.dumps({'a': {'assetId': 'A'}}), encoding='utf-8')
            with patch.object(module, 'registry_path', return_value=str(imports)), \
                    patch.object(links, 'shared_store_path', return_value=shared), \
                    patch.object(links, 'store_path', return_value=local), \
                    patch.object(links, 'read_links', wraps=links.read_links) as reads:
                def snapshot():
                    return module.read_registry(status_only=True)
                first = snapshot()
                for _ in range(115):
                    self.assertIs(snapshot(), first)
                self.assertEqual(reads.call_count, 1)
                module.read_registry()['a']['assetId'] = 'mutated'
                self.assertEqual(snapshot()['a']['assetId'], 'A')
                shared.write_text(json.dumps({'a': {'assetId': 'Changed'}}), encoding='utf-8')
                self.assertEqual(snapshot()['a']['assetId'], 'Changed')
                local.write_text(json.dumps({'a': {'assetId': 'Local'}}), encoding='utf-8')
                self.assertEqual(snapshot()['a']['assetId'], 'Local')
                imports.write_text(json.dumps({'b': {'assetId': 'B'}}), encoding='utf-8')
                self.assertIn('b', snapshot())
                local.unlink()
                self.assertEqual(snapshot()['a']['assetId'], 'Changed')
                shared.write_text('{', encoding='utf-8')
                with self.assertRaises(json.JSONDecodeError):
                    snapshot()

    def test_shared_identity_returns_the_other_owners_registered_row(self):
        key, path = 'A:material:cloth', '/Game/Shared/MI_Cloth'
        rows = self.query([{'assetId': 'B', 'entries': [{'key': key, 'path': path}]}],
                          {key: {'assetId': 'A', 'kind': 'material', 'path': path}},
                          [{'key': key, 'path': path + '.MI_Cloth'}])
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]['assetId'], 'A')
        self.assertTrue(rows[0]['present'])
        self.assertFalse(rows[0]['associationPending'])
        self.assertEqual(len(self.calls), 1)

    def test_shared_identity_without_local_registry_is_still_answered(self):
        rows = self.query([{'assetId': 'B', 'entries': [{'key': 'A:material:cloth', 'path': '/Game/Shared/MI_Cloth'}]}],
                          assets=[{'key': 'A:material:cloth', 'path': '/Game/Shared/MI_Cloth.MI_Cloth'}])
        self.assertEqual(rows[0]['key'], 'A:material:cloth')
        self.assertTrue(rows[0]['present'])

    def test_moved_and_duplicated_identity_preserves_association_semantics(self):
        suit = {'assetId': 'A', 'entries': [{'key': 'A:mesh:one', 'path': '/Game/Old/SM_One'}]}
        matches = [{'key': 'A:mesh:one', 'path': '/Game/New/SM_One.SM_One'}]
        row = self.query([suit], assets=matches)[0]
        self.assertEqual(row['path'], matches[0]['path'])
        self.assertFalse(row['associationPending'])
        matches.append({'key': 'A:mesh:one', 'path': '/Game/Copy/SM_One.SM_One'})
        row = self.query([suit], assets=matches)[0]
        self.assertTrue(row['present'])
        self.assertTrue(row['associationPending'])
        self.assertEqual(row['path'], '')

    def test_batch_has_one_native_query_and_no_python_scan_or_load(self):
        suits = [{'assetId': str(i), 'entries': [{'key': f'{i}:mesh:main', 'path': f'/Game/SM_{i}'}]} for i in range(100)]
        rows = self.query(suits)
        self.assertEqual(len(rows), 100)
        self.assertTrue(all(not row['present'] for row in rows))
        self.assertEqual(len(self.calls), 1)
        self.assertEqual(len(self.calls[0][0]), 100)

    def test_registry_loading_is_unknown_and_does_not_emit_deleted_rows(self):
        with self.assertRaisesRegex(RuntimeError, '正在加载'):
            self.query([{'assetId': 'A', 'entries': [{'key': 'A:mesh:main', 'path': '/Game/SM_A'}]}], error='正在加载')

    def test_no_receipt_uses_only_registered_owner_records(self):
        records = {'A:mesh:main': {'assetId': 'A', 'path': '/Game/SM_A'}, 'B:mesh:main': {'assetId': 'B', 'path': '/Game/SM_B'}}
        rows = self.query([{'assetId': 'A', 'entries': []}], registered=records)
        self.assertEqual([row['key'] for row in rows], ['A:mesh:main'])
        self.assertEqual(self.query([{'assetId': 'C', 'entries': []}], registered=records), [])
        self.assertEqual(self.calls, [])

    def test_link_only_without_stamp_stays_linked_but_foreign_stamp_is_pending(self):
        key, path = 'A:mesh:main', '/Game/SM_A'
        records = {key: {'assetId': 'A', 'path': path, 'linkOnly': True}}
        for stamp, pending in [('', False), ('B:mesh:main', True)]:
            rows = self.query([{'assetId': 'A', 'entries': []}], registered=records, assets=[{'key': stamp, 'path': path + '.SM_A'}])
            self.assertEqual(rows[0]['associationPending'], pending)

    def test_capability_requires_native_query_and_old_dll_never_falls_back_to_scan(self):
        with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', types.SimpleNamespace(), create=True):
            self.assertNotIn('characterStatusV3', module.suit_status({'capabilityProbe': True})['capabilities'])
            with self.assertRaisesRegex(RuntimeError, '重启'):
                module.suit_status({'suits': []})
        with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', types.SimpleNamespace(query_character_status_assets=lambda *_: '{}'), create=True):
            self.assertIn('characterStatusV3', module.suit_status({'capabilityProbe': True})['capabilities'])


if __name__ == '__main__':
    unittest.main()
