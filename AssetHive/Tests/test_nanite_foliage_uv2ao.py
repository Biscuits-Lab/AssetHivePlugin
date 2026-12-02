"""验证 Nanite Foliage 可选整株 AO 的共享、覆盖及材质参数绑定。"""
import importlib.util
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location("nanite_ao", Path(__file__).parents[1] / "Content/Python/zion_assethive_nanite_foliage.py")
nf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nf)


class OptionalWholePlantAOTests(unittest.TestCase):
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
        api = SimpleNamespace(Texture2D=Mock, AssetImportTask=SimpleNamespace, load_asset=Mock(side_effect=[None, texture]),
            AssetToolsHelpers=Mock(), TextureCompressionSettings=SimpleNamespace(TC_NORMALMAP="normal", TC_MASKS="masks", TC_DEFAULT="default"))
        with patch.dict("sys.modules", {"unreal": api}), patch.object(nf, "save_asset"):
            self.assertIs(nf.import_texture("ao.png", "/Game/Test", "T_AO", "UV2AO", True), texture)
        texture.set_editor_property.assert_any_call("srgb", False)
        texture.set_editor_property.assert_any_call("compression_settings", "masks")
        texture.set_editor_property.assert_any_call("virtual_texture_streaming", True)

    def test_optional_ao_first_import_and_reimport_bind_explicit_parameter(self):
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
