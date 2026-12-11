"""Normal delivery preserves UE materials; new resources remain additive."""

def known(entry, obj, previous, api):
    if not obj:
        return False
    if entry.get('kind') == 'material' and not isinstance(obj, (api.unreal.Material, api.unreal.MaterialInstanceConstant)):
        return False
    owner = str(api.EAL.get_metadata_tag(obj, api.KEY) or '')
    return (owner == entry['key'] or api.legacy_export_matches(entry, owner, api.receipt(obj))
            or previous.get('linkOnly') and api.same_ue_package(previous.get('path'), api.object_path(obj))
            and (not owner or entry.get('kind') == 'material' and previous.get('linkRevision')
                 and previous.get('preservedMaterialOwner') == owner))


def preserve_slots(entry, obj, api):
    if entry.get('kind') not in ('staticMesh', 'skeletalMesh'):
        return
    saved = api.receipt(obj)
    old_mode = saved.get('materialSourceMode') or saved.get('config', {}).get('materialMode') or 'formal'
    mode = entry.get('materialSourceMode') or entry.get('config', {}).get('materialMode') or 'formal'
    if old_mode != mode:
        return
    for slot in obj.get_editor_property('static_materials' if entry['kind'] == 'staticMesh' else 'materials'):
        name = api.slot_name(slot)
        if not slot.material_interface:
            continue
        entry.setdefault('materials', {}).pop(name, None)
        entry.setdefault('externalMaterials', {})[name] = api.object_path(slot.material_interface)
        entry['unresolvedMaterials'] = [value for value in entry.get('unresolvedMaterials', []) if value != name]


def missing_texture_bindings(obj, entry, api, previous=None):
    """Fill empty parameters; apply explicitly approved new channels once."""
    if not isinstance(obj, api.unreal.MaterialInstanceConstant) or not entry.get('textures'):
        return {}
    available = {str(name) for name in api.MEL.get_texture_parameter_names(obj)}
    # Resolve against the actual UE parent. Incoming VT/template choices must
    # not require an artist's existing shader to expose different parameters.
    parameters = api.base_material_parameters(obj)
    switches = {str(name) for name in api.MEL.get_static_switch_parameter_names(obj)} if hasattr(api.MEL, 'get_static_switch_parameter_names') else set()
    vt_switch = next((name for name in ('Use VT', 'IS_VT') if name in switches), None)
    use_vt = api.MEL.get_material_instance_static_switch_parameter_value(obj, vt_switch) if vt_switch else None
    for channel, aliases in {'ShadingMask': ['Shading Mask_VT', 'Shading Mask'],
                             'D': ['Diffuse_VT', 'Diffuse', 'VT_DiffuseColor'],
                             'N': ['Normal_VT', 'Normal'], 'ORM': ['ORM_VT', 'ORM'],
                             'A': ['OpacityMasked_VT', 'OpacityMasked', 'VT_Alpha'],
                             'Opacity': ['VT_Alpha', 'OpacityMasked_VT', 'OpacityMasked'],
                             'SS': ['SSS_VT'], 'Scatter': ['SSS_VT'],
                             'Root': ['VT_Root'], 'ID': ['VT_Unique_Hair_ID'],
                             'Height': ['VT_Depth', 'IrisHeight'], 'Tangent': ['VT_FlowMap'],
                             'E': ['Emissive_VT', 'Emissive_Tex_VT', 'VT_Emissive', 'Emissive', 'IrisEmissiveColorTex']}.items():
        if channel not in parameters:
            matches = [name for name in aliases if name in available]
            if len(matches) > 1 and use_vt is not None:
                matches = [name for name in matches if ('VT' in name) == use_vt]
            if len(matches) == 1:
                parameters[channel] = matches[0]
    result = {}
    approved = entry.get('confirmedTextureAdditions', {})
    saved = api.receipt(obj, previous or {}) if hasattr(api, 'receipt') else {}
    handled = saved.get('confirmedTextureAdditions', {})
    for channel, key in entry.get('textures', {}).items():
        parameter = parameters.get(channel)
        new_channel = bool(not approved.get(channel) and saved.get('key') and 'textures' in saved and channel not in saved['textures'])
        confirmed = bool(approved.get(channel) and handled.get(channel) != approved[channel] or new_channel)
        if confirmed and parameter not in available:
            raise RuntimeError('当前 UE 材质未提供新增贴图参数：' + channel)
        if parameter in available and (confirmed or not api.MEL.get_material_instance_texture_parameter_value(obj, parameter)):
            result[channel] = {'key': key, 'parameter': parameter, **({'confirmed': True} if confirmed else {})}
    return result


def apply_missing(obj, bindings, resolved, api):
    for channel, binding in bindings.items():
        texture = resolved.get(binding['key'])
        if not texture:
            raise RuntimeError('新增贴图尚未完成：' + binding['key'])
        # Recheck at execution time, preserving any intervening UE edit.
        if binding.get('confirmed') or not api.MEL.get_material_instance_texture_parameter_value(obj, binding['parameter']):
            api.MEL.set_material_instance_texture_parameter_value(obj, binding['parameter'], texture)
            if channel == 'E':
                switches = {str(name) for name in api.MEL.get_static_switch_parameter_names(obj)}
                for switch in ('Use Emissive', 'UseEmissive', 'EyeEmissive_UseEmissive'):
                    if switch in switches:
                        api.MEL.set_material_instance_static_switch_parameter_value(obj, switch, True)
                        break
