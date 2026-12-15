"""验证 Nanite Foliage 必填整株 AO 的共享、覆盖及材质参数绑定。"""
import importlib.util
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location("nanite_ao", Path(__file__).parents[1] / "Content/Python/zion_assethive_nanite_foliage.py")
nf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nf)


class WholePlantAOTests(unittest.TestCase):
    def test_manifest_requires_linear_red_from_uv2_for_every_material(self):
        with tempfile.TemporaryDirectory() as directory:
            atlas = Path(directory) / "AO.png"
            group = {"textures": {"UV2AO": str(atlas)}, "uv2ao": {"uvIndex": 2, "channel": "r"}}
            with self.assertRaisesRegex(ValueError, "WholePlantAO"):
                nf.validate_whole_plant_ao({"groups": [group]})
            atlas.write_bytes(b"atlas")
            nf.validate_whole_plant_ao({"groups": [group]})
            for bad in [{}, {"uvIndex": 1, "channel": "r"}, {"uvIndex": 2, "channel": "a"}]:
                with self.assertRaisesRegex(ValueError, "WholePlantAO"):
                    nf.validate_whole_plant_ao({"groups": [group, {**group, "uv2ao": bad}]})

    def test_shared_ao_has_one_texture_even_with_separate_material_groups(self):
        with tempfile.TemporaryDirectory() as directory:
            atlas = Path(directory) / "AO.png"
            atlas.write_bytes(b"shared whole plant atlas")
            asset = {"name": "Grass", "naniteFoliage": {
                "variants": [{"name": "Grass_01", "materials": [{"key": "a"}]}, {"name": "Grass_02", "materials": [{"key": "b"}]}],
                "groups": [{"name": "Grass", "key": key, "role": "grass", "ownerVariant": "Grass_0" + str(i), "textures": {"UV2AO": str(atlas)}} for i, key in enumerate(("a", "b"), 1)]}}
            layout = nf.resource_layout(asset, "/Game/Grass/NaniteFoliage")
            self.assertEqual(layout["a"]["textures"]["UV2AO"], layout["b"]["textures"]["UV2AO"])
            self.assertIn("/NaniteFoliage/Tex/", layout["a"]["textures"]["UV2AO"])

    def test_ao_import_is_linear_masks_and_matches_virtual_parent(self):
        texture = Mock()
        texture.get_path_name.return_value = "/Game/Test/T_AO.T_AO"
        api = SimpleNamespace(Texture2D=Mock, AssetImportTask=lambda: SimpleNamespace(get_objects=lambda: [texture]), load_asset=Mock(side_effect=[None, texture]),
            AssetToolsHelpers=Mock(), SystemLibrary=SimpleNamespace(get_console_variable_int_value=lambda _: 160),
            TextureCompressionSettings=SimpleNamespace(TC_NORMALMAP="normal", TC_MASKS="masks", TC_DEFAULT="default"))
        with patch.dict("sys.modules", {"unreal": api}), patch.object(nf, "save_asset"):
            self.assertIs(nf.import_texture("ao.png", "/Game/Test", "T_AO", "UV2AO", True), texture)
        texture.set_editor_property.assert_any_call("srgb", False)
        texture.set_editor_property.assert_any_call("compression_settings", "masks")
        texture.set_editor_property.assert_any_call("virtual_texture_streaming", True)

    def test_long_texture_path_import_restores_interchange_limit(self):
        destination = "/Game/Environment/Asset/Vegetation/Tree/ThirdParty/Baltic_Pine_fhqvqaf/NaniteFoliage/Baltic_Pine_01/Tex"
        name = "T_Env_Foliage_fhqvqaf_01_Trunk_Baltic_Pine_01_A_Baked_Mat_NF_D"
        needed = len(destination) + 2 + len(name)
        for previous, fail in [(160, False), (160, True), (needed - 1, False), (needed - 1, True), (220, False), (220, True)]:
            texture, asset_tools, system = Mock(), Mock(), Mock()
            texture.get_path_name.return_value = destination + "/" + name + "." + name
            system.get_console_variable_int_value.return_value = previous
            if fail:
                asset_tools.import_asset_tasks.side_effect = RuntimeError("import failure")
            api = SimpleNamespace(Texture2D=Mock, AssetImportTask=lambda: SimpleNamespace(get_objects=lambda: [texture]),
                load_asset=Mock(side_effect=[None, texture]), SystemLibrary=system,
                AssetToolsHelpers=SimpleNamespace(get_asset_tools=lambda: asset_tools),
                TextureCompressionSettings=SimpleNamespace(TC_DEFAULT="default"))
            with self.subTest(previous=previous, fail=fail), patch.dict("sys.modules", {"unreal": api}), patch.object(nf, "save_asset"):
                if fail:
                    with self.assertRaisesRegex(RuntimeError, "import failure"):
                        nf.import_texture("bark.png", destination, name, "Diffuse", True)
                else:
                    self.assertIs(nf.import_texture("bark.png", destination, name, "Diffuse", True), texture)
            calls = [(None, f"Interchange.MaxAssetPathLength {needed}"), (None, f"Interchange.MaxAssetPathLength {previous}")] if needed > previous else []
            self.assertEqual([c.args for c in system.execute_console_command.call_args_list], calls)

    def test_truncated_reimport_cannot_report_unchanged_old_texture_as_success(self):
        old, imported, system = Mock(), Mock(), Mock()
        imported.get_path_name.return_value = "/Game/Test/Truncated.Truncated"
        system.get_console_variable_int_value.return_value = 160
        api = SimpleNamespace(Texture2D=Mock, load_asset=Mock(return_value=old), SystemLibrary=system,
            AssetImportTask=lambda: SimpleNamespace(get_objects=lambda: [imported]), AssetToolsHelpers=Mock())
        with patch.dict("sys.modules", {"unreal": api}), patch.object(nf, "save_asset") as save:
            with self.assertRaisesRegex(RuntimeError, "未生成指定名称"):
                nf.import_texture("new.png", "/Game/Test", "Expected", "Diffuse", True)
        save.assert_not_called()
        api.load_asset.assert_called_once_with("/Game/Test/Expected")

    def test_preflighted_materials_only_bind_explicit_parameters(self):
        class Material:
            pass
        for has_ao in (False, True):
            for first in (False, True):
                with self.subTest(has_ao=has_ao, first=first):
                    parent, material, texture = Material(), Material(), Mock()
                    slots = {"UV2AO": "ao.png"} if has_ao else {}
                    asset = {"meshOverwritePolicy": ["material", "texture"], "naniteFoliage": {"groups": [{"key": "a", "role": "grass", "textures": slots}]}}
                    layout = {"a": {"material": "/Game/Test/MI_Grass", "textures": {"UV2AO": "/Game/Test/T_AO"}}}
                    def load(path):
                        if path == nf.PARENTS["grass"]:
                            return parent
                        if path == "/Game/Test/MI_Grass":
                            return None if first else material
                        return None if first else texture
                    editing = Mock()
                    editing.get_texture_parameter_names.return_value = ["WholePlantAO"] if has_ao else []
                    editing.get_material_instance_texture_parameter_value.return_value = texture
                    assets = Mock()
                    assets.create_asset.return_value = material
                    api = SimpleNamespace(MaterialInstanceConstant=Material, MaterialInstanceConstantFactoryNew=object,
                        load_asset=load, MaterialEditingLibrary=editing, AssetToolsHelpers=SimpleNamespace(get_asset_tools=lambda: assets))
                    with patch.dict("sys.modules", {"unreal": api}), patch.object(nf, "resource_layout", return_value=layout), \
                            patch.object(nf, "import_texture", return_value=texture), patch.object(nf, "save_asset"):
                        output, updated = nf.prepare_materials(asset, "/Game/Test", {"a"} if first else set())
                    self.assertIs(output["a"], material)
                    self.assertEqual(updated, [material])
                    if has_ao:
                        editing.set_material_instance_texture_parameter_value.assert_called_once_with(material, "WholePlantAO", texture)
                    else:
                        editing.set_material_instance_texture_parameter_value.assert_not_called()
                    editing.clear_all_material_instance_parameters.assert_called_once_with(material)


if __name__ == "__main__":
    unittest.main()
