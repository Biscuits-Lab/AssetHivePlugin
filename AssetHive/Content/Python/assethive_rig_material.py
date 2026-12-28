"""Independent basic FBX materials for rig-owned slots; no outfit textures."""
import math
import unreal

ROOT = '/Game/MaterialLibrary/Character/Common'


def validate(appearance):
    for name, default in [('color', [0.5, 0.5, 0.5]), ('emissive', [0, 0, 0])]:
        value = appearance.get(name, default)
        if len(value) != 3 or not all(isinstance(v, (int, float)) and math.isfinite(v) and v >= 0 for v in value):
            raise RuntimeError('FBX 基础材质颜色读取失败：' + name)
    for name in ['opacity', 'roughness']:
        value = appearance.get(name, 1)
        if not isinstance(value, (int, float)) or not math.isfinite(value) or not 0 <= value <= 1:
            raise RuntimeError('FBX 基础材质参数读取失败：' + name)


def parent(transparent, override=None):
    name = 'M_AssetHive_SK_Source' + ('_Transparent' if transparent else '')
    path = override or ROOT + '/' + name
    obj = unreal.load_asset(path)
    mel = unreal.MaterialEditingLibrary
    if obj:
        if not isinstance(obj, unreal.Material):
            raise RuntimeError('基础材质位置已被其他资源占用：' + path)
        return obj
    if override:
        raise RuntimeError('请在公共材质设置里核对 SK 基础母材质：' + path)
    obj = unreal.AssetToolsHelpers.get_asset_tools().create_asset(name, ROOT, unreal.Material, unreal.MaterialFactoryNew())
    if not obj:
        raise RuntimeError('无法创建 SK 基础母材质：' + path)
    if transparent:
        obj.set_editor_property('blend_mode', unreal.BlendMode.BLEND_TRANSLUCENT)
    for label, vector, prop, default in [
        ('Color', True, unreal.MaterialProperty.MP_BASE_COLOR, [0.5, 0.5, 0.5]),
        ('Emissive', True, unreal.MaterialProperty.MP_EMISSIVE_COLOR, [0, 0, 0]),
        ('Roughness', False, unreal.MaterialProperty.MP_ROUGHNESS, 1),
        ('Opacity', False, unreal.MaterialProperty.MP_OPACITY, 1),
    ]:
        node = mel.create_material_expression(obj, unreal.MaterialExpressionVectorParameter if vector else unreal.MaterialExpressionScalarParameter)
        node.set_editor_property('parameter_name', label)
        node.set_editor_property('default_value', unreal.LinearColor(*default, 1) if vector else default)
        if vector or label != 'Opacity' or transparent:
            mel.connect_material_property(node, '', prop)
    mel.recompile_material(obj)
    if not unreal.EditorAssetLibrary.save_loaded_asset(obj, only_if_is_dirty=False):
        raise RuntimeError('SK 基础母材质未能保存：' + path)
    return obj


def values(obj):
    mel = unreal.MaterialEditingLibrary
    def color(name):
        v = mel.get_material_instance_vector_parameter_value(obj, name)
        return [round(v.r, 6), round(v.g, 6), round(v.b, 6)]
    master = obj.get_editor_property('parent')
    return {'parent': master.get_path_name() if master else '', 'color': color('Color'), 'emissive': color('Emissive'),
            'opacity': round(mel.get_material_instance_scalar_parameter_value(obj, 'Opacity'), 6),
            'roughness': round(mel.get_material_instance_scalar_parameter_value(obj, 'Roughness'), 6)}


def apply(obj, destination, appearance, override=None):
    validate(appearance)
    master = parent(appearance.get('opacity', 1) < 1, override)
    if obj is None:
        directory, name = destination.rsplit('/', 1)
        obj = unreal.AssetToolsHelpers.get_asset_tools().create_asset(name, directory, unreal.MaterialInstanceConstant, unreal.MaterialInstanceConstantFactoryNew())
    if not isinstance(obj, unreal.MaterialInstanceConstant):
        raise RuntimeError('SK 基础材质未能创建：' + destination)
    mel = unreal.MaterialEditingLibrary
    mel.set_material_instance_parent(obj, master)
    for label, key, default in [('Color', 'color', [0.5, 0.5, 0.5]), ('Emissive', 'emissive', [0, 0, 0])]:
        mel.set_material_instance_vector_parameter_value(obj, label, unreal.LinearColor(*appearance.get(key, default), 1))
    for label, key in [('Opacity', 'opacity'), ('Roughness', 'roughness')]:
        mel.set_material_instance_scalar_parameter_value(obj, label, appearance.get(key, 1))
    mel.update_material_instance(obj)
    return obj
