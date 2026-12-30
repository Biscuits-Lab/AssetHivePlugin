"""Normal delivery preserves UE materials; new resources remain additive."""
import hashlib
import re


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


def generated_slot_default(entry, saved, slot, name, api):
    """A previous automatic FBX colour is not a verified texture assignment."""
    if (entry.get('kind') != 'staticMesh' or saved.get('key') != entry.get('key')
            or name in saved.get('publicMaterialExclusions', [])):
        return False
    suffix = ':' + hashlib.sha256(name.encode()).hexdigest()[:16] + ':mi'
    owner = str(api.EAL.get_metadata_tag(slot.material_interface, api.KEY) or '')
    legacy = entry['key'] + ':untextured' + suffix
    if owner not in (entry['key'] + ':source' + suffix, legacy):
        return False
    old = api.receipt(slot.material_interface)
    if owner == legacy and not old.get('config', {}).get('untexturedBlack'):
        return False
    return (old.get('key') == owner and old.get('config', {}).get('sourceSlotOwner') == owner
            and (saved.get('materials', {}).get(name) == owner or api.same_ue_package(
                saved.get('externalMaterials', {}).get(name), api.object_path(slot.material_interface))))


def legacy_body_binding(entry, saved, slot, name, api):
    """Repair only our recorded default on the same mesh, never an artist override."""
    if (entry['kind'] != 'staticMesh' or entry.get('config', {}).get('family') not in ('monster', 'npc')
            or entry.get('key') != saved.get('key') or name not in entry.get('sharedMaterialSlots', [])
            or name in entry.get('publicMaterialExclusions', []) or name in saved.get('publicMaterialExclusions', [])):
        return False
    match = re.fullmatch(r'MI?_Male_?01_(head|arm|foot|eyelash)(?:SG|Material)?', name, re.I)
    if not match:
        return False
    role = match[1].lower()
    directory = api.ROOT + 'Male_01/Mesh/SK_Male01/Materials/MI_'
    suffix = {'head': 'Male01_head01', 'arm': 'Male01_hand', 'foot': 'Male01_leg', 'eyelash': 'Female_eyebrow02'}
    if not api.same_ue_package(entry.get('externalMaterials', {}).get(name), directory + suffix[role]):
        return False
    current = api.object_path(slot.material_interface)
    external = saved.get('externalMaterials', {})
    recorded = api.same_ue_package(external.get(name), current)
    if role != 'head':
        # Legacy FBX reimport could reuse the old foot slot for new eyelashes.
        old = 'foot' if role == 'eyelash' else role
        return recorded and api.same_ue_package(current, directory + 'Male01_' + old)
    # The suffix matcher could assign one generated helmet MI to both head slots.
    owner = str(api.EAL.get_metadata_tag(slot.material_interface, api.KEY) or '')
    if not owner.startswith(entry['key'].split(':', 1)[0] + ':material:') or not owner.endswith('head'):
        return False
    materials = saved.get('materials', {})
    return (recorded or materials.get(name) == owner) and any(
        other != name and other.lower().endswith('_head')
        and (materials.get(other) == owner or api.same_ue_package(external.get(other), current))
        for other in set(materials) | set(external))


def preserve_slots(entry, obj, api, planned=None):
    repairs = []
    if entry.get('kind') not in ('staticMesh', 'skeletalMesh'):
        return repairs
    saved = api.receipt(obj)
    old_mode = saved.get('materialSourceMode') or saved.get('config', {}).get('materialMode') or 'formal'
    mode = entry.get('materialSourceMode') or entry.get('config', {}).get('materialMode') or 'formal'
    if old_mode != mode:
        return repairs
    for slot in obj.get_editor_property('static_materials' if entry['kind'] == 'staticMesh' else 'materials'):
        name = api.slot_name(slot)
        if not slot.material_interface:
            continue
        if (mode == 'formal' and entry.get('config', {}).get('family') == 'monster'
                and name in entry.get('sharedMaterialSlots', []) and name not in entry.get('publicMaterialExclusions', [])):
            import assethive_monster_face as monster_face
            current = api.object_path(slot.material_interface)
            replacement = entry.get('externalMaterials', {}).get(name)
            if (saved.get('key') == entry['key'] and monster_face.was_default(saved, name, current)
                    and (entry.get('materials', {}).get(name) or replacement and not api.same_ue_package(current, replacement))):
                repairs.append(name)
                continue
        if mode == 'formal' and entry.get('kind') == 'staticMesh':
            target = (planned or {}).get(entry.get('materials', {}).get(name), {})
            textured = target.get('kind') == 'material' and target.get('textures')
            if ((textured or name in entry.get('unresolvedMaterials', []))
                    and generated_slot_default(entry, saved, slot, name, api)):
                if textured:
                    repairs.append(name)
                continue
        if mode == 'formal' and legacy_body_binding(entry, saved, slot, name, api):
            repairs.append(name)
            continue
        entry.setdefault('materials', {}).pop(name, None)
        entry.setdefault('externalMaterials', {})[name] = api.object_path(slot.material_interface)
        entry['unresolvedMaterials'] = [value for value in entry.get('unresolvedMaterials', []) if value != name]
    return repairs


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
