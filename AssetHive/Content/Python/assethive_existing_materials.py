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


def missing_texture_bindings(obj, entry, api):
    """Only fill supported empty parameters. Never replace a UE override."""
    if not isinstance(obj, api.unreal.MaterialInstanceConstant) or not entry.get('textures'):
        return {}
    available = {str(name) for name in api.MEL.get_texture_parameter_names(obj)}
    # Resolve against the actual UE parent. Incoming VT/template choices must
    # not require an artist's existing shader to expose different parameters.
    parameters = api.base_material_parameters(obj)
    for channel, aliases in {'ShadingMask': ['Shading Mask_VT', 'Shading Mask'],
                             'D': ['Diffuse_VT', 'Diffuse', 'VT_DiffuseColor'],
                             'N': ['Normal_VT', 'Normal'], 'ORM': ['ORM_VT', 'ORM']}.items():
        if channel not in parameters:
            matches = [name for name in aliases if name in available]
            if len(matches) == 1:
                parameters[channel] = matches[0]
    result = {}
    for channel, key in entry.get('textures', {}).items():
        parameter = parameters.get(channel)
        if parameter in available and not api.MEL.get_material_instance_texture_parameter_value(obj, parameter):
            result[channel] = {'key': key, 'parameter': parameter}
    return result


def apply_missing(obj, bindings, resolved, api):
    for binding in bindings.values():
        texture = resolved.get(binding['key'])
        if not texture:
            raise RuntimeError('新增贴图尚未完成：' + binding['key'])
        # Recheck at execution time, preserving any intervening UE edit.
        if not api.MEL.get_material_instance_texture_parameter_value(obj, binding['parameter']):
            api.MEL.set_material_instance_texture_parameter_value(obj, binding['parameter'], texture)
