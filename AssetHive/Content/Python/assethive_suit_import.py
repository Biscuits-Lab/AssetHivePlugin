"""Editor-only Suit import. Invoked by AssetHive's project-checked TCP dispatcher."""
import hashlib
import json
import math
import os
import re
import traceback
import time
import unreal
import assethive_monster_face as monster_face
from types import SimpleNamespace
from assethive_suit_cache import (desktop_texture_hashes, skeleton_source_bones as _skeleton_source_bones,
                                  source_hashes as _texture_source_hashes)

EAL = unreal.EditorAssetLibrary
MEL = unreal.MaterialEditingLibrary
KEY = 'AssetHive.SuitKey'
STAMP = 'AssetHive.SuitReceipt'
ROOT = '/Game/Characters/Hero/Asset_PJZ/'
WEAPON_ROOT = '/Game/Characters/Weapon_PJZ/'
MONSTER_ROOT = '/Game/Characters/Monster/'
NPC_ROOT = '/Game/Characters/NPC/'
ITEM_ROOT = '/Game/Items/ItemResource/'
INTERACTABLE_ROOT = '/Game/Characters/Interactable/'
# Keep existing associations and jobs from older clients valid.
ITEM_ROOTS = (ITEM_ROOT, INTERACTABLE_ROOT, '/Game/Characters/GameplayItem/')
ITEM_TEMPLATE = '/Game/MaterialLibrary/Character/Common/M_GamePlayItem_VT'
LEGACY_ITEM_TEMPLATE = '/Game/MaterialLibrary/Character/Common/M_GamePlayItem_Base_VT'
ITEM_MASKED_TEMPLATE = '/Game/MaterialLibrary/Character/Common/M_GamePlayItem_Base_Masked_VT'
MONSTER_CLOTH_TEMPLATE = '/Game/MaterialLibrary/Character/Common/M_Char_Monster_ComplexShading'
MONSTER_SKIN_TEMPLATE = '/Game/MaterialLibrary/Character/Common/M_Char_Monster_skin'
TEMPLATE = '/Game/MaterialLibrary/Character/MI_Suit_ComplexShading/'
SHARED_BLOCKOUT_PARENT = '/Game/MaterialLibrary/Character/Common/M_Blockout_AITex'
SHARED_BLOCKOUT_FAMILIES = frozenset(('suit', 'monster', 'npc', 'weapon', 'item'))
SHARED_BLOCKOUT_PARAMETERS = {
	'D': 'Blockout_Basecolor', 'N': 'Blockout_Normal', 'ORM': 'Blockout_ORM', 'A': 'Blockout_Alpha',
}
SUIT_VT_PARENTS = (TEMPLATE + 'MI_Char_Suit_ComplexShading_VT', TEMPLATE + 'MI_Char_Suit_ComplexShading_Masked_VT')
WEAPON_TEMPLATE = '/Game/MaterialLibrary/Weapon/Common/M_Weapon_Slab'
MONSTER_WEAPON_TEMPLATE = '/Game/MaterialLibrary/Weapon/Common/M_Weapon_Monster'


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, ensure_ascii=False).encode('utf-8')).hexdigest()


def load(path):
    if not path:
        return None
    if EAL.does_asset_exist(path):
        return EAL.load_asset(path)
    # Legacy public base materials may gain a variant number during cleanup.
    # Stay inside the exact gender/body folder and accept only one typed match.
    package = path.split('.', 1)[0]
    match = re.fullmatch(ROOT + r'(Male|Female)_(\d{2})/Mesh/SK_\1\2/Materials/MI_\1\2_([A-Za-z]+)', package)
    if not match:
        return None
    directory = package.rsplit('/', 1)[0]
    expected = re.compile(r'MI_' + match[1] + match[2] + '_' + match[3] + r'_?0*1$', re.I)
    matches = {}
    for candidate in EAL.list_assets(directory, recursive=False, include_folder=False):
        name = candidate.rsplit('/', 1)[-1].split('.')[0]
        if expected.fullmatch(name):
            obj = EAL.load_asset(candidate)
            if isinstance(obj, unreal.MaterialInterface):
                matches[obj.get_path_name()] = obj
    return next(iter(matches.values())) if len(matches) == 1 else None


def object_path(obj):
    return obj.get_path_name() if obj else ''


def slot_name(slot):
    # ImportedMaterialSlotName is editor-only, not a Python attribute on StaticMaterial.
    imported = slot.get_editor_property('imported_material_slot_name')
    return str(imported) if imported and str(imported) != 'None' else str(slot.material_slot_name)


def binding_identity(slot, kind):
    # Static FBX reimport can keep the display name while assigning a different
    # imported slot to that index. Never carry the old MI across that change.
    display = str(slot.material_slot_name)
    return (display, slot_name(slot)) if kind == 'staticMesh' else display


def refresh_reimported_sections(mesh):
    """UE can restore the section map after it has built render data in FBX order."""
    kind = unreal.StaticMeshEditorSubsystem
    editor = unreal.get_editor_subsystem(kind) or unreal.get_default_object(kind)
    count = len(mesh.get_editor_property('static_materials'))
    for lod in range(editor.get_lod_count(mesh)):
        for section in range(mesh.get_num_sections(lod)):
            index = editor.get_lod_material_slot(mesh, lod, section)
            if not 0 <= index < count:
                raise RuntimeError(f'LOD{lod} 分区 {section} 的材质槽无效，未保存模型')
            if index != section:
                # Reapply one existing binding to trigger PostEditChange for
                # the whole mesh, retaining slot order and artist overrides.
                editor.set_lod_material_slot(mesh, index, lod, section)
                return


def mapped_slot_name(name, entry, slot_count=None):
    """Map only unambiguous FBX slots, including an unnamed single Item slot."""
    names = set(entry.get('materials', {})) | set(entry.get('externalMaterials', {}))
    if name in names:
        return name
    config = entry.get('config', {})
    if (name == 'WorldGridMaterial' and slot_count == 1 and names == {'__DEFAULT'}
            and entry.get('kind') == 'staticMesh' and config.get('family') == 'item'
            and config.get('itemMaterialVersion') and not config.get('deferMaterials')
            and config.get('materialMode') != 'blockout'
            and bool(entry.get('materials')) != bool(entry.get('externalMaterials'))):
        return '__DEFAULT'
    matches = [source for source in names if re.sub(r'[.\s]', '_', source).casefold() == name.casefold()]
    return matches[0] if len(matches) == 1 else name


def unused_static_material_slot(obj, slot):
    """FBX reimport can retain old slots that no LOD0 triangle references."""
    catalog = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
    if not catalog or not hasattr(catalog, 'get_static_material_geometry'):
        return False
    try:
        geometry = json.loads(catalog.get_static_material_geometry(obj))
        used = {name.casefold() for name in geometry}
        names = {str(slot.material_slot_name).casefold(), slot_name(slot).casefold()}
        return bool(used) and not names.intersection(used)
    except Exception:
        return False


def receipt(obj, previous=None):
    try:
        saved = json.loads(EAL.get_metadata_tag(obj, STAMP) or '{}')
    except ValueError:
        saved = {}
    if previous and previous.get('linkOnly') and same_ue_package(previous.get('path'), object_path(obj)):
        # The asset carries the consumed link revision across workspaces. A
        # fresh checkout has no Saved registry and must not resurrect that link.
        if previous.get('linkRevision') and saved.get('linkRevision') == previous['linkRevision']:
            return saved
        return previous
    return saved


def same_entry_content(saved, entry):
    """Local source locations are transport details, never resource identity."""
    if not saved or saved.get('key') != entry.get('key') or saved.get('kind') != entry.get('kind'):
        return False
    def config(value):
        result = dict(value or {})
        if 'lodSources' in result:
            result['lodSources'] = [{k: v for k, v in lod.items() if k != 'sourcePath' or not lod.get('sourceHash')}
                                    for lod in result['lodSources']]
        if result.get('skinLodSource', {}).get('sourceHash'):
            result['skinLodSource'] = {k: v for k, v in result['skinLodSource'].items() if k != 'sourcePath'}
        return result
    return (bool(saved.get('sourceHash') or saved.get('fingerprint'))
            and config(saved.get('config')) == config(entry.get('config'))
            and set(saved.get('publicMaterialExclusions', [])) == set(entry.get('publicMaterialExclusions', []))
            and all(saved.get(field) == entry.get(field) for field in
                    ('sourceHash', 'skeletonPath', 'materials', 'externalMaterials', 'textures', 'heroSharedRoles')))


def shared_weapon_matches(obj, entry, records, planned):
    """Reuse an identical static weapon without transferring its UE ownership."""
    import assethive_association_sync
    import assethive_content_compare
    from types import SimpleNamespace
    api = SimpleNamespace(**globals())
    try:
        if not assethive_association_sync.same_source_weapon(entry, obj, api):
            return False
        saved = receipt(obj)
        # Source hash and successful import settings are independent of the
        # consuming character. Binding identity is checked against live slots.
        comparable = {**entry, 'key': saved.get('key')}
        for field in ('materials', 'externalMaterials'):
            comparable[field] = saved.get(field)
        if not same_entry_content(saved, comparable):
            return False
        if assethive_content_compare.mesh_material_changes(obj, entry, records, planned, api):
            return False
        if lod_reset_pending(obj, entry):
            return False
        report = lod_policy_report(obj, entry) or {}
        return not (report.get('pending') or report.get('missingManual'))
    except Exception:
        return False


def legacy_fbx_reimport_required(obj, entry):
    """Old Interchange success receipts did not prove any mesh was imported."""
    if not obj or entry.get('kind') != 'staticMesh' or not entry.get('sourcePath', '').lower().endswith('.fbx'):
        return False
    try:
        data = obj.get_editor_property('asset_import_data')
        return data and str(data.get_class().get_name()) == 'InterchangeAssetImportData'
    except (AttributeError, RuntimeError):
        return False


def mismatched_pose_bone(job, mesh, entry):
    """A disabled checkbox alone is not a reason to reimport a linked mesh."""
    pose = entry.get('t0LocalPose')
    if (not pose or not entry.get('useT0AsRefPose') or job.get('associationSync') or job.get('linkOnly')):
        return ''
    data = mesh.get_editor_property('asset_import_data')
    if not isinstance(data, unreal.FbxSkeletalMeshImportData) or data.get_editor_property('use_t0_as_ref_pose'):
        return ''
    # Custom import transforms can intentionally offset the root or scale the mesh.
    if (data.get_editor_property('import_uniform_scale') != 1.0
            or any(data.get_editor_property('import_translation').to_tuple())
            or any(data.get_editor_property('import_rotation').to_tuple())):
        return ''
    component = unreal.SkeletalMeshComponent()
    try:
        component.set_skeletal_mesh_asset(mesh)
        for name, sample in pose.items():
            bone = imported_bone_name(name)
            index = component.get_bone_index(bone)
            if index < 0 or str(component.get_parent_bone(bone)).lower() != (imported_bone_name(sample[0]) or 'none'):
                continue
            actual = component.get_ref_pose_transform(index)
            if math.dist(actual.translation.to_tuple(), sample[1:4]) > 0.05:
                return name
            if sample[0]:
                # q and -q are the same rotation. Ignore FBX rounding below 0.15 degrees.
                q = sample[4:]
                dot = sum(a*b for a, b in zip(actual.rotation.to_tuple(), q))
                if abs(dot) < math.cos(math.radians(0.15) / 2) * math.hypot(*q):
                    return name
        return ''
    finally:
        component.set_skeletal_mesh_asset(None)


def same_mesh_source(saved, entry):
    """Appearance and LOD changes do not require importing base geometry again."""
    if entry.get('kind') not in ('staticMesh', 'skeletalMesh'):
        return False
    if not saved.get('sourceHash') or saved['sourceHash'] != entry.get('sourceHash'):
        return False
    if saved.get('skeletonPath') != entry.get('skeletonPath'):
        return False
    independent = {'lodSources', 'lodImportVersion', 'lodPolicy', 'lodReductionProfile', 'skinLodSource',
                   'lodReset', 'lodResetBaseCount', 'ignoreEmbeddedLods',
                   'materialMode', 'blockoutFallback', 'itemMaterialVersion', 'deferMaterials'}
    return ({key: value for key, value in saved.get('config', {}).items() if key not in independent}
            == {key: value for key, value in entry.get('config', {}).items() if key not in independent})


def private_root_repair(mesh, entry, bone):
    """Limit Skeleton writes to the same bad root on a proven single-mesh rig."""
    if (entry['config'].get('skeletonOverride') or entry['t0LocalPose'].get(bone) != ['', 0, 0, 0]
            or not entry.get('targetBones')):
        return False
    if entry.get('linkedSkeletonPath'):
        # Automatic association also links a mesh to its own original rig.
        # Require the embedded creation receipt and unchanged canonical paths.
        created = receipt(mesh)
        if (not owned_skeleton_entry(created) or created.get('config', {}).get('skeletonOverride')
                or created.get('linkedSkeletonPath') or created.get('key') != entry['key']
                or str(EAL.get_metadata_tag(mesh, KEY)) != entry['key']
                or not all(same_ue_package(path, object_path(mesh)) for path in (
                    created.get('targetPath'), entry.get('associationCanonicalPath'),
                    entry.get('associationExistingPath'), entry.get('targetPath')))
                or not all(same_ue_package(path, entry['skeletonPath']) for path in (
                    created.get('skeletonPath'), entry.get('linkedCanonicalSkeletonPath'), entry['linkedSkeletonPath']))):
            return False
    elif not owned_skeleton_entry(entry):
        return False
    skeleton = mesh.get_editor_property('skeleton')
    if (not skeleton or not same_ue_package(object_path(skeleton), entry['skeletonPath'])
            or str(EAL.get_metadata_tag(skeleton, KEY)) != entry['key'] + ':skeleton'):
        return False
    # Updating the Skeleton replaces its entire reference pose. Never do this
    # with extra bones, other dependents, or uncommitted editor changes.
    target = {b['name']: b['parent'] for b in entry['targetBones']}
    if target.get(bone) != '' or target != {b['name']: b['parent'] for b in entry['bones']}:
        return False
    references = EAL.find_package_referencers_for_asset(entry['skeletonPath'], load_assets_to_confirm=False)
    if len(references) != 1 or not same_ue_package(str(references[0]), object_path(mesh)):
        return False
    root = skeleton.get_reference_pose().get_ref_bone_pose(bone)
    if math.hypot(*root.translation.to_tuple()) <= 0.05:
        return False
    if skeleton.get_outer() in unreal.EditorLoadingAndSavingUtils.get_dirty_content_packages():
        raise RuntimeError('独立骨架有未保存的修改，请先保存后再检查参考姿势。')
    check_skeleton_extension_source_control(entry, pose_repair=True)
    return True


def missing_owned_weapon_rig(entry, linked_path, mesh):
    """A stale automatic link cannot turn a missing private rig into a required shared rig."""
    config = entry.get('config', {})
    if (entry.get('kind') != 'skeletalMesh' or config.get('family') not in ('monster', 'npc')
            or not config.get('ownSkeleton') or config.get('skeletonOverride')):
        return False
    directory, _, name = entry.get('targetPath', '').rpartition('/')
    if not name.startswith('SK_WP_') or not directory.startswith('/Game/'):
        return False
    expected = directory + '/SKEL_' + name[3:]
    if not same_ue_package(linked_path, expected) or not same_ue_package(entry.get('skeletonPath'), expected):
        return False
    if mesh and (not isinstance(mesh, unreal.SkeletalMesh) or mesh.get_editor_property('skeleton')):
        return False
    return not EAL.does_asset_exist(expected)


def preserve_existing_character_layout(entry, previous, resolved_path=None):
    """New Monster/NPC directory rules apply to new assets, not implicit moves."""
    if entry.get('ownerRename'):
        return  # An explicit whole-asset rename overrides only this owner's old location.
    if entry.get('monsterWeaponNamingVersion') == 1 and not previous.get('associationCanonicalPath'):
        old = previous.get('targetPath', '')
        directory, _, name = old.rpartition('/')
        corrected = re.sub(r'^(MI|T)_(?!WP_)', r'\1_WP_', name)
        if old and corrected != name and directory + '/' + corrected == entry.get('targetPath'):
            return
    # A receipt may outlive its linked object (or point at another resource).
    # Keep the layout of the object we resolved, never move a different object
    # into the old association just because its canonical name matches.
    if (resolved_path and previous.get('associationExistingPath')
            and not same_ue_package(resolved_path, previous['associationExistingPath'])):
        return
    associated = (previous.get('associationCanonicalPath'), previous.get('associationExistingPath'))
    if all(associated) and any(same_ue_package(entry.get(field), saved) for field in ('targetPath', 'weaponPreviousPath', 'familyCanonicalPath') for saved in associated):
        entry['associationCanonicalPath'] = previous['associationCanonicalPath']
        entry['associationExistingPath'] = previous['associationExistingPath']
        entry['targetPath'] = previous['associationExistingPath']
        if entry['kind'] == 'skeletalMesh' and not entry.get('config', {}).get('skeletonOverride'):
            # A location-only link need not contain rig information. The resolved
            # mesh can already use a shared skeleton outside the weapon folder.
            mesh = load(resolved_path) if resolved_path else None
            skeleton = mesh.get_editor_property('skeleton') if isinstance(mesh, getattr(unreal, 'SkeletalMesh', ())) else None
            physics = mesh.get_editor_property('physics_asset') if skeleton else None
            if skeleton:
                entry['linkedCanonicalSkeletonPath'] = entry.get('skeletonPath', '')
                entry['skeletonPath'] = entry['linkedSkeletonPath'] = object_path(skeleton).split('.', 1)[0]
            else:
                linked = previous.get('linkedSkeletonPath') or previous.get('skeletonPath', entry.get('skeletonPath'))
                if missing_owned_weapon_rig(entry, linked, mesh):
                    return  # Keep normal helper validation and creation at the canonical target.
                entry['skeletonPath'] = linked
            entry['config'] = {**entry['config'], 'ownSkeleton': False, 'createPhysicsAsset': False,
                               'physicsAssetPath': object_path(physics).split('.', 1)[0] if skeleton else previous.get('config', {}).get('physicsAssetPath', '')}
            skeleton = skeleton or load(entry['skeletonPath'])
            if skeleton:
                entry['targetBones'] = json.loads(unreal.AssetHiveModelCatalogLibrary.get_link_skeleton_bones(skeleton))
        return
    if entry.get('config', {}).get('family') not in ('monster', 'npc'):
        return
    def normalized(path):
        value = str(path or '').split('.')[0].lower()
        value = value.replace('/weapon/mesh/', '/weapon/').replace('/skeletalmesh/', '/')
        for prefix in ('sk', 'sm', 'skel', 'mi', 't'):
            value = value.replace('/' + prefix + '_wp_', '/' + prefix + '_')
        return value
    old, new = previous.get('targetPath'), entry.get('targetPath')
    if not old or old == new or normalized(old) != normalized(new):
        return
    entry['targetPath'] = old
    if previous.get('name'):
        entry['name'] = previous['name']
    if not entry.get('config', {}).get('skeletonOverride'):
        old_skeleton = previous.get('skeletonPath')
        if old_skeleton and normalized(old_skeleton) == normalized(entry.get('skeletonPath')):
            entry['skeletonPath'] = old_skeleton
    old_physics = previous.get('config', {}).get('physicsAssetPath')
    if old_physics and normalized(old_physics) == normalized(entry.get('config', {}).get('physicsAssetPath')):
        entry['config']['physicsAssetPath'] = old_physics


def legacy_blockout_key_matches(entry, old_key, saved):
    selected = entry.get('legacyBlockoutKey')
    shared = re.fullmatch(r'([^:]+):blockout:([a-f0-9]{16}):mi', entry.get('key', ''))
    old = re.fullmatch(r'([^:]+):(?:staticMesh|skeletalMesh):.+:blockout:([a-f0-9]{12}|[a-f0-9]{16}):mi', old_key or '')
    if (selected == old_key and shared and old and shared[1] == old[1] and shared[2].startswith(old[2])
            and entry.get('kind') == saved.get('kind') == 'material'
            and 'blockoutMaterial' in entry.get('config', {}) and 'blockoutMaterial' in saved.get('config', {})):
        return True
    """同一主体同一槽的旧 12 位标识升级，保持 UE 材质对象及引用。"""
    current = re.fullmatch(r'(.+:blockout:)([a-f0-9]{16}):mi', entry.get('key', ''))
    previous = re.fullmatch(r'(.+:blockout:)([a-f0-9]{12}):mi', old_key or '')
    return bool(current and previous and current[1] == previous[1] and current[2].startswith(previous[2])
                and entry.get('kind') == saved.get('kind') == 'material'
                and 'blockoutMaterial' in entry.get('config', {}) and 'blockoutMaterial' in saved.get('config', {})
                and saved.get('name') == entry.get('name') and saved.get('targetPath')
                and same_ue_package(saved['targetPath'], entry.get('targetPath')))


def legacy_blockout_mesh_key_matches(entry, old_key, saved):
    """Older imports included _Blockout in the part token, not the stage key."""
    current = re.fullmatch(r'([^:]+):staticMesh:([^:]+):blockout', entry.get('key', ''))
    return bool(current and old_key in (f'{current[1]}:staticMesh:{current[2]}blockout',
                                        f'{current[1]}:staticMesh:{current[2]}blockout:blockout')
                and entry.get('kind') == saved.get('kind') == 'staticMesh'
                and entry.get('config', {}).get('materialMode') == 'blockout'
                and saved.get('config', {}).get('materialMode') == 'blockout'
                and saved.get('name') == entry.get('name')
                and re.search(r'_Blockout$', entry.get('name', ''), re.I)
                and saved.get('targetPath')
                and same_ue_package(saved['targetPath'], entry.get('targetPath')))


def legacy_export_matches(entry, old_key, saved):
    """Match only the same exported resource after its AssetHive owner ID changed."""
    if legacy_blockout_key_matches(entry, old_key, saved):
        return True
    if legacy_blockout_mesh_key_matches(entry, old_key, saved):
        return True
    # The stage suffix was added to static mesh identities after older
    # Blockout imports. Accept only this same owner's same part and object,
    # with existing Blockout evidence; never reinterpret a formal mesh.
    if (old_key and entry.get('kind') == saved.get('kind') == 'staticMesh'
            and entry.get('key') == old_key + ':blockout'
            and entry.get('config', {}).get('materialMode') == 'blockout'
            and (saved.get('config', {}).get('materialMode') == 'blockout'
                 or re.search(r'_Blockout(?:\.|$)', saved.get('targetPath', ''), re.I))
            and saved.get('targetPath')
            and same_ue_package(saved['targetPath'], entry.get('targetPath'))):
        return True
    if not old_key or ':' not in old_key or ':' not in entry.get('key', ''):
        return False
    return (old_key.split(':', 1)[1] == entry['key'].split(':', 1)[1]
            and saved.get('kind') == entry.get('kind')
            and saved.get('name') == entry.get('name')
            and bool(saved.get('targetPath'))
            and same_ue_package(saved['targetPath'], entry.get('targetPath')))


def reassociated_receipt(saved, old_key, new_key):
    """Only replace owner identities, preserving UE's last applied values."""
    previous = old_key.split(':', 1)[0] + ':'
    current = new_key.split(':', 1)[0] + ':'
    result = dict(saved)
    for field in ('textures', 'materials'):
        if field in saved:
            result[field] = {slot: current + key[len(previous):] if key.startswith(previous) else key
                             for slot, key in saved[field].items()}
    return result


def save(obj, entry):
    previous = {tag: str(EAL.get_metadata_tag(obj, tag) or '') for tag in (KEY, STAMP)}
    EAL.set_metadata_tag(obj, KEY, entry['key'])
    EAL.set_metadata_tag(obj, STAMP, json.dumps(entry, ensure_ascii=False))
    try:
        if not EAL.save_loaded_asset(obj, only_if_is_dirty=False):
            raise RuntimeError('UE 资源保存失败：' + object_path(obj) + '；请检查该文件的 P4 状态后重新发送。')
    except Exception:
        # A failed disk save is never a successful import baseline in memory.
        for tag, value in previous.items():
            if value: EAL.set_metadata_tag(obj, tag, value)
            else: EAL.remove_metadata_tag(obj, tag)
        raise


def ensure_job_saved(rows, resolved, entries):
    """Save only resources handled by this send, including late material edits."""
    utility = getattr(unreal, 'EditorLoadingAndSavingUtils', None)
    if not utility:
        raise RuntimeError('无法核验 UE 保存状态，请更新 UE 插件后重试。')
    def dirty_paths():
        return {package.get_path_name().split('.', 1)[0] for package in utility.get_dirty_content_packages()}
    handled = [(row, resolved[row['key']]) for row in rows
               if row['status'] in ('success', 'unchanged') and resolved.get(row['key'])
               and not (row.get('preserveExistingMaterial') and not row.get('newTextureBindings'))]
    def fail(row, obj, reason):
        row.update(status='failed', message='UE 资源未保存：' + object_path(obj)
                   + '；请检查此文件的 P4 签出状态后重新发送。' + str(reason))
    # Saving a later material/mesh can dirty an earlier resource. Rescan the
    # job's packages after each pass; never save unrelated artist work.
    for _ in range(3):
        dirty = dirty_paths()
        pending = [(row, obj) for row, obj in handled if row['status'] != 'failed'
                   and object_path(obj).split('.', 1)[0] in dirty]
        if not pending:
            break
        for row, obj in pending:
            try:
                if not EAL.save_loaded_asset(obj, only_if_is_dirty=False):
                    raise RuntimeError('保存未成功')
                if object_path(obj).split('.', 1)[0] in dirty_paths():
                    raise RuntimeError('资源仍有未保存改动')
            except Exception as error:
                fail(row, obj, error)
    dirty = dirty_paths()
    for row, obj in handled:
        if row['status'] != 'failed' and object_path(obj).split('.', 1)[0] in dirty:
            fail(row, obj, '保存其他资源后再次产生未保存改动')
    failed = {row['key'] for row in rows if row['status'] == 'failed'}
    # A mesh cannot be reported complete when its newly assigned material failed.
    changed = True
    while changed:
        changed = False
        for row in rows:
            entry = entries.get(row['key'], {})
            dependencies = set(row.get('effectiveDependencies', list(entry.get('materials', {}).values()) + list(entry.get('textures', {}).values())))
            if row['status'] in ('success', 'unchanged') and dependencies & failed:
                row.update(status='failed', message='依赖资源未保存：' + '、'.join(sorted(dependencies & failed)) + '。请先处理对应的保存失败项，再重新发送。')
                failed.add(row['key'])
                changed = True


def check_existing_mesh_slots(obj, entry, previous):
    """Reusing a mesh must validate its actual slots, not only the old receipt."""
    if entry.get('kind') != 'skeletalMesh' or not same_mesh_source(receipt(obj, previous), entry):
        return
    config = entry.get('config', {})
    if entry.get('materialHandoff', {}).get('version') == 2:
        return  # The name-based handoff already includes unchanged UE-only slots.
    if config.get('materialMode') == 'blockout' and config.get('blockoutFallback') or config.get('deferMaterials'):
        return
    known = set(entry.get('materials', {})) | set(entry.get('externalMaterials', {}))
    extra = sorted({mapped_slot_name(slot_name(slot), entry) for slot in obj.get_editor_property('materials')} - known)
    if extra:
        entry['unresolvedMaterials'] = sorted(set(entry.get('unresolvedMaterials', [])) | set(extra))
        raise RuntimeError('UE 模型另有材质槽：' + '、'.join(extra) + '。请在下方选择对应材质；确认是布料代理体时选择“辅助面片”。本次会保留模型几何。')


def skeleton_submission_warnings(entry, cache):
    """A read-only dependency warning even when the FBX adds no bones."""
    path = entry.get('skeletonPath', '').split('.', 1)[0]
    if not path.startswith('/Game/') or owned_skeleton_entry(entry):
        return []
    if path in cache:
        return cache[path]
    warnings = []
    cache[path] = warnings
    control = getattr(unreal, 'SourceControl', None)
    if not control or not control.is_enabled():
        return warnings
    try:
        if not control.is_available():
            raise RuntimeError('P4 未连接')
        filename = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()), path[len('/Game/'):] + '.uasset')
        states = control.query_file_states([filename], silent=True, use_source_control_state_cache=False)
        if len(states) != 1 or not getattr(states[0], 'is_valid', False):
            raise RuntimeError('无法读取版本状态')
        state = states[0]
        if getattr(state, 'is_source_controlled', False) and not getattr(state, 'is_added', False) and not state.is_current:
            warnings.append('提交前需要更新公共骨架：' + path + '。请保存并关闭 UE，在 P4 获取这个文件的最新版本，再打开 UE 重新检查；无需重新绑定。')
        elif getattr(state, 'is_conflicted', False) or getattr(state, 'is_deleted', False):
            warnings.append('公共骨架存在冲突或待删除：' + path + '。请先让 TA 处理此文件的 P4 状态，再提交。')
    except Exception as error:
        warnings.append('公共骨架版本尚未核对：' + path + '。请确认 P4 已登录后重新检查。' + str(error))
    return warnings


def registry_path():
    return os.path.join(unreal.Paths.project_saved_dir(), 'AssetHive', 'SuitImports.json')


_status_cache = None


def _registry_stamp(path):
    if not path:
        return None
    try:
        info = os.stat(path)
    except FileNotFoundError:
        return (str(path), None)
    return (str(path), info.st_mtime_ns, info.st_size, info.st_ino)


def read_registry(status_only=False):
    global _status_cache
    import assethive_link_only
    path = registry_path()
    if status_only:
        # Only suit_status uses the read-only snapshot. Send/association jobs mutate
        # records and must always get their own freshly parsed dictionaries.
        paths = (path, assethive_link_only.shared_store_path(), assethive_link_only.store_path())
        stamp = tuple(map(_registry_stamp, paths))
        if _status_cache and _status_cache[0] == stamp:
            return _status_cache[1]
    records = {}
    if os.path.isfile(path):
        with open(path, encoding='utf-8') as source:
            records.update(json.load(source))
    for key, linked in assethive_link_only.read_links().items():
        revision = linked.get('linkRevision') or digest(linked)
        # A newly verified association supersedes old imports/UObject
        # stamps. A later send consumes that revision and becomes current.
        if records.get(key, {}).get('linkRevision') != revision:
            records[key] = {**linked, 'linkRevision': revision}
    # Bone arrays belong to this inspection, not the persistent identity receipt.
    # Old versions stored both full hierarchies on every mesh and rewrote them
    # after each imported resource. Drop only these derived validation fields.
    for record in records.values():
        record.pop('bones', None)
        record.pop('targetBones', None)
    if status_only:
        if tuple(map(_registry_stamp, paths)) != stamp:
            raise RuntimeError('UE 关联记录正在更新，资源状态暂未核验')
        _status_cache = stamp, records
    return records


def registry_for_send(job, replacement_keys=()):
    """Recover missing channel history after a checkout, never replace an import or a manual association."""
    records = read_registry()
    library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
    if job.get('associationSync') or not hasattr(library, 'query_character_status_assets'):
        return records

    candidates = {}
    for suit in job.get('suits', []):
        for entry in suit['entries']:
            key = entry['key']
            if entry['kind'] == 'material' and (job.get('preserveExistingMaterials') or job.get('removals')):
                candidates[key] = (suit['assetId'], 'material', records.get(key, {}).get('path') or entry.get('targetPath'))
    for item in job.get('removals', []):
        # A fresh P4 workspace has the stamped mesh and instances but no Saved
        # registry. Only recover keys derived from actual slots in this check.
        if (item.get('kind') == 'material' and item['key'] in replacement_keys
                and item.get('eventId') == 'replace-shared-blockout'):
            candidates[item['key']] = (item['assetId'], 'material', item['path'])
        if (item.get('kind') == 'texture' and item.get('eventId') and not item.get('shared')
                and item.get('sourceHash') and item.get('sourceName') and item.get('channel')):
            candidates[item['key']] = (item['assetId'], 'texture', item['path'])

    # Only an empty location link or a missing local cache may be filled in.
    # A stale hash, channel map, shared owner or a different path stays protected.
    pending = {}
    for key, (owner, kind, path) in candidates.items():
        old = records.get(key, {})
        if old and not (old.get('pathOnly') and old.get('linkOnly') and old.get('key') == key
                        and old.get('assetId') == owner and old.get('kind') == kind
                        and same_ue_package(old.get('path'), path)
                        and not any(field in old for field in ('textures', 'appliedMaterial', 'sourceHash', 'sourcePath',
                                                             'channel', 'fingerprint', 'preservedMaterialOwner',
                                                             'sharedReferenceKeys', 'sharedMeshOwner'))):
            continue
        if owner and path and key.startswith(owner + ':') and (old or job.get('removals')):
            pending[key] = (owner, kind, path)
    if not pending:
        return records
    snapshot = json.loads(library.query_character_status_assets(list(pending), []))
    if snapshot.get('error'):
        return records
    matches = {}
    for row in snapshot['assets']:
        matches.setdefault(row['key'], []).append(row['path'])
    for key, (owner, kind, path) in pending.items():
        paths = matches.get(key, [])
        if len(paths) != 1 or not same_ue_package(paths[0], path):
            continue
        obj = load(path)
        if not obj or str(EAL.get_metadata_tag(obj, KEY)) != key:
            continue
        stamp = receipt(obj)
        if kind == 'material' and ('textures' not in stamp or 'appliedMaterial' not in stamp):
            continue
        if (stamp.get('key') == key and stamp.get('kind') == kind and stamp.get('assetId', owner) == owner
                and same_ue_package(stamp.get('targetPath'), path) and same_ue_package(object_path(obj), path)
                and not stamp.get('preservedMaterialOwner') and not stamp.get('sharedMeshOwner')
                and not (set(stamp.get('sharedReferenceKeys', [])) - {key})):
            records[key] = {**stamp, 'assetId': owner, 'path': object_path(obj), **records.get(key, {})}
    return records


def preserved_material_values(obj, previous, additions, resolved):
    """Only the parameters just written and read back become new binding evidence."""
    applied = receipt(obj, previous).get('appliedMaterial', {})
    if not additions:
        return applied
    textures = dict(applied.get('textures', {}))
    for channel, binding in additions.items():
        actual = MEL.get_material_instance_texture_parameter_value(obj, binding['parameter'])
        if not actual or not same_ue_package(object_path(actual), object_path(resolved.get(binding['key']))):
            raise RuntimeError('新增贴图参数未生效：' + binding['parameter'])
        textures[channel] = object_path(actual)
    return {**applied, 'textures': textures}


def write_registry(records):
    path = registry_path()
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + '.tmp', 'w', encoding='utf-8') as output:
        json.dump(records, output, ensure_ascii=False)
    os.replace(path + '.tmp', path)


def identity_candidates(registry, wanted):
    # The native tag index includes all saved matches, including duplicates.
    # Also look at unsaved packages, which have no on-disk tag yet.
    query = getattr(getattr(unreal, 'AssetHiveModelCatalogLibrary', None), 'query_character_status_assets', None)
    dirty = getattr(getattr(unreal, 'EditorLoadingAndSavingUtils', None), 'get_dirty_content_packages', None)
    if query and dirty:
        snapshot = json.loads(query(list(wanted), []))
        if snapshot.get('error'):
            raise RuntimeError(snapshot['error'])
        for row in snapshot['assets']:
            if row['key'] in wanted and row['path'].startswith('/Game/'):
                yield row['key'], load(row['path'])
        def pending():
            for package in dirty() or []:
                name = package.get_path_name()
                if name.startswith('/Game/'):
                    yield from registry.get_assets_by_package_name(name) or []
        candidates = pending()
    else:
        candidates = registry.get_assets_by_path('/Game', recursive=True)
    for data in candidates:
        key = str(data.get_tag_value(KEY) or '')
        if key in wanted and not data.is_redirector():
            yield key, data.get_asset()


def owned_objects(keys):
    """Read registry identity tags; only load matches, including moved/duplicated objects."""
    result = {key: [] for key in keys}
    if not keys:
        return result
    registry = unreal.AssetRegistryHelpers.get_asset_registry()
    for key, obj in identity_candidates(registry, result):
        # Registry tags may lag a move/delete/ownership change. Only live
        # objects with the requested identity count, once per UE package.
        if obj and str(EAL.get_metadata_tag(obj, KEY) or '') == key:
            if not any(same_ue_package(object_path(obj), object_path(other)) for other in result[key]):
                result[key].append(obj)
    return result


def blockout_stage_receipt(obj, previous):
	"""A location-only auto-link must not hide a verified stage on the second probe."""
	if (previous.get('pathOnly') and previous.get('linkOnly') and not previous.get('sourceHash')
			and same_ue_package(previous.get('path'), object_path(obj))
			and previous.get('key') == str(EAL.get_metadata_tag(obj, KEY) or '')):
		stamp = receipt(obj)
		if stamp.get('kind') == 'staticMesh' and stamp.get('key') == previous['key']:
			return stamp
	return receipt(obj, previous)


def confirmed_identity_target(entry, previous):
    """A verified location link remains authoritative when a copy keeps its tag.

    An ordinary last-send path is not an explicit choice between duplicates.
    Never delete, retag, merge, or update the other copies here.
    """
    if (previous.get('key') != entry['key'] or previous.get('kind') != entry['kind']
            or not previous.get('linkRevision') or not previous.get('associationCanonicalPath')
            or not previous.get('associationExistingPath')
            or not same_ue_package(previous.get('path'), previous['associationExistingPath'])):
        return None
    if not entry.get('ownerRename') and not any(same_ue_package(entry.get('targetPath'), previous[field])
            for field in ('associationCanonicalPath', 'associationExistingPath')):
        return None
    selected = load(previous['associationExistingPath'])
    if not selected:
        return None
    owner = str(EAL.get_metadata_tag(selected, KEY) or '')
    if owner != entry['key'] and not (not owner and previous.get('linkOnly')):
        return None
    return selected


def material_parameters(parent, entry=None):
    mapping = base_material_parameters(parent, entry)
    if entry and 'ShadingMask' in entry.get('textures', {}):
        names = [str(name) for name in MEL.get_texture_parameter_names(parent)]
        parameter = 'Shading Mask_VT' if entry.get('config', {}).get('virtualTexture', True) else 'Shading Mask'
        if parameter not in names:
            raise RuntimeError('当前母材质不支持 ShadingMask 参数：' + parameter + '；' + parent.get_path_name())
        mapping['ShadingMask'] = parameter
    return mapping


def base_material_parameters(parent, entry=None):
    names = [str(name) for name in MEL.get_texture_parameter_names(parent)]
    if entry and entry.get('config', {}).get('materialRole') == 'monsterEye':
        return {channel: name for channel, name in monster_face.EYE_PARAMETERS.items() if name in names}
    # Existing-material updates resolve the active parent's parameters without an entry.
    if (entry and entry.get('config', {}).get('materialRole') == 'sharedBlockout'
            or not entry and set(SHARED_BLOCKOUT_PARAMETERS.values()).issubset(names)):
        return {channel: name for channel, name in SHARED_BLOCKOUT_PARAMETERS.items() if name in names}
    if entry and item_material_entry(entry):
        mapping = {'D': 'Diffuse_VT', 'N': 'Normal_VT', 'ORM': 'ORM_VT', 'E': 'Emissive_Tex_VT', 'A': 'OpacityMasked_VT'}
        return {channel: name for channel, name in mapping.items() if name in names}
    if entry and entry.get('config', {}).get('materialRole', '').startswith('hero_'):
        role = entry['config']['materialRole']
        mapping = ({'D': 'VT_DiffuseColor', 'Opacity': 'VT_Alpha', 'Root': 'VT_Root', 'ID': 'VT_Unique_Hair_ID', 'Height': 'VT_Depth', 'Tangent': 'VT_FlowMap'}
                   if role in ('hero_hair', 'hero_eyebrow') else
                   {'D': 'IrisColorTex', 'N': 'ScleraNormal', 'Height': 'IrisHeight', 'E': 'IrisEmissiveColorTex'} if role == 'hero_eye' else
                   {'D': 'Diffuse_VT', 'N': 'Normal_VT', 'ORM': 'ORM_VT', 'Opacity': 'OpacityMasked_VT', 'E': 'Emissive_VT', 'Scatter': 'SSS_VT'})
        return {channel: name for channel, name in mapping.items() if name in names}
    # Verified against Zion M_Char_Suit_ComplexShading via the editor, not guessed from texture order.
    role = entry.get('config', {}).get('materialRole') if entry else ''
    mapping = ({'D': 'Diffuse', 'N': 'Normal', 'ORM': 'ORM', 'A': 'OpacityMasked', 'E': 'Emissive'}
               if entry and weapon_material_entry(entry) and not entry.get('config', {}).get('virtualTexture', False) else
               {'D': 'Diffuse_VT', 'N': 'Normal_VT', 'ORM': 'ORM_VT', 'A': 'OpacityMasked_VT', 'E': 'Emissive_VT'}
               if role == 'monsterSkin' else
               {'D': 'VT_Diffuse', 'N': 'VT_Normal', 'ORM': 'VT_ORM', 'A': 'VT_OpacityMasked', 'E': 'VT_Emissive'})
    return {channel: name if name in names else channel for channel, name in mapping.items() if name in names or channel in names}


def weapon_entry(entry):
    return entry.get('config', {}).get('family') == 'weapon'


def weapon_static_peer(entry, path):
    """Only compare the exact other prefix in this folder, including the stage and weapon side."""
    if entry.get('kind') != 'staticMesh':
        return ''
    directory, _, name = path.split('.', 1)[0].rpartition('/')
    if not weapon_entry(entry) and not (entry.get('config', {}).get('family') in ('monster', 'npc')
                                       and ('/weapon/' in (directory + '/').casefold() or '_wp_' in name.casefold())):
        return ''
    prefix, _, stem = name.partition('_')
    other = {'sm': 'SK', 'sk': 'SM'}.get(prefix.casefold())
    return directory + '/' + other + '_' + stem if other and stem else ''


def check_weapon_static_target(entry, row, obj, previous, planned_statics):
    path = entry['targetPath'].split('.', 1)[0]
    peer = weapon_static_peer(entry, path)
    if not peer:
        return
    if peer.casefold() in planned_statics:
        raise RuntimeError('武器静态模型重复，本次同时指定了两个静态模型。请核对发送清单。\n' + path + '\n' + peer)
    other = load(peer)
    # Redirectors can resolve to the very same object. Real rigs are independent.
    if not other or not isinstance(other, unreal.StaticMesh) or same_ue_package(object_path(other), path):
        return
    if not same_ue_package(object_path(other), peer):
        return
    row['weaponStaticPeer'] = peer
    linked = (obj and same_ue_package(object_path(obj), path) and isinstance(obj, unreal.StaticMesh)
              and (str(EAL.get_metadata_tag(obj, KEY) or '') == entry['key']
                   or previous.get('linkOnly') and same_ue_package(previous.get('path'), path)))
    if not linked or not path.rsplit('/', 1)[1].casefold().startswith('sm_'):
        raise RuntimeError('武器静态模型目标不明确，已停止新建或覆盖。请核对两处位置和引用。\n发送目标 ' + path + '\n已有静态模型 ' + peer)
    row['submissionWarnings'] = ['同目录另有静态模型 ' + peer + '。本次仅以 ' + path + ' 为目标。请检查额外模型的来源和引用，勿一并提交。']


def item_static_mesh(job, entry):
    return (entry['kind'] == 'staticMesh' and entry.get('config', {}).get('family') == 'item'
            and not job.get('associationSync') and not job.get('linkOnly'))


def item_collision_state(mesh):
    editor = unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem)
    if not editor:
        raise RuntimeError('无法读取道具简单碰撞，请在 UE 编辑器中重试。')
    # UE counts boxes/spheres/capsules and convex hulls (including UCX) separately.
    primitives = editor.get_simple_collision_count(mesh)
    hulls = editor.get_convex_collision_count(mesh)
    if min(primitives, hulls) < 0:
        raise RuntimeError('无法检查道具碰撞：' + object_path(mesh))
    simple_only = editor.get_collision_complexity(mesh) == unreal.CollisionTraceFlag.CTF_USE_SIMPLE_AS_COMPLEX
    return editor, primitives + hulls, simple_only


def item_collision_pending(mesh):
    _, shapes, simple_only = item_collision_state(mesh)
    return not shapes or not simple_only


def ensure_item_collision(mesh):
    editor, shapes, simple_only = item_collision_state(mesh)
    if shapes and simple_only:
        return
    mesh.modify()
    if not shapes:
        # One inexpensive convex shape for pickups. Never clear a supplied UCX or hand-built primitive.
        editor.add_simple_collisions(mesh, unreal.ScriptCollisionShapeType.NDOP26)
        if not item_collision_state(mesh)[1]:
            editor.add_simple_collisions(mesh, unreal.ScriptCollisionShapeType.BOX)
        if not item_collision_state(mesh)[1]:
            raise RuntimeError('未能生成道具简单碰撞：' + object_path(mesh))
    if not simple_only:
        body = mesh.get_editor_property('body_setup')
        body.modify()
        body.set_editor_property('collision_trace_flag', unreal.CollisionTraceFlag.CTF_USE_SIMPLE_AS_COMPLEX)
    if item_collision_pending(mesh):
        raise RuntimeError('道具简单碰撞校验失败：' + object_path(mesh))


def item_material_entry(entry):
    config = entry.get('config', {})
    return config.get('family') == 'item' and config.get('materialRole') != 'sharedBlockout'


def normalize_item_parent(job):
    # Older desktops send the retired opaque template. Normalize before
    # comparison and validation, without touching custom or masked parents.
    for suit in job.get('suits', []):
        for entry in suit.get('entries', []):
            config = entry.get('config', {})
            if (entry.get('kind') == 'material' and config.get('family') == 'item'
                    and config.get('materialRole') == 'gameplayItem' and 'A' not in entry.get('textures', {})
                    and config.get('parentPath') == LEGACY_ITEM_TEMPLATE):
                config['parentPath'] = ITEM_TEMPLATE


def template_source(entry):
    return entry.get('templateSource') or entry.get('config', {}).get('parentPath', '')


def apply_template_path(entry, paths):
    if entry.get('kind') != 'material':
        return
    cfg = entry.get('config', {})
    source = cfg.get('parentPath')
    entry.pop('templateSource', None)
    if not source or source not in paths:
        return
    target = paths[source]
    if not isinstance(target, str) or not re.fullmatch(r'/Game/(?:\w+/)*\w+', target):
        raise RuntimeError('请在公共材质设置里核对母材质路径。')
    entry['templateSource'] = source
    cfg['parentPath'] = target


def item_parent(entry):
    config = entry.get('config', {})
    parent = load(config.get('parentPath', ''))
    expected = ITEM_MASKED_TEMPLATE if 'A' in entry.get('textures', {}) else ITEM_TEMPLATE
    if template_source(entry).split('.')[0] != expected or not isinstance(parent, unreal.Material):
        raise RuntimeError('Gameplay Item 母材质缺失或路径不正确：' + (config.get('parentPath') or expected))
    if 'A' in entry.get('textures', {}) and parent.get_editor_property('blend_mode') != unreal.BlendMode.BLEND_MASKED:
        raise RuntimeError('Gameplay Item 透贴母材质必须使用 Masked 模式')
    missing = set(entry.get('textures', {})) - set(material_parameters(parent, entry))
    if missing:
        raise RuntimeError('当前 Gameplay Item 母材质不支持这些贴图通道：' + ', '.join(sorted(missing)))
    if not config.get('virtualTexture'):
        raise RuntimeError('Gameplay Item 母材质使用 VT 采样，贴图必须启用虚拟纹理')
    if 'E' in entry.get('textures', {}) and 'UseEmissive' not in {str(name) for name in MEL.get_static_switch_parameter_names(parent)}:
        raise RuntimeError('Gameplay Item 母材质缺少 UseEmissive 开关')
    return parent


def is_default_mesh_material(material):
    return not material or object_path(material).split('.')[0] in (
        '/Engine/EngineMaterials/DefaultMaterial', '/Engine/EngineMaterials/WorldGridMaterial')


def deferred_item_material_conflicts(obj, entry):
    if entry['kind'] not in ('staticMesh', 'skeletalMesh') or entry.get('config', {}).get('family') != 'item':
        return []
    if not receipt(obj).get('config', {}).get('deferMaterials') or not entry['config'].get('itemMaterialVersion'):
        return []
    slots = obj.get_editor_property('static_materials' if entry['kind'] == 'staticMesh' else 'materials')
    return [slot_name(slot) for slot in slots if (slot_name(slot) in entry.get('materials', {}) or slot_name(slot) in entry.get('externalMaterials', {})) and not is_default_mesh_material(slot.material_interface)]


def weapon_material_entry(entry):
    config = entry.get('config', {})
    return (weapon_entry(entry) and config.get('materialRole') != 'sharedBlockout') or (config.get('family') in ('monster', 'npc') and config.get('materialRole') == 'monsterWeapon')


def monster_material_entry(entry):
    config = entry.get('config', {})
    return config.get('family') in ('monster', 'npc') and config.get('materialRole') in ('monsterCloth', 'monsterSkin')


def owned_skeleton_entry(entry):
    config = entry.get('config', {})
    return config.get('ownSkeleton', False) and (config.get('family') in ('weapon', 'monster', 'npc', 'item') or config.get('skeletonOverride') == 'create')


def validate_weapon_helper(entry, path, key, expected_type, deleted_owners=()):
    root = re.split(r'/(?:Mesh|Material)/', entry['targetPath'], maxsplit=1, flags=re.IGNORECASE)[0]
    if (not path or not path.casefold().startswith(root.casefold() + '/') or '\\' in path
            or any(p in ('', '.', '..') for p in path[1:].split('/'))):
        raise RuntimeError('武器依赖路径不属于当前武器：' + path)
    obj = load(path)
    if obj:
        owner = str(EAL.get_metadata_tag(obj, KEY))
        reassociate = (':' in owner and owner.split(':', 1)[0] in deleted_owners
                       and owner.split(':', 1)[1] == key.split(':', 1)[1])
        if not isinstance(obj, expected_type) or (owner != key and not reassociate):
            raise RuntimeError('武器依赖名称已被占用：' + path)
    return obj


def weapon_physics_enabled(entry):
    config = entry.get('config', {})
    return entry['kind'] == 'skeletalMesh' and config.get('family') in ('weapon', 'monster', 'npc', 'item') and config.get('createPhysicsAsset', False)


def weapon_physics_for_import(entry, mesh):
    # Keep existing, possibly hand-tuned or shared physics exactly as assigned.
    assigned = mesh.get_editor_property('physics_asset') if mesh else None
    return assigned or load(entry['config'].get('physicsAssetPath', ''))


def reuses_assigned_physics(entry):
    """Reuse only this mesh's existing assignment. An unrelated path still blocks creation."""
    mesh = load(entry['targetPath'])
    if not isinstance(mesh, unreal.SkeletalMesh) or not hasattr(mesh, 'get_editor_property'):
        return False
    assigned = mesh.get_editor_property('physics_asset')
    return (isinstance(assigned, unreal.PhysicsAsset)
            and same_ue_package(object_path(assigned), entry['config'].get('physicsAssetPath', ''))
            and not EAL.get_metadata_tag(assigned, KEY))


def save_weapon_physics(entry, mesh, previous_physics):
    physics = mesh.get_editor_property('physics_asset')
    if previous_physics and physics != previous_physics:
        mesh.set_editor_property('physics_asset', previous_physics)
        physics = previous_physics
    if not physics:
        # Interchange reimport may ignore FbxImportUI.create_physics_asset.
        # The editor subsystem creates bodies without a modal factory dialog.
        default_path = object_path(mesh).split('.')[0] + '_PhysicsAsset'
        if load(default_path):
            raise RuntimeError('Physics asset generation path already exists: ' + default_path)
        physics = unreal.SkeletalMeshEditorSubsystem.create_physics_asset(mesh, True, 0)
    if not isinstance(physics, unreal.PhysicsAsset):
        raise RuntimeError('武器物理资产未生成，请检查模型骨骼和尺寸')
    key = entry['key'] + ':physics'
    owned = str(EAL.get_metadata_tag(physics, KEY)) == key
    if previous_physics and not owned:
        return  # Never rename or overwrite an existing user-assigned physics asset.
    target = entry['config']['physicsAssetPath']
    if object_path(physics).split('.')[0] != target:
        if not EAL.rename_asset(object_path(physics), target):
            raise RuntimeError('武器物理资产规范命名失败')
    if not previous_physics or owned:
        save(physics, {'key': key, 'kind': 'weaponPhysics'})


def synchronize_owned_helpers(entry, mesh):
    """Pure mesh renames must also move owned helpers; never move shared/user assets."""
    if entry.get('kind') != 'skeletalMesh':
        return
    helpers = []
    if owned_skeleton_entry(entry):
        helpers.append(('skeleton', entry.get('skeletonPath'), ':skeleton'))
    if weapon_physics_enabled(entry):
        helpers.append(('physics_asset', entry.get('config', {}).get('physicsAssetPath'), ':physics'))
    for prop, target, suffix in helpers:
        helper = mesh.get_editor_property(prop)
        if not helper or not target or str(EAL.get_metadata_tag(helper, KEY)) != entry['key'] + suffix:
            continue
        if object_path(helper).split('.')[0] == target:
            continue
        collision = load(target)
        if collision and collision != helper:
            raise RuntimeError('骨架或物理资产改名目标已被占用：' + target)
        if not EAL.rename_asset(object_path(helper), target):
            raise RuntimeError('骨架或物理资产改名失败：' + target)
        if not EAL.save_loaded_asset(helper, only_if_is_dirty=False):
            raise RuntimeError('骨架或物理资产改名保存失败：' + target)


def weapon_parent(entry):
    """Reuse the project's shared master; never create or modify a base material."""
    path = entry.get('config', {}).get('parentPath', '')
    parent = load(path)
    expected = MONSTER_WEAPON_TEMPLATE if entry.get('config', {}).get('materialRole') == 'monsterWeapon' else WEAPON_TEMPLATE
    if template_source(entry).split('.')[0] != expected or not isinstance(parent, unreal.Material):
        raise RuntimeError('武器母材质缺失：' + (path or expected))
    parameters = material_parameters(parent, entry)
    for channel in entry.get('textures', {}):
        if channel not in parameters:
            raise RuntimeError('武器母材质缺少贴图参数：' + channel)
    switches = {str(name) for name in MEL.get_static_switch_parameter_names(parent)}
    required_switches = {'Use VT', 'Use OpacityMasked'} | ({'Use Emissive'} if 'E' in entry.get('textures', {}) else set())
    if not required_switches.issubset(switches):
        raise RuntimeError('武器母材质缺少开关：' + ', '.join(sorted(required_switches - switches)))
    return parent


def monster_parent(entry):
    """Use the two verified shared monster masters; never modify either master."""
    config = entry.get('config', {})
    expected = MONSTER_SKIN_TEMPLATE if config.get('materialRole') == 'monsterSkin' else MONSTER_CLOTH_TEMPLATE
    path = config.get('parentPath', '')
    parent = load(path)
    if template_source(entry).split('.')[0] != expected or not isinstance(parent, unreal.Material):
        raise RuntimeError('怪物母材质缺失或类型不正确：' + (path or expected))
    parameters = material_parameters(parent, entry)
    for channel in entry.get('textures', {}):
        if channel not in parameters:
            raise RuntimeError('怪物母材质缺少贴图参数：' + channel)
    switches = {str(name) for name in MEL.get_static_switch_parameter_names(parent)}
    required = {'Use VT', 'Use OpacityMasked'} | ({'Use Emissive'} if 'E' in entry.get('textures', {}) else set())
    if not required.issubset(switches):
        raise RuntimeError('怪物母材质缺少开关：' + ', '.join(sorted(required - switches)))
    return parent


def material_vt_switch_mismatch(obj, entry):
    if not entry.get('textures') or 'blockoutMaterial' in entry.get('config', {}):
        return False
    switches = {str(name) for name in MEL.get_static_switch_parameter_names(obj)}
    if 'Use VT' not in switches:
        return False  # Some parents use VT samplers directly, without a switch.
    expected = bool(entry.get('config', {}).get('virtualTexture', True))
    return MEL.get_material_instance_static_switch_parameter_value(obj, 'Use VT') != expected


def ensure_material_vt_switch(obj, entry):
    if not material_vt_switch_mismatch(obj, entry):
        return False
    expected = bool(entry.get('config', {}).get('virtualTexture', True))
    MEL.set_material_instance_static_switch_parameter_value(obj, 'Use VT', expected)
    MEL.update_material_instance(obj)
    if material_vt_switch_mismatch(obj, entry):
        raise RuntimeError('材质 Use VT 开关设置失败，尚未绑定贴图')
    return True


def configure_weapon_instance(obj, entry, previous):
    # Change only import-owned switches when new/reparented or their policy changed.
    config = entry['config']
    old = previous.get('config', {})
    reparented = old.get('parentPath') != config['parentPath']
    for field, parameter, value in [('virtualTexture', 'Use VT', bool(config.get('virtualTexture', False))),
                                     ('useOpacityMasked', 'Use OpacityMasked', bool(entry.get('textures', {}).get('A')))]:
        if reparented or old.get(field) != value:
            # This engine's setter returns False even after a successful write; verify the stored value.
            MEL.set_material_instance_static_switch_parameter_value(obj, parameter, value)
            if MEL.get_material_instance_static_switch_parameter_value(obj, parameter) != value:
                raise RuntimeError('武器材质实例参数设置失败：' + parameter)


def configure_monster_instance(obj, entry, previous):
    """Set importer-owned switches only for a new/reparented or changed policy."""
    config = entry['config']
    old = previous.get('config', {})
    reparented = old.get('parentPath') != config['parentPath']
    for field, parameter, value in [('virtualTexture', 'Use VT', True),
                                     ('useOpacityMasked', 'Use OpacityMasked', bool(entry.get('textures', {}).get('A')))]:
        if reparented or old.get(field) != value:
            MEL.set_material_instance_static_switch_parameter_value(obj, parameter, value)
            if MEL.get_material_instance_static_switch_parameter_value(obj, parameter) != value:
                raise RuntimeError('怪物材质实例参数设置失败：' + parameter)


def configure_emissive_instance(obj, entry, previous):
    """Enable a newly managed emissive channel without overwriting later UE edits."""
    config = entry['config']
    if config.get('materialRole') == 'sharedBlockout':
        return
    reparented = previous.get('config', {}).get('parentPath') != config['parentPath']
    has_emissive = bool(entry.get('textures', {}).get('E'))
    had_emissive = bool(previous.get('textures', {}).get('E'))
    if not reparented and (not has_emissive or had_emissive):
        return
    parameter = ('EyeEmissive_UseEmissive' if config.get('materialRole') == 'hero_eye'
                 else 'UseEmissive' if item_material_entry(entry) else 'Use Emissive')
    MEL.set_material_instance_static_switch_parameter_value(obj, parameter, has_emissive)
    if MEL.get_material_instance_static_switch_parameter_value(obj, parameter) != has_emissive:
        raise RuntimeError('材质实例参数设置失败：' + parameter)


def current_material_values(obj, entry):
    if entry.get('config', {}).get('sourceSlotOwner'):
        import assethive_rig_material
        return {'parent': '', 'textures': {}, 'blockout': assethive_rig_material.values(obj)}
    if 'blockoutMaterial' in entry.get('config', {}) and isinstance(obj, (unreal.Material, unreal.MaterialInstanceConstant)):
        import assethive_blockout
        return {'parent': '', 'textures': {}, 'blockout': assethive_blockout.values(obj)}
    if not isinstance(obj, unreal.MaterialInstanceConstant):
        return {}
    names = material_parameters(obj, entry)
    channels = set(entry.get('textures', {}))
    if entry.get('config', {}).get('materialRole') == 'monsterEye':
        channels.update(monster_face.EYE_PARAMETERS)
    if entry.get('config', {}).get('monsterOralBody'):
        channels.update(('D', 'N'))
    return {'parent': object_path(obj.get_editor_property('parent')),
            'textures': {channel: object_path(MEL.get_material_instance_texture_parameter_value(obj, param))
                         for channel, param in names.items() if channel in channels}}


def material_conflicts(current, saved, entry):
    applied = saved.get('appliedMaterial', {})
    if not applied:
        return []
    if 'blockoutMaterial' in entry.get('config', {}):
        return ['blockout'] if current.get('blockout') != applied.get('blockout') else []
    conflicts = []
    old_config = saved.get('config', {})
    if entry['config'].get('parentPath') != old_config.get('parentPath') and current['parent'] != applied.get('parent'):
        conflicts.append('parent')
    old_mapping = saved.get('textures', {})
    for channel, key in entry['textures'].items():
        if old_mapping.get(channel) != key and channel in applied.get('textures', {}) and current['textures'].get(channel) != applied['textures'][channel]:
            conflicts.append(channel)
    return conflicts


def apply_material_textures(obj, entry, previous, resolved, decision='', repair=()):
    parameters = material_parameters(obj, entry)
    parent_changed = previous.get('config', {}).get('parentPath') != entry['config']['parentPath']
    saved_mapping = previous.get('textures', {})
    written = {}
    if (parent_changed or not previous or decision == 'applyMapping') and (
            entry['config'].get('materialRole') == 'monsterEye' or entry['config'].get('monsterOralBody')):
        defaults = monster_face.default_maps(obj.get_editor_property('parent'), entry, SimpleNamespace(**globals()))
        for channel, texture in defaults.items():
            MEL.set_material_instance_texture_parameter_value(obj, parameters[channel], texture)
            written[channel] = texture
    for channel, texture_key in entry['textures'].items():
        if channel not in parameters:
            raise RuntimeError('UE 手调母材质缺少参数：' + channel)
        if parent_changed or saved_mapping.get(channel) != texture_key or decision == 'applyMapping' or not previous or channel in repair:
            texture = resolved[texture_key]
            MEL.set_material_instance_texture_parameter_value(obj, parameters[channel], texture)
            written[channel] = texture
    MEL.update_material_instance(obj)
    # Verify after the entire batch: a successful API call alone is not proof
    # that all earlier channels survived the final material update.
    for channel, texture in written.items():
        actual = MEL.get_material_instance_texture_parameter_value(obj, parameters[channel])
        if object_path(actual) != object_path(texture):
            raise RuntimeError('材质贴图绑定未生效：' + parameters[channel])


def imported_bone_name(name):
    # Match this engine's FFbxImporter::MakeName + FSkeletalMeshImportData::FixupBoneName.
    return re.sub(r'[.,/`%]', '_', name.rsplit(':', 1)[-1]).strip().replace(' ', '-').lower()


def native_source_skeleton_bones(entry):
    """Use the UE FBX importer on a private transient rig, never the shared rig."""
    catalog = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
    if not catalog or not all(hasattr(catalog, name) for name in
                              ('parse_link_mesh_source', 'get_link_skeleton_bones', 'release_link_mesh_source')):
        raise RuntimeError('请更新 UE 插件，以按实际导入骨架核对骨骼变化。')
    source = entry['sourcePath']
    stat = os.stat(source)
    key = (source, entry.get('sourceHash'), stat.st_size, stat.st_mtime_ns)
    with open(source, 'rb') as stream:
        if hashlib.file_digest(stream, 'sha256').hexdigest() != entry.get('sourceHash'):
            raise RuntimeError('绑定文件在检查后发生变化，请重新检查。')
    if key in _skeleton_source_bones:
        return json.loads(_skeleton_source_bones[key])
    parsed = None
    try:
        # No assigned Skeleton: even a hierarchy conflict cannot touch the real one.
        parsed = catalog.parse_link_mesh_source(unreal.SkeletalMesh(), source)
        if not parsed:
            raise RuntimeError('UE 无法解析绑定文件骨架，请检查 FBX。')
        bones = json.loads(catalog.get_link_skeleton_bones(parsed.get_editor_property('skeleton')))
        if not bones:
            raise RuntimeError('UE 导入结果没有可用骨骼。')
        after = os.stat(source)
        if (after.st_size, after.st_mtime_ns) != (stat.st_size, stat.st_mtime_ns):
            raise RuntimeError('绑定文件在解析过程中发生变化，请重新检查。')
        if len(_skeleton_source_bones) >= 64:
            _skeleton_source_bones.clear()
        _skeleton_source_bones[key] = json.dumps(bones)
        return bones
    finally:
        if parsed:
            catalog.release_link_mesh_source(parsed)


def resolve_hero_shared_materials(entry):
    config = entry.get('config', {})
    if config.get('heroPart'):
        gender, body = config.get('gender'), config.get('bodyCode')
        for slot, role in entry.get('heroSharedRoles', {}).items():
            if gender not in ('Male', 'Female') or not re.fullmatch(r'\d{2}', str(body)):
                raise RuntimeError('共享角色材质缺少性别/体型')
            base = ROOT + gender + '_' + body + '/Mesh/SK_' + gender + body + '/Materials/'
            paths = {'oral': base + 'MI_' + gender + body + '_oral', 'hair': base + 'MI_' + gender + body + '_hair01',
                     'eyebrow': base + 'MI_' + (gender + body if gender == 'Male' else gender) + '_eyebrow01',
                     'skin': base + 'MI_' + gender + body + '_body',
                     'eye': '/Game/MaterialLibrary/Character/MI_Eye/MI_Char_ProceduralIris',
                     'lacrimal': '/Game/MaterialLibrary/Character/MI_Eye/MI_Char_LacriMIalfluid',
                     'occlusion': base + 'MI_' + gender + body + '_EyeOcclusion' if gender == 'Male' else '/Game/MaterialLibrary/Character/MI_Eye/MI_Char_EyeOcclusion'}
            if role not in paths:
                raise RuntimeError('无法确定共享材质用途：' + slot)
            entry.setdefault('externalMaterials', {})[slot] = paths[role]


def check_skeleton_extension_source_control(entry, pose_repair=False):
    """Read-only check, used during inspection and again immediately before import."""
    if not pose_repair and not entry.get('skeletonAddedBones') and not entry.get('skeletonParentChanges'):
        return
    path = entry['skeletonPath'].split('.', 1)[0]
    control = getattr(unreal, 'SourceControl', None)
    if not control or not control.is_enabled():
        return
    if not control.is_available():
        raise RuntimeError('骨架版本控制未连接：' + path + '；请先在 UE 中连接 P4，再重新检查。')
    if not path.startswith('/Game/'):
        raise RuntimeError('待扩展骨架不在工程内容目录：' + path + '；请联系 TA 确认骨架位置。')
    filename = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()), path[len('/Game/'):] + '.uasset')
    states = control.query_file_states([filename], silent=True, use_source_control_state_cache=False)
    if len(states) != 1 or not getattr(states[0], 'is_valid', False):
        raise RuntimeError('无法读取骨架版本状态：' + path + '；请确认 UE 已连接正确的 P4 工作区，再重新检查。')
    state = states[0]
    if getattr(state, 'is_conflicted', False) or getattr(state, 'is_deleted', False):
        raise RuntimeError('骨架存在版本冲突或待删除：' + path + '；请联系 TA 保留本地改动并处理 P4 状态。')
    if getattr(state, 'is_source_controlled', False) and not getattr(state, 'is_added', False) and not state.is_current:
        raise RuntimeError('骨架不是最新版本：' + path + '；请先保存工作并关闭 UE，在 P4 对这个文件获取最新版本，然后重新打开 UE 并在 AssetHive 重新检查。服务器新版可能已经包含这些骨骼，不需要重新绑定。')
    if getattr(state, 'is_checked_out_other', False):
        raise RuntimeError('骨架被其他人占用：' + path + '；占用者：' + str(getattr(state, 'checked_out_other', '') or '其他同事') + '。请让对方提交并解锁，再更新文件并重新检查。')


def normalize_shared_blockout(job):
	"""R3 sends the dedicated shared directory but still names the regular suit template."""
	for suit in job['suits']:
		for entry in suit['entries']:
			config = entry.get('config', {})
			if (entry.get('kind') == 'material' and config.get('family') == 'suit'
					and not config.get('materialRole') and config.get('parentPath') in SUIT_VT_PARENTS
					and '/Materials/SharedBlockout/' in entry.get('targetPath', '')
					and entry.get('groupName', '').lower() == 'blockout' and entry.get('textures', {}).get('D')):
				config.update(materialRole='sharedBlockout', parentPath=SHARED_BLOCKOUT_PARENT, virtualTexture=True)
				entry['fingerprint'] = digest([entry.get('fingerprint'), config])


def shared_blockout_mesh(entry, planned):
	cfg = entry.get('config', {})
	if (entry.get('kind') != 'staticMesh' or cfg.get('family') not in SHARED_BLOCKOUT_FAMILIES
			or cfg.get('materialMode') != 'blockout' or cfg.get('blockoutVariant') != 'shared'):
		return False
	return any(planned.get(key, {}).get('config', {}).get('materialRole') == 'sharedBlockout'
		for key in entry.get('materials', {}).values())


def retiring_blockout_materials(suit, entry, obj):
	"""Only prior, stamped original-color instances actually used by this mesh."""
	if not obj or not isinstance(obj, unreal.StaticMesh):
		return {}
	old = receipt(obj)
	old_key = str(EAL.get_metadata_tag(obj, KEY) or '')
	if old.get('config', {}).get('materialMode') != 'blockout' or old.get('key') != old_key:
		return {}
	if old_key != entry['key'] and not legacy_blockout_mesh_key_matches(entry, old_key, old):
		return {}
	owner = suit['assetId']
	found = {}
	for slot in obj.get_editor_property('static_materials'):
		mi = slot.material_interface
		if not isinstance(mi, unreal.MaterialInstanceConstant):
			continue
		key = str(EAL.get_metadata_tag(mi, KEY) or '')
		if (not key.startswith(owner + ':') or ':blockout:' not in key or not key.endswith(':mi')
				or not mi.get_name().startswith('MI_BO_')):
			continue
		stamp = receipt(mi)
		cfg = stamp.get('config', {})
		parent = '/Game/MaterialLibrary/Character/Common/M_Blockout'
		if (cfg.get('parentPath') != parent or 'blockoutMaterial' not in cfg or cfg.get('auxiliaryOwner')
				or not same_ue_package(object_path(mi.get_editor_property('parent')), parent)):
			continue
		location = object_path(mi)
		if (key not in old.get('materials', {}).values() and not any(same_ue_package(v,location)
				for v in old.get('externalMaterials', {}).values())):
			continue
		found[key] = dict(key=key, kind='material', name=mi.get_name(), assetId=owner, path=location,
			root=suit['targetRoot'], eventId='replace-shared-blockout', sourceHash=stamp.get('sourceHash'))
	return found


def validate_shared_blockout(entry):
	config = entry['config']
	if config.get('family') not in SHARED_BLOCKOUT_FAMILIES or template_source(entry) != SHARED_BLOCKOUT_PARENT:
		raise RuntimeError('共享贴图 Blockout 需要指定 M_Blockout_AITex')
	if not config.get('virtualTexture') or not entry.get('textures', {}).get('D'):
		raise RuntimeError('共享贴图 Blockout 需要 VT 贴图和 D 底色')
	parent = load(config['parentPath'])
	if not isinstance(parent, unreal.Material):
		raise RuntimeError('共享贴图 Blockout 母材质缺失，请同步 ' + config['parentPath'])
	missing = set(entry['textures']) - set(base_material_parameters(parent, entry))
	if missing:
		raise RuntimeError('M_Blockout_AITex 缺少贴图参数：' + '、'.join(SHARED_BLOCKOUT_PARAMETERS.get(k, k) for k in sorted(missing)))


def validate_entry(entry, deleted_owners=()):
    config = entry.get('config', {})
    if entry['kind'] in ('staticMesh', 'skeletalMesh'):
        validate_lod_sources(entry)
        if not skeletal_lods_paused(entry) and config.get('lodPolicy') in ('existing-settings-v1', 'lod1-reduction-v2'):
            library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
            method = 'complete_character_lods' if config['lodPolicy'] == 'lod1-reduction-v2' else 'complete_configured_lods'
            if not library or not hasattr(library, method) or not hasattr(library, 'protect_imported_lod'):
                raise RuntimeError('请更新 AssetHive UE 插件并重启编辑器，以使用自适应 LOD')
            if config['lodPolicy'] == 'lod1-reduction-v2' and (not hasattr(library, 'get_character_lod_quality_version') or library.get_character_lod_quality_version() != 1):
                raise RuntimeError('请更新并重启 UE 插件，以启用 LOD 结构保护；尚未导入任何资源')
    resolve_hero_shared_materials(entry)
    if entry.get('publicMaterialRules'):
        import assethive_public_materials
        assethive_public_materials.remap_entry(entry, entry['publicMaterialRules'], SimpleNamespace(**globals()))
    if entry.get('validationError'):
        raise RuntimeError(entry['validationError'])
    path = entry.get('targetPath', '')
    family = config.get('family')
    root = ITEM_ROOTS if family == 'item' else NPC_ROOT if family == 'npc' else MONSTER_ROOT if family == 'monster' else WEAPON_ROOT if weapon_entry(entry) else ROOT
    existing_association = entry.get('associationExistingPath') == path and load(path)
    if existing_association and str(EAL.get_metadata_tag(existing_association, KEY)) in ('', entry['key'], *entry.get('associationReferenceKeys', [])):
        root = '/Game/'
    if not path.startswith(root) or any(segment in ('', '.', '..') for segment in path[1:].split('/')):
        raise RuntimeError('Invalid Suit destination: ' + path)
    if entry['kind'] not in ('texture', 'material', 'staticMesh', 'skeletalMesh', 'groom'):
        raise RuntimeError('Unsupported Suit resource')
    if entry.get('unresolvedMaterials'):
        raise RuntimeError('材质槽待指定：' + ', '.join(entry['unresolvedMaterials']))
    for slot, path in entry.get('externalMaterials', {}).items():
        if slot in entry.get('sharedMaterialSlots', []) and not load(path):
            # Some existing public MIs omit the body number (e.g. MI_Female_eyebrow01).
            # Match only this suit's own gender/body directory, never another character family.
            directory, expected = path.rsplit('/', 1)
            suffix = re.sub(r'^MI_(?:Male|Female)\d*_', '', expected, flags=re.I).lower()
            matches = []
            for candidate in EAL.list_assets(directory, recursive=False, include_folder=False):
                name = candidate.rsplit('/', 1)[-1].split('.')[0]
                if re.sub(r'^MI_(?:Male|Female)\d*_', '', name, flags=re.I).lower() == suffix:
                    obj = load(candidate)
                    if isinstance(obj, unreal.MaterialInstanceConstant):
                        matches.append(object_path(obj))
            if len(matches) == 1:
                path = matches[0]
                entry['externalMaterials'][slot] = path
            elif len(matches) > 1:
                raise RuntimeError('公共材质存在多个匹配：' + slot + '；请整理 ' + directory)
        material = load(path) if path.startswith(('/Game/', '/Engine/')) else None
        if not isinstance(material, unreal.MaterialInterface):
            raise RuntimeError('指定的共享材质不存在或类型不正确：' + path)
        if not EAL.does_asset_exist(path):
            entry['externalMaterials'][slot] = object_path(material)
    if entry['kind'] == 'texture' and config.get('monsterOralBody'):
        if entry.get('channel') != 'ORM' or not config.get('virtualTexture'):
            raise RuntimeError('怪物口腔遮罩必须为 ORM 虚拟贴图')
        monster_face.oral_map(entry, 'ORM', SimpleNamespace(**globals()))
        return
    if entry['kind'] != 'material' and not os.path.isfile(entry.get('sourcePath', '')):
        raise RuntimeError('Managed source missing: ' + entry.get('sourcePath', ''))
    if entry.get('retainedAuxiliarySlots') and entry.get('materialHandoff', {}).get('version') != 2:
        existing = load(entry['targetPath'])
        if not existing or not same_mesh_source(receipt(existing), entry):
            raise RuntimeError('UE 中的布料代理体已保留；当前新 FBX 不包含它，请上传包含代理体的完整 SK 后更新：' + ', '.join(entry['retainedAuxiliarySlots']))
    if entry['kind'] == 'skeletalMesh':
        # A recheck may use the same entry after the source or target changed.
        # Do not retain a previously accepted extension count on a failed check.
        entry.pop('skeletonAddedBones', None)
        entry.pop('skeletonParentChanges', None)
        entry.pop('skeletonConflict', None)
        if entry.get('skeletonImportRequired') is False:
            return
        owned = owned_skeleton_entry(entry)
        skeleton = validate_weapon_helper(entry, entry.get('skeletonPath', ''), entry['key'] + ':skeleton', unreal.Skeleton, deleted_owners) if owned else load(entry.get('skeletonPath'))
        catalog = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
        if skeleton and catalog and hasattr(catalog, 'get_link_skeleton_bones'):
            entry['targetBones'] = json.loads(catalog.get_link_skeleton_bones(skeleton))
        if not owned and not isinstance(skeleton, unreal.Skeleton):
            if (entry.get('skeletonPath') or '').startswith(ROOT):
                raise RuntimeError('公共骨架不可用，请核对 P4 同步和 UE 工程：' + entry['skeletonPath'])
            raise RuntimeError('请指定有效的已有 Skeleton；此 SK 暂不导入')
        if weapon_physics_enabled(entry) and not reuses_assigned_physics(entry):
            validate_weapon_helper(entry, entry['config'].get('physicsAssetPath', ''), entry['key'] + ':physics', unreal.PhysicsAsset, deleted_owners)
        target = {bone['name'].lower(): bone['parent'].lower() for bone in entry.get('targetBones', [])}
        source_bones = native_source_skeleton_bones(entry)
        entry['bones'] = source_bones
        incoming = [{'name': imported_bone_name(bone['name']), 'parent': imported_bone_name(bone['parent']),
                     'rootParents': [imported_bone_name(name) for name in bone.get('rootParents', [])]} for bone in source_bones]
        if len({bone['name'] for bone in incoming}) != len(incoming):
            raise RuntimeError('骨骼名称规范化后重名；请由绑定人员整理')
        incoming_parents = {bone['name']: bone['parent'] for bone in incoming}
        def compatible_addition(name):
            # Extra clothing branches must terminate at an existing bone.
            # A new root, missing ancestor, or cycle is not an extension.
            visited = set()
            while name not in target:
                if not name or name in visited or name not in incoming_parents:
                    return False
                visited.add(name)
                name = incoming_parents[name]
            return True
        def parent_matches(bone):
            if bone['name'] not in target:
                return compatible_addition(bone['name'])
            parent = target[bone['name']]
            if parent == bone['parent']:
                return True
            # FBX Null rig containers can become bones in UE. Only accept the
            # complete ancestor chain actually present in the source FBX.
            if bone['parent'] or not bone['rootParents']:
                return False
            for source_parent in bone['rootParents']:
                if parent != source_parent or parent not in target:
                    return False
                parent = target[parent]
            return not parent
        incompatible = [bone for bone in incoming if not parent_matches(bone)]
        parent_conflicts = [bone for bone in incompatible if bone['name'] in target]
        if parent_conflicts:
            # Report valid additions before the pending parent-change error.
            # Both inspections must describe the same confirmed change set.
            entry['skeletonAddedBones'] = [bone['name'] for bone in incoming
                                           if bone['name'] not in target and compatible_addition(bone['name'])]
            import assethive_skeleton_policy
            proposal = assethive_skeleton_policy.conflict(entry, incoming, target, parent_conflicts)
            entry['skeletonConflict'] = proposal
            if proposal['confirmed'] and all(bone in parent_conflicts for bone in incompatible):
                library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
                if not library or not hasattr(library, 'merge_confirmed_skeleton_hierarchy'):
                    raise RuntimeError('请更新 UE 插件并重启，当前插件还不能执行你确认的骨架修改。')
                entry['skeletonParentChanges'] = proposal['changes']
                incompatible = []
        if not incoming or ((not owned or skeleton) and (not target or incompatible)):
            details = []
            source_names = {imported_bone_name(bone['name']): bone['name'] for bone in entry.get('bones', [])}
            target_names = {bone['name'].lower(): bone['name'] for bone in entry.get('targetBones', [])}
            children = {}
            for bone in incoming:
                children.setdefault(bone['parent'], []).append(bone['name'])
            for bone in incompatible[:8]:
                parent = (target_names.get(target[bone['name']], target[bone['name']]) or '根节点') if bone['name'] in target else '目标骨架中没有此骨骼，新增分支未接到已有骨骼'
                details.append(source_names.get(bone['name'], bone['name']) + '；FBX 父骨：' + (source_names.get(bone['parent'], bone['parent']) or '根节点') + '；UE 父骨：' + parent)
                if bone in parent_conflicts:
                    branch, seen = [bone['name']], {bone['name']}
                    for name in branch:
                        for child in children.get(name, []):
                            if child not in seen:
                                seen.add(child)
                                branch.append(child)
                    details.append('FBX 分支（' + str(len(branch)) + ' 根）：'
                                   + '、'.join(source_names.get(name, name) for name in branch[:12])
                                   + ('…' if len(branch) > 12 else ''))
            if not incoming:
                details.append('FBX 中没有可检查的骨骼')
            elif not target:
                details.append('目标 Skeleton 没有可检查的骨骼')
            if parent_conflicts:
                details.append('新骨与已有骨重名。继续会修改已有骨的连接位置，不会新增第二根；其他使用它的角色可能受影响。请确认修改，或返回选择其他骨架/调整文件。')
            raise RuntimeError(('同名骨骼父级冲突：\n' if parent_conflicts else 'FBX 骨骼名称/父子层级与目标 Skeleton 不兼容：\n') + '\n'.join(details)
                               + '\n模型：' + entry.get('name', entry.get('key', ''))
                               + '\n源文件：' + entry.get('sourcePath', '')
                               + '\n目标骨架：' + entry.get('skeletonPath', '')
                               + '\n检查没有修改 FBX 或公共骨架。新增且不重名的辅助分支仍可正常加入。')
        entry['skeletonAddedBones'] = [bone['name'] for bone in incoming if bone['name'] not in target] if target else []
        check_skeleton_extension_source_control(entry)
    if entry['kind'] == 'texture' and entry['channel'] == 'N' and entry['config'].get('normalFormat', '').lower() not in ('directx', 'opengl', 'dx', 'gl'):
        raise RuntimeError('请确认法线格式 DirectX / OpenGL')
    if entry['kind'] == 'material':
        if config.get('sourceSlotOwner'):
            import assethive_rig_material
            assethive_rig_material.validate(config['blockoutMaterial'])
            if entry.get('templateSource'):
                assethive_rig_material.parent(config['blockoutMaterial'].get('opacity', 1) < 1, config['parentPath'])
            return
        if 'blockoutMaterial' in config:
            import assethive_blockout
            assethive_blockout.validate(config['blockoutMaterial'], config.get('parentPath') if entry.get('templateSource') else None)
            return
        if item_material_entry(entry):
            item_parent(entry)
            return
        if config.get('materialRole') == 'sharedBlockout':
            validate_shared_blockout(entry)
            return
        if config.get('materialRole', '').startswith('hero_'):
            expected = {'hero_face': 'M_Char_Face', 'hero_hair': 'M_Char_Hair', 'hero_eyebrow': 'M_Char_EyeBrow', 'hero_eye': 'M_Char_Eye_CustomIris'}.get(config['materialRole'])
            if config['materialRole'] == 'hero_eye' and config.get('virtualTexture'):
                expected = 'M_Char_Eye_CustomIris_VT'
            if template_source(entry) != '/Game/MaterialLibrary/Character/Common/' + str(expected):
                raise RuntimeError('脸部/头发母材质映射不正确')
            parent = load(config['parentPath'])
            if not parent:
                raise RuntimeError('脸部/头发母材质缺失：' + config['parentPath'])
            missing = set(entry.get('textures', {})) - set(material_parameters(parent, entry))
            if missing:
                raise RuntimeError('母材质缺少贴图参数：' + ', '.join(sorted(missing)))
            return
        if weapon_material_entry(entry):
            weapon_parent(entry)
            return
        if config.get('materialRole') == 'monsterEye':
            monster_face.default_maps(load(config['parentPath']), entry, SimpleNamespace(**globals()))
            return
        if monster_material_entry(entry):
            parent = monster_parent(entry)
            if config.get('monsterOralBody'):
                monster_face.default_maps(parent, entry, SimpleNamespace(**globals()))
            return
        parent = load(entry['config'].get('parentPath'))
        if not parent or not template_source(entry).startswith(TEMPLATE):
            raise RuntimeError('套装母材质模板缺失，请核对 P4 同步和 UE 工程：' + (entry['config'].get('parentPath') or '未指定路径'))
        parameters = material_parameters(parent)
        if not MEL.get_material_instance_static_switch_parameter_value(parent, 'Use VT'):
            raise RuntimeError('套装模板未启用 Use VT；请核对工程模板')
        if 'A' in entry['textures'] and not MEL.get_material_instance_static_switch_parameter_value(parent, 'Use OpacityMasked'):
            raise RuntimeError('透明模板未启用 Use OpacityMasked；请核对工程模板')
        if 'E' in entry['textures'] and 'Use Emissive' not in {str(name) for name in MEL.get_static_switch_parameter_names(parent)}:
            raise RuntimeError('母材质缺少 Use Emissive 开关')
        for channel in entry['textures']:
            if channel not in parameters:
                raise RuntimeError('母材质贴图参数待指定：' + channel)


def same_ue_package(left, right):
    # UE package/FName identity is case-insensitive; object suffixes are not
    # another package. A case-only rename would attempt to move an object onto itself.
    return str(left or '').split('.', 1)[0].rstrip('/').casefold() == str(right or '').split('.', 1)[0].rstrip('/').casefold()


def relocate_resource(obj, source, target):
    if same_ue_package(source, target):
        return source, obj
    collision = load(target)
    if collision and collision != obj:
        raise RuntimeError('接管目标已被其他 UE 对象占用')
    if not obj or not EAL.rename_asset(source, target):
        raise RuntimeError('UE 资源迁移失败；请检查目标冲突、写入权限和版本控制连接')
    moved = load(target)
    if not moved:
        raise RuntimeError('迁移后无法读取目标资源')
    return target, moved


def normalize_monster_weapon_names(job):
    """Correct 2.3.10 appearance names in Python; no desktop/DLL rebuild required."""
    remapped = {}
    for suit in job.get('suits', []):
        for entry in suit.get('entries', []):
            if entry.get('config', {}).get('family') != 'monster':
                continue
            folder, prefix = {'material': ('Material', 'MI'), 'texture': ('Texture', 'T')}.get(entry.get('kind'), ('', ''))
            old = entry.get('targetPath', '')
            directory, _, name = old.rpartition('/')
            if not folder or not directory.endswith('/Weapon/' + folder) or not name.startswith(prefix + '_'):
                continue
            corrected = name if name.startswith(prefix + '_WP_') else prefix + '_WP_' + name[len(prefix) + 1:]
            entry['monsterWeaponNamingVersion'] = 1
            entry['name'] = corrected
            if corrected == name:
                continue
            entry['weaponPreviousPath'] = old
            entry['targetPath'] = directory + '/' + corrected
            if 'associationNames' in entry:
                entry['associationNames'] = list(dict.fromkeys([*entry['associationNames'], name, corrected]))
            remapped[old] = entry['targetPath']
            remapped[old + '.' + name] = entry['targetPath'] + '.' + corrected
    for suit in job.get('suits', []):
        for entry in suit.get('entries', []):
            for field in ('externalMaterials', 'linkMaterialPaths'):
                if field in entry:
                    entry[field] = {slot: remapped.get(path, path) for slot, path in entry[field].items()}


# Mode B ChaosCloth LOD1 auto-inheritance and LOD2-5 skin-only pipeline are enabled.
CHARACTER_SK_LODS_ENABLED = True


def artist_skeletal_lods(entry):
    config = entry.get('config', {})
    return (entry.get('kind') == 'skeletalMesh' and config.get('lodPolicy') == 'artist-sk-v1'
            and config.get('lodImportVersion') == 1 and bool(config.get('lodSources'))
            and not config.get('skinLodSource') and not config.get('lodReductionProfile'))


def skeletal_lods_paused(entry):
    return not CHARACTER_SK_LODS_ENABLED and entry.get('kind') == 'skeletalMesh' and not artist_skeletal_lods(entry)


def normalize_character_lod_policy(job):
    for suit in job.get('suits', []):
        for entry in suit.get('entries', []):
            if skeletal_lods_paused(entry):
                config = entry.setdefault('config', {})
                config['lodPolicy'] = 'disabled-sk-lods-v1'
                for key in ('lodSources', 'lodImportVersion', 'lodReductionProfile', 'skinLodSource',
                            'lodReset', 'lodResetBaseCount', 'ignoreEmbeddedLods'):
                    config.pop(key, None)


def rescan_local_suit_files(paths, *, configured=False):
    """After a P4 sync the editor may not yet have indexed these exact packages."""
    if not (hasattr(unreal, 'AssetRegistryHelpers') and hasattr(unreal, 'Paths')
            and hasattr(EAL, 'does_asset_exist')):
        return
    files = set()
    for path in set(paths):
        package = (path or '').split('.', 1)[0]
        if ((not configured and not package.startswith(('/Game/Characters/', TEMPLATE)))
                or not re.fullmatch(r'/Game/(?:\w+/)*\w+', package)
                or EAL.does_asset_exist(package)):
            continue
        relative = package[len('/Game/'):] + '.uasset'
        filename = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir() + relative)
        if os.path.isfile(filename):
            files.add(filename)
    if files:
        unreal.AssetRegistryHelpers.get_asset_registry().scan_files_synchronous(sorted(files), True)


def previous_suit_mesh(entry):
    rename = entry.get('ownerRename') or {}
    old = rename.get('previousMeshPath', '')
    before, after = rename.get('fromRoot', ''), rename.get('toRoot', '')
    branch = {'skeletalMesh': '/Mesh/SkeletalMesh/SK_', 'staticMesh': '/Mesh/StaticMesh/SM_'}.get(entry['kind'])
    if (branch and before.startswith(ROOT) and before.rpartition('/')[0] == after.rpartition('/')[0]
            and entry['targetPath'].startswith(after + branch) and old.startswith(before + branch)
            and re.fullmatch(r'/Game/(?:\w+/)*\w+', old)):
        return old
    return ''


def associated_directory_is_local(canonical, existing):
    # Hero outfits have an outer Mesh folder as well as an inner one. An old
    # sibling location is not authority to create a new mesh in another outfit.
    if canonical.startswith(ROOT) and canonical.rsplit('/', 1)[-1].startswith(('SK_', 'SM_')):
        outfit = canonical.rpartition('/Mesh/')[0]
        if '/Mesh/' in outfit and not existing.casefold().startswith(outfit.casefold() + '/'):
            return False
    # An individual public material link is not a folder relocation. Material
    # siblings may follow a legacy directory only inside their own character.
    if not canonical.rsplit('/', 1)[-1].startswith(('MI_', 'M_')):
        return True
    # An old formal-material link to a Blockout instance is not a directory
    # migration. Otherwise every new formal sibling inherits /Blockout too.
    if bool(re.search(r'/Blockout(?:/|$)', canonical, re.I)) != bool(re.search(r'/Blockout(?:/|$)', existing, re.I)):
        return False
    root, separator, _ = canonical.partition('/Mesh/')
    if separator:
        # Hero outfits have an additional /Mesh/<outfit> layer.
        if '/Hero/' in root:
            remainder = canonical.split('/Mesh/', 1)[1]
            root += '/Mesh/' + remainder.split('/', 1)[0]
        return existing.casefold().startswith(root.casefold() + '/')
    return canonical.rsplit('/', 1)[0].casefold() == existing.rsplit('/', 1)[0].casefold()


def formal_blockout_repairs(entry, obj, planned):
    """Upgrade verified generated color slots to the planned production MI."""
    if (entry.get('kind') != 'staticMesh' or entry.get('config', {}).get('family') not in ('monster', 'npc')
            or entry.get('config', {}).get('materialMode') == 'blockout' or not hasattr(obj, 'get_editor_property')):
        return {}
    repairs = {}
    prefix = entry['key'].split(':', 1)[0] + ':'
    for slot in obj.get_editor_property('static_materials'):
        name = slot_name(slot)
        key = entry.get('materials', {}).get(name)
        target = planned.get(key, {})
        if not slot.material_interface or target.get('kind') != 'material' or target.get('config', {}).get('blockoutMaterial'):
            continue
        old = receipt(slot.material_interface)
        owner = str(EAL.get_metadata_tag(slot.material_interface, KEY) or '')
        if (owner.startswith(prefix) and ':blockout:' in owner and old.get('key') == owner
                and old.get('config', {}).get('blockoutMaterial')):
            repairs[name] = key
    return repairs


def inspect_progress(job, percent, stage):
    # Apply revalidates the plan first. Keep both phases on one increasing scale.
    if job.get('phase') == 'apply':
        percent = int(percent * 0.3)
    if hasattr(unreal, 'log'):
        unreal.log('AssetHiveSuitProgress:%d|%s' % (percent, stage))


def inspect(job):
    inspect_progress(job, 2, '正在查找 UE 中已关联的资源…')
    from types import SimpleNamespace
    import assethive_association_sync as association_rules
    association_api = SimpleNamespace(**globals())
    if job.get('removalOnly'):
        import assethive_resource_removals
        return assethive_resource_removals.inspect(job, [], read_registry(), association_api)
    import assethive_existing_materials as existing_materials
    preserve_materials = bool(job.get('preserveExistingMaterials') and not job.get('associationSync'))
    normalize_item_parent(job)
    normalize_character_lod_policy(job)
    normalize_shared_blockout(job)
    normalize_monster_weapon_names(job)
    # A long-running editor may predate the P4 sync. Resolve the known files
    # before matching existing assets so a missed package is never a new import.
    rescan_local_suit_files(path for suit in job['suits'] for item in suit['entries']
                            if item['targetPath'].startswith(ROOT)
                            for path in (item['targetPath'], previous_suit_mesh(item), item.get('skeletonPath'),
                                         (item.get('config') or {}).get('parentPath')) if path)
    if job.get('autoAssociate') and not job.get('associationSync'):
        import assethive_auto_association
        assethive_auto_association.prepare(job, association_api)
    if job.get('associationSync'):
        from types import SimpleNamespace
        import assethive_association_sync
        assethive_association_sync.prepare(job, SimpleNamespace(**globals()))
    records = registry_for_send(job)
    skeleton_warnings = {}
    # A missing/new sibling belongs in the directory already associated by the
    # user, rather than recreating the desktop's historical folder alongside it.
    directories = {}
    for saved in records.values():
        canonical, existing = saved.get('associationCanonicalPath'), saved.get('associationExistingPath')
        if canonical and existing and associated_directory_is_local(canonical, existing):
            directories.setdefault(canonical.rsplit('/', 1)[0], set()).add(existing.rsplit('/', 1)[0])
    for suit in job['suits']:
        for entry in suit['entries']:
            directory, _, name = entry['targetPath'].rpartition('/')
            destinations = directories.get(directory, set())
            if len(destinations) == 1 and not entry.get('destinationExplicit'):
                inherited = next(iter(destinations)) + '/' + name
                previous = records.get(entry['key'], {})
                # Repeat sends of a newly created sibling retain that inherited
                # directory too. An actual filename change still remains a rename.
                if not previous or previous.get('targetPath') == inherited:
                    entry['targetPath'] = inherited
    import assethive_material_handoff
    planned = {entry['key']: entry for suit in job['suits'] for entry in suit['entries']}
    def saved_material_entry(key, target=None):
        previous = records.get(key, {})
        obj = load(previous.get('path')) or load(target or planned.get(key, {}).get('targetPath'))
        if not obj or str(EAL.get_metadata_tag(obj, KEY)) not in ('', key):
            return None
        saved = receipt(obj, previous)
        if saved.get('key') != key and not isinstance(obj, (unreal.StaticMesh, unreal.SkeletalMesh)):
            return None
        if isinstance(obj, (unreal.StaticMesh, unreal.SkeletalMesh)):
            # Resolve the actual material references, including on a teammate's
            # machine where the local Saved registry has never existed.
            saved = dict(saved)
            saved['kind'] = 'skeletalMesh' if isinstance(obj, unreal.SkeletalMesh) else 'staticMesh'
            saved['path'] = object_path(obj)
            slots = obj.get_editor_property('materials' if isinstance(obj, unreal.SkeletalMesh) else 'static_materials')
            saved['slotNames'] = [slot_name(slot) for slot in slots]
            def verified_material_path(path):
                material = load(path)
                return object_path(material) if isinstance(material, unreal.MaterialInterface) else ''
            saved['externalMaterials'] = assethive_material_handoff.recover_empty_bindings(
                {slot_name(slot): object_path(slot.material_interface) for slot in slots if slot.material_interface},
                saved, saved['slotNames'],
                lambda key: records.get(key, {}).get('path') or planned.get(key, {}).get('targetPath'),
                verified_material_path)
            saved['materials'] = {}
        return saved
    def material_geometry_matches(entry, static):
        library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
        if not library or not hasattr(library, 'get_static_material_geometry'):
            raise RuntimeError('请更新 AssetHive UE 插件，以核验 SM/SK 材质对应的模型分区')
        reference = load(static.get('path'))
        model = None
        parsed_reference = None
        try:
            if not reference and static.get('sourcePath'):
                with open(static['sourcePath'], 'rb') as stream:
                    if hashlib.file_digest(stream, 'sha256').hexdigest() != static.get('sourceHash'):
                        raise RuntimeError('美术模型在检查后发生变化，请重新检查')
                parsed_reference = library.parse_link_mesh_source(unreal.StaticMesh(), static['sourcePath'])
                reference = parsed_reference
            if not reference:
                return {}
            model = library.parse_link_mesh_source(reference, entry['sourcePath'])
            if not model:
                return {}
            source = json.loads(library.get_static_material_geometry(model))
            target = json.loads(library.get_static_material_geometry(reference))
            return {slot: [name for name, signature in target.items() if signature and signature == value]
                    for slot, value in source.items() if value}
        finally:
            if model:
                library.release_link_mesh_source(model)
            if parsed_reference:
                library.release_link_mesh_source(parsed_reference)
    inspect_progress(job, 14, '正在核对材质和模型的对应关系…')
    assethive_material_handoff.prepare(job, saved_material_entry,
                                      lambda key: records.get(key, {}).get('path') or planned.get(key, {}).get('targetPath'),
                                      material_geometry_matches)
    planned.update((item['key'], item) for suit in job['suits'] for item in suit['entries'])
    templates = job.get('materialTemplates', {})
    configured_paths = set()
    for suit in job['suits']:
        for item in suit['entries']:
            apply_template_path(item, templates)
            if item.get('templateSource'):
                configured_paths.add(item['config']['parentPath'])
            configured_paths.update(rule['to'] for rule in item.get('publicMaterialRules', []))
    if configured_paths:
        rescan_local_suit_files(configured_paths, configured=True)
    rescan_local_suit_files(path for suit in job['suits'] for item in suit['entries']
                            if item['kind'] in ('skeletalMesh', 'staticMesh') and item['targetPath'].startswith(ROOT)
                            for path in item.get('externalMaterials', {}).values())
    deleted_owners = set(job.get('deletedOwnerIds', [])) - {suit['assetId'] for suit in job['suits']}
    resources = [(suit, entry) for suit in job['suits'] for entry in suit['entries']]
    planned_statics = {entry['targetPath'].split('.', 1)[0].casefold() for _, entry in resources if entry['kind'] == 'staticMesh'}
    legacy_keys = {entry['key']: [key for key, saved in records.items()
                                  if key != entry['key'] and legacy_export_matches(entry, key, saved)]
                   for _, entry in resources}
    unresolved = []
    located = {}
    for _, entry in resources:
        previous = records.get(entry['key'], {})
        obj = load(previous.get('path'))
        if obj and (str(EAL.get_metadata_tag(obj, KEY)) == entry['key'] or previous.get('linkOnly') and not str(EAL.get_metadata_tag(obj, KEY))
                    or preserve_materials and existing_materials.known(entry, obj, previous, association_api)
                    or association_rules.blockout_slot_transition(entry, obj, planned.values(), association_api)
                    or association_rules.reuse_slot_material(entry, obj, planned.values(), association_api)
                    or previous.get('sharedMeshOwner') == str(EAL.get_metadata_tag(obj, KEY))
                    and shared_weapon_matches(obj, entry, records, planned)):
            located[entry['key']] = [obj]
        elif previous:
            unresolved.append(entry['key'])
    inspect_progress(job, 20, '正在核对 UE 资源归属…')
    # Query every identity, so copying an owned asset also surfaces an ambiguity.
    indexed = owned_objects(list({entry['key'] for _, entry in resources}
                                 | {key for keys in legacy_keys.values() for key in keys}))
    for key, matches in indexed.items():
        if matches:
            located[key] = matches
    rows = []
    replacing = {}
    for position, (suit, entry) in enumerate(resources):
        label = '正在检查骨架' if entry['kind'] == 'skeletalMesh' else '正在检查资源'
        inspect_progress(job, 25 + position * 50 // len(resources),
                         '%s %d/%d · %s' % (label, position + 1, len(resources), entry['name']))
        row = {'assetId': suit['assetId'], 'key': entry['key'], 'name': entry['name'], 'kind': entry['kind'],
               'partSlot': entry.get('partSlot', ''), 'targetPath': entry['targetPath'], 'status': 'ready', 'action': 'added', 'message': ''}
        pose_bone = ''
        try:
            previous = records.get(entry['key'], {})
            matches = located.get(entry['key'], [])
            # A location-only link intentionally does not stamp its UObject.
            # Even one indexed copy must not replace that confirmed destination.
            selected = confirmed_identity_target(entry, previous)
            if selected:
                matches = [selected]
            elif len(matches) > 1:
                row['identityCandidates'] = sorted({object_path(obj) for obj in matches if obj})
                raise RuntimeError('多个 UE 对象具有相同来源身份，请先明确目标：' + '、'.join(row['identityCandidates']))
            target_obj = load(entry['targetPath'])
            previous_name_obj = load(entry.get('weaponPreviousPath'))
            if previous_name_obj and target_obj and previous_name_obj != target_obj:
                raise RuntimeError('新旧武器名称对应不同 UE 对象，请联系 TA 核对，未覆盖')
            target_obj = target_obj or previous_name_obj
            legacy_matches = []
            if not matches and not target_obj:
                for old_key in legacy_keys.get(entry['key'], []):
                    candidates = indexed.get(old_key, [])
                    if not candidates:
                        candidate = load(records.get(old_key, {}).get('path'))
                        candidates = [candidate] if candidate else []
                    for candidate in candidates:
                        if candidate not in legacy_matches:
                            legacy_matches.append(candidate)
                if len(legacy_matches) > 1:
                    raise RuntimeError('多个旧 AssetHive 归属对象符合当前资源，不能自动选择')
            obj = matches[0] if matches else target_obj or (legacy_matches[0] if legacy_matches else None)
            prior_mesh = previous_suit_mesh(entry)
            if not obj and prior_mesh:
                raise RuntimeError('UE 未找到已关联的套装模型，请同步新旧目录后重新检查，未创建副本。' + prior_mesh)
            previous = records.get(entry['key'], {})
            previous_obj = load(previous.get('path'))
            if obj and not association_rules.material_stage_matches(entry, obj, association_api):
                # Old location links may point production material keys at a
                # Blockout MI. Keep that MI and use the production destination.
                candidate = load(entry['targetPath'])
                if candidate and not association_rules.material_stage_matches(entry, candidate, association_api):
                    raise RuntimeError('目标位置属于另一阶段的材质；Blockout 与正式材质不能互相覆盖。')
                obj, previous, previous_obj = candidate, {}, None
            previous_owner = str(EAL.get_metadata_tag(previous_obj, KEY) or '') if previous_obj else ''
            shared_keys = set(entry.get('sharedReferenceKeys', [])) | set(entry.get('associationReferenceKeys', []))
            if (previous_owner and previous_owner not in shared_keys | {entry['key']}
                    and previous.get('preservedMaterialOwner') != previous_owner
                    and not association_rules.blockout_slot_transition(entry, previous_obj, planned.values(), association_api)
                    and not association_rules.reuse_slot_material(entry, previous_obj, planned.values(), association_api)
                    and not legacy_export_matches(entry, previous_owner, receipt(previous_obj))):
                # The old link now belongs to a different resource. It is not
                # evidence that this entry was deleted, nor a baseline to reuse.
                previous = {}
            # Existence is independent of material/rig validation. A blocked
            # existing mesh must not be advertised as a new import.
            if obj:
                if association_rules.legacy_static_stage_upgrade(entry, obj, association_api):
                    row.update(legacyStageUpgrade=True, message='旧版 Blockout 模型将原位升级为正式资产。')
                row.update(path=object_path(obj), action='updated')
                preserve_existing_character_layout(entry, previous if previous.get('linkOnly') else receipt(obj, previous) or previous, object_path(obj))
                row['targetPath'] = entry['targetPath']
                if entry.get('kind') == 'material' and entry.get('materialType') == '':
                    import assethive_content_compare
                    from types import SimpleNamespace
                    assethive_content_compare.inherit_material_type(obj, entry, SimpleNamespace(**globals()))
                    if entry.get('materialType'):
                        row['materialType'] = entry['materialType']
            elif previous:
                row.update(action='restore')
            check_weapon_static_target(entry, row, obj, previous, planned_statics)
            if (previous.get('linkedSkeletonPath') and entry.get('config', {}).get('ownSkeleton')
                    and not entry.get('config', {}).get('skeletonOverride')
                    and same_ue_package(previous.get('targetPath'), entry.get('targetPath'))
                    and same_ue_package(previous.get('linkedCanonicalSkeletonPath', previous.get('skeletonPath')), entry.get('skeletonPath'))
                    and not missing_owned_weapon_rig(entry, previous['linkedSkeletonPath'], obj)):
                entry['linkedSkeletonPath'] = previous['linkedSkeletonPath']
                entry['linkedCanonicalSkeletonPath'] = previous.get('linkedCanonicalSkeletonPath', previous.get('skeletonPath'))
                entry['skeletonPath'] = previous['linkedSkeletonPath']
                entry['config'] = {**entry['config'], 'ownSkeleton': False, 'createPhysicsAsset': False}
                catalog = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
                if not catalog or not hasattr(catalog, 'get_link_skeleton_bones'):
                    raise RuntimeError('请更新正式插件，以验证已关联模型的骨架')
                entry['targetBones'] = json.loads(catalog.get_link_skeleton_bones(load(entry['skeletonPath'])))
            if association_rules.reuse_slot_material(entry, obj, planned.values(), association_api):
                row.update(action='unchanged', reuseSlotMaterial=True,
                           message='沿用已对应的材质，不新建黑色材质。')
                rows.append(row)
                continue
            if entry['kind'] == 'skeletalMesh':
                # Recompute on every check, including apply's recheck. This flag
                # is never trusted from the desktop or a previous receipt.
                entry['skeletonImportRequired'] = True
                if obj and entry.get('skeletonPath') and hasattr(obj, 'get_editor_property'):
                    pose_bone = mismatched_pose_bone(job, obj, entry)
                    actual_skeleton = obj.get_editor_property('skeleton')
                    prior = receipt(obj, previous)
                    if (not pose_bone and same_ue_package(object_path(actual_skeleton), entry.get('skeletonPath'))
                            and (same_mesh_source(prior, entry) or imported_source_matches(obj, entry))):
                        entry['skeletonImportRequired'] = False
            known_existing = preserve_materials and existing_materials.known(entry, obj, previous, association_api)
            blockout = (not job.get('associationSync') and obj and entry['kind'] == 'staticMesh'
                        and entry.get('config', {}).get('family') in SHARED_BLOCKOUT_FAMILIES
                        and entry['config'].get('materialMode') == 'blockout')
            prior_ai = blockout and blockout_stage_receipt(obj, previous).get('config', {}).get('blockoutVariant') == 'shared'
            if prior_ai and entry['config'].get('blockoutVariant') != 'shared':
                raise RuntimeError('该部件已升级至 AITex，不能用原色 Blockout 覆盖。请刷新资产。')
            upgrade = blockout and not prior_ai and shared_blockout_mesh(entry, planned)
            if upgrade:
                retiring = retiring_blockout_materials(suit, entry, obj)
                if retiring:
                    row['replacingBlockout'] = sorted(retiring)
                    for old_key, item in retiring.items():
                        replacing.setdefault(old_key, (item, set()))[1].add(entry['key'])
            repairs = formal_blockout_repairs(entry, obj, planned) if obj and not job.get('associationSync') else {}
            slot_repairs = existing_materials.preserve_slots(entry, obj, association_api, planned) if known_existing and not upgrade else []
            if repairs:
                entry['materials'].update(repairs)
                for slot in repairs:
                    entry.get('externalMaterials', {}).pop(slot, None)
            if repairs or slot_repairs:
                row['repair'] = sorted(set(repairs).union(slot_repairs))
            if known_existing and entry.get('kind') == 'material':
                additions = existing_materials.missing_texture_bindings(obj, entry, association_api, previous)
                owner = str(EAL.get_metadata_tag(obj, KEY) or '')
                row.update(action='updated' if additions else 'unchanged',
                           preserveExistingMaterial=True, newTextureBindings=additions,
                           effectiveDependencies=[value['key'] for value in additions.values()],
                           effectiveUnresolvedMaterials=[], effectiveExternalMaterials={}, message='')
                if owner and owner != entry['key']:
                    row['preservedMaterialOwner'] = owner
                rows.append(row)
                continue
            validate_entry(entry, deleted_owners)
            if obj:
                check_existing_mesh_slots(obj, entry, previous)
                key = str(EAL.get_metadata_tag(obj, KEY))
                if not key and previous.get('linkOnly') and same_ue_package(previous.get('path'), object_path(obj)):
                    key = entry['key']
                row['path'] = object_path(obj)
                if key != entry['key']:
                    old = receipt(obj) or records.get(key, {})
                    shared_adoption = job.get('associationSync') and key in entry.get('associationReferenceKeys', [])
                    shared_weapon = bool(key and shared_weapon_matches(obj, entry, records, planned))
                    blockout_transition = association_rules.blockout_slot_transition(entry, obj, planned.values(), association_api)
                    if key and not blockout_transition and not shared_weapon and not shared_adoption and not legacy_export_matches(entry, key, old):
                        raise RuntimeError('此目标属于另一个库资产，不能覆盖')
                    legacy_blockout = legacy_blockout_key_matches(entry, key, old)
                    legacy_blockout_mesh = legacy_blockout_mesh_key_matches(entry, key, old)
                    if shared_weapon:
                        row.update(action='unchanged', sharedMeshOwner=key,
                                   message='与已有武器的模型和材质相同，直接共用，无需重复发送。')
                    elif legacy_blockout or legacy_blockout_mesh or blockout_transition or key and key.split(':', 1)[0] in deleted_owners:
                        saved = reassociated_receipt(old, key, entry['key'])
                        same = all(saved.get(field) == entry.get(field) for field in
                                   ('sourceHash', 'config', 'skeletonPath', 'textures', 'materials', 'externalMaterials'))
                        row.update(action='relinked' if same else 'updated', oldKey=key,
                                   message='将更新这个槽的旧 Blockout 材质，保留原位置。' if legacy_blockout or blockout_transition else '旧库资产已删除，已自动匹配；确认发送后重新关联')
                        if entry['kind'] == 'material':
                            current = current_material_values(obj, entry)
                            row['currentMaterial'] = current
                            # Identity-only migration must retain UE appearance.
                            # No source or settings changed, so there is nothing to overwrite.
                            if not same and material_conflicts(current, saved, entry):
                                row.update(status='conflict', message='UE 材质已手调：选择保留 UE 或采用本次映射')
                    else:
                        row.update(status='conflict', action='adopt', oldKey=key,
                                   message=('检测到同一规范资源的旧 AssetHive 归属；确认接管后更新，UE 对象不会被删除'
                                            if key else '同名 UE 资产尚未关联；确认关联后更新，UE 对象不会被删除'))
                else:
                    saved = receipt(obj, previous)
                    # A material handoff can change the effective plan after the
                    # desktop fingerprint was computed. Compare actual fields.
                    same_fingerprint = not slot_repairs and not entry.get('materialHandoff') and saved.get('fingerprint') == entry['fingerprint']
                    same_content = same_entry_content(saved, entry)
                    if not same_content and entry['kind'] in ('staticMesh', 'skeletalMesh') and same_mesh_source(saved, entry):
                        comparable = {**entry, 'materials': saved.get('materials'), 'externalMaterials': saved.get('externalMaterials')}
                        if same_entry_content(saved, comparable):
                            # Handoff resolves managed bindings into actual UE
                            # paths. That representation change is not an edit.
                            import assethive_content_compare
                            same_content = not assethive_content_compare.mesh_material_changes(obj, entry, records, planned, association_api)
                    row['action'] = 'unchanged' if same_fingerprint or same_content else 'updated'
                    if row['action'] == 'updated':
                        row['message'] = '将更新已关联位置，不会新增一份。'
                        if entry['kind'] == 'texture':
                            describe_texture_update(obj, entry, saved, row)
                        else:
                            import assethive_content_compare
                            from types import SimpleNamespace
                            assethive_content_compare.describe(obj, entry, records, planned, row, SimpleNamespace(**globals()))
                    if entry['kind'] in ('staticMesh', 'skeletalMesh'):
                        reset_pending = lod_reset_pending(obj, entry)
                        lod_report = None if reset_pending else lod_policy_report(obj, entry)
                        if reset_pending:
                            row.update(action='updated', message='本次将更新基础模型并清理失效的旧 LOD；有配套 LOD1 时自动生成后续等级')
                        if lod_report:
                            row['lodReport'] = lod_report
                            if lod_report.get('waitingForRig'):
                                row['message'] = '等待新版骨骼模型：SM LOD1 与当前 SK LOD0 不匹配；旧 SK LOD1–5 已清理。新版 SK 发送后将使用已有 SM LOD1 自动生成。'
                            if (lod_report.get('pending') or lod_report.get('missingManual')) and row['action'] == 'unchanged':
                                row.update(action='updated', message=('将导入随模型提供的独立骨骼 LOD' if artist_skeletal_lods(entry)
                                                                   else '将重新验证美术 LOD，并补齐自动减面等级'))
                            elif lod_report.get('missing'):
                                row['message'] = ('请补充美术 LOD1 后自动生成 LOD2–5；本次仍可发送已有模型' if entry.get('config', {}).get('lodPolicy') == 'lod1-reduction-v2'
                                                  else '未配置减面设置：' + '、'.join('LOD' + str(index) for index in lod_report['missing']) + '；本次仍可发送美术模型')

                    # A manually moved object stays where the user put it unless the canonical name changed.
                    move_from = object_path(obj) if prior_mesh else previous.get('targetPath')
                    if move_from and not same_ue_package(move_from, entry['targetPath']):
                        collision = load(entry['targetPath'])
                        if collision and collision != obj:
                            raise RuntimeError('改名目标已被其他 UE 对象占用')
                        row['action'] = 'renamed' if row['action'] == 'unchanged' else 'updatedRenamed'
                        if entry.get('ownerRename'):
                            row['message'] = '整套改名：将资源移至新资产文件夹并保留引用。'
                    if entry['kind'] == 'material' and row['action'] not in ('unchanged', 'renamed'):
                        current = current_material_values(obj, entry)
                        row['currentMaterial'] = current
                        if material_conflicts(current, saved, entry):
                            row.update(status='conflict', message='UE 材质已手调：选择保留 UE 或采用本次映射')
                if row['status'] == 'ready' and not known_existing and deferred_item_material_conflicts(obj, entry):
                    row.update(status='conflict', message='此玩法物件已有手动材质：选择保留 UE 材质，或采用新母材质映射')
            elif previous and not job.get('preserveExistingMaterials'):
                row.update(status='missing', action='restore', message='UE 中已缺失：选择补回或跳过本次')
        except Exception as error:
            row.update(status='blocked', message=str(error))
            if entry.get('skeletonConflict') and not entry['skeletonConflict']['confirmed']:
                row['status'] = 'confirmation'
        if pose_bone and row['status'] == 'ready' and not row.get('sharedMeshOwner'):
            row.update(action='updatedRenamed' if row['action'] in ('renamed', 'updatedRenamed') else 'updated',
                       repairImportSettings=True, poseMismatchBone=pose_bone,
                       message=pose_bone + ' 的参考姿势与 FBX 第 0 帧不一致，将按第 0 帧重导模型。')
            try:
                if private_root_repair(obj, entry, pose_bone):
                    row.update(repairOwnedRoot=True, message=row['message'] + ' 同步修复该模型独用骨架的参考姿势。')
            except Exception as error:
                row.update(status='blocked', message=str(error))
        if row['status'] == 'ready' and not row.get('sharedMeshOwner') and legacy_fbx_reimport_required(obj, entry):
            row.update(action='updatedRenamed' if row['action'] in ('renamed', 'updatedRenamed') else 'updated',
                       repairImportSettings=True, message='将重新导入当前 FBX，修复旧导入记录与模型内容不一致。')
        if entry.get('associationMergePaths'):
            row['sharedMergePaths'] = entry['associationMergePaths']
            if row['action'] == 'unchanged':
                row['action'] = 'updated'
        row['effectiveDependencies'] = list(entry.get('materials', entry.get('textures', {})).values())
        row['effectiveUnresolvedMaterials'] = entry.get('unresolvedMaterials', [])
        row['effectiveExternalMaterials'] = entry.get('externalMaterials', {})
        if entry.get('kind') in ('staticMesh', 'skeletalMesh'):
            row['sourceHash'] = entry.get('sourceHash', '')
        if entry.get('kind') == 'skeletalMesh':
            if entry.get('skeletonParentChanges') and row['action'] == 'unchanged':
                row['action'] = 'updated'
            row['materialBindings'] = entry.get('materialBindings', [])
            if entry.get('skeletonConflict'):
                row['skeletonConflict'] = entry['skeletonConflict']
            row['skeletonPath'] = entry.get('skeletonPath', '')
            row['skeletonAddedBones'] = entry.get('skeletonAddedBones', [])
            row['materialSourceMode'] = entry.get('materialSourceMode', entry.get('config', {}).get('materialMode', 'formal'))
            row['sourceHash'] = entry.get('sourceHash', '')
            row['submissionWarnings'] = skeleton_submission_warnings(entry, skeleton_warnings)
        if entry.get('config', {}).get('untexturedBlack') and row['status'] not in ('blocked', 'failed'):
            row['message'] = '未找到贴图，使用黑色材质实例'
        rows.append(row)
    missing = {row['key'] for row in rows if row['status'] == 'missing'}
    row_by_key = {row['key']: row for row in rows}
    for _, entry in resources:
        row = row_by_key[entry['key']]
        if row['action'] != 'unchanged' or row['status'] != 'ready' or row.get('preserveExistingMaterial'):
            continue
        obj = load(row.get('path'))
        repair = []
        if entry['kind'] == 'material' and 'blockoutMaterial' not in entry.get('config', {}):
            parameters = material_parameters(obj, entry)
            overrides = {str(value.parameter_info.name): value.parameter_value for value in obj.get_editor_property('texture_parameter_values')}
            # A deleted override resolves to the parent's fallback texture via MEL.
            # Inspect the actual override so restoration can reconnect it without touching other values.
            repair = [channel for channel, key in entry['textures'].items()
                      if key in missing and parameters.get(channel) in overrides and not overrides[parameters[channel]]]
            saved = receipt(obj, records.get(entry['key']))
            if material_vt_switch_mismatch(obj, entry):
                # Rebind all channels after switching: UE can reset parameter overrides.
                repair += list(entry.get('textures', {}))
                row['message'] = '先修正材质 Use VT 开关，再重新绑定贴图'
            if not saved.get('materialBindingVersion'):
                current = current_material_values(obj, entry)
                applied = saved.get('appliedMaterial', {}).get('textures', {})
                repair += [channel for channel in entry['textures'] if parameters.get(channel) not in overrides
                           and current['textures'].get(channel) == applied.get(channel)]
        elif entry['kind'] in ('staticMesh', 'skeletalMesh'):
            slots = obj.get_editor_property('static_materials' if entry['kind'] == 'staticMesh' else 'materials')
            # The mapping is already validated. An empty slot needs repair even
            # when its material still exists; do not overwrite nonempty UE edits.
            repair = list(row.get('repair', []))
            for slot in slots:
                name = mapped_slot_name(slot_name(slot), entry, len(slots))
                placeholder = name == '__DEFAULT' and slot_name(slot) == 'WorldGridMaterial'
                if (not slot.material_interface or (placeholder and is_default_mesh_material(slot.material_interface))) and (
                        entry.get('materials', {}).get(name) or entry.get('externalMaterials', {}).get(name)):
                    repair.append(name)
            repair += [slot_name(slot) for slot in slots
                       if slot_name(slot) in entry.get('publicMaterialChangedSlots', [])
                       and object_path(slot.material_interface) != object_path(load(entry.get('externalMaterials', {}).get(slot_name(slot))))]
        if weapon_physics_enabled(entry) and not obj.get_editor_property('physics_asset'):
            row.update(action='updated', message='补充武器物理资产')
        elif repair:
            row.update(action='repair', repair=repair, message='补齐已管理的贴图或材质引用')
        elif item_static_mesh(job, entry) and item_collision_pending(obj):
            row.update(action='repair', repairItemCollisionOnly=True, message='补齐道具简单碰撞，保留模型和材质')
    import assethive_shared_references
    from types import SimpleNamespace
    shared_keys = {key for _, entry in resources for key in entry.get('sharedReferenceKeys', [])}
    inspect_progress(job, 76, '正在核对共享材质和贴图…')
    shared_index = owned_objects(list(shared_keys)) if shared_keys else {}
    shared_api = SimpleNamespace(**globals())
    shared_api.owned_objects = lambda keys: {key: shared_index.get(key, []) for key in keys}
    for _, entry in resources:
        row = row_by_key[entry['key']]
        if row['status'] == 'blocked' or row.get('reuseSlotMaterial') or entry['kind'] not in ('texture', 'material'):
            continue
        previous = records.get(entry['key'], {})
        entry['associationReferencePaths'] = sorted(set(entry.get('associationReferencePaths', [])) | set(previous.get('associationReferencePaths', [])))
        try:
            updates = assethive_shared_references.plan(entry, previous, records, shared_api)
            if updates:
                row['sharedReferenceUpdates'] = updates
                if row['action'] == 'unchanged':
                    row['action'] = 'repair'
                row['message'] = (row.get('message', '') + ' 本次会同步 ' + str(len(updates)) + ' 个模型或材质的共享引用，无需重新绑定。').strip()
        except Exception as error:
            row.update(status='blocked', message=str(error))
    import assethive_monster_bones as monster_bones
    for _, entry in resources:
        row = row_by_key[entry['key']]
        if (row['status'] != 'ready' or row.get('sharedMeshOwner') or row['action'] in ('retained', 'renamed', 'relinked')
                or not monster_bones.is_body(job, entry)):
            continue
        try:
            monster_bones.plan(entry, row, load(row.get('path') or entry['targetPath']),
                               load(entry['skeletonPath']), check_skeleton_extension_source_control)
        except Exception as error:
            row.update(status='blocked', message=str(error))
    # Compute protection after repairs and conflict decisions, before hashing the plan.
    import assethive_sk_inventory
    meshes = [entry for _, entry in resources if entry['kind'] == 'skeletalMesh']
    for position, entry in enumerate(meshes):
        row = row_by_key[entry['key']]
        if row['status'] in ('blocked', 'missing') or row['action'] in ('unchanged', 'retained', 'repair', 'renamed', 'relinked'):
            continue
        try:
            inspect_progress(job, 80 + position * 16 // len(meshes), '正在核对布料引用与分区 · ' + entry['name'])
            model = load(row.get('path') or entry['targetPath'])
            if model:
                assethive_sk_inventory.protect_reimport(model, entry, row, receipt(model, records.get(entry['key'])),
                                                       association_api, job.get('clothDeliveries', {}).get(entry['key']))
        except Exception as error:
            row.update(status='blocked', message=str(error))
    inspect_progress(job, 97, '正在汇总本次变更…')
    current_keys = {entry['key'] for _, entry in resources}
    for suit in job['suits']:
        if suit.get('selectedSlot'):
            continue
        for key, previous in records.items():
            if previous.get('assetId') == suit['assetId'] and key not in current_keys:
                rows.append({'assetId': suit['assetId'], 'key': key, 'name': previous.get('name', key),
                             'action': 'retained', 'status': 'unchanged', 'path': previous.get('path', ''),
                             'message': '未包含在本次发送中，UE 保留'})
    if replacing:
        import assethive_resource_removals
        if not hasattr(assethive_resource_removals, 'inspect_blockout_replacement'):
            import importlib
            importlib.reload(assethive_resource_removals)
        return assethive_resource_removals.inspect_blockout_replacement(job, rows, records, association_api, replacing)
    if job.get('removals'):
        import assethive_resource_removals
        return assethive_resource_removals.inspect(job, rows, records, association_api)
    return {'entries': rows, 'inspectToken': digest([rows, templates] if templates else rows)}


def validate_lod_sources(entry):
    if skeletal_lods_paused(entry):
        return None
    skin_source = entry.get('config', {}).get('skinLodSource')
    if skin_source:
        if entry['kind'] != 'skeletalMesh' or skin_source.get('version') != 1 or skin_source.get('sourceLod') not in (0, 1):
            raise RuntimeError('SM → SK LOD 来源配置无效')
        library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
        if not library or not hasattr(library, 'complete_skinned_lods_from_static'):
            raise RuntimeError('请更新并重启 UE 插件，以从 SM LOD1 生成蒙皮 LOD')
        if not skin_source.get('sourcePath', '').lower().endswith('.fbx'):
            raise RuntimeError('SM LOD1 来源必须为 FBX')
        with open(skin_source['sourcePath'], 'rb') as stream:
            if hashlib.file_digest(stream, 'sha256').hexdigest() != skin_source.get('sourceHash'):
                raise RuntimeError('SM LOD1 文件已变化，请重新检查')
    levels = entry.get('config', {}).get('lodSources', [])
    for index, source in enumerate(levels, 1):
        if source.get('index') != index or not source.get('sourcePath', '').lower().endswith('.fbx'):
            raise RuntimeError('LOD 等级必须连续且来源必须为 FBX')
        with open(source['sourcePath'], 'rb') as stream:
            actual = hashlib.file_digest(stream, 'sha256').hexdigest()
        if actual != source.get('sourceHash'):
            raise RuntimeError('LOD 文件已变化，请重新检查：' + source['sourcePath'])


def lod_policy_report(obj, entry, regenerate=False, source_changed=True):
    if skeletal_lods_paused(entry):
        return None
    if artist_skeletal_lods(entry):
        manual = [0] + [source['index'] for source in entry['config']['lodSources']]
        # Inspect actual render data. Never request reduction or SM-to-SK transfer.
        report = json.loads(unreal.AssetHiveModelCatalogLibrary.complete_character_lods(obj, manual, False, False))
        if report.get('error') or 'levels' not in report:
            raise RuntimeError(report.get('error') or '请更新 UE 插件以核对手工 LOD')
        return dict(policy='artist-sk-v1', levels=report['levels'], count=report['count'],
                    missingManual=report.get('missingManual', []), automatic=[], pending=[], missing=[])
    policy = entry.get('config', {}).get('lodPolicy')
    if policy not in ('existing-settings-v1', 'lod1-reduction-v2'):
        return None
    library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
    skin_source = entry.get('config', {}).get('skinLodSource')
    if skin_source:
        if not library or not hasattr(library, 'complete_skinned_lods_from_static'):
            raise RuntimeError('请更新并重启 UE 插件，以从 SM LOD1 生成蒙皮 LOD')
        source_materials = skin_source.get('sourceMaterials', {})
        if not source_materials and entry.get('key'):
            records = read_registry()
            static_record = records.get(entry['key'].replace(':skeletalMesh:', ':staticMesh:'), {})
            source_materials = dict(static_record.get('externalMaterials', {}))
            for slot, key in static_record.get('materials', {}).items():
                if records.get(key, {}).get('path'):
                    source_materials[slot] = records[key]['path']
        def inspect_skin(build):
            args = (obj, skin_source['sourcePath'], skin_source['sourceHash'], skin_source['sourceLod'], build)
            return json.loads(library.complete_skinned_lods_from_static(*args,
                              json.dumps(source_materials, sort_keys=True)))
        report = inspect_skin(False)
        if report.get('error'):
            raise RuntimeError('蒙皮 LOD 生成失败：' + report['error'])
        wait_key = json.dumps([entry.get('sourceHash'), report.get('rigHash'),
                               skin_source['sourceHash'], skin_source['sourceLod'], source_materials], sort_keys=True)
        tag = 'AssetHive.SkinLOD.WaitingForRig'
        waiting = EAL.get_metadata_tag(obj, tag) == wait_key
        if regenerate and not waiting:
            result = inspect_skin(True)
            if result.get('error', '').startswith('SM LOD1 is not aligned with SK LOD0; skin transfer rejected'):
                # All generated descriptions are checked before native installation.
                # Keep LOD0, but do not leave an obsolete derived chain active.
                reset_model_lods(obj, entry)
                EAL.set_metadata_tag(obj, tag, wait_key)
                waiting = True
                report = inspect_skin(False)
            else:
                report = result
                if not report.get('error'):
                    EAL.remove_metadata_tag(obj, tag)
        if waiting:
            if report.get('count') != 1:
                if regenerate:
                    reset_model_lods(obj, entry)
                    report = inspect_skin(False)
                else:
                    report['pending'] = [1]
                    return report
            report.update(waitingForRig=True, pending=[], missing=[], automatic=[])
        if report.get('error'):
            raise RuntimeError('蒙皮 LOD 生成失败：' + report['error'])
        return report
    method = 'complete_character_lods' if policy == 'lod1-reduction-v2' else 'complete_configured_lods'
    if not library or not hasattr(library, method):
        raise RuntimeError('请更新 AssetHive UE 插件并重启编辑器，以使用自适应 LOD')
    manual = [0] + [source['index'] for source in entry.get('config', {}).get('lodSources', [])]
    waiting_for_lod1 = policy == 'lod1-reduction-v2' and entry.get('kind') == 'staticMesh' and 1 not in manual
    if waiting_for_lod1:
        regenerate = False
    args = (obj, manual, regenerate, source_changed) if policy == 'lod1-reduction-v2' and hasattr(library, 'get_character_lod_quality_version') else (obj, manual, regenerate)
    report = json.loads(getattr(library, method)(*args))
    if waiting_for_lod1:
        report.update(waitingForArtistLod1=True, pending=[], missingManual=[], automatic=[], missing=[1])
    return report


def verify_lod_report(entry, report):
    if skeletal_lods_paused(entry):
        return None
    if artist_skeletal_lods(entry):
        levels = (report or {}).get('levels', [])
        if (len(levels) != 1 + len(entry['config']['lodSources']) or report.get('missingManual')
                or any(row.get('index') != i or row.get('triangles', 0) <= 0 or row.get('source') != 'imported'
                       for i, row in enumerate(levels))):
            raise RuntimeError('骨骼模型手工 LOD 数量、来源或三角面不匹配，请检查原始层级。')
        return
    if report and report.get('waitingForRig'):
        if entry.get('kind') != 'skeletalMesh' or not entry.get('config', {}).get('skinLodSource') or report.get('count') != 1 or [r.get('index') for r in report.get('levels', [])] != [0]:
            raise RuntimeError('等待新版骨骼模型时必须仅保留 SK LOD0')
        return
    if reset_base_only(entry) and (not report or report.get('count') != 1
            or [level.get('index') for level in report.get('levels', [])] != [0]):
        raise RuntimeError('旧 LOD 清理未完成：本次仅提供 LOD0，UE 必须只保留 LOD0')
    if entry.get('config', {}).get('lodPolicy') != 'lod1-reduction-v2':
        return
    if not report or report.get('policy') != 'lod1-reduction-v2':
        raise RuntimeError('UE 未返回有效 LOD 验证结果，请更新插件并重试')
    if report.get('qualityVersion') != 1:
        raise RuntimeError('请更新并重启 UE 插件，以启用 LOD 结构保护')
    levels = {level['index']: level for level in report.get('levels', [])}
    manual = [0] + [s['index'] for s in entry.get('config', {}).get('lodSources', [])]
    if report.get('missingManual') or any(levels.get(i, {}).get('triangles', 0) <= 0 or levels[i].get('source') != 'imported' for i in manual):
        raise RuntimeError('UE 美术 LOD 未正确挂入或网格为空，请重新发送')
    if report.get('waitingForArtistLod1') and entry.get('kind') == 'staticMesh' and 1 not in manual:
        return
    if entry.get('config', {}).get('skinLodSource') or 1 in levels and levels[1].get('source') in ('imported', 'existing'):
        if report.get('missing') or report.get('pending') or any(levels.get(i, {}).get('triangles', 0) <= 0 or (levels[i].get('source') == 'generated' and not levels[i].get('structureVerified')) for i in range(2, 6)):
            report['reductionWarning'] = '模型已保存；自动 LOD 尚未全部生成，实际等级和面数见下方记录。'
            return
        stalled = [i for i in range(2, 6) if levels[i].get('source') == 'generated'
                   and levels.get(i - 1, {}).get('triangles', 0) > 2
                   and levels[i]['triangles'] >= levels[i - 1]['triangles']]
        if stalled:
            counts = '；'.join('LOD%d=%d，LOD%d=%d' % (i - 1, levels[i - 1]['triangles'], i, levels[i]['triangles']) for i in stalled)
            report['reductionWarning'] = '模型已更新；自动 LOD 实际面数：' + counts


def reset_base_only(entry):
    if skeletal_lods_paused(entry):
        return False
    config = entry.get('config', {})
    return bool(config.get('lodReset') and config.get('lodResetBaseCount') == 1
                and not config.get('lodSources') and not config.get('skinLodSource'))


def lod_reset_pending(obj, entry):
    if skeletal_lods_paused(entry):
        return False
    token = entry.get('config', {}).get('lodReset')
    if token and EAL.get_metadata_tag(obj, 'AssetHive.LodReset') != token:
        return True
    if reset_base_only(entry):
        kind = unreal.SkeletalMeshEditorSubsystem if entry['kind'] == 'skeletalMesh' else unreal.StaticMeshEditorSubsystem
        subsystem = unreal.get_editor_subsystem(kind) or unreal.get_default_object(kind)
        return subsystem.get_lod_count(obj) != 1
    return False


def reset_model_lods(obj, entry):
    if skeletal_lods_paused(entry):
        return None
    """Explicit base revision invalidation; only called during confirmed send."""
    kind = unreal.SkeletalMeshEditorSubsystem if entry['kind'] == 'skeletalMesh' else unreal.StaticMeshEditorSubsystem
    subsystem = unreal.get_editor_subsystem(kind) or unreal.get_default_object(kind)
    count = subsystem.get_lod_count(obj)
    if count > 1:
        ok = subsystem.remove_lods(obj, list(range(1, count))) if entry['kind'] == 'skeletalMesh' else subsystem.remove_lods(obj)
        if not ok or subsystem.get_lod_count(obj) != 1:
            raise RuntimeError('旧 LOD 清理失败，未记录本次更新成功')
    for index in range(1, max(count, 6)):
        for prefix in ('AssetHive.ComponentLOD.', 'AssetHive.LodSource.', 'AssetHive.SkinLOD.'):
            EAL.remove_metadata_tag(obj, prefix + str(index))


def apply_model_lods(obj, entry, previous=None):
    if skeletal_lods_paused(entry):
        return None
    levels = entry.get('config', {}).get('lodSources', [])
    adaptive = entry.get('config', {}).get('lodPolicy') in ('existing-settings-v1', 'lod1-reduction-v2')
    if entry.get('kind') == 'staticMesh' and entry.get('config', {}).get('lodPolicy') == 'lod1-reduction-v2' and not any(source.get('index') == 1 for source in levels):
        return lod_policy_report(obj, entry)
    if not levels and not adaptive:
        return
    validate_lod_sources(entry)
    subsystem_type = unreal.SkeletalMeshEditorSubsystem if entry['kind'] == 'skeletalMesh' else unreal.StaticMeshEditorSubsystem
    subsystem = unreal.get_editor_subsystem(subsystem_type) or unreal.get_default_object(subsystem_type)
    library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
    old_levels = {source['index']: source.get('sourceHash') for source in (previous or {}).get('config', {}).get('lodSources', [])}
    before = lod_policy_report(obj, entry) if adaptive or artist_skeletal_lods(entry) else None
    if artist_skeletal_lods(entry) and subsystem.get_lod_count(obj) > len(levels) + 1:
        raise RuntimeError('引擎有额外 LOD，保留现有层级，请先核对。')
    missing_manual = set((before or {}).get('missingManual', []))
    changed = []
    for source in levels:
        if old_levels.get(source['index']) == source.get('sourceHash') and source['index'] not in missing_manual and subsystem.get_lod_count(obj) > source['index']:
            continue
        if adaptive:
            library.protect_imported_lod(obj, source['index'])
        imported = subsystem.import_lod(obj, source['index'], source['sourcePath'])
        if imported != source['index']:
            raise RuntimeError('UE 导入 LOD 失败：LOD' + str(source['index']) + ' ' + source['sourcePath'])
        changed.append(source['index'])
        if adaptive:
            library.protect_imported_lod(obj, source['index'])
    if levels and subsystem.get_lod_count(obj) < levels[-1]['index'] + 1:
        raise RuntimeError('UE LOD 数量回读不一致')
    if previous and not changed and before and not any(before.get(field) for field in ('missing', 'pending', 'missingManual')):
        verify_lod_report(entry, before)
        return before
    report = lod_policy_report(obj, entry, True, source_changed=not previous or 1 in changed)
    verify_lod_report(entry, report)
    return report


def writable_skeleton(entry):
    target = load(entry['skeletonPath'])
    if not target:
        raise RuntimeError('无法读取目标骨架：' + entry['skeletonPath'])
    control = getattr(unreal, 'SourceControl', None)
    if control and control.is_enabled():
        if not EAL.checkout_loaded_asset(target):
            raise RuntimeError('无法签出待扩展的骨架：' + entry['skeletonPath'])
    else:
        path = entry['skeletonPath'].split('.', 1)[0]
        filename = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()), path[len('/Game/'):] + '.uasset')
        if os.path.exists(filename) and not os.access(filename, os.W_OK):
            raise RuntimeError('骨架文件只读，无法保存修改：' + filename)
    return target


def reimport_model(library, model, entry, options):
    # UE's FBX reimport factory replaces the task's import data with the mesh's
    # saved data. Set only the two pose options there and keep all artist settings.
    saved = {}
    if entry['kind'] == 'skeletalMesh' and entry.get('useT0AsRefPose', True):
        data = model.get_editor_property('asset_import_data')
        if isinstance(data, unreal.FbxSkeletalMeshImportData):
            saved = {key: data.get_editor_property(key) for key in ('update_skeleton_reference_pose', 'use_t0_as_ref_pose')}
    try:
        for key in saved:
            data.set_editor_property(key, options.skeletal_mesh_import_data.get_editor_property(key))
        if not library.reimport_linked_model(model, entry['sourcePath'], options):
            raise RuntimeError('模型自动重新导入失败，未要求手动选择源文件')
    except Exception:
        for key, value in saved.items():
            data.set_editor_property(key, value)
        raise


def import_file(entry, destination, repair_root=''):
    check_skeleton_extension_source_control(entry)
    if entry.get('skeletonAddedBones') or entry.get('skeletonParentChanges'):
        # Only confirmed imports may extend a shared skeleton. Check out before
        # FBX import mutates it; inspect never writes or checks anything out.
        target_skeleton = writable_skeleton(entry)
    if entry.get('skeletonParentChanges'):
        # Parse privately, without the live skeleton, before changing it. Native
        # code checks every actual parent against the exact approved changes.
        library = unreal.AssetHiveModelCatalogLibrary
        parsed = library.parse_link_mesh_source(unreal.SkeletalMesh(), entry['sourcePath'])
        try:
            if not parsed or not library.merge_confirmed_skeleton_hierarchy(parsed, target_skeleton, json.dumps(entry['skeletonParentChanges'])):
                raise RuntimeError('骨架更新未完成。请重新检查当前骨架与 FBX 的挂接位置，再确认发送。')
            if not EAL.save_loaded_asset(target_skeleton, only_if_is_dirty=True):
                raise RuntimeError('骨架修改未能保存：' + entry['skeletonPath'] + '。请检查 P4 签出和文件写入权限。')
        finally:
            if parsed:
                library.release_link_mesh_source(parsed)
    directory, name = destination.rsplit('/', 1)
    task = unreal.AssetImportTask()
    task.filename = entry['sourcePath']
    task.destination_path = directory
    task.destination_name = name
    task.automated = True
    task.replace_existing = True
    task.replace_existing_settings = False
    task.save = False
    previous_model = load(destination)
    previous_skeleton = previous_model.get_editor_property('skeleton') if entry['kind'] == 'skeletalMesh' and previous_model else None
    previous_physics = weapon_physics_for_import(entry, load(destination)) if weapon_physics_enabled(entry) else None
    if entry['kind'] == 'texture':
        task.factory = unreal.TextureFactory()
    if entry['kind'] == 'groom':
        if not entry['sourcePath'].lower().endswith('.abc') or not hasattr(unreal, 'GroomImportOptions'):
            raise RuntimeError('Groom 需要 ABC 以及启用的 Groom/Alembic Groom Importer 插件')
        task.factory = unreal.HairStrandsFactory()
        task.options = unreal.GroomImportOptions()
        if previous_model:
            library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
            if not library or not hasattr(library, 'copy_groom_import_options'):
                raise RuntimeError('请更新正式插件，以保留 Groom 导入设置')
            previous_options = library.copy_groom_import_options(previous_model)
            if not previous_options:
                raise RuntimeError('Groom 缺少原始导入设置，未覆盖现有资源')
            task.options = previous_options
    if entry['kind'] in ('staticMesh', 'skeletalMesh'):
        options = unreal.FbxImportUI()
        skeletal = entry['kind'] == 'skeletalMesh'
        options.set_editor_property('automated_import_should_detect_type', False)
        options.import_as_skeletal = skeletal
        options.mesh_type_to_import = unreal.FBXImportType.FBXIT_SKELETAL_MESH if skeletal else unreal.FBXImportType.FBXIT_STATIC_MESH
        options.import_mesh = True
        options.import_materials = False
        options.import_textures = False
        options.import_animations = False
        options.create_physics_asset = bool(weapon_physics_enabled(entry) and not previous_physics)
        if previous_physics:
            options.physics_asset = previous_physics
        if skeletal:
            options.skeleton = load(entry['skeletonPath'])
            if repair_root:
                if not previous_model or not private_root_repair(previous_model, entry, repair_root):
                    raise RuntimeError('独立骨架的引用或状态已变化，请重新检查。')
                writable_skeleton(entry)
            options.skeletal_mesh_import_data.set_editor_property('update_skeleton_reference_pose', bool(repair_root))
            options.skeletal_mesh_import_data.set_editor_property('use_t0_as_ref_pose', bool(entry.get('useT0AsRefPose', True)))
            options.skeletal_mesh_import_data.set_editor_property('import_morph_targets', True)
        else:
            options.static_mesh_import_data.combine_meshes = True
            options.static_mesh_import_data.auto_generate_collision = False
            if (previous_model and entry.get('config', {}).get('family') in SHARED_BLOCKOUT_FAMILIES
                    and entry['config'].get('materialMode') == 'blockout'
                    and entry['config'].get('blockoutVariant') == 'shared'):
                options.set_editor_property('reset_to_fbx_on_material_conflict', True)
                options.static_mesh_import_data.set_editor_property('reorder_material_to_fbx_order', True)
        # Normalize each FBX source axis system, independent of editor import presets.
        mesh_import_data = options.skeletal_mesh_import_data if skeletal else options.static_mesh_import_data
        mesh_import_data.set_editor_property('import_mesh_lods', not skeletal_lods_paused(entry) and not artist_skeletal_lods(entry))
        mesh_import_data.set_editor_property('convert_scene', True)
        mesh_import_data.set_editor_property('force_front_x_axis', False)
        task.options = options
        task.factory = unreal.FbxFactory()
    reimported = False
    if previous_model and entry['kind'] in ('staticMesh', 'skeletalMesh'):
        library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
        if not library or not hasattr(library, 'reimport_linked_model'):
            raise RuntimeError('请更新 AssetHive 插件，以自动更新已关联模型')
        reimport_model(library, previous_model, entry, task.options)
        reimported = True
    else:
        unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks([task])
    obj = load(destination)
    expected = getattr(unreal, 'GroomAsset', None) if entry['kind'] == 'groom' else {'texture': unreal.Texture2D, 'staticMesh': unreal.StaticMesh, 'skeletalMesh': unreal.SkeletalMesh}[entry['kind']]
    if not isinstance(obj, expected) or (not reimported and not task.imported_object_paths):
        raise RuntimeError('UE 未返回预期类型的导入资产：' + entry['name'])
    if entry['kind'] == 'skeletalMesh':
        if repair_root:
            obj.get_editor_property('asset_import_data').set_editor_property('update_skeleton_reference_pose', False)
        if entry.get('useT0AsRefPose', True) and not obj.get_editor_property('asset_import_data').get_editor_property('use_t0_as_ref_pose'):
            raise RuntimeError('UE 未应用 FBX 第 0 帧参考姿势，请检查绑定模型的导入设置。')
        skeleton = obj.get_editor_property('skeleton')
        if owned_skeleton_entry(entry) and not load(entry['skeletonPath']):
            if skeleton == previous_skeleton:
                # Reimport can retain the old assignment even with an empty import Skeleton.
                # Create from the updated mesh; never rename an existing/shared skeleton.
                skeleton = unreal.AssetHiveModelCatalogLibrary.create_skeleton_for_mesh(obj, entry['skeletonPath'])
                if not skeleton:
                    raise RuntimeError('创建新骨架失败，原骨架已保留')
                if not unreal.AssetHiveModelCatalogLibrary.assign_existing_skeleton(obj, skeleton):
                    raise RuntimeError('新骨架与模型不兼容，未替换原骨架')
            elif not skeleton or not EAL.rename_asset(object_path(skeleton), entry['skeletonPath']):
                raise RuntimeError('骨架规范命名失败')
            save(skeleton, {'key': entry['key'] + ':skeleton', 'kind': 'weaponSkeleton'})
        if skeleton != load(entry['skeletonPath']):
            # Compatibility was checked before apply; preserve the shared skeleton's tree.
            skeleton = load(entry['skeletonPath'])
            if not isinstance(skeleton, unreal.Skeleton):
                raise RuntimeError('指定的已有骨架不可用')
            if not unreal.AssetHiveModelCatalogLibrary.assign_existing_skeleton(obj, skeleton, bool(entry.get('skeletonAddedBones'))):
                raise RuntimeError('已有骨架与模型不兼容，未修改共享骨架')
        if skeleton != load(entry['skeletonPath']):
            raise RuntimeError('导入后的 Skeleton 不符合目标')
        if repair_root:
            root = skeleton.get_reference_pose().get_ref_bone_pose(repair_root)
            if math.hypot(*root.translation.to_tuple()) > 0.05 or not EAL.save_loaded_asset(skeleton, only_if_is_dirty=False):
                raise RuntimeError('独立骨架的根骨参考姿势未能修复或保存。')
        if entry.get('skeletonAddedBones') or entry.get('skeletonParentChanges'):
            actual = json.loads(unreal.AssetHiveModelCatalogLibrary.get_link_skeleton_bones(skeleton))
            names = {bone['name'].lower() for bone in actual}
            if any(name not in names for name in entry['skeletonAddedBones']):
                raise RuntimeError('衣服辅助骨骼未完整合并到目标 Skeleton')
            # Do not stamp a shared skeleton with this garment's ownership.
            if not EAL.save_loaded_asset(skeleton, only_if_is_dirty=True):
                raise RuntimeError('扩展骨架保存失败：' + entry['skeletonPath'])
    if weapon_physics_enabled(entry):
        save_weapon_physics(entry, obj, previous_physics)
    return obj


def texture_source_matches(obj, entry, saved=None):
    return entry.get('kind') == 'texture' and imported_source_matches(obj, entry, saved)


def source_signature(path, stat, digest):
    return (path, stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns, digest)


def imported_source_matches(obj, entry, saved=None):
    """Use a successful receipt or UE's recorded import hash, never a name match."""
    if not obj or not entry.get('sourceHash'):
        return False
    if (saved or {}).get('sourceHash') == entry['sourceHash']:
        return True
    try:
        data = EAL.find_asset_data(object_path(obj))
        sources = json.loads(data.get_tag_value('AssetImportData') or '[]')
        if len(sources) != 1:
            return False
        imported = sources[0].get('FileMD5', '').lower()
        if not re.fullmatch(r'[0-9a-f]{32}', imported):
            return False
        path = entry['sourcePath']
        stat = os.stat(path)
        cache_key = source_signature(path, stat, entry['sourceHash'])
        hashes = _texture_source_hashes.get(cache_key)
        if hashes is None:
            if entry.get('kind') == 'texture':
                hashes = desktop_texture_hashes(path, entry['sourceHash'], stat)
            if hashes is None:
                hashes = read_source_hashes(path)
            if source_signature(path, os.stat(path), entry['sourceHash']) != cache_key:
                return False
            if len(_texture_source_hashes) >= 256:
                _texture_source_hashes.clear()
            _texture_source_hashes[cache_key] = hashes
        return hashes == (entry['sourceHash'], imported)
    except (AttributeError, OSError, ValueError, TypeError, KeyError, RuntimeError):
        return False


def read_source_hashes(path):
    sha, md5 = hashlib.sha256(), hashlib.md5()
    with open(path, 'rb') as source:
        for block in iter(lambda: source.read(4 * 1024 * 1024), b''):
            sha.update(block)
            md5.update(block)
    return sha.hexdigest(), md5.hexdigest()


def texture_properties(entry):
    channel = entry['channel']
    properties = {
        'compression_settings': unreal.TextureCompressionSettings.TC_NORMALMAP if channel == 'N'
            else unreal.TextureCompressionSettings.TC_DEFAULT if channel in ('D', 'E') else unreal.TextureCompressionSettings.TC_MASKS,
        'srgb': channel in ('D', 'E'),
        'lod_group': unreal.TextureGroup.TEXTUREGROUP_CHARACTER_NORMAL_MAP if channel == 'N'
            else unreal.TextureGroup.TEXTUREGROUP_CHARACTER_SPECULAR if channel == 'ORM' else unreal.TextureGroup.TEXTUREGROUP_CHARACTER,
        'virtual_texture_streaming': entry.get('config', {}).get('virtualTexture', True), 'max_texture_size': 0, 'lod_bias': 0,
        'mip_gen_settings': unreal.TextureMipGenSettings.TMGS_FROM_TEXTURE_GROUP,
        'compression_no_alpha': False,
        'lossy_compression_amount': unreal.TextureLossyCompressionAmount.TLCA_DEFAULT,
        'address_x': unreal.TextureAddress.TA_WRAP, 'address_y': unreal.TextureAddress.TA_WRAP,
    }
    if channel == 'N':
        properties['flip_green_channel'] = entry['config']['normalFormat'].lower() in ('gl', 'opengl')
    if entry.get('config', {}).get('family') == 'item' and entry['config'].get('itemMaterialVersion'):
        properties.update(virtual_texture_streaming=True, max_texture_size=2048,
                          lod_group=unreal.TextureGroup.TEXTUREGROUP_WORLD_NORMAL_MAP if channel == 'N' else unreal.TextureGroup.TEXTUREGROUP_WORLD,
                          lossy_compression_amount=unreal.TextureLossyCompressionAmount.TLCA_LOW if channel in ('D', 'N') else unreal.TextureLossyCompressionAmount.TLCA_MEDIUM)
    return properties


def texture_setting_changes(obj, entry):
    return {name: value for name, value in texture_properties(entry).items() if obj.get_editor_property(name) != value}


def describe_texture_update(obj, entry, saved, row):
    if not texture_source_matches(obj, entry, saved):
        return
    changes = texture_setting_changes(obj, entry)
    row['repairSettings'] = bool(changes)
    labels = {'compression_settings': '压缩方式', 'srgb': '颜色空间', 'lod_group': '贴图分组',
              'virtual_texture_streaming': 'VT 开关', 'max_texture_size': '最大尺寸', 'lod_bias': '清晰度等级',
              'mip_gen_settings': '缩小贴图设置', 'compression_no_alpha': '透明通道',
              'lossy_compression_amount': '压缩质量', 'address_x': '横向平铺', 'address_y': '纵向平铺',
              'flip_green_channel': '法线方向'}
    row['action'] = 'updated' if changes else 'unchanged'
    row['message'] = ('图片内容相同，只调整设置：' + '、'.join(labels.get(name, name) for name in changes)
                      if changes else '图片内容和设置相同，无需发送。')


def apply_texture(obj, entry):
    changed = texture_setting_changes(obj, entry)
    # UObject.set_editor_properties issues one Pre/PostEditChange for the batch.
    # Individual setters rebuild texture resources repeatedly, even for unchanged values.
    if changed:
        obj.set_editor_properties(changed)


def configure_hair_instance(obj, entry, previous):
    """Initialize texture-only cards once; never reset artist overrides on resend."""
    if entry.get('config', {}).get('materialRole') != 'hero_hair':
        return
    if previous.get('config', {}).get('hairDefaultsVersion') == entry['config'].get('hairDefaultsVersion'):
        had_diffuse = 'D' in previous.get('textures', {})
        has_diffuse = 'D' in entry.get('textures', {})
        if had_diffuse != has_diffuse:
            old_blend = 1.0 if had_diffuse else 0.0
            # Switch only our automatic defaults when adding/removing a colour map.
            if abs(MEL.get_material_instance_scalar_parameter_value(obj, 'Diffuse Tex Blend Intensity') - old_blend) < 0.00001:
                MEL.set_material_instance_scalar_parameter_value(obj, 'Diffuse Tex Blend Intensity', 1.0 if has_diffuse else 0.0)
                for name, fallback in [('Root Color', 0.02), ('Tip Color', 0.04)]:
                    colour = MEL.get_material_instance_vector_parameter_value(obj, name)
                    expected = 1.0 if had_diffuse else fallback
                    if all(abs(value - expected) < 0.00001 for value in (colour.r, colour.g, colour.b)):
                        level = 1.0 if has_diffuse else fallback
                        MEL.set_material_instance_vector_parameter_value(obj, name, unreal.LinearColor(level, level, level, colour.a))
        return
    scalars = {str(v.parameter_info.name) for v in obj.get_editor_property('scalar_parameter_values')}
    vectors = {str(v.parameter_info.name) for v in obj.get_editor_property('vector_parameter_values')}
    # These five data maps carry no colour. Do not sample the mother's placeholder diffuse.
    if 'D' not in entry.get('textures', {}):
        if 'Diffuse Tex Blend Intensity' not in scalars:
            MEL.set_material_instance_scalar_parameter_value(obj, 'Diffuse Tex Blend Intensity', 0.0)
        for name, level in [('Root Color', 0.02), ('Tip Color', 0.04)]:
            if name not in vectors:
                MEL.set_material_instance_vector_parameter_value(obj, name, unreal.LinearColor(level, level, level, 1.0))
    # Match the common hair instance: its view-angle edge mask is disabled by default.
    if 'ISEdgeMask' not in scalars:
        MEL.set_material_instance_scalar_parameter_value(obj, 'ISEdgeMask', 0.0)



def complete_rig_import_materials(obj, entry, previous, records, by_key, resolved, rows, asset_id, templates=None):
    """Finish bindings against the slots UE actually kept after reimport."""
    if entry.get('materialHandoff', {}).get('version') != 2:
        return
    import assethive_material_handoff
    import assethive_rig_material
    actual = {}
    for slot in obj.get_editor_property('materials'):
        name = mapped_slot_name(slot_name(slot), entry)
        material = previous.get(slot_name(slot)) or slot.material_interface
        actual[name] = object_path(material) if material and not is_default_mesh_material(material) else ''
    for material in assethive_material_handoff.complete_imported_rig_bindings(entry, actual):
        apply_template_path(material, templates or {})
        key, path = material['key'], material['targetPath']
        row = {'assetId': asset_id, 'key': key, 'name': material['name'], 'kind': 'material',
               'targetPath': path, 'action': 'added', 'status': 'failed'}
        rows.append(row)
        by_key[key] = material
        try:
            current = load(path)
            if current and str(EAL.get_metadata_tag(current, KEY)) != key:
                raise RuntimeError('SK 基础材质位置已被其他资源占用：' + path)
            current = assethive_rig_material.apply(current, path, material['config']['blockoutMaterial'],
                                                   material['config']['parentPath'] if material.get('templateSource') else None)
            saved = {**material, 'appliedMaterial': current_material_values(current, material), 'materialBindingVersion': 1}
            save(current, saved)
            resolved[key] = current
            records[key] = {**saved, 'path': object_path(current), 'assetId': asset_id}
            write_registry(records)
            row.update(status='success', path=object_path(current))
        except Exception as error:
            row['message'] = str(error)
            raise


def source_control_issue():
    control = getattr(unreal, 'SourceControl', None)
    if control and control.is_enabled() and not control.is_available():
        return 'UE 版本控制未连接或登录已过期，请重新登录后发送；未开始修改资源'
    return ''


def apply_job(job):
    started = time.perf_counter()
    checked = inspect(job)
    timings = {'inspectMs': round((time.perf_counter() - started) * 1000), 'hashMs': 0, 'importMs': 0, 'textureSettingsMs': 0, 'saveMs': 0, 'registryMs': 0}
    if checked['inspectToken'] != job.get('inspectToken'):
        raise RuntimeError('UE 状态在检查后变化，请重新检查')
    removal_rows = [row for row in checked['entries'] if row['action'] == 'removeUE' and row['status'] == 'ready']
    if any(job.get('decisions', {}).get(row['key']) not in ('deleteUE', 'skip') for row in removal_rows):
        raise RuntimeError('尚未确认 UE 删除清单，未开始发送。')
    unbinding_materials = {b['key'] for row in removal_rows for b in row['removalBindings']}
    removal_keys = {item['key'] for item in job.get('removals', [])}
    if any(row['status'] == 'confirmation' and job.get('decisions', {}).get(row['key']) != 'skip' for row in checked['entries']):
        raise RuntimeError('骨架修改尚未确认，未开始发送。')
    import assethive_skeleton_policy
    import assethive_monster_bones as monster_bones
    assethive_skeleton_policy.validate_batch([entry for suit in job['suits'] for entry in suit['entries']
                                             if job.get('decisions', {}).get(entry['key']) != 'skip'
                                             and entry.get('skeletonImportRequired') is not False])
    if any(row['action'] not in ('unchanged', 'retained') and job.get('decisions', {}).get(row['key']) != 'skip'
           and row['status'] not in ('blocked', 'protected') for row in checked['entries']):
        issue = source_control_issue()
        if issue:
            raise RuntimeError(issue)
    # Reuse the fixed branches; create missing directories only.
    for suit in job['suits']:
        root = suit.get('targetRoot', '')
        if re.fullmatch(r'/Game/Characters/Hero/Asset_PJZ/(Male|Female)_\d{2}/Mesh/Hair', root):
            for branch in ('HairCard', 'Groom'):
                directory = root + '/' + branch
                if not EAL.does_directory_exist(directory):
                    if not EAL.make_directory(directory):
                        raise RuntimeError('Cannot create hair directory: ' + directory)
    records = registry_for_send(job, {row['key'] for row in removal_rows if row.get('replacementMeshes')})
    decisions = job.get('decisions', {})
    by_key = {entry['key']: entry for suit in job['suits'] for entry in suit['entries']}
    suit_by_key = {entry['key']: suit for suit in job['suits'] for entry in suit['entries']}
    resolved = {}
    supplemental_rows = []
    updated_monsters = []
    pending_count = sum(row['action'] not in ('unchanged', 'retained') for row in checked['entries'])
    families = {asset.get('family', 'suit') for asset in job['suits']}
    labels = {'suit': '套装', 'weapon': '武器', 'monster': '怪物', 'npc': 'NPC', 'hair': '头发', 'face': '脸部', 'item': '玩法物件'}
    category = labels.get(next(iter(families)), '角色资产') if len(families) == 1 else '角色资产'
    progress_label = 'AssetHive：正在导入' + category
    # One parent slow-task window owns the entire batch. UE child import/save
    # tasks reuse it instead of repeatedly creating and destroying dialogs.
    with unreal.ScopedSlowTask(max(1, pending_count), progress_label, pending_count > 0) as progress:
        if pending_count:
            progress.make_dialog(False)
        current_item = 0
        for index, row in enumerate(checked['entries']):
            unreal.log('AssetHiveSuitProgress:%d|%d/%d · %s' % (30 + int(index * 70 / max(1, len(checked['entries']))), index + 1, len(checked['entries']), row['name']))
            if row['action'] not in ('unchanged', 'retained'):
                current_item += 1
                progress.enter_progress_frame(1, progress_label + ' %d/%d' % (current_item, pending_count))
            key = row['key']
            if row['action'] in ('retained', 'removeUE'):
                continue
            cloth_package = None
            entry = by_key[key]
            decision = decisions.get(key, '')
            if decision == 'skip' or row['status'] == 'blocked' or (row['status'] == 'missing' and decision != 'restore') or (row['status'] == 'conflict' and decision not in ('adopt', 'keepUE', 'applyMapping')):
                row['status'] = 'skipped' if row['status'] != 'blocked' else 'blocked'
                continue
            try:
                if row.get('reuseSlotMaterial'):
                    obj = load(row['path'])
                    import assethive_association_sync as association_rules
                    from types import SimpleNamespace
                    if not association_rules.reuse_slot_material(entry, obj, by_key.values(), SimpleNamespace(**globals())):
                        raise RuntimeError('模型的材质对应已变化，请重新检查。')
                    resolved[key] = obj
                    row['status'] = 'unchanged'
                    continue
                dependencies = ({name: value['key'] for name, value in row.get('newTextureBindings', {}).items()}
                                if row.get('preserveExistingMaterial') else entry.get('textures', {}) if entry['kind'] == 'material' else entry.get('materials', {}))
                if entry.get('materialHandoff') and entry.get('adoptStaticMaterials') is False:
                    for dep in dependencies.values():
                        if dep not in resolved:
                            existing_material = load(records.get(dep, {}).get('path'))
                            if existing_material:
                                resolved[dep] = existing_material
                if row['action'] not in ('unchanged', 'renamed', 'relinked') and any(dep not in resolved for dep in dependencies.values()):
                    raise RuntimeError('必要依赖未完成，当前资源待处理')
                import assethive_shared_references
                from types import SimpleNamespace
                shared_api = SimpleNamespace(**globals())
                delivery = job.get('clothDeliveries', {}).get(key) if entry['kind'] == 'skeletalMesh' else None
                if delivery and delivery.get('sk', '').casefold() != entry['name'].casefold():
                    raise RuntimeError('布料与当前 SK 不符，请重新检查')
                shared_updates = row.get('sharedReferenceUpdates', []) if decision != 'keepUE' else []
                if decision == 'keepUE' and row.get('sharedReferenceUpdates'):
                    row['sharedReferenceUpdates'] = []
                    row['message'] = '已保留 UE 设置；本次没有统一旧副本的共享引用。'
                writable = list(shared_updates)
                current_path = row.get('path', entry['targetPath']).split('.')[0]
                if entry.get('sharedReferenceKeys') and entry['kind'] in ('texture', 'material') and load(current_path) and row['action'] != 'unchanged':
                    writable.append({'path': current_path})
                assethive_shared_references.preflight(writable, shared_api)
                destination = row.get('path', entry['targetPath']).split('.')[0]
                obj = load(destination)
                if row.get('path') and not obj and weapon_static_peer(entry, destination):
                    raise RuntimeError('原有武器静态模型已不可用，停止新建，请重新检查。')
                if decision == 'adopt':
                    destination, obj = relocate_resource(obj, destination, entry['targetPath'])
                if row['action'] in ('renamed', 'updatedRenamed'):
                    destination, obj = relocate_resource(obj, destination, entry['targetPath'])
                ensure_joints = (row['action'] not in ('unchanged', 'retained', 'renamed', 'relinked')
                                 and decision != 'keepUE' and monster_bones.is_body(job, entry))
                prior_joints = monster_bones.mesh_joints(obj) if ensure_joints else {}
                if ensure_joints and row.get('gameplaySkeletonAdditions'):
                    writable_skeleton(entry)
                if row.get('preserveExistingMaterial'):
                    if not obj:
                        raise RuntimeError('UE 材质在执行时缺失，请重新检查')
                    import assethive_existing_materials
                    assethive_existing_materials.apply_missing(obj, row.get('newTextureBindings', {}), resolved, shared_api)
                elif row['action'] in ('unchanged', 'renamed', 'relinked') or row.get('repairItemCollisionOnly') or row.get('repairGameplayBonesOnly'):
                    if not obj:
                        raise RuntimeError('UE 资产在执行时缺失')
                    if row['action'] in ('renamed', 'relinked') and entry['kind'] != 'material' and entry.get('sourcePath'):
                        import_data = obj.get_editor_property('asset_import_data')
                        if import_data:
                            import_data.scripted_add_filename(entry['sourcePath'], 0, '')
                elif entry['kind'] == 'texture' and entry['config'].get('monsterOralBody'):
                    if not obj:
                        source = monster_face.oral_map(entry, 'ORM', shared_api)
                        directory, name = destination.rsplit('/', 1)
                        obj = unreal.AssetToolsHelpers.get_asset_tools().duplicate_asset(name, directory, source)
                        if not obj:
                            raise RuntimeError('无法创建怪物口腔 ORM 副本')
                    if decision != 'keepUE':
                        apply_texture(obj, entry)
                elif entry['kind'] == 'material' and 'blockoutMaterial' in entry.get('config', {}):
                    if decision != 'keepUE':
                        if entry['config'].get('sourceSlotOwner'):
                            import assethive_rig_material
                            obj = assethive_rig_material.apply(obj, destination, entry['config']['blockoutMaterial'],
                                                              entry['config']['parentPath'] if entry.get('templateSource') else None)
                        else:
                            import assethive_blockout
                            obj = assethive_blockout.apply(obj, destination, entry['config']['blockoutMaterial'],
                                                         entry['config']['parentPath'] if entry.get('templateSource') else None)
                elif entry['kind'] == 'material':
                    parent = item_parent(entry) if item_material_entry(entry) else weapon_parent(entry) if weapon_material_entry(entry) else monster_parent(entry) if monster_material_entry(entry) else load(entry['config']['parentPath'])
                    if not obj:
                        factory = unreal.MaterialInstanceConstantFactoryNew()
                        directory, name = destination.rsplit('/', 1)
                        obj = unreal.AssetToolsHelpers.get_asset_tools().create_asset(name, directory, unreal.MaterialInstanceConstant, factory)
                        MEL.set_material_instance_parent(obj, parent)
                    if not isinstance(obj, unreal.MaterialInstanceConstant):
                        raise RuntimeError('同名对象不是材质实例')
                    if decision != 'keepUE':
                        previous_receipt = receipt(obj, records.get(key))
                        if row.get('oldKey'):
                            previous_receipt = reassociated_receipt(previous_receipt, row['oldKey'], key)
                        if row.get('repairParent') or row.get('repairSettings'):
                            # A location receipt is not proof of the current parent.
                            # Initialize switches again before rebinding textures.
                            previous_receipt = {**previous_receipt, 'config': {}}
                        if previous_receipt.get('config', {}).get('parentPath') != entry['config']['parentPath']:
                            MEL.set_material_instance_parent(obj, parent)
                        vt_rebind = material_vt_switch_mismatch(obj, entry)
                        if weapon_material_entry(entry):
                            configure_weapon_instance(obj, entry, previous_receipt)
                        elif monster_material_entry(entry):
                            configure_monster_instance(obj, entry, previous_receipt)
                        elif entry['config'].get('materialRole', '').startswith('hero_'):
                            if previous_receipt.get('config', {}).get('parentPath') != entry['config']['parentPath']:
                                switches = {str(n) for n in MEL.get_static_switch_parameter_names(obj)}
                                for switch, enabled in [('Use VT', entry['config'].get('virtualTexture', False)), ('UseFlowMapTexture', 'Tangent' in entry['textures']), ('Use OpacityMasked', 'Opacity' in entry['textures'])]:
                                    if switch in switches:
                                        MEL.set_material_instance_static_switch_parameter_value(obj, switch, enabled)
                        configure_hair_instance(obj, entry, previous_receipt)
                        configure_emissive_instance(obj, entry, previous_receipt)
                        vt_changed = ensure_material_vt_switch(obj, entry)
                        if vt_rebind or vt_changed:
                            MEL.update_material_instance(obj)
                            row['repair'] = list(entry.get('textures', {}))
                        apply_material_textures(obj, entry, previous_receipt, resolved, decision, row.get('repair', []))
                else:
                    prior_config = receipt(obj, records.get(key)).get('config', {}) if obj else {}
                    same_skeleton_choice = all(prior_config.get(field) == entry.get('config', {}).get(field)
                                               for field in ('skeletonOverride', 'skeletonOverridePath'))
                    if row['action'] == 'updatedRenamed' and same_skeleton_choice and owned_skeleton_entry(entry) and entry['kind'] == 'skeletalMesh' and obj and not load(entry['skeletonPath']):
                        previous_skeleton = obj.get_editor_property('skeleton')
                        if previous_skeleton and str(EAL.get_metadata_tag(previous_skeleton, KEY)) == entry['key'] + ':skeleton':
                            if not EAL.rename_asset(object_path(previous_skeleton), entry['skeletonPath']):
                                raise RuntimeError('武器骨架改名失败')
                            save(previous_skeleton, {'key': entry['key'] + ':skeleton', 'kind': 'weaponSkeleton'})
                    # Hash again immediately before import; source files are never edited.
                    stage = time.perf_counter()
                    with open(entry['sourcePath'], 'rb') as source:
                        actual = hashlib.file_digest(source, 'sha256').hexdigest()
                    timings['hashMs'] += round((time.perf_counter() - stage) * 1000)
                    if actual != entry['sourceHash']:
                        raise RuntimeError('管理文件内容变化，请重新检查')
                    old_materials = {}
                    static_reimport = False
                    prior_rig_bindings = ({slot_name(slot): slot.material_interface for slot in obj.get_editor_property('materials')}
                                          if obj and entry['kind'] == 'skeletalMesh' else {})
                    if obj and receipt(obj, records.get(key)) and entry['kind'] in ('staticMesh', 'skeletalMesh'):
                        slots = obj.get_editor_property('static_materials' if entry['kind'] == 'staticMesh' else 'materials')
                        old_materials = {binding_identity(slot, entry['kind']): slot.material_interface for slot in slots}
                    old_config = receipt(obj, records.get(key)).get('config') if obj else None
                    adopt_item_materials = bool(old_config and old_config.get('deferMaterials') and entry.get('config', {}).get('itemMaterialVersion') and decision != 'keepUE')
                    if row['action'] != 'repair':
                        stage = time.perf_counter()
                        # Keep base geometry/skin for appearance and LOD-only updates.
                        prior = receipt(obj, records.get(key)) if obj else {}
                        lod_only = bool(obj and same_mesh_source(prior, entry) and not entry.get('skeletonParentChanges') and not row.get('repairImportSettings'))
                        if obj and entry['kind'] == 'skeletalMesh' and not lod_only:
                            import assethive_sk_inventory
                            preserved_cloth = assethive_sk_inventory.protect_reimport(obj, entry, row, prior, shared_api, delivery)
                            if preserved_cloth:
                                cloth_package = obj.get_outer()
                                unreal.log('AssetHiveSuitProgress:%d|正在重导并恢复已有布料绑定 · %s' % (
                                    30 + int(index * 70 / max(1, len(checked['entries']))), row['name']))
                        weights_only = cloth_package is not None and any(ref.get('ca') for ref in preserved_cloth['bindings'])
                        reset = bool(not weights_only and obj and entry['kind'] in ('staticMesh', 'skeletalMesh') and lod_reset_pending(obj, entry))
                        if reset:
                            reset_model_lods(obj, entry)
                        same_texture = texture_source_matches(obj, entry, prior)
                        if weights_only:
                            error = unreal.AssetHiveModelCatalogLibrary.reimport_character_skin_weights(obj, entry['sourcePath'])
                            if error:
                                raise RuntimeError(error)
                        elif not lod_only and not same_texture:
                            static_reimport = bool(obj and entry['kind'] == 'staticMesh')
                            if row.get('repairOwnedRoot'):
                                obj = import_file(entry, destination, repair_root=row['poseMismatchBone'])
                            else:
                                obj = import_file(entry, destination)
                        if not weights_only and entry['kind'] in ('staticMesh', 'skeletalMesh'):
                            if (not lod_only and entry.get('config', {}).get('ignoreEmbeddedLods')
                                    or (reset or not lod_only) and entry.get('config', {}).get('lodReset')
                                    and entry['config'].get('lodResetBaseCount') == 1):
                                reset_model_lods(obj, entry)
                            apply_model_lods(obj, entry, prior if lod_only and not reset else None)
                            if entry.get('config', {}).get('lodReset'):
                                EAL.set_metadata_tag(obj, 'AssetHive.LodReset', entry['config']['lodReset'])
                        timings['importMs'] += round((time.perf_counter() - stage) * 1000)
                    elif entry['kind'] in ('staticMesh', 'skeletalMesh') and (entry.get('config', {}).get('lodPolicy') == 'lod1-reduction-v2' or artist_skeletal_lods(entry)):
                        # Material repair and a missing artist LOD can coexist.
                        apply_model_lods(obj, entry, receipt(obj, records.get(key)))
                    if entry['kind'] == 'texture':
                        if old_config != entry['config'] or row.get('repairSettings'):
                            stage = time.perf_counter()
                            apply_texture(obj, entry)
                            timings['textureSettingsMs'] += round((time.perf_counter() - stage) * 1000)
                    elif entry['kind'] in ('staticMesh', 'skeletalMesh'):
                        peer = weapon_static_peer(entry, destination)
                        if peer:
                            if not isinstance(obj, unreal.StaticMesh) or not same_ue_package(object_path(obj), destination):
                                raise RuntimeError('武器静态模型导入位置与确认位置不一致，请重新检查。')
                            other = load(peer)
                            if (other and isinstance(other, unreal.StaticMesh) and same_ue_package(object_path(other), peer)
                                    and not same_ue_package(row.get('weaponStaticPeer'), peer)):
                                raise RuntimeError('武器静态模型重复，导入期间发现额外模型。请先检查来源和引用，勿一并提交。\n' + peer)
                        if entry['kind'] == 'skeletalMesh':
                            complete_rig_import_materials(obj, entry, prior_rig_bindings, records, by_key, resolved, supplemental_rows, row['assetId'], job.get('materialTemplates'))
                            row['materialBindings'] = entry.get('materialBindings', [])
                            row['effectiveExternalMaterials'] = entry.get('externalMaterials', {})
                            row['effectiveDependencies'] = sorted(set(entry.get('materials', {}).values()))
                        prop = 'static_materials' if entry['kind'] == 'staticMesh' else 'materials'
                        slots = obj.get_editor_property(prop)
                        for index, slot in enumerate(slots):
                            name = mapped_slot_name(slot_name(slot), entry, len(slots))
                            old_material = old_materials.get(binding_identity(slot, entry['kind']))
                            if old_material and name not in entry.get('auxiliarySlots', []) and name not in row.get('repair', []) and name not in entry.get('publicMaterialChangedSlots', []) and not adopt_item_materials and not entry.get('adoptStaticMaterials') and decision != 'applyMapping' and entry.get('config', {}).get('materialMode') != 'blockout' and (old_config or {}).get('materialMode') != 'blockout':
                                slot.material_interface = old_material
                            elif name in entry['materials']:
                                slot.material_interface = resolved[entry['materials'][name]]
                            elif name in entry.get('externalMaterials', {}):
                                slot.material_interface = load(entry['externalMaterials'][name])
                            elif entry.get('config', {}).get('materialMode') == 'blockout' and entry['config'].get('blockoutFallback'):
                                slot.material_interface = resolved[entry['materials']['DefaultMaterial']]
                            elif entry.get('config', {}).get('family') == 'item' and entry['config'].get('deferMaterials'):
                                pass  # No Item master has been selected; keep existing/default binding.
                            elif entry['kind'] == 'staticMesh' and unused_static_material_slot(obj, slot):
                                # Reimport can retain unused slots from the old FBX. Leave unrelated slots alone.
                                if (row.get('replacingBlockout') and slot.material_interface
                                        and str(EAL.get_metadata_tag(slot.material_interface, KEY)) in row['replacingBlockout']):
                                    slot.material_interface = None
                            else:
                                raise RuntimeError('导入后材质槽无法匹配：' + name)
                            # UE Python returns struct copies from array iteration.
                            slots[index] = slot
                        obj.set_editor_property(prop, slots)
                        if static_reimport:
                            refresh_reimported_sections(obj)
                if ensure_joints:
                    expected_virtual = monster_bones.virtual_bones(obj) if row.get('gameplayBones') else set()
                    row['restoredGameplayBones'] = monster_bones.restore(obj, entry, prior_joints, writable_skeleton)
                if row.get('oldKey') and entry['kind'] == 'skeletalMesh' and owned_skeleton_entry(entry):
                    for prop, suffix, kind in [('skeleton', 'skeleton', 'weaponSkeleton'), ('physics_asset', 'physics', 'weaponPhysics')]:
                        helper = obj.get_editor_property(prop)
                        if helper and str(EAL.get_metadata_tag(helper, KEY)) == row['oldKey'] + ':' + suffix:
                            save(helper, {'key': key + ':' + suffix, 'kind': kind})
                if row['action'] != 'unchanged':
                    if item_static_mesh(job, entry):
                        ensure_item_collision(obj)
                    synchronize_owned_helpers(entry, obj)
                if entry['kind'] in ('staticMesh', 'skeletalMesh'):
                    verify_lod_report(entry, lod_policy_report(obj, entry))
                if cloth_package is not None:
                    assethive_sk_inventory.verify_preserved_cloth(obj, unreal.AssetHiveModelCatalogLibrary, preserved_cloth)
                    cloth_package = None
                saved = {field: value for field, value in entry.items() if field not in ('bones', 't0LocalPose', 'targetBones', 'skeletonHierarchyApproval', 'skeletonParentChanges', 'skeletonConflict')}
                if records.get(key, {}).get('linkRevision'):
                    saved['linkRevision'] = records[key]['linkRevision']
                if entry['kind'] == 'material':
                    saved['appliedMaterial'] = (preserved_material_values(obj, records.get(key), row.get('newTextureBindings'), resolved)
                                                if row.get('preserveExistingMaterial') else current_material_values(obj, entry))
                    if removal_keys and row.get('preserveExistingMaterial'):
                        # A simultaneous addition may save the instance before
                        # removal. Keep the old binding proof until unbind saves.
                        old = records.get(key, {}).get('textures', {})
                        saved['textures'] = {**{slot: dep for slot, dep in old.items() if dep in removal_keys},
                                             **saved.get('textures', {})}
                    saved['materialBindingVersion'] = 1
                if delivery:
                    # Validate CA links and section mappings before committing the
                    # imported SK. Keep local source paths out of its receipt.
                    import assethive_cloth_sources
                    cloth_entry = dict(delivery, key=key, path=obj.get_path_name())
                    cloth_job = dict(autoBind=True, suits=[dict(assetId=row['assetId'], entries=[cloth_entry])])
                    save_model = (lambda mesh: save(mesh, saved)) if row['action'] != 'unchanged' else None
                    row['cloth'] = assethive_cloth_sources.run(cloth_job, shared_api, model=obj,
                        previous_report=row.get('skInventory'), save_model=save_model)['entries'][0]
                    row['cloth'].pop('directory', None)
                    row.pop('skInventory', None)
                elif row['action'] != 'unchanged':
                    stage = time.perf_counter()
                    if row.get('preserveExistingMaterial') and (row.get('preservedMaterialOwner') or records.get(key, {}).get('preservedMaterialOwner')):
                        # A verified slot alias may reuse a shared artist material.
                        # Save additive parameters without taking over its identity.
                        if not EAL.save_loaded_asset(obj, only_if_is_dirty=False):
                            raise RuntimeError('新增贴图参数未保存：' + object_path(obj))
                    else:
                        save(obj, saved)
                    timings['saveMs'] += round((time.perf_counter() - stage) * 1000)
                if ensure_joints and row['restoredGameplayBones']:
                    obj = monster_bones.refresh_virtual_bones(obj, expected_virtual)
                    if row.get('gameplayBones'):
                        row['message'] = row.get('message', '').replace('将自动补齐游戏挂点', '已自动补齐游戏挂点')
                if shared_updates:
                    assethive_shared_references.apply(shared_updates, obj, entry, records, shared_api)
                    write_registry(records)
                if job.get('associationSync') and entry.get('associationMergePaths'):
                    duplicates = [load(path) for path in entry['associationMergePaths']]
                    allowed = set(entry.get('associationReferenceKeys', [])) | {key}
                    if any(not item or item == obj or str(EAL.get_metadata_tag(item, KEY)) not in allowed for item in duplicates):
                        raise RuntimeError('旧共享副本归属发生变化，请重新检查')
                    if not EAL.consolidate_assets(obj, duplicates):
                        raise RuntimeError('共享引用未全部同步，请联系 TA 检查 UE 保存权限后重试')
                    for alias in entry.get('associationReferenceKeys', []):
                        if alias != key:
                            records.pop(alias, None)
                row['path'] = object_path(obj)
                if entry.get('ownerRename') and row['action'] in ('renamed', 'updatedRenamed'):
                    import assethive_link_only as link_store
                    links = link_store.read_links()
                    if key in links:
                        links[key] = {**links[key], 'path': row['path'], 'targetPath': entry['targetPath'],
                                      'associationExistingPath': entry['targetPath'],
                                      'associationCanonicalPath': entry['targetPath']}
                        link_store.write_links(links)
                row['status'] = 'unchanged' if row['action'] == 'unchanged' else 'success'
                resolved[key] = obj
                if entry['kind'] == 'skeletalMesh' and row['action'] != 'unchanged':
                    catalog = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
                    owner = suit_by_key[key]
                    part = key.rsplit(':', 1)[-1].lower()
                    is_suit_part = entry.get('config', {}).get('family') == 'suit' and part in ('head', 'upbody', 'downbody', 'arm')
                    ready = catalog and (catalog.update_model_level(obj, key, owner.get('assetId', ''), owner.get('name', ''), part)
                                         if is_suit_part else catalog.update_model_level(obj, key))
                    row['polycountStatus'] = 'ready' if ready else 'pending'
                    if row['polycountStatus'] == 'pending':
                        row['message'] = '模型已发送，面数统计尚未完成或保存；请检查 UE 日志及统计表的版本控制/写入权限'
                if entry['kind'] in ('staticMesh', 'skeletalMesh'):
                    # Replace the inspection hint with the final outcome, rather
                    # than repeating the same warning twice in the result row.
                    if row.get('message', '').startswith(('未配置减面设置：', '将按 UE 已有设置补齐', '将重新验证美术 LOD', '请补充美术 LOD1')):
                        row.pop('message', None)
                    lod_report = lod_policy_report(obj, entry)
                    if lod_report:
                        verify_lod_report(entry, lod_report)
                        if lod_report.get('reductionWarning'):
                            row['message'] = lod_report['reductionWarning']
                        row['lodReport'] = lod_report
                        if lod_report.get('waitingForRig'):
                            row['message'] = '等待新版骨骼模型：已保留 SK LOD0 并清理旧 SK LOD1–5；SM 保持正常。新版 SK 发送后将使用已有 SM LOD1 自动生成。'
                        missing = lod_report.get('missing', [])
                        if missing and not lod_report.get('reductionWarning'):
                            prefix = '模型保持不变；' if row['status'] == 'unchanged' else '模型已发送；'
                            warning = (prefix + '请补充美术 LOD1 后自动生成 LOD2–5。' if entry.get('config', {}).get('lodPolicy') == 'lod1-reduction-v2'
                                       else prefix + '、'.join('LOD' + str(index) for index in missing) + ' 未生成，请在 UE 配置对应减面设置后重试发送。已提供的美术 LOD 保持不变。')
                            row['message'] = (row.get('message', '') + ' ' + warning).strip()
                if row.get('cloth'):
                    files = row['cloth']['files']
                    summary = '已核对 ' + str(len(files)) + ' 个 CA 的分区绑定'
                    generated = sum(f.get('physicsState') == 'created' for f in files)
                    if generated:
                        summary += '，已创建并关联 ' + str(generated) + ' 个 PHYS'
                    if any(not f.get('phys') for f in files):
                        summary += '，部分 CA 未关联 PHYS'
                    row['message'] = (row.get('message', '') + ' ' + summary).strip()
                next_record = {**saved, 'path': row['path'], 'assetId': row['assetId']}
                if row.get('preserveExistingMaterial') and (row.get('preservedMaterialOwner') or records.get(key, {}).get('preservedMaterialOwner')):
                    next_record.update(preservedMaterialOwner=row.get('preservedMaterialOwner') or records[key]['preservedMaterialOwner'], linkOnly=True, pathOnly=True)
                if records.get(key, {}).get('linkRevision'):
                    next_record['linkRevision'] = records[key]['linkRevision']
                if row['action'] == 'unchanged' and (records.get(key, {}).get('linkOnly') or key in unbinding_materials):
                    next_record = records[key]
                if row.get('sharedMeshOwner'):
                    next_record = {**next_record, 'sharedMeshOwner': row['sharedMeshOwner'],
                                   'linkOnly': True, 'pathOnly': True}
                old_key = row.get('oldKey')
                removed_old_record = bool(old_key and old_key != key and old_key in records)
                if old_key and old_key != key:
                    records.pop(old_key, None)
                if removed_old_record or records.get(key) != next_record:
                    records[key] = next_record
                    stage = time.perf_counter()
                    write_registry(records)
                    timings['registryMs'] += round((time.perf_counter() - stage) * 1000)
                if ensure_joints:
                    updated_monsters.append(row)
            except Exception as error:
                row.update(status='failed', message=str(error))
                if cloth_package is not None:
                    try:
                        assethive_sk_inventory.restore_clothed_mesh(cloth_package, preserved_cloth, shared_api)
                        row['message'] += ' 已恢复原模型和布料绑定。'
                    except Exception as restore_error:
                        row['message'] += ' 未保存，恢复失败，请勿保存此模型。' + str(restore_error)
                unreal.log_error('AssetHive Suit: ' + traceback.format_exc())
    checked['entries'].extend(supplemental_rows)
    ensure_job_saved(checked['entries'], resolved, by_key)
    for row in updated_monsters:
        if row['status'] != 'success':
            continue
        try:
            import assethive_groom_bindings
            count = assethive_groom_bindings.queue_for_mesh(resolved[row['key']])
            if count:
                row['message'] = (row.get('message', '') + f' 已安排 {count} 个 Groom 绑定预加载，编译完成后显示毛发。').strip()
        except Exception as error:
            # Optional cache warming must not turn a saved mesh into a failed send.
            unreal.log_warning('AssetHive Groom: 无法安排预加载 ' + row['path'] + ' ' + str(error))
    if removal_rows:
        from types import SimpleNamespace
        import assethive_resource_removals
        assethive_resource_removals.apply(job, checked['entries'], records, SimpleNamespace(**globals()))
    # Old Blockout materials remain for manual cleanup; never scan/delete them here.
    timings['totalMs'] = round((time.perf_counter() - started) * 1000)
    checked['timings'] = timings
    unreal.log('AssetHiveSuitTiming:' + json.dumps(timings))
    return checked


def suit_status(job):
    if job.get('capabilityProbe'):
        capabilities = ['characterModelStagesV1', 'characterUpdateScopeV1', 'characterAssociationSearchPathV1', 'characterPublicMaterialsV1', 'characterStatusV2', 'characterLinkOnlyV1', 'characterLodResetV2', 'characterBlockoutV1', 'characterBlockoutInstancesV2', 'characterShadingMaskV1', 'characterMaterialHandoffV1', 'characterMaterialHandoffV2', 'characterAssociationSyncV1', 'characterPathAssociationV1', 'characterSharedReferencesV1']
        capabilities.append('characterMaterialTemplatesV1')
        library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
        if library and hasattr(library, 'query_character_status_assets'):
            capabilities.append('characterStatusV3')
        if library and hasattr(library, 'inspect_character_sk'):
            capabilities.append('characterSkInventoryV1')
            capabilities.append('characterClothSourcesV1')
            if hasattr(library, 'process_character_cloth'):
                capabilities.append('characterClothApplyV1')
        if library and all(hasattr(library, name) for name in ('parse_link_mesh_source', 'release_link_mesh_source', 'reimport_linked_model', 'get_link_skeleton_bones', 'verify_groom_source', 'copy_groom_import_options')):
            capabilities.append('characterLinkOnlyV2')
        capabilities.append('characterPerModelStagesV1')
        capabilities.append('characterPreserveMaterialsV1')
        capabilities.append('characterSharedTextureAdditionsV1')
        capabilities.append('characterResourceRemovalsV1')
        capabilities.append('characterSharedBlockoutReplaceV1')
        capabilities.append('characterSharedBlockoutFamiliesV1')
        capabilities.append('characterGameplayRootsV1')
        return {'entries': [], 'capabilities': capabilities}
    if job.get('skInventory'):
        from types import SimpleNamespace
        import assethive_sk_inventory
        return assethive_sk_inventory.inspect_targets(job, SimpleNamespace(**globals()))
    if job.get('materialStageProbe'):
        from types import SimpleNamespace
        import assethive_model_stages
        stage_api = SimpleNamespace(**globals())
        if job.get('sharedBlockoutProbe'):
            stage_api.receipt = blockout_stage_receipt
        return assethive_model_stages.inspect(job, stage_api)
    library = getattr(unreal, 'AssetHiveModelCatalogLibrary', None)
    if not library or not hasattr(library, 'query_character_status_assets'):
        raise RuntimeError('请更新 AssetHive 插件并重启编辑器，以使用轻量资源状态检查')
    registered = read_registry(status_only=True)
    records = {}
    # 显式请求的共享 key 可以属于其他资产；不以当前主体前缀过滤或修改真实归属。
    # 无桌面回执时仅查询 UE 已登记记录，不从导出规则猜测身份。
    for suit in job.get('suits', []):
        if not suit.get('entries'):
            records.update({key: value for key, value in registered.items() if value.get('assetId') == suit['assetId']})
        for entry in suit.get('entries', []):
            key = entry.get('key', '')
            if key:
                records[key] = {**entry, 'assetId': suit['assetId'], **registered.get(key, {})}
    if not records:
        return {'entries': []}
    snapshot = json.loads(library.query_character_status_assets(list(records), list({value.get('path', '') for value in records.values()})))
    if snapshot.get('error'):
        raise RuntimeError(snapshot['error'])
    recovered = {}
    if job.get('autoAssociate'):
        from types import SimpleNamespace
        import assethive_auto_association
        recovered = assethive_auto_association.recover_status(records, snapshot, SimpleNamespace(**globals()))
    by_key, by_path = {}, {}
    for row in snapshot['assets']:
        by_key.setdefault(row['key'], []).append(row['path'])
        by_path[row['path'].split('.')[0].lower()] = row
    rows = []
    for key, value in records.items():
        found = by_key.get(key, [])
        if key in recovered:
            found = [recovered[key]]
        known = by_path.get(str(value.get('path') or '').split('.')[0].lower())
        if not found and known and value.get('linkOnly') and (not known['key'] or
                value.get('kind') == 'staticMesh' and value.get('sharedMeshOwner') == known['key']):
            found = [known['path']]
        rows.append({'key': key, 'assetId': value['assetId'], 'kind': value.get('kind', ''),
                     'name': value.get('name', ''), 'partSlot': value.get('partSlot', ''),
                     'present': bool(found or known),
                     'associationPending': len(found) > 1 or bool(not found and known),
                     'path': found[0] if len(found) == 1 else known['path'] if known and not found else ''})
    return {'entries': rows}


def asset_query_issue():
    # AssetSubsystem returns false for every package during PIE, even for
    # indexed packages. Don't turn that into a missing-asset receipt.
    if not hasattr(unreal, 'LevelEditorSubsystem') or not hasattr(unreal, 'get_editor_subsystem'):
        return ''
    levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if levels and levels.is_in_play_in_editor():
        return 'UE 正在播放或模拟。请先停止播放或模拟，再点“重新检查”。无需重传 FBX。'
    helpers = getattr(unreal, 'AssetRegistryHelpers', None)
    if helpers and helpers.get_asset_registry().is_loading_assets():
        return 'UE 正在加载资源列表，请等工程加载完成后重新检查。未修改资产或关联。'
    if not EAL.does_asset_exist('/Engine/EngineMaterials/DefaultMaterial'):
        return 'UE 暂时无法查询资源，连引擎默认材质也无法读取。请停止播放或模拟，等工程加载完成后重新检查。未修改资产或关联。'
    return ''


def run_job_file(input_path, output_path):
    try:
        with open(input_path, encoding='utf-8-sig') as source:
            job = json.load(source)
        if job.get('version') != 1:
            raise RuntimeError('Unsupported Suit protocol')
        if not (job.get('phase') == 'status' and job.get('capabilityProbe')):
            issue = asset_query_issue()
            if issue:
                with open(output_path, 'w', encoding='utf-8') as output:
                    json.dump({'error': issue, 'entries': []}, output, ensure_ascii=False)
                return
        if job.get('phase') in ('pathInspect', 'pathApply'):
            import runpy
            result = runpy.run_path(os.path.join(os.path.dirname(__file__), 'assethive_path_association.py'))['run'](job)
        elif job.get('phase') in ('linkInspect', 'linkNormalize', 'linkApply'):
            import runpy
            result = runpy.run_path(os.path.join(os.path.dirname(__file__), 'assethive_link_only.py'))['run'](job)
        elif job.get('phase') == 'publicMaterials':
            from types import SimpleNamespace
            import assethive_public_materials
            result = assethive_public_materials.run(job, SimpleNamespace(**globals()))
        elif job.get('phase') == 'clothSources':
            from types import SimpleNamespace
            import assethive_cloth_sources
            result = assethive_cloth_sources.run(job, SimpleNamespace(**globals()))
        elif job.get('phase') == 'status':
            result = suit_status(job)
        elif job.get('phase') == 'inspect':
            result = inspect(job)
        elif job.get('phase') == 'apply':
            result = apply_job(job)
        else:
            raise RuntimeError('Unsupported character operation')
    except Exception as error:
        result = {'error': str(error), 'entries': []}
        unreal.log_error(traceback.format_exc())
    with open(output_path, 'w', encoding='utf-8') as output:
        json.dump(result, output, ensure_ascii=False)
