"""USDA / Dynamic Wind 导入。USD 原始几何、UV 和风文件始终保持只读。"""
import hashlib
import json
from pathlib import Path
import re
import uuid
from copy import deepcopy

PARENTS = {
    "grass": "/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_NaniteFoliage_Grass_vt",
    "leaf": "/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_NaniteFoliage_Leaf_VT",
    "trunk": "/Game/MaterialLibrary/Environment/MI_Foliage/MI_Env_NaniteFoliage_Trunk_VT",
}
SLOTS = {"Diffuse": "D", "Normal": "N", "ORM": "ORM", "SubsurfaceColor": "SSC", "UV2AO": "WholePlantAO"}


def texture_parameter(slot):
    return "WholePlantAO" if slot == "UV2AO" else slot + "_VT"


def safe_name(value):
    value = re.sub(r"[^\w]", "_", str(value)).strip("_")
    if not value:
        raise ValueError("资产名称为空")
    return value


def plant_identifier(asset):
    explicit = asset.get("plantObjectIdentifier")
    if explicit:
        return safe_name(explicit)
    tags = {str(t).strip().casefold() for key in ("standardAssetTags", "tags") for t in asset.get(key, [])}
    third_party = bool(tags & {"thirdparty", "megascans", "pbrmax"}) or str(asset.get("source", "")).casefold() in {"megascans", "pbrmax"}
    if third_party and not asset.get("zionTags") and "temp" not in tags:
        if not asset.get("id"):
            raise ValueError("第三方 Nanite Foliage 缺少库 ID")
        return safe_name(asset["id"])
    return safe_name(asset["name"])


def apply_naming(asset):
    asset = deepcopy(asset)
    identifier = plant_identifier(asset)
    for variant in asset["naniteFoliage"]["variants"]:
        key = str(variant.get("variantKey") or (re.search(r"(\d+)$", variant["name"]) or ["", "01"])[1])
        if key.isdigit():
            key = f"{int(key):02d}"
        variant["objectStem"] = f"{identifier}_{safe_name(key)}"
    return asset


def overwrite_targets(policy):
    if isinstance(policy, list):
        if any(x not in {"mesh", "material", "texture"} for x in policy):
            raise ValueError("未知覆盖选项")
        return set(policy)
    return {"mesh"} if policy == "meshOnly" else {"mesh", "material", "texture"}


def variant_paths(folder, variant):
    base = "Env_Foliage_" + safe_name(variant.get("objectStem") or variant["name"])
    mesh_folder = f"{folder}/{safe_name(variant['name'])}/SKM"
    return base, mesh_folder, f"{mesh_folder}/SK_{base}"


def resource_layout(asset, folder, legacy=False):
    """以实际使用变体决定共享层级；同一纹理跨材质组使用时也只导入一次。"""
    manifest = asset["naniteFoliage"]
    owners = {g["key"]: set() for g in manifest["groups"]}
    variant_names = [safe_name(v["name"]) for v in manifest["variants"]]
    if len({n.casefold() for n in variant_names}) != len(variant_names):
        raise ValueError("变体目录名称重复")
    for variant in manifest["variants"]:
        for material in variant["materials"]:
            owners[material["key"]].add(safe_name(variant["name"]))
    output, textures, file_hashes = {}, {}, {}
    identifier = safe_name(asset["name"]) if legacy else plant_identifier(asset)
    stems = {v["name"]: v["name"] if legacy else v.get("objectStem") or v["name"] for v in manifest["variants"]}
    for group in sorted(manifest["groups"], key=lambda g: (g["ownerVariant"], g["name"], g["key"])):
        key = group["key"]
        if not owners[key]:
            raise ValueError(f"材质组没有使用变体：{key}")
        stem = identifier if len(manifest["groups"]) == 1 else safe_name(stems[group["ownerVariant"]]) + "_" + safe_name(group["name"])
        if not legacy:
            stem += "_NF"
        destination = folder if len(owners[key]) > 1 else folder + "/" + next(iter(owners[key]))
        output[key] = {"material": f"{destination}/MI/MI_Env_Foliage_{stem}", "textures": {}}
        for slot, file in group["textures"].items():
            if slot not in SLOTS or (slot == "SubsurfaceColor" and group["role"] == "trunk"):
                continue
            if file not in file_hashes:
                with Path(file).open("rb") as source:
                    file_hashes[file] = hashlib.file_digest(source, "sha256").hexdigest()
            identity = (slot, file_hashes[file])
            texture = textures.setdefault(identity, {"name": f"T_Env_Foliage_{stem}_{SLOTS[slot]}", "owners": set(), "uses": []})
            texture["owners"].update(owners[key])
            texture["uses"].append((key, slot))
    for texture in textures.values():
        destination = folder if len(texture["owners"]) > 1 else folder + "/" + next(iter(texture["owners"]))
        for key, slot in texture["uses"]:
            output[key]["textures"][slot] = f"{destination}/Tex/{texture['name']}"
    return output


def migrate_legacy_names(asset, folder):
    """仅改名已有分支对象，保持材质覆写与网格引用；两套对象并存时停止。"""
    import unreal
    old_layout, new_layout = resource_layout(asset, folder, True), resource_layout(asset, folder)
    targets = overwrite_targets(asset.get("meshOverwritePolicy", "all"))
    paths = {}
    for key, old in old_layout.items():
        if "material" in targets:
            paths[old["material"]] = new_layout[key]["material"]
        if "texture" in targets:
            for slot, source in old["textures"].items():
                paths[source] = new_layout[key]["textures"][slot]
    for variant in asset["naniteFoliage"]["variants"]:
        if "mesh" not in targets:
            continue
        old = {k: v for k, v in variant.items() if k != "objectStem"}
        old_base, _, old_mesh = variant_paths(folder, old)
        new_base, _, new_mesh = variant_paths(folder, variant)
        paths[old_mesh] = new_mesh
        variant_folder = f"{folder}/{safe_name(variant['name'])}"
        paths[f"{variant_folder}/PhyAssets/PHYS_{old_base}"] = f"{variant_folder}/PhyAssets/PHYS_{new_base}"
        if old_base != new_base:
            for source in unreal.EditorAssetLibrary.list_assets(variant_folder, recursive=True):
                source = source.split(".", 1)[0]
                directory, name = source.rsplit("/", 1)
                if old_base in name and ("/Assembly" in directory or "/PhyAssets" in directory):
                    paths[source] = directory + "/" + name.replace(old_base, new_base, 1)
    plans = []
    for source, target in paths.items():
        if source == target or not unreal.EditorAssetLibrary.does_asset_exist(source):
            continue
        obj = unreal.load_asset(source)
        # A redirector from a previous migration is not another asset to rename.
        if not obj or obj.get_path_name().split(".", 1)[0] != source:
            continue
        if unreal.EditorAssetLibrary.does_asset_exist(target):
            raise RuntimeError(f"旧命名与新命名资产同时存在，请先确认：{source} -> {target}")
        plans.append((obj, target))
    for obj in publish_assets(plans):
        save_asset(obj)
    return [target for _, target in plans]


def geometry_path(folder, variant, obj):
    import unreal
    base, _, _ = variant_paths(folder, variant)
    if isinstance(obj, unreal.PhysicsAsset):
        category = "PhyAssets"
    elif isinstance(obj, unreal.SkeletalMesh):
        category = "SKM" if obj.get_name() == "SK_" + base else "Assembly"
    elif isinstance(obj, unreal.Skeleton):
        category = "Skel"
    elif isinstance(obj, unreal.StaticMesh) and variant["assembly"]:
        category = "Assembly"
    else:
        raise RuntimeError(f"USDA 生成了未支持的资产类型：{obj.get_path_name()} ({obj.get_class().get_name()})")
    name = obj.get_name()
    if category == "Assembly" and (base not in name or not re.search(r"(?:^|_)Part_", name, re.IGNORECASE)):
        prefix = "SK" if isinstance(obj, unreal.SkeletalMesh) else "SM"
        part = re.search(r"(?:^|_)Part_(.+)$", name, re.IGNORECASE)
        suffix = part[1] if part else re.sub(r"^(?:SK|SM)_", "", name)
        name = f"{prefix}_{base}_Part_{suffix}"
    return f"{folder}/{safe_name(variant['name'])}/{category}/{name}"


def publish_assets(plans):
    """用原生合并与改名维护资产替换时的外部引用。"""
    import unreal
    if len({path for _, path in plans}) != len(plans):
        raise RuntimeError("USDA 资产目标路径重复")
    for obj, path in plans:
        existing = unreal.load_asset(path)
        if existing and existing.get_class() != obj.get_class():
            raise RuntimeError(f"目标资产类型不一致：{path}")
    for obj, path in plans:
        existing = unreal.load_asset(path)
        if existing and existing != obj:
            if not unreal.EditorAssetLibrary.consolidate_assets(obj, [existing]):
                raise RuntimeError(f"重导资产引用替换失败：{path}")
    renames = [unreal.AssetRenameData(obj, path.rsplit("/", 1)[0], path.rsplit("/", 1)[1]) for obj, path in plans
               if obj.get_path_name().split(".", 1)[0] != path]
    # AssetTools 支持替换合并产生的目标重定向器；EditorAssetLibrary 改名会拒绝该路径。
    if renames and not unreal.AssetToolsHelpers.get_asset_tools().rename_assets(renames):
        raise RuntimeError("无法整理 Nanite Foliage 资产目录")
    for obj, path in plans:
        if obj.get_path_name().split(".", 1)[0] != path:
            raise RuntimeError(f"资产未到达目标目录：{path}")
    return [obj for obj, _ in plans]


def primary_import_mesh(objects, variant):
    import unreal
    expected = "SK_" + variant_paths("", variant)[0]
    meshes = [obj for obj in objects if isinstance(obj, unreal.SkeletalMesh)]
    exact = [obj for obj in meshes if obj.get_name() == expected]
    if len(exact) == 1:
        return exact[0]
    # USD 将末尾 _10 等数字当作自动名称编号移除；用实际 Assembly 识别主网格。
    candidates = [obj for obj in meshes if unreal.ZionAssetHiveFoliageLibrary.is_assembly(obj)] if variant.get("assembly") else meshes
    if len(candidates) != 1:
        raise RuntimeError(f"USDA 无法唯一识别主骨骼网格：{expected}（{len(candidates)} 个候选）")
    return candidates[0]


def publish_geometry(objects, folder, variant):
    import unreal
    part_names = {}
    base, _, primary_path = variant_paths(folder, variant)
    primary = primary_import_mesh(objects, variant)
    primary_physics = primary.get_editor_property("physics_asset")
    if variant.get("assembly"):
        data = primary.get_editor_property("nanite_settings").get_editor_property("nanite_assembly_data")
        available = {obj.get_path_name(): obj for obj in objects}
        for index, part in enumerate(data.get_editor_property("parts")):
            source = part.get_editor_property("mesh_object_path").export_text()
            if source not in available:
                raise RuntimeError(f"Assembly 部件不在本次导入资产中：{source}")
            obj = available[source]
            prefix = "SK" if isinstance(obj, unreal.SkeletalMesh) else "SM"
            part_names.setdefault(source, f"{prefix}_{base}_Part_{index + 1:03d}")
    plans, base_index = [], 0
    for obj in objects:
        if obj == primary:
            target = primary_path
        elif obj == primary_physics:
            target = f"{folder}/{safe_name(variant['name'])}/PhyAssets/PHYS_{base}"
        else:
            target = geometry_path(folder, variant, obj)
        if variant.get("assembly") and isinstance(obj, (unreal.SkeletalMesh, unreal.StaticMesh)) and target != primary_path:
            name = part_names.get(obj.get_path_name())
            if not name:
                base_index += 1
                prefix = "SK" if isinstance(obj, unreal.SkeletalMesh) else "SM"
                name = f"{prefix}_{base}_Part_Base_{base_index:03d}"
            target = f"{folder}/{safe_name(variant['name'])}/Assembly/{name}"
        plans.append((obj, target))
    # 先替换旧主装配；否则逐个替换其部件时，每次都会重新构建整株 Nanite。
    plans.sort(key=lambda plan: plan[0] != primary)
    return publish_assets(plans)


def import_usd_without_physics(task):
	"""NF 主体和部件都不生成物理资产；恢复全局选项，避免影响其他 USD 导入。"""
	import unreal
	flag = "USD.GeneratePhysicsAssets"
	previous = unreal.SystemLibrary.get_console_variable_int_value(flag)
	try:
		unreal.SystemLibrary.execute_console_command(None, flag + " 0")
		unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks([task])
	finally:
		unreal.SystemLibrary.execute_console_command(None, flag + " " + str(previous))


def collision_proxy_path(folder, variant):
    base, _, _ = variant_paths(folder, variant)
    return f"{folder}/{safe_name(variant['name'])}/CollisionProxy/SM_{base}_CollisionProxy"


def uses_collision_proxy(asset, variant):
    return asset.get("exportCollisionProxy", True) is not False and bool(variant.get("collisionProxyFile"))


def validate_collision_proxy(variant):
    file = Path(variant["collisionProxyFile"])
    expected = "UCX_" + variant["name"] + ".fbx"
    if file.name.casefold() != expected.casefold() or not file.is_file():
        raise ValueError(f"碰撞替代模型需要唯一对应 {expected}：{file}")
    return file


def import_collision_proxy(variant, folder):
    """以独立静态网格导入作者碰撞替代面，成功保存后才能解除主网格 PhysicsAsset。"""
    import unreal
    source = validate_collision_proxy(variant)
    target = collision_proxy_path(folder, variant)
    existing = unreal.load_asset(target)
    if existing and not isinstance(existing, unreal.StaticMesh):
        raise RuntimeError(f"碰撞替代目标类型不一致：{target}")
    options = unreal.FbxImportUI()
    for key, value in dict(import_mesh=True, import_as_skeletal=False, import_animations=False,
                           import_materials=False, import_textures=False, automated_import_should_detect_type=False,
                           mesh_type_to_import=unreal.FBXImportType.FBXIT_STATIC_MESH).items():
        options.set_editor_property(key, value)
    data = options.get_editor_property("static_mesh_import_data")
    for key, value in dict(combine_meshes=True, auto_generate_collision=False, build_nanite=False, remove_degenerates=False,
                           one_convex_hull_per_ucx=True,
                           generate_lightmap_u_vs=False, import_mesh_lo_ds=False).items():
        data.set_editor_property(key, value)
    task = unreal.AssetImportTask()
    task.filename = str(source)
    # Native FBX replacement keeps the target UObject/references. Avoid a rename
    # round trip: AssetTools rename forces editor GC while Python wrappers are live.
    task.destination_path = target.rsplit("/", 1)[0]
    task.destination_name = target.rsplit("/", 1)[1]
    task.options = options
    task.factory = unreal.FbxFactory()
    task.automated = True
    task.replace_existing = True
    task.replace_existing_settings = True
    task.save = False
    previous_import_data = existing.get_editor_property("asset_import_data") if existing else None
    if existing:
        # Fbx reimport replaces the task's static-mesh options with the asset's
        # stored import data. Install the explicit proxy options on the asset too.
        proxy_import_data = unreal.FbxStaticMeshImportData(outer=existing)
        for key in ("combine_meshes", "auto_generate_collision", "build_nanite", "remove_degenerates",
                    "one_convex_hull_per_ucx", "generate_lightmap_u_vs", "import_mesh_lo_ds"):
            proxy_import_data.set_editor_property(key, data.get_editor_property(key))
        proxy_import_data.scripted_add_filename(str(source), 0, "")
        existing.set_editor_property("asset_import_data", proxy_import_data)
    # UE can route even an explicit FbxFactory task through Interchange, which
    # ignores these FbxImportUI settings (including small-face preservation).
    # Scope the native FBX route to this synchronous task and restore it on failure.
    flag = "Interchange.FeatureFlags.Import.FBX"
    previous_route = unreal.SystemLibrary.get_console_variable_int_value(flag)
    try:
        unreal.SystemLibrary.execute_console_command(None, flag + " 0")
        unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks([task])
    except Exception:
        if existing:
            existing.set_editor_property("asset_import_data", previous_import_data)
        raise
    finally:
        unreal.SystemLibrary.execute_console_command(None, flag + " " + str(previous_route))
    objects = list(task.get_objects())
    if len(objects) != 1 or not isinstance(objects[0], unreal.StaticMesh):
        raise RuntimeError(f"碰撞替代 FBX 必须生成一个静态网格：{source}")
    proxy = objects[0]
    if proxy.get_path_name().split(".", 1)[0] != target:
        raise RuntimeError(f"碰撞替代导入目标不一致：{proxy.get_path_name()}")
    if proxy.get_num_triangles(0) <= 0:
        raise RuntimeError(f"碰撞替代网格没有有效三角形：{source}")
    body = proxy.get_editor_property("body_setup")
    if not body:
        raise RuntimeError(f"碰撞替代网格没有 BodySetup：{source}")
    editor = unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem) or unreal.StaticMeshEditorSubsystem()
    # 分段 UCX 已按枝杈贴合，保留各凸包。只有纯代理面才用复杂碰撞。
    if editor.get_convex_collision_count(proxy) > 0:
        for section in range(proxy.get_num_sections(0)):
            editor.enable_section_collision(proxy, True, 0, section)
        body.set_editor_property("collision_trace_flag", unreal.CollisionTraceFlag.CTF_USE_SIMPLE_AND_COMPLEX)
        settings = editor.get_nanite_settings(proxy)
        settings.enabled = True
        settings.fallback_relative_error = 0.0
        settings.fallback_percent_triangles = 1.0
        editor.set_nanite_settings(proxy, settings, True)
    else:
        body.set_editor_property("collision_trace_flag", unreal.CollisionTraceFlag.CTF_USE_COMPLEX_AS_SIMPLE)
    save_asset(proxy)
    return proxy


def apply_collision_proxy(mesh, variant, folder):
    """只改变主网格默认物理绑定；Assembly 部件、已有物理资产对象保持原样。"""
    import unreal
    proxy = import_collision_proxy(variant, folder)
    if mesh.get_editor_property("physics_asset") is not None:
        mesh.set_editor_property("physics_asset", None)
    if mesh.get_editor_property("physics_asset") is not None:
        raise RuntimeError(f"无法清空主网格默认物理资产：{mesh.get_path_name()}")
    return proxy


def save_asset(asset):
    import unreal
    if not unreal.EditorAssetLibrary.save_loaded_asset(asset, only_if_is_dirty=False):
        raise RuntimeError(f"保存资产失败：{asset.get_path_name()}")


def cleanup_staging(folder):
    """只清理空暂存目录，同时移除内容浏览器仍保留的注册表路径缓存。"""
    import unreal
    staging = folder + "/_Import"
    registry = unreal.AssetRegistryHelpers.get_asset_registry()
    if unreal.EditorAssetLibrary.list_assets(staging, recursive=True, include_folder=False):
        raise RuntimeError(f"暂存目录仍有资产，保留以便检查：{staging}")
    paths = registry.get_sub_paths(folder, recurse=True)
    if staging not in paths:
        return
    # 不能仅依赖磁盘是否存在；原生改名会删掉磁盘空目录，但保留浏览器缓存。
    unreal.EditorAssetLibrary.delete_directory(staging)
    if any(path == staging or path.startswith(staging + "/") for path in registry.get_sub_paths(folder, recurse=True)):
        raise RuntimeError(f"无法清除暂存目录缓存：{staging}")


def import_texture(file, destination, name, slot, overwrite):
    import unreal
    existing = unreal.load_asset(f"{destination}/{name}")
    if existing and not isinstance(existing, unreal.Texture2D):
        raise RuntimeError(f"目标不是 Texture2D：{destination}/{name}")
    if existing and not overwrite:
        return existing
    task = unreal.AssetImportTask()
    task.filename = str(file)
    task.destination_path = destination
    task.destination_name = name
    task.automated = True
    task.replace_existing = True
    task.save = False
    # Interchange 默认会把超过 160 字符的包路径截短，随后按原名查找就失败。
    # 只在本次同步导入期间扩大命名预算；原生系统路径上限仍由引擎检查。
    variable = "Interchange.MaxAssetPathLength"
    previous_limit = unreal.SystemLibrary.get_console_variable_int_value(variable)
    # 内部 PackagePath 可能自带尾部分隔符，名称预算还会再预留一个字符。
    required_limit = len(destination.rstrip("/")) + 2 + len(name)
    changed_limit = required_limit > previous_limit
    if changed_limit:
        unreal.SystemLibrary.execute_console_command(None, f"{variable} {required_limit}")
    try:
        unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks([task])
    finally:
        if changed_limit:
            unreal.SystemLibrary.execute_console_command(None, f"{variable} {previous_limit}")
    expected_path = f"{destination}/{name}"
    if not any(isinstance(obj, unreal.Texture2D) and obj.get_path_name().split(".", 1)[0] == expected_path
               for obj in task.get_objects()):
        raise RuntimeError(f"纹理导入未生成指定名称（请检查路径长度）：{expected_path}")
    texture = unreal.load_asset(f"{destination}/{name}")
    if not isinstance(texture, unreal.Texture2D):
        raise RuntimeError(f"纹理导入失败：{file}")
    texture.set_editor_property("virtual_texture_streaming", True)
    texture.set_editor_property("srgb", slot in {"Diffuse", "SubsurfaceColor"})
    texture.set_editor_property("compression_settings", unreal.TextureCompressionSettings.TC_NORMALMAP if slot == "Normal"
                                else unreal.TextureCompressionSettings.TC_MASKS if slot in {"ORM", "UV2AO"} else unreal.TextureCompressionSettings.TC_DEFAULT)
    # USDA 的法线来自源 USD 纹理，原始方向不额外翻转。
    if slot == "Normal":
        texture.set_editor_property("flip_green_channel", False)
    save_asset(texture)
    return texture


def prepare_materials(asset, folder, force_groups):
    import unreal
    targets = overwrite_targets(asset.get("meshOverwritePolicy", "all"))
    output, updated_materials = {}, []
    layout = resource_layout(asset, folder)
    imported_textures = {}
    for group in asset["naniteFoliage"]["groups"]:
        key, role = group["key"], group["role"]
        parent = unreal.load_asset(PARENTS[role])
        if not isinstance(parent, unreal.MaterialInstanceConstant):
            raise RuntimeError(f"缺少 Nanite Foliage 父材质：{PARENTS[role]}")
        material_path = layout[key]["material"]
        material_folder, name = material_path.rsplit("/", 1)
        material = unreal.load_asset(material_path)
        if material and not isinstance(material, unreal.MaterialInstanceConstant):
            raise RuntimeError(f"目标不是材质实例：{name}")
        force = key in force_groups
        update_material = "material" in targets or (force and not material)
        update_texture = "texture" in targets
        textures = {}
        for slot, file in group["textures"].items():
            if slot not in SLOTS or (slot == "SubsurfaceColor" and role == "trunk"):
                continue
            texture_path = layout[key]["textures"][slot]
            texture_folder, texture_name = texture_path.rsplit("/", 1)
            existing_texture = unreal.load_asset(texture_path)
            create_texture = force and not existing_texture
            if update_texture or create_texture or existing_texture:
                if texture_path not in imported_textures:
                    imported_textures[texture_path] = import_texture(file, texture_folder, texture_name, slot, update_texture or create_texture)
                textures[slot] = imported_textures[texture_path]
            elif update_material:
                raise RuntimeError(f"未选择覆盖纹理且纹理不存在：{texture_name}")
        if update_material:
            parameters = {str(x) for x in unreal.MaterialEditingLibrary.get_texture_parameter_names(parent)}
            for slot in textures:
                if texture_parameter(slot) not in parameters:
                    raise RuntimeError(f"父材质缺少纹理参数：{texture_parameter(slot)}")
            if not material:
                material = unreal.AssetToolsHelpers.get_asset_tools().create_asset(name, material_folder, unreal.MaterialInstanceConstant, unreal.MaterialInstanceConstantFactoryNew())
            if not isinstance(material, unreal.MaterialInstanceConstant):
                raise RuntimeError(f"材质实例创建失败：{material_path}")
            # 覆盖材质时，源中已经移除的纹理和旧参数应重新继承父材质默认值。
            unreal.MaterialEditingLibrary.clear_all_material_instance_parameters(material)
            unreal.MaterialEditingLibrary.set_material_instance_parent(material, parent)
            for slot, texture in textures.items():
                parameter = texture_parameter(slot)
                unreal.MaterialEditingLibrary.set_material_instance_texture_parameter_value(material, parameter, texture)
            unreal.MaterialEditingLibrary.update_material_instance(material)
            if "UV2AO" in textures:
                bound = unreal.MaterialEditingLibrary.get_material_instance_texture_parameter_value(material, "WholePlantAO")
                if not bound or bound != textures["UV2AO"]:
                    raise RuntimeError(f"WholePlantAO 绑定失败：{material_path}")
            save_asset(material)
            updated_materials.append(material)
        output[key] = material or parent
    return output, updated_materials


def prepare_stage(variant, material_paths, destination):
    """派生 USD 仅修改对象名称和 UE 材质引用，不写回原文件、不变换 UV。"""
    from pxr import Usd, UsdGeom, UsdShade, UsdSkel, Sdf
    source = Usd.Stage.Open(variant["file"])
    if not source or not source.GetDefaultPrim():
        raise RuntimeError("USDA 缺少有效 defaultPrim")
    instances = sum(len(UsdGeom.PointInstancer(p).GetProtoIndicesAttr().Get() or []) for p in source.Traverse() if p.IsA(UsdGeom.PointInstancer))
    instances += sum(1 for p in source.Traverse() if p.IsInstance())
    if bool(instances) != bool(variant["assembly"]):
        raise RuntimeError("USDA 实例已变化，请重新导出")
    layer = source.Flatten()
    stage = Usd.Stage.Open(layer)
    original_root = stage.GetDefaultPrim()
    base = "Env_Foliage_" + safe_name(variant.get("objectStem") or variant["name"])
    # NamespaceEditor 同步更新 Skeleton / material / prototype 关系。
    editor = Usd.NamespaceEditor(stage)
    old_root = original_root.GetPath()
    if not editor.MovePrimAtPath(old_root, Sdf.Path("/" + base)) or not editor.ApplyEdits():
        raise RuntimeError("无法规范化 USD 根节点名称")
    stage.SetDefaultPrim(stage.GetPrimAtPath("/" + base))
    roots = [p.GetPath() for p in stage.Traverse() if p.IsA(UsdSkel.Root)]
    for index, old in enumerate(sorted(roots, key=lambda p: str(p))):
        part_name = base if not variant["assembly"] and len(roots) == 1 else f"{base}_Part_{index + 1:02d}"
        if not editor.MovePrimAtPath(old, old.GetParentPath().AppendChild(part_name)) or not editor.ApplyEdits():
            raise RuntimeError(f"无法规范化 USD 骨骼部件：{old}")
    for prim in list(stage.Traverse()):
        if not prim.IsA(UsdShade.Material):
            continue
        name = prim.GetName()
        if name not in material_paths:
            raise RuntimeError(f"USDA 材质未能一一对应：{name}")
        material = UsdShade.Material(prim)
        shader = UsdShade.Shader.Define(stage, prim.GetPath().AppendChild("AssetHiveUnrealShader"))
        shader.SetSourceAsset(Sdf.AssetPath(material_paths[name]), "unreal")
        material.CreateSurfaceOutput("unreal").ConnectToSource(shader.CreateOutput("out", Sdf.ValueTypeNames.Token))
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    if not stage.GetRootLayer().Export(str(destination)):
        raise RuntimeError("无法写入派生 USD")
    # UE 的 USD Stage Cache 不能复用上次导出的旧内容。
    cached = Sdf.Layer.Find(str(destination))
    if cached:
        cached.Reload(True)
    return str(destination)


def can_merge_material_slots(saved_materials, material_paths):
    """让 USD 同时合并槽和 Assembly 映射；不能由槽数组裁剪来代替。

    旧版按部件追加的槽可能被用户分别改过材质。仅重导网格时，无法从
    旧槽可靠还原这些覆盖对应的源材质组，因此保留有歧义的旧布局。
    """
    source_materials = set(material_paths.values())
    for slots in saved_materials.values():
        identities = {slot.material_interface.get_path_name() if slot.material_interface else None for slot in slots}
        if identities <= source_materials:
            continue
        if len(identities) > len(source_materials) or (len(identities) > 1 and len(slots) > len(identities)):
            return False
    return True


def import_variant(variant, folder, material_paths, derived_dir, preserve_materials=False):
    import unreal
    base, _, primary_path = variant_paths(folder, variant)
    existing = unreal.load_asset(primary_path)
    saved_materials = {}
    if existing and preserve_materials:
        # 包括 Assembly 的所有骨骼部件，按稳定包路径恢复用户现有材质绑定。
        for asset_path in unreal.EditorAssetLibrary.list_assets(f"{folder}/{safe_name(variant['name'])}", recursive=True):
            obj = unreal.load_asset(asset_path)
            if isinstance(obj, unreal.SkeletalMesh):
                saved_materials[obj.get_path_name()] = list(obj.get_editor_property("materials"))
    merge_slots = can_merge_material_slots(saved_materials, material_paths)
    if not merge_slots:
        unreal.log(f"Nanite Foliage: 保留 {variant['name']} 的不同材质绑定及槽位布局")
    filename = prepare_stage(variant, material_paths, Path(derived_dir) / f"{base}.usda")
    options = unreal.UsdStageImportOptions()
    for key, value in dict(import_actors=False, import_geometry=True, import_materials=True, import_skeletal_animations=False,
                           import_level_sequences=False, import_groom_assets=False, import_sounds=False, import_sparse_volume_textures=False,
                           use_existing_asset_cache=False, prim_path_folder_structure=False, render_context_to_import="unreal",
                           merge_identical_material_slots=merge_slots, share_assets_for_identical_prims=False).items():
        options.set_editor_property(key, value)
    options.set_editor_property("existing_asset_policy", unreal.ReplaceAssetPolicy.REPLACE)
    task = unreal.AssetImportTask()
    task.filename = filename
    # 每次导入独立暂存，避免同进程重导时的 Assembly 软引用解析到旧部件重定向。
    staging = f"{folder}/_Import/{uuid.uuid4().hex}"
    task.destination_path = staging
    task.options = options
    task.factory = unreal.UsdStageAssetImportFactory()
    task.automated = True
    task.replace_existing = True
    task.save = False
    import_usd_without_physics(task)
    objects = list(task.get_objects())
    imported_primary = primary_import_mesh(objects, variant)
    for obj in objects:
        if not obj.get_path_name().startswith(staging + "/"):
            raise RuntimeError(f"USDA 返回了暂存目录以外的资产：{obj.get_path_name()}")
    enable_foliage_voxels(objects, imported_primary)
    publish_geometry(objects, folder, variant)
    primary = unreal.load_asset(primary_path)
    if not isinstance(primary, unreal.SkeletalMesh):
        raise RuntimeError(f"USDA 导入未生成预期的骨骼网格：{primary_path}")
    for obj in objects:
        if obj.get_path_name() in saved_materials:
            previous = saved_materials[obj.get_path_name()]
            by_name = {str(slot.material_slot_name): slot.material_interface for slot in previous}
            incoming = list(obj.get_editor_property("materials"))
            for index, slot in enumerate(incoming):
                name = str(slot.material_slot_name)
                if name in by_name:
                    slot.material_interface = by_name[name]
                elif index < len(previous):
                    slot.material_interface = previous[index].material_interface
            obj.set_editor_property("materials", incoming)
    return primary, objects


def enable_foliage_voxels(objects, primary):
    """主网格、基体和 Assembly 部件统一使用 Nanite Voxelize。

    先更新部件，最后更新装配主网格；保留其余 Nanite 参数及装配数据。
    仅在实际导入几何时调用，纹理/材质单独覆盖不修改已有网格。
    """
    import unreal
    for obj in sorted(objects, key=lambda item: item == primary):
        if not isinstance(obj, (unreal.SkeletalMesh, unreal.StaticMesh)):
            continue
        settings = obj.get_editor_property("nanite_settings")
        voxelize = unreal.NaniteShapePreservation.VOXELIZE
        if settings.get_editor_property("enabled") and settings.get_editor_property("shape_preservation") == voxelize:
            continue
        # UE 返回的结构体会引用所属网格；直接改字段会逐次触发重建。
        # 先修改独立副本，再一次性写回，避免 Assembly 被重复构建。
        settings = settings.copy()
        settings.set_editor_property("enabled", True)
        settings.set_editor_property("shape_preservation", voxelize)
        obj.set_editor_property("nanite_settings", settings)


def validate_whole_plant_ao(manifest):
    """在重命名或写包前拦截缺少整株 AO 的旧任务。"""
    for group in manifest["groups"]:
        image = group.get("textures", {}).get("UV2AO")
        sampling = group.get("uv2ao") or {}
        if not image or not Path(image).is_file() or not Path(image).stat().st_size:
            raise ValueError(f"{group.get('name', '')} 缺少 WholePlantAO 纹理")
        if sampling.get("uvIndex") != 2 or sampling.get("channel") != "r":
            raise ValueError(f"{group.get('name', '')} 的 WholePlantAO 必须使用 UV 索引 2 和 R 通道")


NF_LIMITS = {
    "grass": (300, 150000),
    "bush": (500, 500000),
    "tree": (1000, 4500000),
    "herofoliage": (1750, 7500000),
}


def budget_kind(asset, folder):
    category = re.search(r"/Vegetation/([^/]+)/", folder, re.I)
    for tag in [*(asset.get("standardAssetTags") or []), asset.get("plantCategory"), category[1] if category else ""]:
        key = str(tag).strip().casefold()
        if key == "shrub":
            return "bush"
        if key in NF_LIMITS:
            return key
    return None


def source_counts(stage):
    """Count the composed plant once, expanding each placement, not its prototype definition."""
    from collections import Counter
    from pxr import Usd, UsdGeom, UsdSkel

    prototypes = set()
    for prim in stage.Traverse():
        if prim.IsA(UsdGeom.PointInstancer):
            prototypes.update(UsdGeom.PointInstancer(prim).GetPrototypesRel().GetForwardedTargets())
    cache, visiting = {}, set()
    max_joints = 0

    def count(prim):
        nonlocal max_joints
        if not prim:
            raise ValueError("NF 缺少 Assembly 原型")
        path = prim.GetPath()
        if path in cache:
            return cache[path]
        if path in visiting:
            raise ValueError(f"NF 原型循环引用 {path}")
        visiting.add(path)
        total = 0
        if prim.IsInstance():
            total = count(prim.GetPrototype())
        else:
            if prim.IsA(UsdSkel.Skeleton):
                max_joints = max(max_joints, len(UsdSkel.Skeleton(prim).GetJointsAttr().Get() or []))
            elif prim.IsA(UsdGeom.Mesh):
                mesh = UsdGeom.Mesh(prim)
                # Every polygon with n corners contributes n - 2 triangles.
                total = len(mesh.GetFaceVertexIndicesAttr().Get() or []) - 2 * len(mesh.GetFaceVertexCountsAttr().Get() or [])
            elif prim.IsA(UsdGeom.PointInstancer):
                inst = UsdGeom.PointInstancer(prim)
                refs = inst.GetPrototypesRel().GetForwardedTargets()
                indices = inst.GetProtoIndicesAttr().Get() or []
                mask = inst.ComputeMaskAtTime(Usd.TimeCode.Default())
                counts = Counter(i for j, i in enumerate(indices) if not mask or mask[j])
                for index, repeats in counts.items():
                    if index < 0 or index >= len(refs):
                        raise ValueError(f"NF 原型索引越界 {path} [{index}]")
                    total += repeats * count(stage.GetPrimAtPath(refs[index]))
            total += sum(count(child) for child in prim.GetChildren() if child.GetPath() not in prototypes)
        visiting.remove(path)
        cache[path] = total
        return total

    return count(stage.GetDefaultPrim()), max_joints


def validate_nf_budget(variant, kind):
    from pxr import Usd
    bone_limit, face_limit = NF_LIMITS[kind]
    wind = json.loads(Path(variant["windFile"]).read_text(encoding="utf-8-sig"))
    faces, joints = source_counts(Usd.Stage.Open(variant["file"]))
    bones = max(joints, len(wind["Joints"]))
    if bones > bone_limit or faces > face_limit:
        raise ValueError(f"{variant['name']} ({kind}) 超过 NF 预算，含根骨 {bones}/{bone_limit} 根，"
                         f"含 Assembly 实例 {faces}/{face_limit} 个三角面")


def run_job(job):
    import unreal
    if not hasattr(unreal, "ZionAssetHiveFoliageLibrary"):
        raise RuntimeError("请编译并加载包含 Nanite Foliage 的 AssetHive 插件")
    if not hasattr(unreal, "UsdStageAssetImportFactory"):
        raise RuntimeError("请启用 USD Importer 插件并重启编辑器")
    asset, folder = apply_naming(job["asset"]), job["folder"].rstrip("/")
    if not folder.startswith("/Game/") or ".." in folder.split("/"):
        raise ValueError("无效目标路径")
    manifest = asset["naniteFoliage"]
    if manifest.get("version") != 1 or not manifest.get("variants") or not manifest.get("groups"):
        raise ValueError("Nanite Foliage 清单无效")
    validate_whole_plant_ao(manifest)
    targets = overwrite_targets(asset.get("meshOverwritePolicy", "all"))
    kind = budget_kind(asset, folder)
    for v in manifest["variants"]:
        for file in (v["file"], v["windFile"]):
            if not Path(file).is_file():
                raise ValueError(f"源文件不存在：{file}")
        if uses_collision_proxy(asset, v):
            validate_collision_proxy(v)
        if kind and ("mesh" in targets or not unreal.EditorAssetLibrary.does_asset_exist(variant_paths(folder, v)[2])):
            validate_nf_budget(v, kind)
    migrate_legacy_names(asset, folder)
    missing = [v for v in manifest["variants"] if not unreal.EditorAssetLibrary.does_asset_exist(variant_paths(folder, v)[2])]
    force_groups = {m["key"] for v in missing for m in v["materials"]}
    materials, updated_materials = prepare_materials(asset, folder, force_groups)
    derived_dir = Path(unreal.Paths.project_saved_dir()) / "AssetHive" / "NaniteFoliage" / hashlib.sha256(folder.encode()).hexdigest()[:16]
    imported = []
    imported_variants = []
    assembly_cleanup = []
    for variant in manifest["variants"]:
        if variant not in missing and "mesh" not in targets:
            continue
        bindings = {m["name"]: materials[m["key"]].get_path_name() for m in variant["materials"]}
        mesh, objects = import_variant(variant, folder, bindings, derived_dir, preserve_materials=variant not in missing and "material" not in targets)
        error = unreal.ZionAssetHiveFoliageLibrary.apply_wind_data(mesh, variant["windFile"], variant["assembly"])
        if error:
            raise RuntimeError(error)
        if uses_collision_proxy(asset, variant):
            objects.append(apply_collision_proxy(mesh, variant, folder))
        for obj in objects:
            save_asset(obj)
        imported.append(mesh.get_path_name())
        imported_variants.append((variant, mesh))
    from assethive_nf_assembly_reuse import has_authored_source_parts
    reuse_parts = manifest.get("reuseAssemblyParts") is True or has_authored_source_parts(manifest["variants"])
    if reuse_parts and imported_variants:
        from assethive_nf_assembly_reuse import share_imported_parts, schedule_obsolete_cleanup
        shared = share_imported_parts(asset, folder, imported_variants, resource_layout(asset, folder), preserve_existing_bindings="material" not in targets)
        for obj in shared["objects"] + [mesh for _, mesh in imported_variants]:
            save_asset(obj)
        assembly_cleanup = shared["obsolete"]
        schedule_obsolete_cleanup(shared["obsolete"], folder)
    # 首次使用可能补写用途状态；只补存本次创建/覆盖的 MI，不保存用户未选择覆盖的材质。
    if imported:
        for material in updated_materials:
            save_asset(material)
    cleanup_staging(folder)
    return {"ok": True, "meshes": imported, "materialGroups": len(materials), "obsoleteAssemblyPackages": assembly_cleanup}


def run_job_file(input_file, output_file):
    try:
        result = run_job(json.loads(Path(input_file).read_text(encoding="utf-8-sig")))
    except Exception as error:
        import unreal
        unreal.log_error(f"Nanite Foliage: {error}")
        result = {"error": str(error)}
    Path(output_file).write_text(json.dumps(result, ensure_ascii=False), encoding="utf-8")
