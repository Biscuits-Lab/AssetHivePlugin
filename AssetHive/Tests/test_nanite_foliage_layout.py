"""无需编辑器：验证材质组与纹理各自的跨变体共享归属。"""
import importlib.util
from pathlib import Path
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location("nanite_foliage", Path(__file__).parents[1] / "Content/Python/zion_assethive_nanite_foliage.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class NaniteFoliageLayoutTests(unittest.TestCase):
    def test_failed_native_proxy_import_restores_route_and_existing_import_data(self):
        class Properties:
            def __init__(self, **_kwargs): self.values = {}
            def set_editor_property(self, key, value): self.values[key] = value
            def get_editor_property(self, key): return self.values[key]
            def scripted_add_filename(self, *_): pass
        class ImportUI(Properties):
            def __init__(self):
                super().__init__(); self.values['static_mesh_import_data'] = Properties()
        class StaticMesh(Properties): pass
        existing = StaticMesh(); old_data = object(); existing.values['asset_import_data'] = old_data
        system, asset_tools = Mock(), Mock(); system.get_console_variable_int_value.return_value = 1
        asset_tools.import_asset_tasks.side_effect = RuntimeError('import failure')
        unreal = SimpleNamespace(StaticMesh=StaticMesh, load_asset=lambda _: existing, FbxImportUI=ImportUI,
            FbxStaticMeshImportData=Properties, AssetImportTask=Properties, FbxFactory=Properties,
            FBXImportType=SimpleNamespace(FBXIT_STATIC_MESH=0), SystemLibrary=system,
            AssetToolsHelpers=SimpleNamespace(get_asset_tools=lambda: asset_tools))
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'UCX_Tree_01.fbx'; source.write_text('fixture')
            with patch.dict('sys.modules', {'unreal': unreal}), self.assertRaisesRegex(RuntimeError, 'import failure'):
                module.import_collision_proxy({'name': 'Tree_01', 'collisionProxyFile': str(source)}, '/Game/Test')
        self.assertIs(existing.get_editor_property('asset_import_data'), old_data)
        self.assertEqual([c.args for c in system.execute_console_command.call_args_list],
                         [(None, 'Interchange.FeatureFlags.Import.FBX 0'), (None, 'Interchange.FeatureFlags.Import.FBX 1')])
        task = asset_tools.import_asset_tasks.call_args.args[0][0]
        self.assertEqual(task.destination_path, '/Game/Test/Tree_01/CollisionProxy')
        self.assertFalse(task.options.get_editor_property('static_mesh_import_data').get_editor_property('remove_degenerates'))

    def test_proxy_follows_mesh_overwrite_and_first_import(self):
        mesh, material, proxy = Mock(), Mock(), Mock()
        material.get_path_name.return_value = '/Game/Test/MI/Leaf'
        mesh.get_path_name.return_value = '/Game/Test/Tree_01/SKM/SK_Env_Foliage_Tree_01'
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'Tree_01.usda'; source.write_text('fixture')
            collision = Path(directory) / 'UCX_Tree_01.fbx'; collision.write_text('fixture')
            variant = {'name': 'Tree_01', 'file': str(source), 'windFile': str(source), 'collisionProxyFile': str(collision),
                       'assembly': True, 'materials': [{'name': 'Leaf', 'key': 'g'}]}
            asset = {'name': 'Tree', 'naniteFoliage': {'version': 1, 'variants': [variant], 'groups': [{'key': 'g'}]}}
            for exists, policy, enabled in [(True, ['mesh'], True), (True, ['texture'], True),
                                             (False, [], True), (True, ['mesh'], False)]:
                unreal = SimpleNamespace(EditorAssetLibrary=SimpleNamespace(does_asset_exist=lambda _: exists),
                    Paths=SimpleNamespace(project_saved_dir=lambda: directory), UsdStageAssetImportFactory=object,
                    ZionAssetHiveFoliageLibrary=SimpleNamespace(apply_wind_data=lambda *_: ''))
                asset.update(meshOverwritePolicy=policy, exportCollisionProxy=enabled)
                with self.subTest(exists=exists, policy=policy, enabled=enabled), patch.dict('sys.modules', {'unreal': unreal}), \
                    patch.object(module, 'migrate_legacy_names'), patch.object(module, 'cleanup_staging'), \
                    patch.object(module, 'prepare_materials', return_value=({'g': material}, [])), \
                    patch.object(module, 'import_variant', side_effect=lambda *_args, **_kw: (mesh, [mesh])) as imp, \
                    patch.object(module, 'apply_collision_proxy', return_value=proxy) as apply, \
                    patch.object(module, 'rebuild_physics_asset', return_value=[mesh]) as rebuild, patch.object(module, 'save_asset'):
                    module.run_job({'asset': asset, 'folder': '/Game/Test'})
                    importing = not exists or 'mesh' in policy
                    self.assertEqual(imp.call_count, int(importing))
                    self.assertEqual(apply.call_count, int(importing and enabled))
                    self.assertEqual(rebuild.call_count, int(importing and not enabled))

    def test_proxy_clears_only_primary_physics_after_successful_import(self):
        class Mesh:
            def __init__(self, physics): self.physics = physics
            def get_editor_property(self, key): self.assert_key(key); return self.physics
            def set_editor_property(self, key, value): self.assert_key(key); self.physics = value
            def assert_key(self, key): assert key == 'physics_asset'
        old, part_physics = object(), object()
        mesh, part = Mesh(old), Mesh(part_physics)
        variant = {'name': 'Tree_01', 'objectStem': 'thirdparty_01', 'collisionProxyFile': 'UCX_Tree_01.fbx'}
        self.assertEqual(module.collision_proxy_path('/Game/NF', variant), '/Game/NF/Tree_01/CollisionProxy/SM_Env_Foliage_thirdparty_01_CollisionProxy')
        self.assertTrue(module.uses_collision_proxy({}, variant))
        self.assertFalse(module.uses_collision_proxy({'exportCollisionProxy': False}, variant))
        self.assertFalse(module.uses_collision_proxy({}, {'name': 'Tree_02'}))
        with patch.dict('sys.modules', {'unreal': SimpleNamespace()}), patch.object(module, 'import_collision_proxy', side_effect=RuntimeError('Import failed')):
            with self.assertRaisesRegex(RuntimeError, 'Import failed'): module.apply_collision_proxy(mesh, variant, '/Game/NF')
        self.assertIs(mesh.physics, old)
        proxy = object()
        with patch.dict('sys.modules', {'unreal': SimpleNamespace()}), patch.object(module, 'import_collision_proxy', return_value=proxy):
            self.assertIs(module.apply_collision_proxy(mesh, variant, '/Game/NF'), proxy)
        self.assertIsNone(mesh.physics)
        self.assertIs(part.physics, part_physics)

    def test_proxy_sources_require_exact_variant_and_existing_file(self):
        with tempfile.TemporaryDirectory() as directory:
            file = Path(directory) / 'UCX_Tree_01.fbx'; file.write_bytes(b'FBX')
            self.assertEqual(module.validate_collision_proxy({'name': 'Tree_01', 'collisionProxyFile': str(file)}), file)
            with self.assertRaises(ValueError): module.validate_collision_proxy({'name': 'Tree_02', 'collisionProxyFile': str(file)})
            file.unlink()
            with self.assertRaises(ValueError): module.validate_collision_proxy({'name': 'Tree_01', 'collisionProxyFile': str(file)})

    def test_publish_uses_assembly_part_indices_instead_of_usd_generated_names(self):
        class Mesh:
            def __init__(self,name):self.name=name
            def get_name(self):return self.name
            def get_path_name(self):return '/Game/Test/_Import/'+self.name+'.'+self.name
            def get_editor_property(self,key):return None if key == 'physics_asset' else SimpleNamespace(get_editor_property=lambda _:SimpleNamespace(get_editor_property=lambda _:parts))
        main=Mesh('SK_Env_Foliage_id_01')
        meshes=[Mesh('SK_generated_Part'),Mesh('SK_generated_Part_0')]
        parts=[SimpleNamespace(get_editor_property=lambda _,m=m:SimpleNamespace(export_text=m.get_path_name)) for m in meshes]
        api=SimpleNamespace(SkeletalMesh=Mesh,StaticMesh=type('Static',(),{}),PhysicsAsset=type('Physics',(),{}),Skeleton=type('Skeleton',(),{}))
        with patch.dict('sys.modules',{'unreal':api}),patch.object(module,'publish_assets') as publish:
            module.publish_geometry([main]+meshes,'/Game/Test',{'name':'Tree_01','objectStem':'id_01','assembly':True})
        paths=[p for _,p in publish.call_args.args[0]]
        self.assertEqual(paths,['/Game/Test/Tree_01/SKM/SK_Env_Foliage_id_01','/Game/Test/Tree_01/Assembly/SK_Env_Foliage_id_01_Part_001','/Game/Test/Tree_01/Assembly/SK_Env_Foliage_id_01_Part_002'])

    def test_numeric_variant_suffix_uses_actual_assembly_and_normalizes_main_physics(self):
        class Physics:
            def get_name(self):return 'PHYS_Env_Foliage_id'
            def get_path_name(self):return '/Game/Test/_Import/' + self.get_name()
        physics = Physics()
        class Mesh:
            def __init__(self, name):self.name = name
            def get_name(self):return self.name
            def get_path_name(self):return '/Game/Test/_Import/' + self.name
            def get_editor_property(self, key):
                if key == 'physics_asset':return physics
                return SimpleNamespace(get_editor_property=lambda _:SimpleNamespace(get_editor_property=lambda _:[]))
        main, part = Mesh('SK_Env_Foliage_id'), Mesh('SK_Env_Foliage_id_0')
        api = SimpleNamespace(SkeletalMesh=Mesh, StaticMesh=type('Static',(),{}), PhysicsAsset=Physics, Skeleton=type('Skeleton',(),{}),
            ZionAssetHiveFoliageLibrary=SimpleNamespace(is_assembly=lambda mesh:mesh == main))
        variant = {'name':'Tree_10','objectStem':'id_10','assembly':True}
        with patch.dict('sys.modules', {'unreal':api}), patch.object(module,'publish_assets') as publish:
            module.publish_geometry([part, physics, main], '/Game/Test', variant)
            self.assertEqual(publish.call_args.args[0][0], (main, '/Game/Test/Tree_10/SKM/SK_Env_Foliage_id_10'))
            self.assertIn((main, '/Game/Test/Tree_10/SKM/SK_Env_Foliage_id_10'), publish.call_args.args[0])
            self.assertIn((physics, '/Game/Test/Tree_10/PhyAssets/PHYS_Env_Foliage_id_10'), publish.call_args.args[0])
            api.ZionAssetHiveFoliageLibrary.is_assembly = lambda mesh:True
            with self.assertRaisesRegex(RuntimeError, '无法唯一识别'):
                module.primary_import_mesh([part, main], variant)

    def test_assembly_parts_include_asset_identity_and_part_number(self):
        class Static:
            def __init__(self,name):self.name=name
            def get_name(self):return self.name
        class Skinned(Static):pass
        api=SimpleNamespace(StaticMesh=Static,SkeletalMesh=Skinned,PhysicsAsset=type('Physics',(),{}),Skeleton=type('Skeleton',(),{}))
        variant={'name':'Black_Locust_01','objectStem':'2k68k58_01','assembly':True}
        with patch.dict('sys.modules',{'unreal':api}):
            for obj,expected in [(Static('SM_Part_001'),'SM_Env_Foliage_2k68k58_01_Part_001'),(Skinned('SK_Env_Foliage_2k68k58_01_Part_02'),'SK_Env_Foliage_2k68k58_01_Part_02')]:
                self.assertEqual(module.geometry_path('/Game/NF',variant,obj),'/Game/NF/Black_Locust_01/Assembly/'+expected)

    def test_third_party_and_zion_names_use_nf_before_texture_type(self):
        with tempfile.TemporaryDirectory() as directory:
            image = Path(directory) / "AO.png"
            image.write_bytes(b"AO")
            original = {"id": "2k68k58", "name": "Black Locust", "standardAssetTags": ["ThirdParty"],
                "naniteFoliage": {"variants": [{"name": "Black_Locust_01", "variantKey": "01", "materials": [{"key": "g"}]}],
                    "groups": [{"key": "g", "ownerVariant": "Black_Locust_01", "name": "Leaf", "role": "leaf", "textures": {"UV2AO": str(image)}}]}}
            for zion, identifier in [(False,"2k68k58"),(True,"Black_Locust")]:
                original["zionTags"] = ["Zion"] if zion else []
                asset = module.apply_naming(original)
                self.assertNotIn("objectStem", original["naniteFoliage"]["variants"][0])
                self.assertEqual(module.variant_paths("/Game/NF",asset["naniteFoliage"]["variants"][0])[2],f"/Game/NF/Black_Locust_01/SKM/SK_Env_Foliage_{identifier}_01")
                layout=module.resource_layout(asset,"/Game/NF")["g"]
                self.assertTrue(layout["material"].endswith(f"MI_Env_Foliage_{identifier}_NF"))
                self.assertTrue(layout["textures"]["UV2AO"].endswith(f"T_Env_Foliage_{identifier}_NF_WholePlantAO"))

    def test_legacy_rename_keeps_object_identity_and_rejects_conflicts(self):
        material=Mock()
        material.get_path_name.return_value="/Game/NF/MI/Old.Old"
        asset={"naniteFoliage":{"variants":[]}}
        old={"g":{"material":"/Game/NF/MI/Old","textures":{}}}
        new={"g":{"material":"/Game/NF/MI/New","textures":{}}}
        for collision in (False,True):
            api=SimpleNamespace(load_asset=lambda _:material,EditorAssetLibrary=SimpleNamespace(does_asset_exist=lambda p:p.endswith("Old") or collision))
            with patch.dict("sys.modules",{"unreal":api}),patch.object(module,"resource_layout",side_effect=[old,new]),patch.object(module,"publish_assets",return_value=[material]) as publish,patch.object(module,"save_asset") as save:
                if collision:
                    with self.assertRaisesRegex(RuntimeError,"同时存在"):module.migrate_legacy_names(asset,"/Game/NF")
                    publish.assert_not_called()
                else:
                    self.assertEqual(module.migrate_legacy_names(asset,"/Game/NF"),["/Game/NF/MI/New"])
                    publish.assert_called_once_with([(material,"/Game/NF/MI/New")])
                    save.assert_called_once_with(material)

    def test_first_usd_import_enables_native_slot_and_assembly_remapping(self):
        class Mesh:
            path = "/Game/Test/_Import/SK_Env_Foliage_Test_01"
            def get_name(self):
                return "SK_Env_Foliage_Test_01"
            def get_path_name(self):
                return self.path
        mesh = Mesh()
        options, task = Mock(), Mock()
        task.get_objects.return_value = [mesh]
        unreal = SimpleNamespace(SkeletalMesh=Mesh, load_asset=Mock(side_effect=[None, mesh]),
            UsdStageImportOptions=lambda: options, AssetImportTask=lambda: task, UsdStageAssetImportFactory=object,
            ReplaceAssetPolicy=SimpleNamespace(REPLACE="replace"), AssetToolsHelpers=Mock())
        def publish(*_):
            mesh.path = "/Game/Test/Test_01/SKM/SK_Env_Foliage_Test_01"
        with patch.dict("sys.modules", {"unreal": unreal}), patch.object(module, "prepare_stage", return_value="test.usda"), \
                patch.object(module, "publish_geometry", side_effect=publish), \
                patch.object(module, "enable_foliage_voxels") as voxels:
            module.import_variant({"name": "Test_01"}, "/Game/Test", {"Grass": "/Game/MI.Grass"}, "derived")
        options.set_editor_property.assert_any_call("merge_identical_material_slots", True)
        voxels.assert_called_once_with([mesh], mesh)

    def test_voxel_defaults_cover_assembly_and_parts_without_resetting_settings(self):
        writes = []
        class Settings:
            def __init__(self):
                self.values = {"enabled": False, "shape_preservation": "none", "nanite_assembly_data": object(), "keep_percent_triangles": 0.75}
            def get_editor_property(self, key):return self.values[key]
            def set_editor_property(self, key, value):self.values[key] = value
            def copy(self):
                clone = Settings()
                clone.values = dict(self.values)
                return clone
        class Mesh:
            def __init__(self, name):self.name, self.settings = name, Settings()
            def get_editor_property(self, key):return self.settings
            def set_editor_property(self, key, value):
                assert self.settings.values["shape_preservation"] == "none", "Live settings must stay unchanged until writeback"
                writes.append(self.name)
                self.settings = value
        class Static(Mesh):pass
        primary, base, part = Mesh("main"), Mesh("base"), Static("part")
        original_assembly = primary.settings.values["nanite_assembly_data"]
        api = SimpleNamespace(SkeletalMesh=Mesh, StaticMesh=Static, NaniteShapePreservation=SimpleNamespace(VOXELIZE="voxelize"))
        with patch.dict("sys.modules", {"unreal": api}):
            module.enable_foliage_voxels([primary, object(), base, part], primary)
            self.assertEqual(writes, ["base", "part", "main"])
            for mesh in (primary, base, part):
                self.assertTrue(mesh.settings.values["enabled"])
                self.assertEqual(mesh.settings.values["shape_preservation"], "voxelize")
                self.assertEqual(mesh.settings.values["keep_percent_triangles"], 0.75)
            self.assertIs(primary.settings.values["nanite_assembly_data"], original_assembly)
            module.enable_foliage_voxels([primary, base, part], primary)
            self.assertEqual(writes, ["base", "part", "main"], "Repeated defaults must not rebuild unchanged meshes")

    def test_material_slot_merge_preserves_custom_splits(self):
        def slots(*names):
            return [SimpleNamespace(material_interface=SimpleNamespace(get_path_name=lambda name=name: name) if name else None)
                    for name in names]
        cases = [
            ({}, {"Grass": "A"}, True),
            ({"main": slots(*["A"] * 10), "part": slots("A")}, {"Grass": "A"}, True),
            ({"main": slots("custom", "custom")}, {"Grass": "A"}, True),
            ({"main": slots("trunk", "leaf")}, {"Trunk": "A", "Leaf": "B"}, True),
            ({"main": slots("A", "A", "B", "B")}, {"Trunk": "A", "Leaf": "B"}, True),
            ({"main": slots("A", "custom")}, {"Grass": "A"}, False),
            ({"main": slots("A", None)}, {"Grass": "A"}, False),
            ({"main": slots("A", "A", "custom")}, {"Trunk": "A", "Leaf": "B"}, False),
            ({"main": slots("A"), "part": slots("A", "custom")}, {"Grass": "A"}, False),
            ({"main": slots("A", "B")}, {"Shared1": "A", "Shared2": "A"}, False),
        ]
        for saved, source, expected in cases:
            with self.subTest(saved=saved, source=source):
                self.assertEqual(module.can_merge_material_slots(saved, source), expected)

    def test_shared_atlas_and_variant_specific_materials(self):
        with tempfile.TemporaryDirectory() as directory:
            paths = {}
            for name, data in {"d1": b"diffuse1", "d2": b"diffuse2", "n1": b"normal", "n2": b"normal"}.items():
                file = Path(directory) / name
                file.write_bytes(data)
                paths[name] = str(file)
            asset = {"name": "Katsura", "naniteFoliage": {
                "variants": [
                    {"name": "Katsura_02", "materials": [{"key": "shared"}, {"key": "leaf2"}]},
                    {"name": "Katsura_06", "materials": [{"key": "shared"}, {"key": "leaf6"}]},
                ],
                "groups": [
                    {"key": "shared", "ownerVariant": "Katsura_02", "name": "Trunk", "role": "trunk", "textures": {"Diffuse": paths["d1"]}},
                    {"key": "leaf2", "ownerVariant": "Katsura_02", "name": "Leaf", "role": "leaf", "textures": {"Diffuse": paths["d2"], "Normal": paths["n1"]}},
                    {"key": "leaf6", "ownerVariant": "Katsura_06", "name": "Leaf", "role": "leaf", "textures": {"Normal": paths["n2"]}},
                ],
            }}
            layout = module.resource_layout(asset, "/Game/NaniteFoliage")
            self.assertTrue(layout["shared"]["material"].startswith("/Game/NaniteFoliage/MI/"))
            self.assertTrue(layout["shared"]["textures"]["Diffuse"].startswith("/Game/NaniteFoliage/Tex/"))
            self.assertTrue(layout["leaf2"]["material"].startswith("/Game/NaniteFoliage/Katsura_02/MI/"))
            self.assertTrue(layout["leaf2"]["textures"]["Diffuse"].startswith("/Game/NaniteFoliage/Katsura_02/Tex/"))
            self.assertTrue(layout["leaf6"]["material"].startswith("/Game/NaniteFoliage/Katsura_06/MI/"))
            self.assertEqual(layout["leaf2"]["textures"]["Normal"], layout["leaf6"]["textures"]["Normal"])
            self.assertTrue(layout["leaf2"]["textures"]["Normal"].startswith("/Game/NaniteFoliage/Tex/"))
            asset["naniteFoliage"]["groups"].reverse()
            self.assertEqual(layout, module.resource_layout(asset, "/Game/NaniteFoliage"))

    def test_conflicting_variant_names_are_rejected(self):
        asset = {"naniteFoliage": {"groups": [], "variants": [{"name": "tree 01"}, {"name": "tree_01"}]}}
        with self.assertRaisesRegex(ValueError, "变体目录名称重复"):
            module.resource_layout(asset, "/Game/NaniteFoliage")

    def test_empty_cached_staging_is_removed_without_disk_directory(self):
        registry = Mock()
        registry.get_sub_paths.side_effect = [["/Game/NaniteFoliage/_Import", "/Game/NaniteFoliage/_Import/Variant"], []]
        library = Mock()
        library.list_assets.return_value = []
        unreal = SimpleNamespace(EditorAssetLibrary=library, AssetRegistryHelpers=SimpleNamespace(get_asset_registry=lambda: registry))
        with patch.dict("sys.modules", {"unreal": unreal}):
            module.cleanup_staging("/Game/NaniteFoliage")
        library.delete_directory.assert_called_once_with("/Game/NaniteFoliage/_Import")

    def test_staging_with_assets_is_never_deleted(self):
        library = Mock()
        library.list_assets.return_value = ["/Game/NaniteFoliage/_Import/UnfinishedMesh"]
        unreal = SimpleNamespace(EditorAssetLibrary=library, AssetRegistryHelpers=SimpleNamespace(get_asset_registry=Mock()))
        with patch.dict("sys.modules", {"unreal": unreal}), self.assertRaisesRegex(RuntimeError, "暂存目录仍有资产"):
            module.cleanup_staging("/Game/NaniteFoliage")
        library.delete_directory.assert_not_called()

    def test_failed_physics_generation_does_not_replace_existing_asset(self):
        class PhysicsAsset:
            pass
        existing = PhysicsAsset()
        native = Mock()
        native.create_physics_asset.return_value = None
        library = Mock()
        library.does_asset_exist.return_value = False
        unreal = SimpleNamespace(PhysicsAsset=PhysicsAsset, load_asset=lambda _: existing,
                                 EditorAssetLibrary=library, SkeletalMeshEditorSubsystem=native)
        mesh = Mock()
        mesh.get_name.return_value = "SK_Env_Foliage_Grass_01"
        with patch.dict("sys.modules", {"unreal": unreal}), patch.object(module, "publish_assets") as publish:
            with self.assertRaisesRegex(RuntimeError, "物理资产重建失败"):
                module.rebuild_physics_asset(mesh, [mesh, existing], "/Game/NaniteFoliage", {"name": "Grass_01"})
        publish.assert_not_called()
        native.assign_physics_asset.assert_not_called()

    def test_assembly_rebuild_preserves_part_physics(self):
        class PhysicsAsset:
            pass
        part, rebuilt = PhysicsAsset(), PhysicsAsset()
        native = Mock()
        native.create_physics_asset.return_value = rebuilt
        native.is_physics_asset_compatible.return_value = True
        native.assign_physics_asset.return_value = True
        library = Mock()
        library.does_asset_exist.return_value = False
        unreal = SimpleNamespace(PhysicsAsset=PhysicsAsset, load_asset=lambda _: None,
                                 EditorAssetLibrary=library, SkeletalMeshEditorSubsystem=native)
        mesh = Mock()
        mesh.get_name.return_value = "SK_Env_Foliage_Tree_01"
        with patch.dict("sys.modules", {"unreal": unreal}), patch.object(module, "publish_assets") as publish:
            objects = module.rebuild_physics_asset(mesh, [mesh, part], "/Game/NaniteFoliage", {"name": "Tree_01"})
        self.assertEqual(objects, [mesh, part, rebuilt])
        publish.assert_called_once_with([(rebuilt, "/Game/NaniteFoliage/Tree_01/PhyAssets/PHYS_Env_Foliage_Tree_01")])
        native.assign_physics_asset.assert_called_once_with(mesh, rebuilt)

    def test_material_overwrite_removes_obsolete_texture_overrides(self):
        class Material:
            def __init__(self):
                self.parameters = {"ORM_VT": "old ORM", "SubsurfaceColor_VT": "old leaf texture"}
        parent, material = Material(), Material()
        editing = Mock()
        editing.get_texture_parameter_names.return_value = ["Diffuse_VT", "Normal_VT", "ORM_VT"]
        editing.clear_all_material_instance_parameters.side_effect = lambda value: value.parameters.clear()
        editing.set_material_instance_texture_parameter_value.side_effect = lambda value, name, texture: value.parameters.update({name: texture})
        unreal = SimpleNamespace(MaterialInstanceConstant=Material, MaterialEditingLibrary=editing,
                                 load_asset=lambda value: parent if value in module.PARENTS.values() else material)
        asset = {"meshOverwritePolicy": ["material"], "naniteFoliage": {"groups": [
            {"key": "g", "role": "trunk", "textures": {"Diffuse": "d.png", "Normal": "n.png"}},
        ]}}
        layout = {"g": {"material": "/Game/Test/MI/Tree", "textures": {"Diffuse": "/Game/Test/Tex/D", "Normal": "/Game/Test/Tex/N"}}}
        with patch.dict("sys.modules", {"unreal": unreal}), patch.object(module, "resource_layout", return_value=layout), \
                patch.object(module, "import_texture", side_effect=lambda file, *_: file), patch.object(module, "save_asset"):
            bindings, updated = module.prepare_materials(asset, "/Game/Test", set())
        self.assertEqual(bindings, {"g": material})
        self.assertEqual(updated, [material])
        self.assertEqual(material.parameters, {"Diffuse_VT": "d.png", "Normal_VT": "n.png"})

    def test_selective_reimport_never_saves_unselected_material(self):
        class Material:
            def get_path_name(self):
                return "/Game/Test/MI/Tree.Tree"
        parent, material = Material(), Material()
        editing = Mock()
        editing.get_texture_parameter_names.return_value = []
        mesh, physics = Mock(), Mock()
        mesh.get_path_name.return_value = "/Game/Test/Tree_01/SKM/SK_Env_Foliage_Tree_01"
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "source.usda"
            source.write_text("fixture", encoding="utf-8")
            variant = {"name": "Tree_01", "file": str(source), "windFile": str(source), "assembly": True,
                       "materials": [{"name": "Mesh_Mat", "key": "g"}]}
            asset = {"name": "Tree", "naniteFoliage": {"version": 1, "variants": [variant], "groups": [{"key": "g", "role": "trunk", "textures": {}}]}}
            unreal = SimpleNamespace(MaterialInstanceConstant=Material, MaterialEditingLibrary=editing,
                load_asset=lambda value: parent if value in module.PARENTS.values() else material,
                EditorAssetLibrary=SimpleNamespace(does_asset_exist=lambda _: True),
                Paths=SimpleNamespace(project_saved_dir=lambda: directory), UsdStageAssetImportFactory=object,
                ZionAssetHiveFoliageLibrary=SimpleNamespace(apply_wind_data=lambda *_: ""))
            for policy in [[], ["texture"], ["mesh"], ["mesh", "texture"], ["material"]]:
                with self.subTest(policy=policy), patch.dict("sys.modules", {"unreal": unreal}), \
                        patch.object(module, "resource_layout", return_value={"g": {"material": "/Game/Test/MI/Tree", "textures": {}}}), \
                        patch.object(module, "import_variant", return_value=(mesh, [mesh])) as import_mesh, \
                        patch.object(module, "rebuild_physics_asset", return_value=[mesh, physics]) as rebuild, \
                        patch.object(module, "save_asset") as save, patch.object(module, "cleanup_staging"), patch.object(module, "migrate_legacy_names"):
                    asset["meshOverwritePolicy"] = policy
                    module.run_job({"asset": asset, "folder": "/Game/Test"})
                    saved = [call.args[0] for call in save.call_args_list]
                    self.assertEqual(material in saved, "material" in policy)
                    self.assertEqual(import_mesh.call_count, int("mesh" in policy))
                    self.assertEqual(rebuild.call_count, int("mesh" in policy))


if __name__ == "__main__":
    unittest.main()
