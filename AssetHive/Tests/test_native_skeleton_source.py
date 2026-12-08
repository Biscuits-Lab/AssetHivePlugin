"""Native FBX source bones are authoritative; no shared Skeleton is passed to import."""
import hashlib
import json
import pathlib
import tempfile
import types
import unittest
from unittest.mock import Mock, patch
from test_suit_import import module


class NativeSkeletonSourceTests(unittest.TestCase):
    def test_native_result_replaces_desktop_extra_bones_and_releases_private_parse(self):
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / 'rig.fbx'
            source.write_bytes(b'rig source')
            source_rig = object()
            parsed = types.SimpleNamespace(get_editor_property=lambda prop: source_rig)
            native_bones = [{'name': 'Root', 'parent': ''}, {'name': 'Cloth', 'parent': 'Root'}]
            catalog = types.SimpleNamespace(parse_link_mesh_source=Mock(return_value=parsed),
                get_link_skeleton_bones=Mock(return_value=json.dumps(native_bones)), release_link_mesh_source=Mock())
            entry = {'sourcePath': str(source), 'sourceHash': hashlib.sha256(source.read_bytes()).hexdigest(),
                     'bones': native_bones + [{'name': 'head_head_m_01', 'parent': 'Root'}]}
            blank = object()
            with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', catalog, create=True), \
                 patch.object(module.unreal, 'SkeletalMesh', return_value=blank, create=True):
                self.assertEqual(module.native_source_skeleton_bones(entry), native_bones)
                self.assertEqual(module.native_source_skeleton_bones(entry), native_bones)
                catalog.parse_link_mesh_source.assert_called_once_with(blank, str(source))
                catalog.get_link_skeleton_bones.assert_called_once_with(source_rig)
                catalog.release_link_mesh_source.assert_called_once_with(parsed)
                source.write_bytes(b'changed source')
                with self.assertRaisesRegex(RuntimeError, '变化'):
                    module.native_source_skeleton_bones(entry)

    def test_failed_parse_is_released_and_never_cached(self):
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / 'rig.fbx'
            source.write_bytes(b'rig')
            parsed = types.SimpleNamespace(get_editor_property=lambda prop: object())
            catalog = types.SimpleNamespace(parse_link_mesh_source=Mock(return_value=parsed),
                get_link_skeleton_bones=Mock(return_value='[]'), release_link_mesh_source=Mock())
            entry = {'sourcePath': str(source), 'sourceHash': hashlib.sha256(source.read_bytes()).hexdigest()}
            with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', catalog, create=True), \
                 patch.object(module.unreal, 'SkeletalMesh', return_value=object(), create=True):
                for _ in range(2):
                    with self.assertRaisesRegex(RuntimeError, '没有可用骨骼'):
                        module.native_source_skeleton_bones(entry)
                self.assertEqual(catalog.release_link_mesh_source.call_count, 2)
