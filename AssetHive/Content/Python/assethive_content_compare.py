"""Compare linked resources with actual UE content, without inventing a receipt."""


def reference(key, records, planned, api):
    return api.load(records.get(key, {}).get('path')) or api.load(planned.get(key, {}).get('targetPath'))


def inherit_material_type(obj, entry, api):
    if entry.get('kind') != 'material' or entry.get('materialType') != '':
        return
    parent = api.object_path(obj.get_editor_property('parent')).split('.', 1)[0]
    choices = {api.MONSTER_SKIN_TEMPLATE: ('skin', 'monsterSkin'),
               api.MONSTER_CLOTH_TEMPLATE: ('cloth', 'monsterCloth')}
    if parent not in choices or parent != entry.get('config', {}).get('parentPath'):
        return
    entry['materialType'] = choices[parent][0]
    if entry.get('validationError') in ('请选择衣服或皮肤', '请选择衣服、皮肤或毛发'):
        entry.pop('validationError')


def material_changes(obj, entry, records, planned, api):
    config = entry.get('config', {})
    if 'blockoutMaterial' in config or config.get('sourceSlotOwner'):
        return None  # Special materials have their own persisted appearance contract.
    current = api.current_material_values(obj, entry)
    if not current:
        return None
    changes = []
    if not api.same_ue_package(current.get('parent'), config.get('parentPath')):
        changes.append('母材质')
    for channel, key in entry.get('textures', {}).items():
        target = reference(key, records, planned, api)
        if not target or not api.same_ue_package(current.get('textures', {}).get(channel), api.object_path(target)):
            changes.append(channel + ' 贴图引用')
    switches = {str(name) for name in api.MEL.get_static_switch_parameter_names(obj)}
    expected = {'Use VT': bool(config.get('virtualTexture', True))}
    if config.get('materialRole') == 'hero_hair':
        expected.update({'UseFlowMapTexture': 'Tangent' in entry.get('textures', {}),
                         'Use OpacityMasked': 'Opacity' in entry.get('textures', {})})
    if config.get('materialRole') in ('monsterSkin', 'monsterCloth', 'monsterWeapon') or '/Weapon/' in config.get('parentPath', ''):
        expected['Use OpacityMasked'] = bool(entry.get('textures', {}).get('A'))
    for name, value in expected.items():
        if name in switches and api.MEL.get_material_instance_static_switch_parameter_value(obj, name) != value:
            changes.append(name + ' 开关')
    return changes


def mesh_changes(obj, entry, records, planned, api):
    if not api.imported_source_matches(obj, entry):
        return None
    changes = []
    skeletal = entry['kind'] == 'skeletalMesh'
    if skeletal and not api.same_ue_package(api.object_path(obj.get_editor_property('skeleton')), entry.get('skeletonPath')):
        changes.append('使用的骨架')
    data = obj.get_editor_property('asset_import_data')
    expected = {'convert_scene': True, 'force_front_x_axis': False,
                'import_translation': (0.0, 0.0, 0.0), 'import_rotation': (0.0, 0.0, 0.0), 'import_uniform_scale': 1.0}
    if skeletal:
        # use_t0_as_ref_pose is not compared: legacy imports and AssetHive's
        # verified T0 imports are both valid, and older clients must not revert it.
        expected.update(import_morph_targets=True)
    for name, value in expected.items():
        try:
            actual = data.get_editor_property(name)
            if isinstance(value, tuple):
                fields = ('x', 'y', 'z') if name == 'import_translation' else ('pitch', 'yaw', 'roll')
                actual = tuple(getattr(actual, field) for field in fields)
            if actual != value:
                changes.append('模型导入设置')
                break
        except Exception:
            return None  # Unknown import settings cannot prove equality.
    changes.extend(mesh_material_changes(obj, entry, records, planned, api))
    return changes


def mesh_material_changes(obj, entry, records, planned, api):
    """Compare actual bindings, including sources imported by Interchange."""
    changes = []
    skeletal = entry['kind'] == 'skeletalMesh'
    slots = obj.get_editor_property('materials' if skeletal else 'static_materials')
    seen = set()
    for slot in slots:
        name = api.mapped_slot_name(api.slot_name(slot), entry)
        key = entry.get('materials', {}).get(name)
        external = entry.get('externalMaterials', {}).get(name)
        if not key and not external:
            continue  # Preserve rig-owned extra sections.
        seen.add(name)
        target = reference(key, records, planned, api) if key else api.load(external)
        if not target or api.object_path(slot.material_interface) != api.object_path(target):
            changes.append('材质槽 ' + name)
    if (set(entry.get('materials', {})) | set(entry.get('externalMaterials', {}))) - seen:
        changes.append('材质槽对应关系')
    return changes


def describe(obj, entry, records, planned, row, api):
    try:
        if entry['kind'] == 'material':
            changes = material_changes(obj, entry, records, planned, api)
        elif entry['kind'] in ('staticMesh', 'skeletalMesh'):
            changes = mesh_changes(obj, entry, records, planned, api)
        else:
            return
        if changes is None:
            if entry['kind'] in ('staticMesh', 'skeletalMesh'):
                row['message'] = ('源文件相同，旧导入记录缺少设置；本次同步并记录，之后按变化发送。'
                                  if api.imported_source_matches(obj, entry)
                                  else '本次同步库内 FBX，并保留已关联的 UE 位置。')
            return
        if entry['kind'] == 'material' and changes:
            row['repairParent'] = '母材质' in changes
            row['repairSettings'] = any(value.endswith(' 开关') for value in changes)
            row['repair'] = list(entry.get('textures', {})) if row['repairParent'] else [
                channel for channel in entry.get('textures', {}) if channel + ' 贴图引用' in changes]
        if entry['kind'] in ('staticMesh', 'skeletalMesh') and changes:
            row['repair'] = [value[len('材质槽 '):] for value in changes if value.startswith('材质槽 ')]
            row['repairImportSettings'] = '模型导入设置' in changes or '使用的骨架' in changes
        row['action'] = 'updated' if changes else 'unchanged'
        row['message'] = ('已关联，只更新：' + '、'.join(changes) if changes else '内容和设置相同，无需发送。')
    except Exception:
        # Missing engine introspection must not turn unknown content into success.
        return
