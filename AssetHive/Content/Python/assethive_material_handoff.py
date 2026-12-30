"""Plan verified shared appearance changes without mutating UE during inspection."""
import hashlib
import json
import re

import assethive_monster_face as monster_face


def _slot_identity(value):
    value = str(value or '')
    value = value.rsplit('/', 1)[-1].split('.')[-1] if value.startswith('/') else value
    value = re.sub(r'^(?:MI|M)_', '', value, flags=re.I)
    return re.sub(r'(?:SG|Material)$', '', value, flags=re.I).casefold()


def _source_material(entry, slot):
    handoff = entry['materialHandoff']
    suffix = hashlib.sha256(slot.encode()).hexdigest()
    key = entry['key'] + ':source:' + suffix[:16] + ':mi'
    subject = re.sub(r'[^A-Za-z0-9_]', '_', entry['name'].removeprefix('SK_'))
    label = re.sub(r'[^A-Za-z0-9_]', '_', re.sub(r'^(?:MI|M)_', '', slot, flags=re.I))[:48]
    name = 'MI_' + subject + '_' + label + '_' + suffix[:8]
    appearance = handoff.get('appearances', {}).get(slot) or {'color': [0.5, 0.5, 0.5], 'opacity': 1, 'emissive': [0, 0, 0], 'roughness': 1}
    if handoff.get('untexturedBlack'):
        appearance = {'color': [0, 0, 0], 'opacity': 1, 'emissive': [0, 0, 0], 'roughness': 1}
    material = {'key': key, 'kind': 'material', 'name': name, 'partSlot': entry.get('partSlot', ''),
                'targetPath': handoff['sourceMaterialRoot'] + '/' + name, 'textures': {},
                'sourceHash': hashlib.sha256(json.dumps(appearance, sort_keys=True).encode()).hexdigest(),
                'config': {'version': entry['config'].get('version'), 'family': entry['config'].get('family'),
                           'parentPath': '/Game/MaterialLibrary/Character/Common/M_AssetHive_SK_Source' + ('_Transparent' if appearance.get('opacity', 1) < 1 else ''),
                           'blockoutMaterial': appearance, 'blockoutInstanceVersion': 1, 'sourceSlotOwner': key, 'untexturedBlack': bool(handoff.get('untexturedBlack'))}}
    material['fingerprint'] = hashlib.sha256(json.dumps(material, sort_keys=True).encode()).hexdigest()
    return material




def recover_empty_bindings(actual, saved, slot_names, material_path, verified_path):
    """Use a valid saved binding only when that actual mesh slot is empty."""
    result = dict(actual)
    for slot in slot_names:
        if result.get(slot):
            continue
        key = saved.get('materials', {}).get(slot)
        path = material_path(key) if key else saved.get('externalMaterials', {}).get(slot)
        if path:
            path = verified_path(path)
            if path:
                result[slot] = path
    return result


def complete_imported_rig_bindings(entry, actual_slots):
    """Reimport can retain UE section slots absent from the source FBX.

    Keep their real named bindings, never infer a different material by slot
    index or a `_Section` suffix. An empty extra slot gets its own basic MI.
    """
    if entry.get('materialHandoff', {}).get('version') != 2:
        return []
    known = set(entry.get('materials', {})) | set(entry.get('externalMaterials', {}))
    additions = []
    for slot, path in actual_slots.items():
        if slot in known:
            continue
        if path:
            entry.setdefault('externalMaterials', {})[slot] = path
            origin = 'existing'
        else:
            material = _source_material(entry, slot)
            additions.append(material)
            entry.setdefault('materials', {})[slot] = material['key']
            path, origin = material['targetPath'], 'source'
        entry.setdefault('materialBindings', []).append({'slot': slot, 'origin': origin, 'path': path})
        known.add(slot)
    return additions


def _prepare_rig(entry, planned, saved_entry, material_path):
    """Names identify bindings; the rig owns geometry, slot count and ordering."""
    handoff = entry['materialHandoff']
    static_key = handoff.get('staticKey') or entry['key'].replace(':skeletalMesh:', ':staticMesh:')
    static = saved_entry(static_key, handoff.get('staticTargetPath')) or planned.get(static_key) or {}
    saved = saved_entry(entry['key'], entry.get('targetPath')) or {}
    same_delivery = bool(saved.get('sourceHash') and saved['sourceHash'] == entry.get('sourceHash'))
    old_paths = list(saved.get('externalMaterials', {}).values()) + [material_path(key) for key in saved.get('materials', {}).values()]
    saved_mode = saved.get('materialSourceMode') or ('blockout' if saved.get('config', {}).get('materialMode') == 'blockout'
        or any(re.search(r'/(?:Blockout/|MI_BO_)', path or '', re.I) for path in old_paths) else 'formal')
    mode = handoff.get('materialMode', entry.get('config', {}).get('materialMode', 'formal'))
    if same_delivery and not handoff.get('modeExplicit'):
        mode = saved_mode
    switch_mode = bool(handoff.get('modeExplicit') and mode != saved_mode)
    if same_delivery and not switch_mode:
        if 'blockoutFallback' in saved.get('config', {}):
            entry['config']['blockoutFallback'] = saved['config']['blockoutFallback']
        else:
            entry['config'].pop('blockoutFallback', None)
    entry['materialSourceMode'] = mode
    if same_delivery and not switch_mode:
        if 'materialMode' in saved.get('config', {}):
            entry['config']['materialMode'] = saved['config']['materialMode']
        else:
            entry['config'].pop('materialMode', None)
    elif mode == 'blockout':
        entry['config']['materialMode'] = mode
    else:
        entry['config'].pop('materialMode', None)
        entry['config'].pop('blockoutFallback', None)
    if static.get('config', {}).get('materialMode', 'formal') != mode:
        static = planned.get(static_key) or {}
        if static.get('config', {}).get('materialMode', 'formal') != mode:
            static = {}
    def compatible(binding):
        path = material_path(binding[1]) if binding[0] == 'managed' else binding[1]
        # Public skin/eye/rig-added materials are independent of SM appearance.
        blockout = bool(re.search(r'/(?:Blockout/|MI_BO_)', path or '', re.I))
        if mode == 'formal':
            return not blockout
        material = planned.get(binding[1], {}) if binding[0] == 'managed' else {}
        return blockout or bool(material.get('config', {}).get('sourceSlotOwner'))
    def bindings(source):
        rows = {slot: ('external', path) for slot, path in source.get('externalMaterials', {}).items() if path}
        rows.update({slot: ('managed', key) for slot, key in source.get('materials', {}).items() if key})
        return rows
    static_bindings = bindings(static)
    static_bindings = {slot: binding for slot, binding in static_bindings.items() if compatible(binding)}
    # A material's own name is useful when the artist renamed the visible slot.
    def match(slot):
        identity = _slot_identity(slot)
        candidates = {binding for name, binding in static_bindings.items()
                      if _slot_identity(name) == identity or _slot_identity(
                          material_path(binding[1]) if binding[0] == 'managed' else binding[1]) == identity}
        return next(iter(candidates)) if len(candidates) == 1 else None
    original = bindings(entry)
    old = bindings(saved)
    slots = list(handoff.get('slots', []))
    # When only materials change, keep UE-only slots/geometry. A new FBX is the
    # rigger's new delivery and is allowed to remove obsolete slots.
    if same_delivery:
        slots = list(dict.fromkeys(slots + list(saved.get('slotNames', [])) + list(old)))
    explicit = set(handoff.get('explicitSlots', []))
    defaults = monster_face.implicit_slots(entry) if mode == 'formal' else set()
    explicit -= defaults
    entry['materials'], entry['externalMaterials'], entry['unresolvedMaterials'] = {}, {}, []
    entry['adoptStaticMaterials'] = True
    entry['materialBindings'] = []
    additions = []
    roles = entry.get('heroSharedRoles', {})
    for slot in slots:
        keep = same_delivery and not switch_mode and slot not in explicit
        if slot in defaults and monster_face.was_default(saved, slot, saved.get('externalMaterials', {}).get(slot, '')):
            keep = False
        binding = old.get(slot) if keep else None
        origin = 'existing' if binding else ''
        if not binding:
            binding = original.get(slot) if slot in explicit else match(slot)
            origin = 'selected' if slot in explicit and binding else 'static' if binding else ''
        if not binding:
            binding = original.get(slot)
            origin = 'library' if binding else ''
        if binding and origin != 'existing' and slot not in explicit and not compatible(binding):
            binding, origin = None, ''
        if not binding and slot in roles:
            entry['materialBindings'].append({'slot': slot, 'origin': 'shared'})
            continue
        if not binding and slot not in explicit:
            binding = old.get(slot)
            if binding and not compatible(binding):
                binding = None
            origin = 'existing' if binding else ''
        if binding and origin == 'existing':
            owned = _source_material(entry, slot)
            own_path = material_path(owned['key']) or owned['targetPath']
            if binding == ('managed', owned['key']) or (binding[0] == 'external' and binding[1].split('.')[0].casefold() == own_path.split('.')[0].casefold()):
                # Keep our generated MI managed on later sends. Converting
                # it into an external reference would lose FBX edits and
                # report a change on an otherwise identical second send.
                binding = None
        if not binding:
            material = _source_material(entry, slot)
            additions.append(material)
            binding, origin = ('managed', material['key']), 'source'
        destination = 'materials' if binding[0] == 'managed' else 'externalMaterials'
        entry[destination][slot] = binding[1]
        entry['materialBindings'].append({'slot': slot, 'origin': origin,
                                         'path': material['targetPath'] if origin == 'source' else material_path(binding[1]) if binding[0] == 'managed' else binding[1]})
    return additions


def prepare(job, saved_entry, material_path, geometry_matches):
    """Change the send plan only. Callbacks return verified, existing UE receipts."""
    for suit in job['suits']:
        additions = []
        planned_entries = {item['key']: item for item in suit['entries']}
        planned_materials = {item['key']: item for item in suit['entries'] if item.get('kind') == 'material'}
        for entry in list(suit['entries']):
            if entry.get('kind') != 'skeletalMesh' or not entry.get('materialHandoff'):
                continue
            if entry['materialHandoff'].get('version') == 2:
                additions.extend(_prepare_rig(entry, planned_entries, saved_entry, material_path))
                continue
            requested_blockout = entry.get('config', {}).get('materialMode') == 'blockout'
            static_key = entry['key'].replace(':skeletalMesh:', ':staticMesh:')
            planned_static = planned_entries.get(static_key)
            static = saved_entry(static_key, entry['materialHandoff'].get('staticTargetPath'))
            # A new or changed SM must be verified against its current FBX,
            # without importing or saving a production asset during inspection.
            use_planned = bool(planned_static and planned_static.get('sourcePath'))
            if use_planned:
                geometry_source = planned_static
                appearance_source = planned_static
            elif static:
                geometry_source = static
                appearance_source = static
                # Compatibility with callers that supply only a planned receipt.
                if planned_static and static.get('sourceHash') == planned_static.get('sourceHash') and static.get('sourceHash'):
                    use_planned = True
                    appearance_source = planned_static
            else:
                continue
            bindings = dict(appearance_source.get('externalMaterials', {}))
            bindings.update({slot: material_path(key) for slot, key in appearance_source.get('materials', {}).items()})
            bindings = {slot: path for slot, path in bindings.items() if path}
            slots = entry['materialHandoff'].get('slots', [])
            verified_slots = geometry_matches(entry, geometry_source)
            # An explicit Blockout send may reuse verified SM bindings, but an
            # older formal SM receipt must not disable the FBX-colour fallback.
            blockout = requested_blockout or appearance_source.get('config', {}).get('materialMode') == 'blockout'
            original_materials = dict(entry.get('materials', {}))
            original_external = dict(entry.get('externalMaterials', {}))
            entry['materials'] = {}
            entry['externalMaterials'] = {}
            entry['linkMaterialPaths'] = {}
            entry['unresolvedMaterials'] = []
            entry['sharedMaterialSlots'] = []
            entry['heroSharedRoles'] = {}
            entry['adoptStaticMaterials'] = True
            entry['config'].pop('materialMode', None)
            if blockout:
                entry['config']['materialMode'] = 'blockout'
            for slot in slots:
                matches = [name for name in bindings if name in verified_slots.get(slot, [])]
                if len(matches) == 1:
                    material_key = appearance_source.get('materials', {}).get(matches[0]) if use_planned else None
                    if material_key:
                        entry['materials'][slot] = material_key
                    else:
                        entry['externalMaterials'][slot] = bindings[matches[0]]
                elif not blockout and original_materials.get(slot):
                    # 已有明确材质对应不依赖 SM 分区完全相同；这里只禁止猜测借用。
                    entry['materials'][slot] = original_materials[slot]
                elif not blockout and original_external.get(slot):
                    entry['externalMaterials'][slot] = original_external[slot]
                elif blockout:
                    # An extra/renamed slot is not proof of another slot's identity.
                    # Preserve its own FBX colour rather than guessing by array index.
                    planned = planned_materials.get(original_materials.get(slot))
                    if planned and 'blockoutMaterial' in planned.get('config', {}):
                        entry['materials'][slot] = planned['key']
                        continue
                    # Match the suit exporter's string hash for implicit Blockout plans.
                    suffix = hashlib.sha256(slot.encode()).hexdigest()
                    key = entry['key'] + ':blockout:' + suffix[:16] + ':mi'
                    name = 'MI_BO_' + entry['name'] + '_' + suffix[:12]
                    appearance = entry['materialHandoff'].get('appearances', {}).get(slot) or {'color': [1, 1, 1], 'opacity': 1, 'emissive': [0, 0, 0], 'roughness': 1}
                    material = {'key': key, 'kind': 'material', 'name': name, 'partSlot': entry.get('partSlot', ''),
                                'targetPath': entry['materialHandoff']['blockoutRoot'] + '/' + name, 'textures': {},
                                'sourceHash': hashlib.sha256(json.dumps(appearance, sort_keys=True).encode()).hexdigest(),
                                'config': {'version': entry['config'].get('version'), 'family': entry['config'].get('family'),
                                           'parentPath': '/Game/MaterialLibrary/Character/Common/M_Blockout',
                                           'blockoutMaterial': appearance, 'blockoutInstanceVersion': 1}}
                    material['fingerprint'] = hashlib.sha256(json.dumps(material, sort_keys=True).encode()).hexdigest()
                    additions.append(material)
                    entry['materials'][slot] = key
                else:
                    entry['unresolvedMaterials'].append(slot)
        if not job.get('associationSync') and not job.get('linkOnly') and not job.get('removalOnly'):
            additions.extend(monster_face.prepare(suit, saved_entry))
        used = {key for entry in suit['entries'] for key in entry.get('materials', {}).values()}
        suit['entries'] = [entry for entry in suit['entries'] if not (
            entry.get('kind') == 'material' and 'blockoutMaterial' in entry.get('config', {}) and entry['key'] not in used)]
        existing = {entry['key'] for entry in suit['entries']}
        suit['entries'] = [entry for entry in additions if entry['key'] not in existing] + suit['entries']
