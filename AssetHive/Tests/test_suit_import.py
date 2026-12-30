"""Run without Unreal: python -m unittest discover -s Tests -p test_suit_import.py."""
import importlib.util
import pathlib
import sys
import types
import unittest
from unittest.mock import patch

unreal_stub = types.ModuleType('unreal')
unreal_stub.EditorAssetLibrary = types.SimpleNamespace(
    get_metadata_tag=lambda obj, key: getattr(obj, 'tags', {}).get(key, ''),
    remove_metadata_tag=lambda obj, key: getattr(obj, 'tags', {}).pop(key, None))
unreal_stub.MaterialEditingLibrary = types.SimpleNamespace()
unreal_stub.EditorLoadingAndSavingUtils = types.SimpleNamespace(get_dirty_content_packages=lambda: [])
class SlowTask:
    instances = []
    def __init__(self, work, desc, enabled=True):
        self.work = work
        self.opened = 0
        self.closed = False
        self.frames = []
        self.instances.append(self)
    def __enter__(self):
        return self
    def __exit__(self, *args):
        self.closed = True
    def make_dialog(self, cancel):
        self.opened += 1
    def enter_progress_frame(self, work, desc):
        self.frames.append(work)

unreal_stub.ScopedSlowTask = SlowTask
unreal_stub.log = lambda text: None
unreal_stub.log_error = lambda text: None
sys.modules.setdefault('unreal', unreal_stub)
script = pathlib.Path(__file__).resolve().parents[1] / 'Content/Python/assethive_suit_import.py'
if not script.exists():
    script = pathlib.Path(__file__).with_name('assethive_suit_import.py')
spec = importlib.util.spec_from_file_location('suit_import', script)
sys.path.insert(0, str(script.parent))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class Asset:
    def __init__(self, key, path, stamp):
        import json
        self.path = path
        self.tags = {module.KEY: key, module.STAMP: json.dumps(stamp)}

    def get_path_name(self):
        return self.path


class SuitImportTests(unittest.TestCase):
    def test_weapon_helper_case_only_rename_still_checks_package_boundary_type_and_owner(self):
        root = '/Game/Characters/Weapon_PJZ/Sword/Sword004_Pojiu'
        entry = {'targetPath': root + '/Mesh/SkeletalMesh/SK_Sword004_Pojiu'}
        helper = root.replace('Pojiu', 'PoJiu') + '/Mesh/SkeletalMesh/SKEL_Sword004_PoJiu_Custom'
        key = 'weapon:skeletalMesh:main:skeleton'
        with patch.object(module, 'load', return_value=None):
            self.assertIsNone(module.validate_weapon_helper(entry, helper, key, Asset))
            self.assertIsNone(module.validate_weapon_helper(entry, helper + '_Physics', key, Asset))
            for path in (helper.replace('PoJiu/', 'PoJiu2/'), helper.replace('004', '006'),
                         helper.replace('/Mesh/', '/../'), helper.replace('/Mesh/', '//'),
                         helper.replace('/Mesh/', '/..\\Other/')):
                with self.assertRaisesRegex(RuntimeError, '不属于当前武器'):
                    module.validate_weapon_helper(entry, path, key, Asset)
        obj = Asset(key, helper, {})
        with patch.object(module, 'load', return_value=obj):
            self.assertIs(module.validate_weapon_helper(entry, helper, key, Asset), obj)
            with self.assertRaisesRegex(RuntimeError, '名称已被占用'):
                module.validate_weapon_helper(entry, helper, key, str)
            with self.assertRaisesRegex(RuntimeError, '名称已被占用'):
                module.validate_weapon_helper(entry, helper, 'another:mesh:skeleton', Asset)

    def test_path_only_link_reuses_rig_on_resolved_mesh_but_respects_user_override(self):
        base = '/Game/Characters/Weapon_PJZ/Sword/Sword004_Pojiu/Mesh/SkeletalMesh'
        path = base + '/SK_Sword004_Pojiu'
        prior = {'associationExistingPath': path, 'associationCanonicalPath': path, 'pathOnly': True}
        rig = Asset('', '/Game/Characters/Weapon_PJZ/0_Common/SKEL/SKEL_Weapon.SKEL_Weapon', {})
        mesh = Asset('', path, {})
        mesh.get_editor_property = lambda key: {'skeleton': rig, 'physics_asset': None}[key]
        def make():
            return {'kind': 'skeletalMesh', 'targetPath': path.replace('Pojiu','PoJiu'),
                    'skeletonPath': base + '/SKEL_Proposed', 'config': {'family':'weapon','ownSkeleton':True}}
        catalog = types.SimpleNamespace(get_link_skeleton_bones=lambda _: '[{"name":"WP_root","parent":""}]')
        with patch.object(module, 'load', return_value=mesh), patch.object(module.unreal, 'SkeletalMesh', Asset, create=True), \
                patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', catalog, create=True):
            entry = make()
            module.preserve_existing_character_layout(entry, prior, path)
            self.assertEqual(entry['skeletonPath'], rig.path.split('.')[0])
            self.assertEqual(entry['targetBones'][0]['name'], 'WP_root')
            self.assertFalse(entry['config']['ownSkeleton'])
            self.assertFalse(entry['config']['createPhysicsAsset'])
            self.assertEqual(entry['config']['physicsAssetPath'], '')
            for mode in ('create', 'existing'):
                explicit = make()
                explicit['config']['skeletonOverride'] = mode
                module.preserve_existing_character_layout(explicit, prior, path)
                self.assertEqual(explicit['skeletonPath'], base + '/SKEL_Proposed')
            other = make()
            module.preserve_existing_character_layout(other, prior, path.replace('004','005'))
            self.assertNotIn('linkedSkeletonPath', other)

    def test_static_reimport_cannot_reuse_a_display_slot_with_a_new_imported_name(self):
        def slot(imported):
            return types.SimpleNamespace(material_slot_name='MI_Male01_foot',
                                         get_editor_property=lambda _: imported)
        before = module.binding_identity(slot('MI_Male01_foot'), 'staticMesh')
        self.assertNotEqual(before, module.binding_identity(slot('MI_Male01_eyelash'), 'staticMesh'))
        self.assertEqual(before, module.binding_identity(slot('MI_Male01_foot'), 'staticMesh'))
        self.assertEqual('MI_Male01_foot', module.binding_identity(slot('Other'), 'skeletalMesh'))

    def test_static_reimport_refreshes_non_identity_sections_once_without_reordering(self):
        calls = []
        maps = [[0, 1, 2], [0, 1]]
        mesh = types.SimpleNamespace(get_num_sections=lambda lod: len(maps[lod]),
                                     get_editor_property=lambda _: ['head', 'arm', 'helmet'])
        editor = types.SimpleNamespace(get_lod_count=lambda _: len(maps),
            get_lod_material_slot=lambda obj, lod, section: maps[lod][section],
            set_lod_material_slot=lambda obj, index, lod, section: calls.append((index, lod, section)))
        with patch.object(module.unreal, 'StaticMeshEditorSubsystem', object(), create=True), \
                patch.object(module.unreal, 'get_editor_subsystem', lambda kind: editor, create=True):
            module.refresh_reimported_sections(mesh)
            self.assertFalse(calls)
            maps[1] = [2, 0]
            module.refresh_reimported_sections(mesh)
            self.assertEqual(calls, [(2, 1, 0)])
            maps[0] = [0, -1, 2]
            with self.assertRaisesRegex(RuntimeError, 'LOD0'):
                module.refresh_reimported_sections(mesh)

    def test_formal_body_repairs_require_a_verified_legacy_default(self):
        import assethive_existing_materials as existing
        key, group = 'char:staticMesh:01', 'char:material:01head'
        head, helmet = 'MI_Male01_head', 'MI_Example_head'
        prefix = module.ROOT + 'Male_01/Mesh/SK_Male01/Materials/MI_'
        directory = prefix + 'Male01_'
        legacy = Asset(group, '/Game/Example/MI_Example_01_head', {})
        slot = types.SimpleNamespace(material_slot_name=head, material_interface=legacy,
                                     get_editor_property=lambda _: head)
        saved = dict(key=key, materials={head: group, helmet: group})
        mesh = Asset(key, '/Game/Example/SM_Example', saved)
        mesh.get_editor_property = lambda _: [slot]
        entry = dict(key=key, kind='staticMesh', config={'family':'monster'},
                     sharedMaterialSlots=[head], externalMaterials={head: directory+'head01'})
        self.assertEqual(existing.preserve_slots(entry, mesh, module), [head])
        self.assertEqual(entry['externalMaterials'][head], directory+'head01')
        recorded = dict(key=key, externalMaterials={head: legacy.path, helmet: legacy.path})
        self.assertTrue(existing.legacy_body_binding(entry, recorded, slot, head, module))
        for previous in (dict(saved, key='other'), dict(saved, materials={head: group}),
                         dict(saved, publicMaterialExclusions=[head]), {}):
            self.assertFalse(existing.legacy_body_binding(entry, previous, slot, head, module))
        slot.material_interface = Asset('', '/Game/Artist/CustomHead', {})
        self.assertFalse(existing.preserve_slots(entry, mesh, module))
        self.assertEqual(entry['externalMaterials'][head], '/Game/Artist/CustomHead')
        for role, old, target in [('arm', 'arm', 'Male01_hand'), ('foot', 'foot', 'Male01_leg'),
                                  ('eyelash', 'foot', 'Female_eyebrow02')]:
            name = 'MI_Male01_' + role
            slot.material_interface = Asset('', directory+old, {})
            previous = dict(key=key, externalMaterials={name: directory+old})
            plan = dict(entry, sharedMaterialSlots=[name], externalMaterials={name: prefix+target})
            self.assertTrue(existing.legacy_body_binding(plan, previous, slot, name, module))
            self.assertFalse(existing.legacy_body_binding(plan, dict(key=key), slot, name, module))
            slot.material_interface = Asset('', '/Game/Artist/Custom', {})
            self.assertFalse(existing.legacy_body_binding(plan, previous, slot, name, module))

    def test_formal_weapon_only_upgrades_its_own_generated_source_material(self):
        import hashlib
        import assethive_existing_materials as existing
        key, name = 'char:staticMesh:torch', 'MI_Example_Torch'
        source = key + ':source:' + hashlib.sha256(name.encode()).hexdigest()[:16] + ':mi'
        target = 'char:material:wp01torch'
        planned = {target: dict(kind='material', config={'materialRole':'monsterWeapon'}, textures={'D':'color'})}
        entry = dict(key=key, kind='staticMesh', config={'family':'monster'}, materials={name:target})
        material = Asset(source, '/Game/Source/Old', dict(key=source, config={'sourceSlotOwner':source}))
        slot = types.SimpleNamespace(material_slot_name=name, get_editor_property=lambda _: name, material_interface=material)
        mesh = Asset(key, '/Game/Weapon/Torch', dict(key=key, materials={name:source}))
        mesh.get_editor_property = lambda _: [slot]
        self.assertEqual(existing.preserve_slots(entry, mesh, module, planned), [name])
        self.assertEqual(entry['materials'][name], target)
        missing = dict(entry,materials={},unresolvedMaterials=[name])
        self.assertFalse(existing.preserve_slots(missing, mesh, module, planned))
        self.assertEqual(missing['unresolvedMaterials'], [name])
        self.assertFalse(existing.generated_slot_default(entry, dict(key=key, materials={name:source},
            publicMaterialExclusions=[name]), slot, name, module))
        self.assertFalse(existing.generated_slot_default(dict(entry,key='char:staticMesh:other'),
            module.receipt(mesh), slot, name, module))
        black = source.replace(':source:', ':untextured:')
        path = '/Game/Weapon/Material/MI_Torch_Black'
        old = dict(key=black, config={'sourceSlotOwner': black, 'untexturedBlack': True})
        mesh = Asset(key, '/Game/Weapon/Torch', dict(key=key, externalMaterials={name:path}))
        mesh.get_editor_property = lambda _: [slot]
        slot.material_interface = Asset(black, path, old)
        self.assertEqual(existing.preserve_slots(entry, mesh, module, planned), [name])
        slot.material_interface = Asset(black, path, dict(key=black, config={'sourceSlotOwner':black}))
        self.assertFalse(existing.generated_slot_default(entry, module.receipt(mesh), slot, name, module))
        slot.material_interface = Asset('', '/Game/Artist/Manual', {})
        self.assertFalse(existing.preserve_slots(entry, mesh, module, planned))
        self.assertEqual(entry['externalMaterials'][name], '/Game/Artist/Manual')

    def test_only_replace_our_own_generated_blockout_when_promoting_a_weapon(self):
        key = 'monster:staticMesh:axe'
        entry = dict(key=key, kind='staticMesh', config=dict(family='monster'),
                     materials={'Axe': 'monster:material:axe'})
        planned = {'monster:material:axe': dict(kind='material', config=dict(materialRole='monsterWeapon'))}
        owner = 'monster:blockout:0123456789abcdef:mi'
        previous = Asset(owner, '/Game/Test/MI_BO', dict(key=owner, config=dict(blockoutMaterial=dict(opacity=1))))
        slot = types.SimpleNamespace(get_editor_property=lambda key: 'Axe', material_interface=previous)
        mesh = types.SimpleNamespace(get_editor_property=lambda key: [slot])
        self.assertEqual(module.formal_blockout_repairs(entry, mesh, planned), entry['materials'])
        self.assertFalse(module.formal_blockout_repairs(entry, mesh, {}))
        self.assertFalse(module.formal_blockout_repairs({**entry, 'key':'other:staticMesh:axe'}, mesh, planned))
        self.assertFalse(module.formal_blockout_repairs({**entry, 'config':dict(family='npc',materialMode='blockout')}, mesh, planned))
        slot.material_interface = Asset('', '/Game/Test/Artist', {})
        self.assertFalse(module.formal_blockout_repairs(entry, mesh, planned))

    def test_reuse_unowned_physics_only_when_already_assigned_at_this_path(self):
        entry = dict(targetPath='/Game/Test/SK_Test', config=dict(physicsAssetPath='/Game/Test/PA_Test'))
        existing = Asset('', '/Game/Test/PA_Test.PA_Test', {})
        mesh = Asset('m:body', entry['targetPath'], {})
        mesh.get_editor_property = lambda name: existing
        with patch.object(module, 'load', return_value=mesh), patch.object(module.unreal, 'PhysicsAsset', Asset, create=True), patch.object(module.unreal, 'SkeletalMesh', Asset, create=True):
            self.assertTrue(module.reuses_assigned_physics(entry))
            existing.tags[module.KEY] = 'other:physics'
            self.assertFalse(module.reuses_assigned_physics(entry))
            existing.tags[module.KEY] = ''
            entry['config']['physicsAssetPath'] = '/Game/Test/Other'
            self.assertFalse(module.reuses_assigned_physics(entry))

    def test_shared_blockout_transition_requires_matching_clothing_instance(self):
        entry = dict(kind='staticMesh', config=dict(family='suit', materialMode='blockout', blockoutVariant='shared'),
                     materials={'MI_Blockout': 'suit:material:blockout'})
        materials = {'suit:material:blockout': {'config': {'materialRole': 'sharedBlockout'}}}
        self.assertTrue(module.shared_blockout_mesh(entry, materials))
        self.assertFalse(module.shared_blockout_mesh(entry, {}))
        self.assertFalse(module.shared_blockout_mesh({**entry, 'kind':'skeletalMesh'}, materials))
        for family in ('monster', 'npc', 'item', 'weapon'):
            changed = {**entry, 'config': {**entry['config'], 'family':family}}
            self.assertTrue(module.shared_blockout_mesh(changed, materials))
            self.assertFalse(module.shared_blockout_mesh(changed, {}))
            shared = dict(config=dict(family=family, materialRole='sharedBlockout'))
            self.assertFalse(module.item_material_entry(shared))
            self.assertFalse(module.weapon_material_entry(shared))
            self.assertFalse(module.monster_material_entry(shared))
        for field, other in [('family','environment'), ('materialMode','formal'), ('blockoutVariant','original')]:
            changed = {**entry, 'config': {**entry['config'], field:other}}
            self.assertFalse(module.shared_blockout_mesh(changed, materials))

    def test_blockout_recheck_preserves_stamp_only_for_matching_empty_link(self):
        key, path = 'suit:staticMesh:arm:blockout', '/Game/Test/SM_Arm_Blockout'
        stamp = dict(key=key, kind='staticMesh', sourceHash='original', config={'materialMode':'blockout'})
        mesh = Asset(key, path, stamp)
        link = dict(key=key, path=path, pathOnly=True, linkOnly=True)
        self.assertEqual(module.blockout_stage_receipt(mesh, link), stamp)
        for changes in ({'key':'other'}, {'sourceHash':'confirmed'}, {'pathOnly':False}):
            existing = {**link, **changes}
            self.assertEqual(module.blockout_stage_receipt(mesh, existing), existing)

    def test_retire_only_owned_original_colors_on_previous_slots(self):
        class Mesh(Asset):
            def get_editor_property(self, prop): return self.slots
        class Instance(Asset):
            def get_name(self): return self.path.rsplit('/', 1)[-1]
            def get_editor_property(self, prop): return self.parent
        master = '/Game/MaterialLibrary/Character/Common/M_Blockout'
        old = 'suit:blockout:abc:mi'
        key = 'suit:staticMesh:arm:blockout'
        mi = Instance(old, '/Game/Test/MI_BO_Test', dict(key=old, config=dict(parentPath=master, blockoutMaterial={})))
        mi.parent = Asset('', master, {})
        mesh = Mesh(key, '/Game/Test/SM_Arm_Blockout',
                    dict(key=key, config=dict(materialMode='blockout'), materials={'clothing':old}))
        mesh.slots = [types.SimpleNamespace(material_interface=mi)]
        def retire(owner):
            return module.retiring_blockout_materials(dict(assetId=owner, targetRoot='/Game/Test'), {'key':key}, mesh)
        with patch.object(module.unreal, 'StaticMesh', Mesh, create=True), patch.object(module.unreal, 'MaterialInstanceConstant', Instance, create=True):
            self.assertEqual(list(retire('suit')), [old])
            self.assertEqual(retire('other'), {})
            mi.parent = Asset('', master + '_AITex', {})
            self.assertEqual(retire('suit'), {})
            mi.parent = Asset('', master, {})
            mi.tags[module.KEY] = 'suit:blockout:xyz:mi'
            self.assertEqual(retire('suit'), {})

    def test_checkout_recovers_only_unique_empty_links_for_explicit_texture_removal(self):
        import json
        key, tex = 'A:material:hat', 'A:texture:hat:N'
        root = '/Game/Characters/Monster/A/'
        matpath, texpath = root + 'MI_Hat', root + 'T_Hat_N'
        link = dict(key=key, assetId='A', kind='material', path=matpath, pathOnly=True,
                    linkOnly=True, linkRevision='link')
        material = dict(key=key, kind='material', targetPath=matpath, textures={'N': tex},
                        appliedMaterial={'textures': {'N': texpath}})
        texture = dict(key=tex, kind='texture', targetPath=texpath, sourceHash='old', channel='N')
        objects = {matpath: Asset(key, matpath, material), texpath: Asset(tex, texpath, texture)}
        job = dict(preserveExistingMaterials=True, suits=[dict(assetId='A', entries=[material])],
                   removals=[dict(assetId='A', key=tex, kind='texture', path=texpath,
                                  eventId='event', channel='N', sourceHash='old', sourceName='T_Hat_N.png')])
        rows = [dict(key=key, path=matpath), dict(key=tex, path=texpath)]
        library = types.SimpleNamespace(query_character_status_assets=lambda *args: json.dumps({'assets': rows}))
        registry = {key: link}
        with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', library, create=True), \
                patch.object(module, 'load', side_effect=objects.get), \
                patch.object(module, 'read_registry', side_effect=lambda: dict(registry)):
            restored = module.registry_for_send(job)
            self.assertEqual(restored[key]['linkRevision'], 'link')
            self.assertEqual(restored[key]['appliedMaterial']['textures']['N'], texpath)
            self.assertEqual(restored[tex]['sourceHash'], 'old')
            self.assertNotIn('textures', link)
            rows.append(dict(key=tex, path=texpath + '_Copy'))
            self.assertNotIn(tex, module.registry_for_send(job))
            rows.pop()
            objects[texpath].tags[module.KEY] = 'B:texture:hat:N'
            self.assertNotIn(tex, module.registry_for_send(job))
            objects[texpath].tags[module.KEY] = tex
            job['removals'][0]['shared'] = True
            self.assertNotIn(tex, module.registry_for_send(job))
            job['removals'][0]['shared'] = False
            registry[tex] = dict(texture, path=texpath, assetId='A', linkOnly=True, pathOnly=True, sourceHash='new')
            self.assertEqual(module.registry_for_send(job)[tex]['sourceHash'], 'new')
            for conflict in (dict(preservedMaterialOwner='B:material:hat'), dict(textures={}),
                             dict(path=matpath + '_Moved'), dict(assetId='B')):
                registry[key] = {**link, **conflict}
                self.assertEqual(module.registry_for_send(job)[key], registry[key])

    def test_additional_binding_requires_readback_and_keeps_untouched_history(self):
        old = {'parent': '/Game/M', 'textures': {'D': '/Game/T_D.T_D'}}
        obj = Asset('A:material:hat', '/Game/MI', {'appliedMaterial': old})
        texture = Asset('A:texture:hat:N', '/Game/T_N.T_N', {})
        new = {'N': {'key': 'A:texture:hat:N', 'parameter': 'VT_Normal'}}
        resolved = {'A:texture:hat:N': texture}
        with patch.object(module.MEL, 'get_material_instance_texture_parameter_value', create=True,
                          return_value=texture) as read:
            saved = module.preserved_material_values(obj, {}, new, resolved)
            read.assert_called_once_with(obj, 'VT_Normal')
            self.assertEqual(saved['textures'], {'D': '/Game/T_D.T_D', 'N': texture.path})
            self.assertEqual(saved['parent'], old['parent'])
            read.return_value = Asset('other', '/Game/Other.Other', {})
            with self.assertRaises(RuntimeError):
                module.preserved_material_values(obj, {}, new, resolved)

    def test_preserved_unchanged_material_never_saves_preexisting_dirty_artist_work(self):
        obj=Asset('old','/Game/MI_Locked.MI_Locked',{})
        dirty=[types.SimpleNamespace(get_path_name=lambda:'/Game/MI_Locked')]
        row={'key':'new','status':'unchanged','preserveExistingMaterial':True,'newTextureBindings':{}}
        with patch.object(module.unreal.EditorLoadingAndSavingUtils,'get_dirty_content_packages',return_value=dirty), \
             patch.object(module.EAL,'save_loaded_asset',side_effect=AssertionError('Must not save preserved material'),create=True):
            module.ensure_job_saved([row],{'new':obj},{})
        self.assertEqual(row['status'],'unchanged')

    def test_normal_send_preserves_edited_materials_even_when_source_and_template_changed(self):
        for family in ('suit', 'monster', 'npc', 'weapon', 'item'):
            for blockout in (True, False):
                entry = {'key':family+':material:body', 'kind':'material', 'name':'MI_Body',
                         'targetPath':'/Game/Test/MI_Body', 'fingerprint':'new', 'sourceHash':'new', 'textures':{},
                         'config':{'family':family, **({'blockoutMaterial':{'color':[1,0,0]}} if blockout else {})}}
                obj = Asset(entry['key'], entry['targetPath'], {**entry, 'sourceHash':'old'})
                self.records = {entry['key']:{**entry,'path':obj.path}}
                self.job = {'preserveExistingMaterials':True,'suits':[{'assetId':family,'entries':[entry]}]}
                with patch.object(module.unreal,'Material',Asset,create=True), \
                     patch.object(module.unreal,'MaterialInstanceConstant',Asset,create=True), \
                     patch('assethive_material_handoff.prepare'), \
                     patch.object(module,'current_material_values',side_effect=AssertionError('Must not compare or reset UE shader')), \
                     patch('assethive_association_sync.material_stage_matches',return_value=True):
                    row = self.inspect({obj.path:obj})['entries'][0]
                    self.assertEqual((row['status'],row['action']),('ready','unchanged'),row)
                    self.assertTrue(row['preserveExistingMaterial'])

    def test_normal_send_restores_missing_known_resources_without_extra_decision(self):
        self.job['preserveExistingMaterials'] = True
        row = self.inspect({})['entries'][0]
        self.assertEqual((row['status'],row['action']),('ready','restore'))

    def test_blockout_mesh_suffix_migration_requires_same_owner_stage_and_object(self):
        for family in ('suit', 'monster', 'npc', 'weapon', 'item'):
            key = family + ':staticMesh:body:blockout'
            old_key = family + ':staticMesh:bodyblockout'
            entry = {'key':key, 'kind':'staticMesh', 'name':'SM_Body_Blockout',
                     'targetPath':'/Game/Test/SM_Body_Blockout', 'config':{'materialMode':'blockout'}}
            saved = {**entry, 'key':old_key}
            self.assertTrue(module.legacy_blockout_mesh_key_matches(entry, old_key, saved))
            self.assertTrue(module.legacy_blockout_mesh_key_matches(entry, old_key + ':blockout', saved))
            for bad in (old_key.replace(family + ':', 'other:'), old_key.replace('body', 'arm')):
                self.assertFalse(module.legacy_blockout_mesh_key_matches(entry, bad, saved))
            for change in ({'config':{}}, {'name':'SM_Other_Blockout'}, {'targetPath':'/Game/Other'}):
                self.assertFalse(module.legacy_blockout_mesh_key_matches(entry, old_key, {**saved, **change}))

    def test_blockout_identity_only_migration_preserves_manual_color_without_conflict(self):
        import copy
        old_key = 'owner:staticMesh:body:blockout:1234567890abcdef:mi'
        entry = {'key':'owner:blockout:1234567890abcdef:mi','kind':'material','name':'MI_BO_Test',
                 'targetPath':'/Game/Test/MI_BO_Test','fingerprint':'new','legacyBlockoutKey':old_key,
                 'textures':{},'sourceHash':'gray','config':{'blockoutMaterial':{'color':[.1,.1,.1]}}}
        saved = {**copy.deepcopy(entry), 'key':old_key, 'fingerprint':'old',
                 'appliedMaterial':{'blockout':{'color':[.1,.1,.1]}}}
        obj = Asset(old_key,entry['targetPath'],saved)
        self.job = {'suits':[{'assetId':'owner','entries':[entry]}]}
        self.records = {old_key:{**saved,'path':obj.path}}
        with patch.object(module,'current_material_values',return_value={'blockout':{'color':[.8,.2,.1]}}), \
             patch('assethive_material_handoff.prepare', create=True):
            row = self.inspect({obj.path:obj})['entries'][0]
            self.assertEqual((row['status'],row['action']),('ready','relinked'),row)
            entry['sourceHash']='new-source'
            entry['config']['blockoutMaterial']['color']=[.2,.3,.4]
            row = self.inspect({obj.path:obj})['entries'][0]
            self.assertEqual(row['status'],'conflict',row)

    def test_legacy_static_upgrade_is_an_explicit_update_and_repeated_formal_check_is_unchanged(self):
        import copy
        entry = {'key':'old:staticMesh:body','kind':'staticMesh','name':'SM_Old',
                 'targetPath':'/Game/Characters/Monster/Test/Mesh/StaticMesh/SM_Old',
                 'fingerprint':'formal','config':{'materialMode':'formal'},'materials':{},'externalMaterials':{}}
        saved={**copy.deepcopy(entry),'fingerprint':'blockout','config':{'materialMode':'blockout'}}
        obj=Asset(entry['key'],entry['targetPath'],saved)
        obj.get_editor_property=lambda name: []
        self.job={'suits':[{'assetId':'old','entries':[entry]}]}
        self.records={entry['key']:{**saved,'path':obj.path}}
        row=self.inspect({obj.path:obj})['entries'][0]
        self.assertEqual(row['status'],'ready',row)
        self.assertEqual(row['action'],'updated',row)
        self.assertTrue(row['legacyStageUpgrade'])
        obj=Asset(entry['key'],entry['targetPath'],entry)
        obj.get_editor_property=lambda name: []
        self.records={entry['key']:{**entry,'path':obj.path}}
        row=self.inspect({obj.path:obj})['entries'][0]
        self.assertEqual(row['action'],'unchanged',row)
        self.assertNotIn('legacyStageUpgrade',row)

    def test_formal_material_directory_never_inherits_legacy_blockout_link(self):
        root='/Game/Characters/Monster/Normal/Example/Mesh/Material/'
        self.assertFalse(module.associated_directory_is_local(root+'MI_Arm',root+'Blockout/MI_BO_Arm'))
        self.assertFalse(module.associated_directory_is_local(root+'Blockout/MI_BO_Arm',root+'MI_Arm'))
        self.assertTrue(module.associated_directory_is_local(root+'MI_Arm',root.replace('/Material/','/Materials/')+'MI_Arm'))

    def test_interchange_static_success_receipt_requires_verified_fbx_reimport(self):
        self.entry.update(kind='staticMesh', sourcePath='new.fbx', sourceHash='changed', config={}, materials={}, externalMaterials={})
        obj = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        data = types.SimpleNamespace(get_class=lambda: types.SimpleNamespace(get_name=lambda: 'InterchangeAssetImportData'))
        obj.get_editor_property = lambda prop: data if prop == 'asset_import_data' else []
        row = self.inspect({obj.path: obj})['entries'][0]
        self.assertEqual(row['action'], 'updated', row)
        self.assertTrue(row['repairImportSettings'])
        self.assertEqual(row['sourceHash'], 'changed')

    def test_fbx_migration_does_not_reimport_unchanged_skeletal_or_native_mesh(self):
        data = types.SimpleNamespace(get_class=lambda: types.SimpleNamespace(get_name=lambda: 'InterchangeAssetImportData'))
        obj = types.SimpleNamespace(get_editor_property=lambda prop: data)
        self.assertFalse(module.legacy_fbx_reimport_required(obj, {'kind':'skeletalMesh','sourcePath':'rig.fbx'}))
        self.assertFalse(module.legacy_fbx_reimport_required(obj, {'kind':'staticMesh','sourcePath':'mesh.obj'}))
        data.get_class = lambda: types.SimpleNamespace(get_name=lambda: 'FbxStaticMeshImportData')
        self.assertFalse(module.legacy_fbx_reimport_required(obj, {'kind':'staticMesh','sourcePath':'mesh.fbx'}))

    def test_shared_blockout_migration_reuses_only_the_selected_old_material(self):
        suffix = '1234567890abcdef'
        old = 'owner:staticMesh:arm:blockout:' + suffix + ':mi'
        entry = {'kind':'material', 'key':'owner:blockout:' + suffix + ':mi', 'legacyBlockoutKey':old,
                 'config':{'blockoutMaterial':{'color':[1,1,1]}}}
        saved = {'kind':'material','config':{'blockoutMaterial':{'color':[1,1,1]}}}
        self.assertTrue(module.legacy_blockout_key_matches(entry,old,saved))
        self.assertFalse(module.legacy_blockout_key_matches(entry,old.replace(':arm:',':head:'),saved))
        self.assertFalse(module.legacy_blockout_key_matches(entry,old.replace('owner:','other:'),saved))
        self.assertFalse(module.legacy_blockout_key_matches({**entry,'config':{}},old,saved))

    def test_suit_progress_reserves_apply_steps_and_preserves_stage(self):
        with patch.object(module.unreal, 'log', create=True) as log:
            module.inspect_progress({'phase': 'inspect'}, 80, 'SK')
            module.inspect_progress({'phase': 'apply'}, 80, 'SK')
            self.assertEqual([call.args[0] for call in log.call_args_list],
                             ['AssetHiveSuitProgress:80|SK', 'AssetHiveSuitProgress:24|SK'])

    def test_desktop_texture_cache_needs_matching_path_version_and_file_identity(self):
        import hashlib, json, os, tempfile
        from assethive_suit_cache import desktop_texture_hashes
        with tempfile.TemporaryDirectory() as directory, patch.dict(os.environ, ASSETHIVE_CHARACTER_INSPECTION_CACHE=directory):
            source = pathlib.Path(directory) / 'Body_D.tga'
            source.write_bytes(b'body texture')
            path = str(source)
            stat = source.stat()
            entry = dict(sourcePath=path, sourceHash=hashlib.sha256(source.read_bytes()).hexdigest(), kind='texture')
            md5 = hashlib.md5(source.read_bytes()).hexdigest()
            stamp = list(map(str, (stat.st_size, stat.st_ino, getattr(stat, 'st_birthtime_ns', stat.st_ctime_ns), stat.st_mtime_ns)))
            cache = source.parent / ('file-' + hashlib.sha256(path.encode('utf8')).hexdigest() + '.json')
            proof = dict(value=dict(entry), texture=dict(stamp=stamp, md5=md5))
            cache.write_text(json.dumps(proof), encoding='utf8')
            self.assertEqual(desktop_texture_hashes(path, entry['sourceHash'], stat), (entry['sourceHash'], md5))
            self.assertIsNone(desktop_texture_hashes(path, '1' * 64, stat))
            for n in range(4):
                stale = stamp.copy()
                stale[n] = 'stale'
                cache.write_text(json.dumps(dict(proof, texture=dict(stamp=stale, md5=md5))), encoding='utf8')
                self.assertIsNone(desktop_texture_hashes(path, entry['sourceHash'], stat))
            cache.write_text(json.dumps(dict(proof, value=dict(entry, sourcePath='other'))), encoding='utf8')
            self.assertIsNone(desktop_texture_hashes(path, entry['sourceHash'], stat))
            cache.write_text('invalid', encoding='utf8')
            data = types.SimpleNamespace(get_tag_value=lambda key: json.dumps([{'FileMD5': md5}]))
            with patch.object(module.EAL, 'find_asset_data', return_value=data, create=True), \
                 patch.object(module, 'read_source_hashes', wraps=module.read_source_hashes) as fallback:
                self.assertTrue(module.imported_source_matches(Asset('', '/Game/T.T', {}), entry))
                fallback.assert_called_once_with(path)

    def test_session_digest_rechecks_both_file_stamp_and_live_ue_digest(self):
        import hashlib, json, tempfile, runpy
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / 'Body_D.tga'
            source.write_bytes(b'old')
            entry = dict(sourcePath=str(source), sourceHash=hashlib.sha256(b'old').hexdigest())
            obj = Asset('', '/Game/T.T', {})
            tags = [{'FileMD5': hashlib.md5(b'old').hexdigest()}]
            data = types.SimpleNamespace(get_tag_value=lambda key: json.dumps(tags))
            with patch.object(module.EAL, 'find_asset_data', return_value=data, create=True):
                self.assertTrue(module.imported_source_matches(obj, entry))
                next_job = runpy.run_path(module.__file__)['imported_source_matches']
                with patch('builtins.open', side_effect=AssertionError('duplicate network read')):
                    self.assertTrue(next_job(obj, entry))
                    tags[0]['FileMD5'] = hashlib.md5(b'new').hexdigest()
                    self.assertFalse(next_job(obj, entry))
                source.write_bytes(b'replacement')
                tags[0]['FileMD5'] = hashlib.md5(b'old').hexdigest()
                self.assertFalse(next_job(obj, entry))

    def test_mesh_native_import_proof_includes_same_size_skin_weight_changes(self):
        import hashlib, json, tempfile
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / 'rig.fbx'
            path.write_bytes(b'geometry+weights1')
            entry = {'kind': 'skeletalMesh', 'sourcePath': str(path), 'sourceHash': hashlib.sha256(path.read_bytes()).hexdigest()}
            obj = Asset('', '/Game/SK.SK', {})
            data = types.SimpleNamespace(get_tag_value=lambda key: json.dumps([{'FileMD5': hashlib.md5(b'geometry+weights1').hexdigest()}]))
            with patch.object(module.EAL, 'find_asset_data', return_value=data, create=True):
                self.assertTrue(module.imported_source_matches(obj, entry))
                path.write_bytes(b'geometry+weights2')
                entry['sourceHash'] = hashlib.sha256(path.read_bytes()).hexdigest()
                self.assertFalse(module.imported_source_matches(obj, entry))

    def test_texture_native_import_proof_rejects_unknown_stale_and_multisource(self):
        import hashlib, json, tempfile
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / 'same.tga'
            path.write_bytes(b'actual texture bytes')
            entry = {'kind': 'texture', 'sourcePath': str(path), 'sourceHash': hashlib.sha256(path.read_bytes()).hexdigest()}
            obj = Asset('', '/Game/T.T', {})
            source = [{'FileMD5': hashlib.md5(path.read_bytes()).hexdigest()}]
            data = types.SimpleNamespace(get_tag_value=lambda key: json.dumps(source))
            module._texture_source_hashes.clear()
            with patch.object(module.EAL, 'find_asset_data', return_value=data, create=True):
                self.assertTrue(module.texture_source_matches(obj, entry))
                with patch('builtins.open', side_effect=AssertionError('repeat check must reuse verified hash')):
                    self.assertTrue(module.texture_source_matches(obj, entry))
                source.append(dict(source[0]))
                self.assertFalse(module.texture_source_matches(obj, entry))
                source.pop()
                source[0]['FileMD5'] = ''
                self.assertFalse(module.texture_source_matches(obj, entry))
                source[0]['FileMD5'] = hashlib.md5(b'actual texture bytes').hexdigest()
                path.write_bytes(b'updated texture bytes')
                self.assertFalse(module.texture_source_matches(obj, entry))
                entry['sourceHash'] = hashlib.sha256(path.read_bytes()).hexdigest()
                self.assertFalse(module.texture_source_matches(obj, entry))
                source[0]['FileMD5'] = hashlib.md5(path.read_bytes()).hexdigest()
                self.assertTrue(module.texture_source_matches(obj, entry))

    def test_linked_texture_inspect_distinguishes_same_settings_and_settings_only(self):
        self.entry.update(sourceHash='sha', config={}, channel='D')
        self.records[self.entry['key']].update(linkOnly=True, pathOnly=True)
        self.records[self.entry['key']].pop('fingerprint')
        obj = Asset('', self.entry['targetPath'], {})
        obj.get_editor_property = lambda name: True
        with patch.object(module, 'texture_source_matches', return_value=True), patch.object(module, 'texture_properties', return_value={'virtual_texture_streaming': True}):
            row = self.inspect({obj.path: obj})['entries'][0]
            self.assertEqual(row['action'], 'unchanged', row)
            obj.get_editor_property = lambda name: False
            row = self.inspect({obj.path: obj})['entries'][0]
            self.assertEqual(row['action'], 'updated', row)
            self.assertEqual(row['message'], '图片内容相同，只调整设置：VT 开关')

    def test_verified_texture_settings_update_does_not_reimport_source(self):
        import hashlib
        self.entry.update(sourcePath=str(script), sourceHash=hashlib.sha256(script.read_bytes()).hexdigest(), config={}, channel='D')
        obj = Asset(self.entry['key'], self.entry['targetPath'], {'config': {'old': True}})
        checked = {'entries': [{'key': self.entry['key'], 'assetId': 'owner', 'kind': 'texture', 'name': self.entry['name'],
                               'targetPath': obj.path, 'path': obj.path, 'action': 'updated', 'status': 'ready'}], 'inspectToken': 'test'}
        self.job['inspectToken'] = 'test'
        with patch.object(module, 'inspect', return_value=checked), patch.object(module, 'read_registry', return_value=self.records), \
             patch.object(module, 'load', return_value=obj), patch.object(module, 'save'), patch.object(module, 'write_registry'), \
             patch.object(module, 'texture_source_matches', return_value=True), patch.object(module, 'apply_texture') as settings, \
             patch.object(module, 'import_file') as importer:
            result = module.apply_job(self.job)
        self.assertEqual(result['entries'][0]['status'], 'success', result)
        settings.assert_called_once_with(obj, self.entry)
        importer.assert_not_called()

    def test_save_rechecks_packages_dirtied_by_a_later_save(self):
        a = Asset('a', '/Game/Test/A.A', {})
        b = Asset('b', '/Game/Test/B.B', {})
        dirty = {'/Game/Test/B', '/Game/Unrelated/ArtistWork'}
        saved = []
        def packages():
            return [types.SimpleNamespace(get_path_name=lambda p=p:p) for p in dirty]
        def save(obj, **kwargs):
            saved.append(obj.path)
            dirty.discard(obj.path.split('.')[0])
            if obj is b:
                dirty.add('/Game/Test/A')
            return True
        rows = [{'key':'a','status':'unchanged'}, {'key':'b','status':'success'}]
        with patch.object(module.unreal.EditorLoadingAndSavingUtils, 'get_dirty_content_packages', side_effect=packages), patch.object(module.EAL, 'save_loaded_asset', side_effect=save, create=True):
            module.ensure_job_saved(rows, {'a':a,'b':b}, {})
        self.assertEqual(saved, [b.path, a.path])
        self.assertEqual(dirty, {'/Game/Unrelated/ArtistWork'})
        self.assertEqual([row['status'] for row in rows], ['unchanged','success'])

    def test_save_cycle_is_bounded_and_unsaved_dependency_is_not_success(self):
        objects = {key:Asset(key, '/Game/Test/'+key+'.'+key, {}) for key in ['A','B']}
        dirty = {'/Game/Test/A'}
        def packages():
            return [types.SimpleNamespace(get_path_name=lambda p=p:p) for p in dirty]
        def save(obj, **kwargs):
            dirty.discard(obj.path.split('.')[0])
            dirty.add('/Game/Test/B' if obj is objects['A'] else '/Game/Test/A')
            return True
        rows = [{'key':key,'status':'success'} for key in objects]
        with patch.object(module.unreal.EditorLoadingAndSavingUtils, 'get_dirty_content_packages', side_effect=packages), patch.object(module.EAL, 'save_loaded_asset', side_effect=save, create=True) as writer:
            module.ensure_job_saved(rows, objects, {'A':{'materials':{'m':'B'}}})
        self.assertEqual(writer.call_count,3)
        self.assertTrue(all(row['status']=='failed' for row in rows))

    def test_bone_conflict_shows_both_parents_and_target_without_altering_skeleton(self):
        entry = {'key':'owner:skeletalMesh:main','kind':'skeletalMesh','sourcePath':str(script),
                 'targetPath':'/Game/Characters/Hero/Asset_PJZ/SK_Test', 'skeletonPath':'/Game/Characters/Hero/Asset_PJZ/SKEL_Test', 'config':{},
                 'bones':[{'name':'root','parent':''},{'name':'cloth','parent':'right'}],
                 'targetBones':[{'name':'root','parent':''},{'name':'cloth','parent':'left'}]}
        with patch.object(module, 'load', return_value=object()), patch.object(module.unreal, 'Skeleton', object, create=True), patch.object(module,'check_skeleton_extension_source_control') as extend:
            with self.assertRaisesRegex(RuntimeError, 'FBX 父骨：right；UE 父骨：left') as error:
                module.validate_entry(entry)
            self.assertIn(entry['skeletonPath'], str(error.exception))
            extend.assert_not_called()

    def test_confirmed_parent_change_keeps_original_bone_names_for_every_family(self):
        import copy
        for family in ['suit', 'monster', 'npc', 'weapon', 'item']:
            with self.subTest(family=family):
                root = {'suit':module.ROOT,'monster':module.MONSTER_ROOT,'npc':module.NPC_ROOT,'weapon':module.WEAPON_ROOT,'item':module.ITEM_ROOT}[family]
                core = [{'name':'root','parent':''},{'name':'left','parent':'root'},{'name':'right','parent':'root'}]
                entry = {'key':'owner:skeletalMesh:main','kind':'skeletalMesh','name':'SK_Any','sourcePath':str(script),'sourceHash':'one',
                         'targetPath':root+'SK_Any','skeletonPath':root+'SKEL_Any','config':{'family':family},
                         'bones':core+[{'name':'helper','parent':'right'},{'name':'helper_new','parent':'helper'}],
                         'targetBones':core+[{'name':'helper','parent':'left'}]}
                original = copy.deepcopy(entry['bones'])
                library = types.SimpleNamespace(merge_confirmed_skeleton_hierarchy=lambda *args: self.fail('inspect must not write'))
                with patch.object(module,'load',return_value=object()), patch.object(module.unreal,'Skeleton',object,create=True), patch.object(module.unreal,'AssetHiveModelCatalogLibrary',library,create=True), patch.object(module,'check_skeleton_extension_source_control'):
                    with self.assertRaisesRegex(RuntimeError,'同名骨骼父级冲突'):
                        module.validate_entry(entry)
                    self.assertFalse(entry['skeletonConflict']['confirmed'])
                    self.assertEqual(entry['skeletonAddedBones'], ['helper_new'])
                    first_token = entry['skeletonConflict']['token']
                    entry['skeletonHierarchyApproval'] = first_token
                    module.validate_entry(entry)
                    self.assertTrue(entry['skeletonConflict']['confirmed'])
                    self.assertEqual(entry['skeletonConflict']['token'], first_token)
                    self.assertEqual(entry['skeletonParentChanges'][0]['bone'],'helper')
                    self.assertEqual(entry['skeletonAddedBones'],['helper_new'])
                    self.assertEqual(entry['bones'], original)
                    entry['sourceHash'] = 'two'
                    with self.assertRaisesRegex(RuntimeError,'同名骨骼父级冲突'):
                        module.validate_entry(entry)
                    self.assertNotIn('skeletonParentChanges',entry)

    def test_unique_helper_branch_resolves_collision_for_all_character_families(self):
        import copy
        for family in ['suit', 'monster', 'npc', 'weapon', 'item']:
            with self.subTest(family=family):
                core = [{'name': 'root', 'parent': ''}, {'name': 'left', 'parent': 'root'}, {'name': 'right', 'parent': 'root'}]
                old = core + [{'name': 'ClothA', 'parent': 'left'}, {'name': 'ClothB', 'parent': 'ClothA'}]
                source = core + [{'name': 'ClothA', 'parent': 'right'}, {'name': 'ClothB', 'parent': 'ClothA'}, {'name': 'ClothC', 'parent': 'ClothB'}]
                root = {'suit': module.ROOT, 'monster': module.MONSTER_ROOT, 'npc': module.NPC_ROOT, 'weapon': module.WEAPON_ROOT, 'item': module.ITEM_ROOT}[family]
                entry = {'key': 'owner:skeletalMesh:main', 'name': 'SK_AnyAsset', 'kind': 'skeletalMesh', 'sourcePath': str(script),
                         'targetPath': root + 'SK_Test', 'skeletonPath': root + 'SKEL_Test',
                         'config': {'family': family}, 'targetBones': copy.deepcopy(old), 'bones': copy.deepcopy(source),
                         'skeletonAddedBones': ['stale_previous_result']}
                with patch.object(module, 'load', return_value=object()), patch.object(module.unreal, 'Skeleton', object, create=True), patch.object(module, 'check_skeleton_extension_source_control') as check:
                    with self.assertRaisesRegex(RuntimeError, '同名骨骼父级冲突') as error:
                        module.validate_entry(entry)
                    self.assertIn('ClothA；FBX 父骨：right；UE 父骨：left', str(error.exception))
                    self.assertIn('FBX 分支（3 根）：ClothA、ClothB、ClothC', str(error.exception))
                    self.assertIn('继续会修改已有骨的连接位置', str(error.exception))
                    self.assertIn('其他使用它的角色可能受影响', str(error.exception))
                    self.assertEqual(entry['skeletonAddedBones'], ['clothc'])
                    self.assertEqual(entry['bones'], source)
                    self.assertEqual(entry['targetBones'], old)
                    check.assert_not_called()
                    # Renaming just the first joint moves the conflict to its child.
                    entry['bones'] = [{**bone, 'name': 'Unique_' + bone['name'] if bone['name'] == 'ClothA' else bone['name'],
                                      'parent': 'Unique_' + bone['parent'] if bone['parent'] == 'ClothA' else bone['parent']} for bone in source]
                    with self.assertRaisesRegex(RuntimeError, 'ClothB；FBX 父骨：Unique_ClothA；UE 父骨：ClothA'):
                        module.validate_entry(entry)
                    # Naming the entire outfit-specific branch leaves core and old bones untouched.
                    names = {'ClothA', 'ClothB', 'ClothC'}
                    entry['bones'] = [{**bone, 'name': 'Unique_' + bone['name'] if bone['name'] in names else bone['name'],
                                      'parent': 'Unique_' + bone['parent'] if bone['parent'] in names else bone['parent']} for bone in source]
                    module.validate_entry(entry)
                    self.assertEqual(entry['skeletonAddedBones'], ['unique_clotha', 'unique_clothb', 'unique_clothc'])
                    self.assertEqual(entry['targetBones'], old)
                    check.assert_called_once_with(entry)

    def test_final_save_checks_only_sent_objects_and_reports_failed_dependents(self):
        material = Asset('material', '/Game/Test/MI_Test.MI_Test', {})
        mesh = Asset('mesh', '/Game/Test/SK_Test.SK_Test', {})
        dirty = [types.SimpleNamespace(get_path_name=lambda: '/Game/Test/MI_Test'),
                 types.SimpleNamespace(get_path_name=lambda: '/Game/Unrelated/ArtistWork')]
        rows = [{'key': 'material', 'status': 'success'}, {'key': 'mesh', 'status': 'success'}]
        entries = {'mesh': {'materials': {'cloth': 'material'}}}
        with patch.object(module.unreal.EditorLoadingAndSavingUtils, 'get_dirty_content_packages', return_value=dirty), patch.object(module.EAL, 'save_loaded_asset', return_value=False, create=True) as save:
            module.ensure_job_saved(rows, {'material': material, 'mesh': mesh}, entries)
            save.assert_called_once_with(material, only_if_is_dirty=False)
        self.assertEqual([r['status'] for r in rows], ['failed', 'failed'])
        self.assertIn('未保存', rows[0]['message'])

    def test_final_save_repairs_unchanged_receipt_with_dirty_package(self):
        material = Asset('material', '/Game/Test/MI_Test.MI_Test', {})
        dirty = [types.SimpleNamespace(get_path_name=lambda: '/Game/Test/MI_Test')]
        rows = [{'key': 'material', 'status': 'unchanged'}]
        def save(*args, **kwargs):
            dirty.clear()
            return True
        with patch.object(module.unreal.EditorLoadingAndSavingUtils, 'get_dirty_content_packages', return_value=dirty), patch.object(module.EAL, 'save_loaded_asset', side_effect=save, create=True) as writer:
            module.ensure_job_saved(rows, {'material': material}, {})
            writer.assert_called_once()
        self.assertEqual(rows[0]['status'], 'unchanged')

    def test_final_save_rejects_true_return_if_package_remains_dirty(self):
        material = Asset('material', '/Game/Test/MI_Test.MI_Test', {})
        rows = [{'key': 'material', 'status': 'success'}]
        dirty = [types.SimpleNamespace(get_path_name=lambda: '/Game/Test/MI_Test')]
        with patch.object(module.unreal.EditorLoadingAndSavingUtils, 'get_dirty_content_packages', return_value=dirty), patch.object(module.EAL, 'save_loaded_asset', return_value=True, create=True):
            module.ensure_job_saved(rows, {'material': material}, {})
        self.assertEqual(rows[0]['status'], 'failed')

    def test_existing_ue_only_slot_is_reported_before_import_without_guessing_proxy_use(self):
        entry = {'key': 'mesh', 'kind': 'skeletalMesh', 'sourceHash': 'same', 'config': {}, 'materials': {'Cloth': 'cloth'}}
        mesh = Asset('mesh', '/Game/Test/SK_Test', entry)
        slots = [types.SimpleNamespace(material_slot_name=n, get_editor_property=lambda prop, n=n: n) for n in ['Cloth', 'lambert1']]
        mesh.get_editor_property = lambda prop: slots
        with self.assertRaisesRegex(RuntimeError, 'UE 模型另有材质槽：lambert1'):
            module.check_existing_mesh_slots(mesh, entry, {})
        self.assertEqual(entry['unresolvedMaterials'], ['lambert1'])
        entry['materials']['lambert1'] = 'independent-helper'
        entry['unresolvedMaterials'] = []
        module.check_existing_mesh_slots(mesh, entry, {})
        self.assertEqual(entry['unresolvedMaterials'], [])

    def test_nonextending_skeleton_has_nonblocking_version_warning_cached_per_inspection(self):
        from unittest.mock import Mock
        entry = {'kind': 'skeletalMesh', 'skeletonPath': '/Game/Common/SKEL_Test', 'config': {}}
        state = types.SimpleNamespace(is_valid=True, is_source_controlled=True, is_added=False, is_current=False)
        control = types.SimpleNamespace(is_enabled=lambda: True, is_available=lambda: True, query_file_states=Mock(return_value=[state]))
        paths = types.SimpleNamespace(project_content_dir=lambda: 'D:/Project/Content', convert_relative_path_to_full=lambda p:p)
        with patch.object(module.unreal, 'SourceControl', control, create=True), patch.object(module.unreal, 'Paths', paths, create=True):
            cache = {}
            self.assertIn('提交前需要更新公共骨架', module.skeleton_submission_warnings(entry, cache)[0])
            module.skeleton_submission_warnings(entry, cache)
            control.query_file_states.assert_called_once()
            self.assertFalse(control.query_file_states.call_args.kwargs['use_source_control_state_cache'])
            state.is_current = True
            self.assertEqual(module.skeleton_submission_warnings(entry, {}), [])

    def test_project_sk_lod_policy_keeps_mode_b_sources(self):
        entry = {'kind': 'skeletalMesh', 'config': {'lodPolicy': 'lod1-reduction-v2',
                 'skinLodSource': {'sourceHash': 'existing'}}}
        module.normalize_character_lod_policy({'suits': [{'entries': [entry]}]})
        self.assertEqual(entry['config']['lodPolicy'], 'lod1-reduction-v2')
        self.assertEqual(entry['config']['skinLodSource'], {'sourceHash': 'existing'})

    @patch.object(module, 'CHARACTER_SK_LODS_ENABLED', False)
    def test_paused_skeletal_lods_ignore_old_clients_without_touching_mesh(self):
        entry = {'kind': 'skeletalMesh', 'config': {'lodPolicy': 'lod1-reduction-v2',
                 'lodSources': [{'index': 1, 'sourcePath': 'missing.fbx'}], 'skinLodSource': {'sourceHash': 'old'},
                 'lodReset': 'old-reset', 'lodResetBaseCount': 1}}
        obj = object()  # No UE subsystem or asset properties may be accessed.
        module.validate_lod_sources(entry)
        self.assertIsNone(module.lod_policy_report(obj, entry, True))
        module.verify_lod_report(entry, None)
        self.assertFalse(module.reset_base_only(entry))
        self.assertFalse(module.lod_reset_pending(obj, entry))
        module.reset_model_lods(obj, entry)
        module.apply_model_lods(obj, entry)
        module.normalize_character_lod_policy({'suits': [{'entries': [entry]}]})
        self.assertEqual(entry['config'], {'lodPolicy': 'disabled-sk-lods-v1'})

    def test_equal_or_heavier_automatic_lods_do_not_block_model_save(self):
        import copy
        entry = {'config': {'lodPolicy': 'lod1-reduction-v2', 'lodSources': [{'index': 1}]}}
        report = {'policy': 'lod1-reduction-v2', 'qualityVersion': 1, 'count': 6,
                  'levels': [{'index': i, 'triangles': n, 'source': 'imported' if i < 2 else 'generated',
                              'structureVerified': True} for i, n in enumerate([1000, 500, 200, 75, 50, 10])]}
        module.verify_lod_report(entry, report)
        for triangles in (75, 100):
            broken = copy.deepcopy(report)
            broken['levels'][4]['triangles'] = triangles
            module.verify_lod_report(entry, broken)
            self.assertIn('LOD3=75', broken['reductionWarning'])
            broken['levels'][4]['source'] = 'existing'
            module.verify_lod_report(entry, broken)

    def test_skeleton_extension_checks_fresh_p4_state_without_checkout(self):
        from unittest.mock import Mock
        entry = {'skeletonPath': '/Game/Common/SKEL_Test', 'skeletonAddedBones': ['cloth']}
        state = types.SimpleNamespace(is_valid=True, is_source_controlled=True, is_added=False,
                                      is_current=True, is_checked_out_other=False,
                                      is_conflicted=False, is_deleted=False)
        control = types.SimpleNamespace(is_enabled=lambda: True, is_available=lambda: True,
                                        query_file_states=Mock(return_value=[state]))
        paths = types.SimpleNamespace(project_content_dir=lambda: 'D:/Project/Content',
                                      convert_relative_path_to_full=lambda value: value)
        with patch.object(module.unreal, 'SourceControl', control, create=True), patch.object(module.unreal, 'Paths', paths, create=True), patch.object(module.EAL, 'checkout_loaded_asset', create=True) as checkout:
            module.check_skeleton_extension_source_control(entry)
            self.assertFalse(control.query_file_states.call_args.kwargs['use_source_control_state_cache'])
            checkout.assert_not_called()
            state.is_current = False
            with self.assertRaisesRegex(RuntimeError, '骨架不是最新版本：/Game/Common/SKEL_Test'):
                module.check_skeleton_extension_source_control(entry)
            state.is_current = True
            state.is_checked_out_other = True
            state.checked_out_other = 'artist@other'
            with self.assertRaisesRegex(RuntimeError, '占用者：artist@other'):
                module.check_skeleton_extension_source_control(entry)
            state.is_checked_out_other = False
            state.is_conflicted = True
            with self.assertRaisesRegex(RuntimeError, '骨架存在版本冲突'):
                module.check_skeleton_extension_source_control(entry)
            state.is_conflicted = False
            state.is_valid = False
            with self.assertRaisesRegex(RuntimeError, '无法读取骨架版本状态'):
                module.check_skeleton_extension_source_control(entry)
            entry['skeletonAddedBones'] = []
            control.query_file_states.reset_mock()
            module.check_skeleton_extension_source_control(entry)
            control.query_file_states.assert_not_called()

    def test_skeleton_write_without_source_control_checks_real_file_access(self):
        entry = {'skeletonPath': '/Game/Common/SKEL_Test'}
        target = object()
        control = types.SimpleNamespace(is_enabled=lambda: False)
        paths = types.SimpleNamespace(project_content_dir=lambda: 'D:/Project/Content', convert_relative_path_to_full=lambda value: value)
        with patch.object(module, 'load', return_value=target), patch.object(module.unreal, 'SourceControl', control, create=True), patch.object(module.unreal, 'Paths', paths, create=True), patch.object(module.EAL, 'checkout_loaded_asset', create=True) as checkout, patch.object(module.os.path, 'exists', return_value=True), patch.object(module.os, 'access', return_value=True) as access:
            self.assertIs(module.writable_skeleton(entry), target)
            checkout.assert_not_called()
            access.return_value = False
            with self.assertRaisesRegex(RuntimeError, '骨架文件只读'):
                module.writable_skeleton(entry)
            control.is_enabled = lambda: True
            checkout.return_value = False
            with self.assertRaisesRegex(RuntimeError, '无法签出'):
                module.writable_skeleton(entry)

    def test_root_repair_requires_tagged_single_user_rig_and_identical_hierarchy(self):
        key = 'cart:skeletalMesh:01'
        rig = Asset(key + ':skeleton', '/Game/Cart/SKEL_Cart', {})
        root = types.SimpleNamespace(translation=types.SimpleNamespace(to_tuple=lambda: (30, 0, 0)))
        rig.get_reference_pose = lambda: types.SimpleNamespace(get_ref_bone_pose=lambda _: root)
        rig.get_outer = lambda: 'rig'
        mesh = Asset(key, '/Game/Cart/SK_Cart', {})
        mesh.get_editor_property = lambda _: rig
        bones = [dict(name='root', parent='')]
        entry = dict(key=key, skeletonPath=rig.path, config=dict(family='npc', ownSkeleton=True),
                     bones=bones, targetBones=bones, t0LocalPose={'root': ['', 0, 0, 0]})
        with patch.object(module.EAL, 'find_package_referencers_for_asset', return_value=[mesh.path], create=True) as refs:
            self.assertTrue(module.private_root_repair(mesh, entry, 'root'))
            self.assertFalse(module.private_root_repair(mesh, dict(entry, linkedSkeletonPath=rig.path), 'root'))
            linked = dict(entry, config=dict(family='npc', ownSkeleton=False), targetPath=mesh.path,
                          associationCanonicalPath=mesh.path, associationExistingPath=mesh.path,
                          linkedSkeletonPath=rig.path, linkedCanonicalSkeletonPath=rig.path)
            with patch.object(module, 'receipt', return_value=dict(entry, targetPath=mesh.path)):
                self.assertTrue(module.private_root_repair(mesh, linked, 'root'))
                self.assertFalse(module.private_root_repair(mesh, dict(linked, linkedCanonicalSkeletonPath='/Game/Other'), 'root'))
                self.assertFalse(module.private_root_repair(mesh, dict(linked, associationExistingPath='/Game/Other'), 'root'))
                refs.return_value = [mesh.path, '/Game/Cart/AS_Walk']
                self.assertFalse(module.private_root_repair(mesh, linked, 'root'))
                refs.return_value = [mesh.path]
            with patch.object(module, 'receipt', return_value=linked):
                self.assertFalse(module.private_root_repair(mesh, linked, 'root'))
            self.assertFalse(module.private_root_repair(mesh, dict(entry, config={'ownSkeleton':False}), 'root'))
            self.assertFalse(module.private_root_repair(mesh, dict(entry, targetBones=bones+[dict(name='other',parent='root')]), 'root'))
            self.assertFalse(module.private_root_repair(mesh, dict(entry, t0LocalPose={'root':['',1,2,3]}), 'root'))
            refs.return_value = [mesh.path, '/Game/Cart/AS_Walk']
            self.assertFalse(module.private_root_repair(mesh, entry, 'root'))
            refs.return_value = [mesh.path]
            rig.tags[module.KEY] = ''
            self.assertFalse(module.private_root_repair(mesh, entry, 'root'))

    def test_t0_reimport_updates_saved_fbx_pose_options_and_restores_them_on_failure(self):
        class Data(dict):
            get_editor_property = dict.__getitem__
            set_editor_property = dict.__setitem__

        data = Data(use_t0_as_ref_pose=False, update_skeleton_reference_pose=True, import_morph_targets=False)
        original = data.copy()
        mesh = types.SimpleNamespace(get_editor_property=lambda name: data)
        task = types.SimpleNamespace(skeletal_mesh_import_data=Data(use_t0_as_ref_pose=True, update_skeleton_reference_pose=False))
        entry = dict(kind='skeletalMesh', sourcePath='bird.fbx', useT0AsRefPose=True)
        def reimport(model, source, options):
            self.assertEqual(data, dict(original, use_t0_as_ref_pose=True, update_skeleton_reference_pose=False))
            return success

        library = types.SimpleNamespace(reimport_linked_model=reimport)
        with patch.object(module.unreal, 'FbxSkeletalMeshImportData', Data, create=True):
            success = False
            with self.assertRaisesRegex(RuntimeError, '重新导入失败'):
                module.reimport_model(library, mesh, entry, task)
            self.assertEqual(data, original)
            success = True
            module.reimport_model(library, mesh, entry, task)
            self.assertTrue(data['use_t0_as_ref_pose'])
            self.assertFalse(data['update_skeleton_reference_pose'])
            self.assertFalse(data['import_morph_targets'])

    def test_skeleton_extension_rechecks_before_any_fbx_import(self):
        entry = {'skeletonPath': '/Game/Common/SKEL_Test', 'skeletonAddedBones': ['cloth']}
        with patch.object(module, 'check_skeleton_extension_source_control', side_effect=RuntimeError('骨架不是最新版本')) as check, patch.object(module, 'load') as load:
            with self.assertRaisesRegex(RuntimeError, '骨架不是最新版本'):
                module.import_file(entry, '/Game/Test/SK_Test')
            check.assert_called_once_with(entry)
            load.assert_not_called()

    def test_failed_save_restores_old_receipt_so_retry_cannot_claim_unchanged(self):
        obj = Asset('owned','/Game/Test/Test',{'key':'owned','sourceHash':'old'})
        before = dict(obj.tags)
        with patch.object(module.EAL,'set_metadata_tag',lambda o,k,v:o.tags.__setitem__(k,v),create=True), patch.object(module.EAL,'save_loaded_asset',return_value=False,create=True):
            with self.assertRaisesRegex(RuntimeError,'保存失败'):module.save(obj,{'key':'owned','sourceHash':'new'})
        self.assertEqual(obj.tags,before)

    def test_linked_weapon_location_survives_prefix_normalization(self):
        canonical = '/Game/Characters/Monster/Old/Mesh/Weapon/Material/MI_Owner_Knife'
        existing = '/Game/Characters/Monster/New/Mesh/Weapon/Material/MI_WP_Owner_02_Knife'
        entry = {'key':'material', 'kind':'material', 'name':'MI_Owner_Knife', 'targetPath':canonical, 'config':{'family':'monster'}}
        module.normalize_monster_weapon_names({'suits':[{'entries':[entry]}]})
        module.preserve_existing_character_layout(entry, {'associationCanonicalPath':canonical, 'associationExistingPath':existing})
        self.assertEqual(entry['targetPath'], existing)

    def test_explicit_owner_rename_overrides_old_association_without_reverting_layout(self):
        entry = {'kind': 'texture', 'targetPath': '/Game/Characters/Monster/New/Textures/T_New_D',
                 'familyCanonicalPath': '/Game/Characters/Monster/Old/Texture/T_Old_D',
                 'ownerRename': {'revision': 'explicit', 'fromRoot': '/Game/Characters/Monster/Old', 'toRoot': '/Game/Characters/Monster/New'},
                 'config': {'family': 'monster'}}
        previous = {'associationCanonicalPath': entry['familyCanonicalPath'],
                    'associationExistingPath': '/Game/Characters/Monster/Old/Textures/T_Old_D'}
        module.preserve_existing_character_layout(entry, previous)
        self.assertEqual(entry['targetPath'], '/Game/Characters/Monster/New/Textures/T_New_D')

    def test_family_folder_remap_does_not_rename_associated_texture(self):
        canonical='/Game/Characters/Monster/3_Elite/Giant/Mesh/Texture/T_Giant_01_head_01_D'
        existing='/Game/Characters/Monster/3_Elite/GiantWarrior/Mesh/Texture/T_Giant_01_head_D'
        entry={'kind':'texture','targetPath':canonical.replace('/Giant/', '/GiantWarrior/'),
               'familyCanonicalPath':canonical,'config':{'family':'monster'}}
        previous={'associationCanonicalPath':canonical,'associationExistingPath':existing}
        module.preserve_existing_character_layout(entry,previous)
        self.assertEqual(entry['targetPath'],existing)
        renamed={**entry,'targetPath':canonical.replace('head_01','body'),
                 'familyCanonicalPath':canonical.replace('head_01','body')}
        module.preserve_existing_character_layout(renamed,previous)
        self.assertNotEqual(renamed['targetPath'],existing)

    def test_stale_association_cannot_move_resolved_object_onto_another_resource(self):
        target = self.entry['targetPath']
        wrong = target.replace('Head_D', 'Head_Other_D')
        self.records[self.entry['key']].update(path=wrong, targetPath=wrong,
            associationCanonicalPath=target, associationExistingPath=wrong)
        existing = Asset('', target, {})
        unrelated = Asset('another:texture:head:D', wrong, {})
        report = self.inspect({target: existing, wrong: unrelated})
        row = report['entries'][0]
        self.assertEqual(row['path'], target)
        self.assertEqual(row['targetPath'], target)
        self.assertEqual(row['action'], 'adopt')
        self.assertEqual(unrelated.tags[module.KEY], 'another:texture:head:D')

    def test_foreign_stale_link_without_actual_object_is_new_not_deleted(self):
        target = self.entry['targetPath']
        wrong = target.replace('Head_D', 'Head_Other_D')
        self.records[self.entry['key']].update(path=wrong, targetPath=wrong,
            associationCanonicalPath=target, associationExistingPath=wrong)
        report = self.inspect({wrong: Asset('another:texture:head:D', wrong, {})})
        row = report['entries'][0]
        self.assertEqual(row['status'], 'ready')
        self.assertEqual(row['action'], 'added')
        self.assertEqual(row['targetPath'], target)

    def test_valid_association_still_preserves_actual_resolved_location(self):
        target = self.entry['targetPath']
        existing = target.replace('/Textures/', '/Historical/')
        self.records[self.entry['key']].update(path=existing, targetPath=existing,
            linkOnly=True, associationCanonicalPath=target, associationExistingPath=existing)
        obj = Asset('', existing, {})
        report = self.inspect({existing: obj})
        row = report['entries'][0]
        self.assertEqual(row['path'], existing)
        self.assertEqual(row['targetPath'], existing)
        self.assertNotIn(row['action'], ('renamed', 'updatedRenamed', 'adopt'))

    def test_monster_weapon_appearance_names_keep_number_and_wp(self):
        import copy
        root = '/Game/Characters/Monster/5_Minion/Minion_Villager/Mesh/Weapon'
        entries = [dict(key='villager:' + kind, kind=kind, name=name,
                        targetPath=root + '/' + folder + '/' + name, config={'family': 'monster'})
                   for kind, folder, name in [('material', 'Material', 'MI_Villager_02_Bell'),
                                             ('texture', 'Texture', 'T_Villager_02_Bell_Parta_01_D')]]
        old_path = entries[0]['targetPath']
        entries.append({'kind': 'skeletalMesh', 'config': {'family': 'monster'},
                        'externalMaterials': {'Bell': old_path + '.MI_Villager_02_Bell'}})
        job = {'suits': [{'entries': entries}]}
        module.normalize_monster_weapon_names(job)
        self.assertEqual(entries[0]['name'], 'MI_WP_Villager_02_Bell')
        self.assertEqual(entries[1]['name'], 'T_WP_Villager_02_Bell_Parta_01_D')
        self.assertEqual(entries[2]['externalMaterials']['Bell'], root + '/Material/MI_WP_Villager_02_Bell.MI_WP_Villager_02_Bell')
        previous = {'targetPath': old_path, 'name': 'MI_Villager_02_Bell'}
        module.preserve_existing_character_layout(entries[0], previous)
        self.assertEqual(entries[0]['targetPath'], root + '/Material/MI_WP_Villager_02_Bell')
        snapshot = copy.deepcopy(job)
        module.normalize_monster_weapon_names(job)
        self.assertEqual(job, snapshot)

    def test_weapon_prefix_patch_does_not_touch_other_families_or_body(self):
        import copy
        entries = [dict(kind='texture', name='T_Villager_02_D', config={'family': family}, targetPath=path)
                   for family, path in [('monster', '/Game/Characters/Monster/Mesh/Texture/T_Villager_02_D'),
                                        ('npc', '/Game/Characters/NPC/Mesh/Weapon/Texture/T_Villager_02_D'),
                                        ('weapon', '/Game/Characters/Weapon_PJZ/X/Texture/T_Villager_02_D')]]
        job = {'suits': [{'entries': entries}]}
        snapshot = copy.deepcopy(job)
        module.normalize_monster_weapon_names(job)
        self.assertEqual(job, snapshot)

    def test_weapon_prefix_renames_owned_old_asset_but_blocks_distinct_collision(self):
        import copy
        path = '/Game/Characters/Monster/5_Minion/Minion_Villager/Mesh/Weapon/Texture/T_Villager_02_Bell_D'
        self.entry.update(targetPath=path, name='T_Villager_02_Bell_D', config={'family': 'monster'})
        self.records = {self.entry['key']: {**self.entry, 'path': path}}
        original = copy.deepcopy(self.job)
        asset = Asset(self.entry['key'], path, self.entry)
        corrected = path.replace('/T_', '/T_WP_')
        result = self.inspect({path: asset})
        self.assertEqual(result['entries'][0]['action'], 'renamed')
        self.assertEqual(result['entries'][0]['targetPath'], corrected)
        self.job = original
        result = self.inspect({path: asset, corrected: Asset('other', corrected, {})})
        self.assertEqual(result['entries'][0]['status'], 'blocked')
        self.assertIn('新旧武器名称对应不同 UE 对象', result['entries'][0]['message'])

    def test_clothing_extensions_allow_branches_but_not_core_changes(self):
        entry = {'key': 'owner:skeletalMesh:main', 'kind': 'skeletalMesh', 'sourcePath': str(script),
                 'targetPath': '/Game/Characters/Hero/Asset_PJZ/SK_Test', 'skeletonPath': '/Game/Characters/Hero/Asset_PJZ/SKEL_Test',
                 'config': {}, 'targetBones': [{'name': 'root', 'parent': ''}, {'name': 'chest', 'parent': 'root'}]}
        core = [{'name': 'root', 'parent': ''}, {'name': 'chest', 'parent': 'root'}]
        with patch.object(module, 'load', return_value=object()), patch.object(module.unreal, 'Skeleton', object, create=True):
            entry['bones'] = core + [{'name': 'cloth1', 'parent': 'chest'}, {'name': 'cloth2', 'parent': 'cloth1'}]
            module.validate_entry(entry)
            self.assertEqual(entry['skeletonAddedBones'], ['cloth1', 'cloth2'])
            for bones in [
                core + [{'name': 'cloth', 'parent': ''}],
                core + [{'name': 'cloth', 'parent': 'missing'}],
                core + [{'name': 'a', 'parent': 'b'}, {'name': 'b', 'parent': 'a'}],
                [{'name': 'root', 'parent': ''}, {'name': 'chest', 'parent': 'cloth'}, {'name': 'cloth', 'parent': 'root'}],
            ]:
                entry['bones'] = bones
                with self.assertRaises(RuntimeError):
                    module.validate_entry(entry)

    def test_appearance_and_lods_preserve_base_but_source_and_skeleton_changes_do_not(self):
        import copy
        old = {'kind': 'skeletalMesh', 'sourceHash': 'geometry', 'skeletonPath': '/Game/Rig',
               'config': {'family': 'suit', 'materialMode': 'blockout', 'blockoutFallback': True}}
        new = copy.deepcopy(old)
        new['config'] = {'family': 'suit', 'lodPolicy': 'lod1-reduction-v2', 'lodReductionProfile': 'targets-40-15-10-2'}
        new['externalMaterials'] = {'Body': '/Game/MI_Formal'}
        self.assertTrue(module.same_mesh_source(old, new))
        for field, value in [('sourceHash', 'new-geometry'), ('skeletonPath', '/Game/NewRig')]:
            changed = {**new, field: value}
            self.assertFalse(module.same_mesh_source(old, changed))
        new['config']['updateReferencePose'] = True
        self.assertFalse(module.same_mesh_source(old, new))

    def test_apply_formal_appearance_preserves_existing_sk_and_does_not_import_geometry(self):
        import copy
        import hashlib
        from contextlib import ExitStack
        entry = {'key': 'owner:skeletalMesh:main', 'name': 'SK_Test', 'kind': 'skeletalMesh',
                 'sourcePath': str(script), 'sourceHash': hashlib.sha256(script.read_bytes()).hexdigest(),
                 'targetPath': '/Game/Test/SK_Test', 'skeletonPath': '/Game/Test/Rig',
                 'config': {'family': 'monster'}, 'materials': {},
                 'externalMaterials': {'Body': '/Game/Test/MI_Formal'}, 'adoptStaticMaterials': True}
        old = copy.deepcopy(entry)
        old['config']['materialMode'] = 'blockout'
        old['externalMaterials']['Body'] = '/Game/Test/MI_BO'
        slot = types.SimpleNamespace(material_slot_name='Body', material_interface=object(),
                                     get_editor_property=lambda name: 'Body')
        mesh = Asset(entry['key'], entry['targetPath'], old)
        mesh.get_editor_property = lambda name: [slot] if name == 'materials' else None
        mesh.set_editor_property = lambda name, value: None
        material = object()
        checked = {'inspectToken': 'token', 'entries': [{'key': entry['key'], 'name': entry['name'],
                   'kind': entry['kind'], 'assetId': 'owner', 'status': 'ready', 'action': 'updated',
                   'path': entry['targetPath']}]}
        job = {'inspectToken': 'token', 'suits': [{'assetId': 'owner', 'entries': [entry]}]}
        with ExitStack() as stack:
            for name, value in [('inspect', checked), ('read_registry', {}), ('source_control_issue', ''),
                                ('lod_reset_pending', False), ('lod_policy_report', None),
                                ('apply_model_lods', None), ('verify_lod_report', None),
                                ('synchronize_owned_helpers', None), ('write_registry', None), ('save', None)]:
                stack.enter_context(patch.object(module, name, return_value=value))
            stack.enter_context(patch.object(module, 'load', side_effect=lambda path: material if path == '/Game/Test/MI_Formal' else mesh))
            importer = stack.enter_context(patch.object(module, 'import_file'))
            result = module.apply_job(job)
        self.assertEqual(result['entries'][0]['status'], 'success', result)
        self.assertIs(slot.material_interface, material)
        importer.assert_not_called()

    def test_lod_source_drive_change_is_not_content_change(self):
        import copy
        entry = {'key':'mesh','kind':'staticMesh','sourceHash':'lod0', 'config':{'lodSources':[{'index':1,'sourceHash':'lod1','sourcePath':'Z:/Library/lod1.fbx'}]}}
        saved = copy.deepcopy(entry)
        saved['config']['lodSources'][0]['sourcePath'] = '//fileshare/share/Artist/AssetLibrary/lod1.fbx'
        self.assertTrue(module.same_entry_content(saved, entry))
        saved['config']['lodSources'][0]['sourceHash'] = 'changed'
        self.assertFalse(module.same_entry_content(saved, entry))

    def test_synced_asset_receipt_wins_over_consumed_link_without_local_cache(self):
        linked = {'path': '/Game/Test.Test', 'linkOnly': True, 'linkRevision': 'first', 'fingerprint': 'old'}
        asset = Asset('key', '/Game/Test.Test', {'key': 'key', 'linkRevision': 'first', 'fingerprint': 'updated'})
        self.assertEqual(module.receipt(asset, linked)['fingerprint'], 'updated')
        self.assertEqual(module.receipt(asset, {**linked, 'linkRevision': 'second'})['fingerprint'], 'old')

    def test_engine_material_is_a_valid_shared_dependency(self):
        material = object()
        entry = {'kind':'staticMesh', 'key':'test:staticMesh:main', 'targetPath':'/Game/Characters/Monster/Test/SM_Test',
                 'sourcePath':__file__, 'config':{'family':'monster'},
                 'externalMaterials':{'WorldGridMaterial':'/Engine/EngineMaterials/WorldGridMaterial'}}
        with patch.object(module, 'load', return_value=material), patch.object(module.unreal, 'MaterialInterface', object, create=True), patch.object(module.EAL, 'does_asset_exist', return_value=True, create=True):
            module.validate_entry(entry)
        with patch.object(module, 'load', return_value=None), patch.object(module.unreal, 'MaterialInterface', str, create=True):
            with self.assertRaises(RuntimeError): module.validate_entry(entry)

    def test_new_link_supersedes_old_import_and_later_send_consumes_revision(self):
        import json
        import tempfile
        with tempfile.TemporaryDirectory() as temp:
            root = pathlib.Path(temp)
            links = root / 'Config/AssetHive/Links.json'
            links.parent.mkdir(parents=True)
            registry = root / 'imports.json'
            linked = {'path':'/Game/Test.Test', 'linkOnly':True, 'fingerprint':'verified'}
            links.write_text(json.dumps({'key':linked}), encoding='utf-8')
            registry.write_text(json.dumps({'key':{'fingerprint':'old'}}), encoding='utf-8')
            with patch.object(module, 'registry_path', return_value=str(registry)), patch.object(module.unreal, 'Paths', types.SimpleNamespace(project_dir=lambda:temp), create=True):
                current = module.read_registry()['key']
                self.assertEqual(current['fingerprint'], 'verified')
                registry.write_text(json.dumps({'key':{'fingerprint':'later-send', 'linkRevision':current['linkRevision']}}), encoding='utf-8')
                self.assertEqual(module.read_registry()['key']['fingerprint'], 'later-send')
                links.write_text(json.dumps({'key':{**linked, 'linkRevision':'new-association'}}), encoding='utf-8')
                self.assertEqual(module.read_registry()['key']['fingerprint'], 'verified')

    def test_root_container_requires_the_source_ancestor_chain(self):
        entry = {'key': 'owner:skeletalMesh:main', 'kind': 'skeletalMesh', 'sourcePath': str(script),
                 'targetPath': '/Game/Characters/Monster/Test/SK_Test', 'skeletonPath': '/Game/Characters/Monster/Test/SKEL_Test',
                 'config': {'family': 'monster', 'ownSkeleton': True},
                 'bones': [{'name': 'root', 'parent': '', 'rootParents': ['Rig']}],
                 'targetBones': [{'name': 'Rig', 'parent': ''}, {'name': 'root', 'parent': 'Rig'}]}
        with patch.object(module, 'validate_weapon_helper', return_value=object()), patch.object(module.unreal, 'Skeleton', object, create=True):
            module.validate_entry(entry)
            entry['bones'][0]['rootParents'] = ['OtherRig']
            with self.assertRaises(RuntimeError):
                module.validate_entry(entry)
            entry['bones'][0]['rootParents'] = []
            with self.assertRaises(RuntimeError):
                module.validate_entry(entry)

    def test_item_opaque_master_and_legacy_clients(self):
        self.assertEqual(module.ITEM_TEMPLATE, '/Game/MaterialLibrary/Character/Common/M_GamePlayItem_VT')
        entry = dict(kind='material', config=dict(family='item', materialRole='gameplayItem',
                     parentPath=module.LEGACY_ITEM_TEMPLATE), textures={'D': 'd'})
        masked = dict(entry, textures={'A': 'mask'}, config=dict(entry['config'], parentPath=module.ITEM_MASKED_TEMPLATE))
        other = dict(entry, config=dict(entry['config'], family='suit'))
        custom = dict(entry, config=dict(entry['config'], parentPath='/Game/Artist'))
        module.normalize_item_parent(dict(suits=[dict(entries=[entry, masked, other, custom])]))
        self.assertEqual(entry['config']['parentPath'], module.ITEM_TEMPLATE)
        self.assertEqual(masked['config']['parentPath'], module.ITEM_MASKED_TEMPLATE)
        self.assertEqual(other['config']['parentPath'], module.LEGACY_ITEM_TEMPLATE)
        self.assertEqual(custom['config']['parentPath'], '/Game/Artist')

    def test_unnamed_item_slot_requires_one_unambiguous_static_slot(self):
        config = dict(family='item', itemMaterialVersion=1)
        entry = dict(kind='staticMesh', config=config, materials={'__DEFAULT': 'mi'})
        grid = 'WorldGridMaterial'
        self.assertEqual(module.mapped_slot_name(grid, entry, 1), '__DEFAULT')
        self.assertEqual(module.mapped_slot_name(grid, entry, 2), grid)
        self.assertEqual(module.mapped_slot_name(grid, entry), grid)
        self.assertEqual(module.mapped_slot_name('Artist', entry, 1), 'Artist')
        for change in (dict(kind='skeletalMesh'), dict(config=dict(config, family='suit')),
                       dict(config=dict(config, deferMaterials=True)), dict(config=dict(config, materialMode='blockout')),
                       dict(externalMaterials={'__DEFAULT': '/Game/MI'}), dict(materials={'__DEFAULT': 'mi', grid: 'other'})):
            self.assertEqual(module.mapped_slot_name(grid, dict(entry, **change), 1), grid)

    def test_manual_skeletal_lods_require_imported_render_data(self):
        entry = dict(kind='skeletalMesh', config=dict(lodPolicy='artist-sk-v1', lodImportVersion=1,
                                                     lodSources=[dict(index=1)]))
        self.assertTrue(module.artist_skeletal_lods(entry))
        self.assertFalse(module.skeletal_lods_paused(entry))
        levels = [dict(index=i, triangles=100, source='imported') for i in range(2)]
        module.verify_lod_report(entry, dict(levels=levels))
        with self.assertRaises(RuntimeError):
            module.verify_lod_report(entry, dict(levels=levels[:1]))
        levels[1]['source'] = 'reduced'
        with self.assertRaises(RuntimeError):
            module.verify_lod_report(entry, dict(levels=levels))

    def test_fbx_slot_dot_sanitization_is_unique(self):
        entry = {'materials': {'Body.003': 'body'}}
        self.assertEqual(module.mapped_slot_name('Body_003', entry), 'Body.003')
        self.assertEqual(module.mapped_slot_name('Other', entry), 'Other')
        self.assertEqual(module.mapped_slot_name('mi_upbody', {'externalMaterials': {'MI_Upbody':'/Game/MI_Upbody'}}), 'MI_Upbody')
        self.assertEqual(module.mapped_slot_name('BODY', {'materials': {'Body':'one','body':'two'}}), 'BODY')
        self.assertEqual(module.mapped_slot_name('Fbx_Default_Material', {'externalMaterials': {'Fbx Default Material':'/Engine/EngineMaterials/DefaultMaterial'}}), 'Fbx Default Material')
        self.assertEqual(module.mapped_slot_name('A_B', {'materials': {'A.B':'one','A B':'two'}}), 'A_B')
        ambiguous = {'materials': {'A.B_C': 'one', 'A_B.C': 'two'}}
        self.assertEqual(module.mapped_slot_name('A_B_C', ambiguous), 'A_B_C')
        entry['materials']['Body_003'] = 'exact'
        self.assertEqual(module.mapped_slot_name('Body_003', entry), 'Body_003')

    def test_legacy_static_stage_key_requires_same_owner_part_path_and_blockout_evidence(self):
        old_key = 'one:staticMesh:head'
        saved = {'kind':'staticMesh', 'targetPath':'/Game/Test/SM_Head', 'config':{'materialMode':'blockout'}}
        entry = {**saved, 'key':old_key + ':blockout'}
        self.assertTrue(module.legacy_export_matches(entry, old_key, saved))
        self.assertFalse(module.legacy_export_matches(entry, 'other:staticMesh:head', saved))
        self.assertFalse(module.legacy_export_matches(entry, 'one:staticMesh:arm', saved))
        self.assertFalse(module.legacy_export_matches(entry, old_key, {**saved,'targetPath':'/Game/Other/SM_Head'}))
        self.assertFalse(module.legacy_export_matches(entry, old_key, {**saved,'config':{'materialMode':'formal'}}))
        self.assertFalse(module.legacy_export_matches({**entry,'kind':'skeletalMesh'}, old_key, saved))
        renamed = {**saved,'targetPath':'/Game/Test/SM_Head_Blockout','config':{}}
        self.assertTrue(module.legacy_export_matches({**entry,'targetPath':renamed['targetPath']}, old_key, renamed))

    def test_unused_static_slots_need_geometry_proof_and_keep_used_slots_strict(self):
        slot = types.SimpleNamespace(material_slot_name='OldSlot')
        with patch.object(module, 'slot_name', return_value='OldSlot'), patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', types.SimpleNamespace(get_static_material_geometry=lambda obj:'{"CurrentSlot":"digest"}'), create=True):
            self.assertTrue(module.unused_static_material_slot(object(), slot))
            slot.material_slot_name = 'currentslot'
            self.assertFalse(module.unused_static_material_slot(object(), slot))
        with patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', types.SimpleNamespace(get_static_material_geometry=lambda obj:'{}'), create=True):
            self.assertFalse(module.unused_static_material_slot(object(), slot))

    def test_same_name_in_another_character_directory_is_not_a_legacy_owner(self):
        entry = {'key':'new:staticMesh:main','kind':'staticMesh','name':'SM_Main','targetPath':'/Game/Characters/NPC/A/SM_Main'}
        saved = {**entry, 'targetPath':'/Game/Characters/Monster/B/SM_Main'}
        self.assertFalse(module.legacy_export_matches(entry, 'old:staticMesh:main', saved))
        self.assertTrue(module.legacy_export_matches(entry, 'old:staticMesh:main', {**saved, 'targetPath':entry['targetPath']}))

    def test_old_blockout_key_length_is_only_migrated_for_the_same_owner_slot_and_object(self):
        old_key = 'one:skeletalMesh:head:blockout:0123456789ab:mi'
        old = {'kind': 'material', 'key': old_key, 'name': 'MI_BO_Head_0123456789ab', 'targetPath': '/Game/Test/MI_BO_Head_0123456789ab', 'config': {'blockoutMaterial': {}}}
        entry = {**old, 'key': 'one:skeletalMesh:head:blockout:0123456789abcdef:mi'}
        self.assertTrue(module.legacy_blockout_key_matches(entry, old_key, old))
        self.assertTrue(module.legacy_export_matches(entry, old_key, old))
        self.assertFalse(module.legacy_blockout_key_matches(entry, old_key.replace('one:', 'other:'), old))
        self.assertFalse(module.legacy_blockout_key_matches(entry, old_key.replace(':head:', ':arm:'), old))
        self.assertFalse(module.legacy_blockout_key_matches(entry, old_key, {**old, 'targetPath': '/Game/Other/MI_BO_Head_0123456789ab'}))
        self.assertFalse(module.legacy_blockout_key_matches(entry, old_key, {**old, 'config': {}}))

    def test_verified_sidecar_supersedes_stale_native_receipt_at_exact_object(self):
        obj = Asset('', '/Game/Existing.SM_Existing', {})
        sidecar = {'path':'/Game/Existing.SM_Existing', 'linkOnly':True, 'fingerprint':'verified'}
        self.assertEqual(module.receipt(obj, sidecar), sidecar)
        self.assertEqual(module.receipt(obj, {**sidecar, 'path':'/Game/Other.SM_Other'}), {})
        self.assertEqual(module.receipt(obj, {**sidecar, 'linkOnly':False}), {})
        obj = Asset('owner', obj.path, {'fingerprint':'new-import'})
        self.assertEqual(module.receipt(obj, sidecar), sidecar)
        self.assertEqual(module.receipt(obj, {**sidecar, 'linkOnly':False}), {'fingerprint':'new-import'})

    def test_buqiang_case_only_destination_keeps_existing_material(self):
        source = '/Game/Suit/Materials/MI_Zhou_Manhunt_head.MI_Zhou_Manhunt_head'
        target = '/Game/Suit/Materials/MI_Zhou_Manhunt_Head'
        obj = Asset('', source, {})
        with patch.object(module.EAL, 'rename_asset', create=True) as rename, patch.object(module, 'load') as load:
            self.assertEqual(module.relocate_resource(obj, source, target), (source, obj))
            rename.assert_not_called()
            load.assert_not_called()
        self.assertFalse(module.same_ue_package(source, target + '02'))

    def test_real_relocation_still_rejects_occupied_destination(self):
        obj = Asset('owner:material:head', '/Game/Old/MI_Head', {})
        with patch.object(module, 'load', return_value=object()), patch.object(module.EAL, 'rename_asset', create=True) as rename:
            with self.assertRaises(RuntimeError):
                module.relocate_resource(obj, obj.path, '/Game/New/MI_Head')
            rename.assert_not_called()

    def test_status_checks_library_paths_without_local_registry_and_preserves_foreign_owner(self):
        owned = Asset('owner:material:head', '/Game/Suit/MI_Head', {})
        foreign = Asset('other:staticMesh:head', '/Game/Suit/SM_Head', {})
        objects = {owned.path: owned, foreign.path: foreign}
        job = {'suits': [{'assetId': 'owner', 'entries': [
            {'key': 'owner:material:head', 'path': owned.path},
            {'key': 'owner:staticMesh:head', 'path': foreign.path},
            {'key': 'owner:skeletalMesh:head', 'path': '/Game/Deleted/SK_Head'},
            {'key': 'other:material:head', 'path': owned.path}]}]}
        library = types.SimpleNamespace(query_character_status_assets=lambda keys, paths: __import__('json').dumps(
            {'assets': [{'key': obj.tags[module.KEY], 'path': obj.path} for obj in objects.values()]}))
        with patch.object(module, 'read_registry', return_value={}), patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', library, create=True):
            rows = {row['key']: row for row in module.suit_status(job)['entries']}
        self.assertEqual(len(rows), 4)
        self.assertTrue(rows['owner:material:head']['present'])
        self.assertFalse(rows['owner:material:head']['associationPending'])
        self.assertTrue(rows['owner:staticMesh:head']['associationPending'])
        self.assertFalse(rows['owner:skeletalMesh:head']['present'])
        self.assertTrue(rows['other:material:head']['associationPending'])
        self.assertEqual(foreign.tags[module.KEY], 'other:staticMesh:head')

    def test_item_destinations_are_limited_to_item_and_interactable_roots_and_legacy_jobs(self):
        self.assertIn('characterGameplayRootsV1', module.suit_status({'capabilityProbe': True})['capabilities'])
        entry = {'kind': 'texture', 'channel': 'D', 'sourcePath': str(script),
                 'config': {'family': 'item'}}
        for root in ['/Game/Items/ItemResource/Eat_001', '/Game/Characters/Interactable/WeaponCase_Test',
                     '/Game/Characters/GameplayItem/Chest/Test']:
            entry['targetPath'] = root + '/Texture/T_Test_D'
            module.validate_entry(entry)
        for root in ['/Game/GameplayItems/Chest/Test', '/Game/Characters/GameplayItem/../Other',
                     '/Game/Items/Other', '/Game/Items/ItemResourceCopy', '/Game/Characters/InteractableOther',
                     '/Game/Items/ItemResource/../Other', '/Game/Characters/Interactable//Other']:
            entry['targetPath'] = root + '/Texture/T_Test_D'
            with self.assertRaisesRegex(RuntimeError, 'Invalid Suit destination'):
                module.validate_entry(entry)
        entry['config']['family'] = 'monster'
        entry['targetPath'] = '/Game/Items/ItemResource/Eat_001/Texture/T_Test_D'
        with self.assertRaisesRegex(RuntimeError, 'Invalid Suit destination'):
            module.validate_entry(entry)

    def test_item_master_uses_exact_vt_parameters_and_rejects_unsupported_channels(self):
        parent = types.SimpleNamespace()
        entry = {'kind': 'material', 'config': {'family': 'item', 'parentPath': module.ITEM_TEMPLATE, 'virtualTexture': True}, 'textures': {'D': 'd', 'N': 'n', 'ORM': 'orm', 'E': 'e'}}
        with patch.object(module, 'load', return_value=parent), patch.object(module.unreal, 'Material', type(parent), create=True), \
             patch.object(module.MEL, 'get_texture_parameter_names', return_value=['Diffuse_VT', 'Normal_VT', 'ORM_VT', 'Emissive_Tex_VT'], create=True), \
             patch.object(module.MEL, 'get_static_switch_parameter_names', return_value=['UseEmissive'], create=True):
            self.assertIs(module.item_parent(entry), parent)
            self.assertEqual(module.material_parameters(parent, entry)['E'], 'Emissive_Tex_VT')
            entry['textures']['SS'] = 'ss'
            with self.assertRaisesRegex(RuntimeError, '不支持'):
                module.item_parent(entry)
            del entry['textures']['SS']
            entry['config']['virtualTexture'] = False
            with self.assertRaisesRegex(RuntimeError, 'VT'):
                module.item_parent(entry)

    def test_item_emissive_uses_its_switch_and_preserves_later_artist_edits(self):
        entry = {'config': {'family': 'item', 'parentPath': module.ITEM_TEMPLATE}, 'textures': {'E': 'e'}}
        values = {}
        with patch.object(module.MEL, 'set_material_instance_static_switch_parameter_value', side_effect=lambda obj, key, value: values.update({key: value}), create=True) as writer, \
             patch.object(module.MEL, 'get_material_instance_static_switch_parameter_value', side_effect=lambda obj, key: values.get(key), create=True):
            module.configure_emissive_instance(object(), entry, {})
            self.assertEqual(values, {'UseEmissive': True})
            values['UseEmissive'] = False
            writer.reset_mock()
            module.configure_emissive_instance(object(), entry, entry)
            writer.assert_not_called()

    def test_eye_emissive_uses_project_eye_switch(self):
        entry = {'config': {'family': 'suit', 'materialRole': 'hero_eye', 'parentPath': '/Game/MaterialLibrary/Character/Common/M_Char_Eye_CustomIris_VT'}, 'textures': {'E': 'eye-e'}}
        values = {}
        with patch.object(module.MEL, 'set_material_instance_static_switch_parameter_value', side_effect=lambda obj, key, value: values.update({key: value}), create=True), \
             patch.object(module.MEL, 'get_material_instance_static_switch_parameter_value', side_effect=lambda obj, key: values.get(key), create=True):
            module.configure_emissive_instance(object(), entry, {})
        self.assertEqual(values, {'EyeEmissive_UseEmissive': True})

    def test_item_upgrade_requires_choice_for_custom_material_but_not_engine_default(self):
        entry = {'kind': 'staticMesh', 'config': {'family': 'item', 'itemMaterialVersion': 1}, 'materials': {'Mat': 'managed-mi'}}
        custom = types.SimpleNamespace(get_path_name=lambda: '/Game/Custom/MI_Artist.MI_Artist')
        slot = types.SimpleNamespace(material_slot_name='Mat', material_interface=custom, get_editor_property=lambda name: 'Mat')
        obj = types.SimpleNamespace(get_editor_property=lambda name: [slot])
        with patch.object(module, 'receipt', return_value={'config': {'deferMaterials': True}}):
            self.assertEqual(module.deferred_item_material_conflicts(obj, entry), ['Mat'])
            slot.material_interface = None
            self.assertEqual(module.deferred_item_material_conflicts(obj, entry), [])

    def test_disconnected_source_control_stops_before_mutation_but_disabled_provider_is_allowed(self):
        control = types.SimpleNamespace(is_enabled=lambda: True, is_available=lambda: False)
        with patch.object(unreal_stub, 'SourceControl', control, create=True):
            self.assertIn('未开始修改资源', module.source_control_issue())
            control.is_enabled = lambda: False
            self.assertEqual(module.source_control_issue(), '')

    def test_pure_rename_moves_only_owned_skeleton_and_physics(self):
        entry = {'key': 'owner:skeletalMesh:main', 'kind': 'skeletalMesh',
                 'skeletonPath': '/Game/New/SKEL_Test',
                 'config': {'family': 'weapon', 'ownSkeleton': True, 'createPhysicsAsset': True,
                            'physicsAssetPath': '/Game/New/SK_Test_Physics'}}
        skeleton = Asset(entry['key'] + ':skeleton', '/Game/Old/SKEL_Test.SKEL_Test', {})
        physics = Asset(entry['key'] + ':physics', '/Game/Old/SK_Test_Physics.SK_Test_Physics', {})
        mesh = types.SimpleNamespace(get_editor_property=lambda prop: {'skeleton': skeleton, 'physics_asset': physics}[prop])
        with patch.object(module, 'load', return_value=None), \
             patch.object(module.EAL, 'rename_asset', return_value=True, create=True) as rename, \
             patch.object(module.EAL, 'save_loaded_asset', return_value=True, create=True):
            module.synchronize_owned_helpers(entry, mesh)
            self.assertEqual(rename.call_count, 2)
            physics.tags[module.KEY] = 'artist-owned'
            entry['config']['ownSkeleton'] = False
            rename.reset_mock()
            module.synchronize_owned_helpers(entry, mesh)
            rename.assert_not_called()

    def test_suit_explicit_new_skeleton_does_not_enable_physics(self):
        entry = {'kind': 'skeletalMesh', 'config': {'family': 'suit', 'ownSkeleton': True,
                 'skeletonOverride': 'create', 'createPhysicsAsset': False}}
        self.assertTrue(module.owned_skeleton_entry(entry))
        self.assertFalse(module.weapon_physics_enabled(entry))

    def test_npc_destination_and_material_contract(self):
        entry = {'key': 'npc:texture:D', 'kind': 'texture', 'channel': 'D', 'sourcePath': __file__,
                 'targetPath': module.NPC_ROOT + 'Merchant/Merchant_FireKeeper/Texture/T_FireKeeper_01_Body_D',
                 'config': {'family': 'npc'}}
        module.validate_entry(entry)
        entry['targetPath'] = module.MONSTER_ROOT + 'Merchant/T_Test'
        with self.assertRaises(RuntimeError):
            module.validate_entry(entry)
        entry['config'].update(ownSkeleton=True, materialRole='monsterSkin')
        self.assertTrue(module.owned_skeleton_entry(entry))
        self.assertTrue(module.monster_material_entry(entry))
        entry['config']['materialRole'] = 'monsterWeapon'
        self.assertTrue(module.weapon_material_entry(entry))

    def setUp(self):
        native = patch.object(module, 'native_source_skeleton_bones', side_effect=lambda entry: entry.get('bones', []))
        native.start()
        self.addCleanup(native.stop)
        self.entry = {'key': 'owner:texture:head:D', 'name': 'T_Test_Head_D', 'kind': 'texture', 'targetPath': module.ROOT + 'Female_01/Mesh/Test/Textures/T_Test_Head_D', 'fingerprint': 'original'}
        self.job = {'suits': [{'assetId': 'owner', 'selectedSlot': '', 'entries': [self.entry]}]}
        self.records = {self.entry['key']: {**self.entry, 'assetId': 'owner', 'path': self.entry['targetPath']}}

    def inspect(self, objects, owned=None, validate=None):
        with patch.object(module, 'read_registry', return_value=self.records), patch.object(module, 'load', side_effect=objects.get), patch.object(module, 'owned_objects', return_value=owned or {}), patch.object(module, 'validate_entry', side_effect=validate):
            return module.inspect(self.job)

    def test_same_source_monster_repairs_a_disabled_t0_once_and_rechecks_the_skeleton(self):
        class Data(dict):
            get_editor_property = dict.__getitem__

        rig = Asset('rig', '/Game/Test/SKEL_Bird', {})
        self.entry.update(kind='skeletalMesh', name='SK_Bird', sourcePath=str(script), sourceHash='same',
                          targetPath=module.MONSTER_ROOT + 'Bird/Mesh/SK_Bird', config={'family': 'monster'},
                          skeletonPath=rig.path, materials={}, externalMaterials={})
        module.normalize_character_lod_policy(self.job)
        mesh = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        self.records[self.entry['key']] = {**self.entry, 'path': mesh.path}
        zero = types.SimpleNamespace(to_tuple=lambda: (0, 0, 0))
        data = Data(use_t0_as_ref_pose=False, import_uniform_scale=1.0, import_translation=zero, import_rotation=zero)
        transform = types.SimpleNamespace(translation=zero, rotation=types.SimpleNamespace(to_tuple=lambda: (0, 0, 0, -1)))
        component = types.SimpleNamespace(set_skeletal_mesh_asset=lambda _: None, get_bone_index=lambda _: 1,
                                          get_parent_bone=lambda _: 'root', get_ref_pose_transform=lambda _: transform)
        mesh.get_editor_property = lambda name: {'skeleton': rig, 'asset_import_data': data}.get(name, [])
        objects = {mesh.path: mesh, rig.path: rig}
        self.entry.update(useT0AsRefPose=True)
        with patch.object(module.unreal, 'FbxSkeletalMeshImportData', Data, create=True), \
             patch.object(module.unreal, 'SkeletalMeshComponent', return_value=component, create=True):
            self.assertEqual(self.inspect(objects)['entries'][0]['action'], 'unchanged')
            self.entry['t0LocalPose'] = {'wing': ['root', 0.001, 0, 0, 0, 0, 0, 1]}
            self.assertEqual(self.inspect(objects)['entries'][0]['action'], 'unchanged')
            self.entry['t0LocalPose'] = {'wing': ['root', 0, 0, 0, 0, 1, 0, 0]}
            for mode in ('linkOnly', 'associationSync'):
                self.assertFalse(module.mismatched_pose_bone({mode: True}, mesh, self.entry))
            row = self.inspect(objects)['entries'][0]
            self.assertEqual(row['status'], 'ready', row)
            self.assertEqual(row['action'], 'updated')
            self.assertEqual(row['poseMismatchBone'], 'wing')
            self.assertTrue(row['repairImportSettings'])
            self.assertTrue(self.entry['skeletonImportRequired'])
            self.assertFalse(data['use_t0_as_ref_pose'], 'inspection must not edit the mesh')
            data['use_t0_as_ref_pose'] = True
            self.assertEqual(self.inspect(objects)['entries'][0]['action'], 'unchanged')
            self.assertFalse(self.entry['skeletonImportRequired'])

    def test_npc_root_displacement_respects_authored_import_offsets(self):
        class Data(dict):
            get_editor_property = dict.__getitem__
        zero = types.SimpleNamespace(to_tuple=lambda: (0, 0, 0))
        data = Data(use_t0_as_ref_pose=False, import_uniform_scale=1.0, import_translation=zero, import_rotation=zero)
        mesh = types.SimpleNamespace(get_editor_property=lambda _: data)
        entry = dict(kind='skeletalMesh', config={'family': 'npc'}, useT0AsRefPose=True, t0LocalPose={'root': ['', 0, 0, 0]})
        offset = types.SimpleNamespace(to_tuple=lambda: (-208.5, 467.3, 201.2))
        component = types.SimpleNamespace(set_skeletal_mesh_asset=lambda _: None, get_bone_index=lambda _: 0,
                                          get_parent_bone=lambda _: 'None',
                                          get_ref_pose_transform=lambda _: types.SimpleNamespace(translation=offset))
        with patch.object(module.unreal, 'FbxSkeletalMeshImportData', Data, create=True), \
             patch.object(module.unreal, 'SkeletalMeshComponent', return_value=component, create=True):
            self.assertEqual(module.mismatched_pose_bone({}, mesh, entry), 'root')
            data['import_translation'] = offset
            self.assertFalse(module.mismatched_pose_bone({}, mesh, entry))

    def test_unchanged_sk_in_a_package_never_checks_or_extends_the_public_skeleton(self):
        import copy
        rig_path = '/Game/Common/SKEL_Shared'
        self.entry.update(kind='skeletalMesh', sourcePath=str(script), sourceHash='same-rig',
                          skeletonPath=rig_path, materials={}, externalMaterials={}, config={},
                          bones=[{'name': 'unrelated_desktop_bone', 'parent': 'root'}],
                          skeletonAddedBones=['stale_bone'], skeletonImportRequired=True)
        module.normalize_character_lod_policy(self.job)
        self.records[self.entry['key']] = {**copy.deepcopy(self.entry), 'path': self.entry['targetPath']}
        rig = Asset('rig', rig_path, {})
        mesh = Asset(self.entry['key'], self.entry['targetPath'], self.records[self.entry['key']])
        mesh.get_editor_property = lambda name: rig if name == 'skeleton' else []
        with patch.object(module, 'native_source_skeleton_bones', side_effect=AssertionError('unrelated SK must not be parsed')) as parser:
            result = self.inspect({self.entry['targetPath']: mesh, rig_path: rig}, validate=module.validate_entry)
        row = result['entries'][0]
        self.assertEqual(row['status'], 'ready', row)
        self.assertEqual(row['action'], 'unchanged', row)
        self.assertEqual(row['skeletonAddedBones'], [])
        self.assertFalse(self.entry['skeletonImportRequired'])
        parser.assert_not_called()

    def test_resolving_unchanged_managed_rig_bindings_to_live_paths_is_not_an_update(self):
        import copy
        class Mesh(Asset):
            pass
        class Material(Asset):
            pass
        rig_path, material_path = '/Game/Common/SKEL', '/Game/Test/MI_Body'
        self.entry.update(kind='skeletalMesh', sourcePath=str(script), sourceHash='same-rig', skeletonPath=rig_path,
                          materials={'Body':'managed-material'}, externalMaterials={}, config={},
                          materialHandoff={'version':2,'slots':['Body'],'sourceMaterialRoot':'/Game/Test/Material/Rig'})
        module.normalize_character_lod_policy(self.job)
        self.records[self.entry['key']] = {**copy.deepcopy(self.entry), 'path':self.entry['targetPath']}
        self.records['managed-material'] = {'path':material_path}
        rig = Asset('rig',rig_path,{})
        material = Material('managed-material',material_path,{})
        slot = types.SimpleNamespace(material_slot_name='Body',material_interface=material,get_editor_property=lambda name:'Body')
        mesh = Mesh(self.entry['key'],self.entry['targetPath'],self.records[self.entry['key']])
        mesh.get_editor_property = lambda name: rig if name=='skeleton' else [slot]
        with patch.object(module.unreal,'SkeletalMesh',Mesh,create=True), \
             patch.object(module.unreal,'StaticMesh',type('StaticMesh',(),{}),create=True), \
             patch.object(module.unreal,'MaterialInterface',Material,create=True), \
             patch.object(module.unreal,'MaterialInstanceConstant',Material,create=True), \
             patch.object(module.EAL,'does_asset_exist',return_value=True,create=True):
            result = self.inspect({self.entry['targetPath']:mesh,rig_path:rig,material_path:material},validate=module.validate_entry)
        self.assertEqual(result['entries'][0]['action'],'unchanged',result)
        self.assertEqual(result['entries'][0]['status'],'ready',result)

    def test_missing_is_not_unchanged_and_skip_does_not_recreate(self):
        result = self.inspect({})
        self.assertEqual(result['entries'][0]['status'], 'missing')
        self.job['inspectToken'] = result['inspectToken']
        with patch.object(module, 'inspect', return_value=result), patch.object(module, 'read_registry', return_value=self.records), patch.object(module, 'import_file') as importer:
            applied = module.apply_job(self.job)
        importer.assert_not_called()
        self.assertEqual(applied['entries'][0]['status'], 'skipped')
        task = SlowTask.instances[-1]
        self.assertEqual(task.opened, 1)
        self.assertTrue(task.closed)
        self.assertEqual(sum(task.frames), task.work)

    def test_item_simple_collision_generation_preserves_existing_shapes_and_is_idempotent(self):
        from unittest.mock import Mock
        mesh, body, editor = Mock(), Mock(), Mock()
        mesh.get_path_name.return_value = '/Game/Test/SM_Item.SM_Item'
        mesh.get_editor_property.return_value = body
        flags = types.SimpleNamespace(CTF_USE_SIMPLE_AS_COMPLEX='simple')
        shapes = types.SimpleNamespace(NDOP26='hull', BOX='box')
        with patch.multiple(module.unreal, create=True, CollisionTraceFlag=flags, ScriptCollisionShapeType=shapes,
                            StaticMeshEditorSubsystem=object, get_editor_subsystem=lambda _: editor):
            for existing in ('hull', 'box', None):
                editor.reset_mock()
                editor.get_simple_collision_count.return_value = int(existing == 'box')
                editor.get_convex_collision_count.return_value = int(existing == 'hull')
                editor.get_collision_complexity.return_value = 'default'
                editor.add_simple_collisions.side_effect = lambda obj, kind: setattr(editor.get_convex_collision_count, 'return_value', 1)
                body.set_editor_property.side_effect = lambda prop, value: setattr(editor.get_collision_complexity, 'return_value', value)
                module.ensure_item_collision(mesh)
                module.ensure_item_collision(mesh)
                self.assertFalse(module.item_collision_pending(mesh))
                if existing:
                    editor.add_simple_collisions.assert_not_called()
                else:
                    editor.add_simple_collisions.assert_called_once_with(mesh, 'hull')
                editor.remove_collisions.assert_not_called()
            editor.get_convex_collision_count.return_value = 0
            editor.add_simple_collisions.side_effect = None
            with self.assertRaisesRegex(RuntimeError, '未能生成'):
                module.ensure_item_collision(mesh)
            editor.add_simple_collisions.assert_called_with(mesh, 'box')

    def test_item_collision_only_repairs_a_normal_send_without_reimport(self):
        self.entry.update(kind='staticMesh', materials={}, externalMaterials={}, config={'family':'item'})
        mesh = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        mesh.get_editor_property = lambda prop: []
        for job in ({'associationSync':True}, {'linkOnly':True}):
            self.assertFalse(module.item_static_mesh(job, self.entry))
        for kind, family in [('skeletalMesh','item'), ('staticMesh','weapon'), ('staticMesh','suit')]:
            self.assertFalse(module.item_static_mesh({}, {'kind':kind, 'config':{'family':family}}))
        with patch.object(module, 'lod_policy_report', return_value=None), patch.object(module, 'lod_reset_pending', return_value=False), \
                patch.object(module, 'item_collision_pending', return_value=True) as pending:
            result = self.inspect({mesh.path: mesh})
            row = result['entries'][0]
            self.assertEqual(row['action'], 'repair', row)
            self.assertTrue(row['repairItemCollisionOnly'])
            self.job['inspectToken'] = result['inspectToken']
            with patch.object(module, 'inspect', return_value=result), patch.object(module, 'load', return_value=mesh), \
                    patch.object(module, 'read_registry', return_value=self.records), patch.object(module, 'write_registry'), \
                    patch.object(module, 'save') as save, patch.object(module, 'import_file') as importer, \
                    patch.object(module, 'ensure_item_collision') as ensure, patch.object(module, 'source_control_issue', return_value=''):
                applied = module.apply_job(self.job)['entries'][0]
                self.assertEqual(applied['status'], 'success', applied)
                importer.assert_not_called()
                ensure.assert_called_once_with(mesh)
                save.assert_called_once()
            pending.return_value = False
            self.assertEqual(self.inspect({mesh.path: mesh})['entries'][0]['action'], 'unchanged')

    def test_unchanged_mesh_repairs_empty_known_slot_when_material_still_exists(self):
        for kind in ('staticMesh', 'skeletalMesh'):
            for external in (False, True):
                with self.subTest(kind=kind, external=external):
                    self.setUp()
                    self.entry.update(kind=kind, materials={} if external else {'Cloth': 'material'},
                                      externalMaterials={'Cloth': '/Game/Test/MI_Cloth'} if external else {}, config={})
                    mesh = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
                    slot = types.SimpleNamespace(material_interface=None, material_slot_name='Cloth',
                                                 get_editor_property=lambda prop: 'Cloth')
                    mesh.get_editor_property = lambda prop: [slot]
                    with patch.object(module, 'lod_policy_report', return_value=None), patch.object(module, 'lod_reset_pending', return_value=False):
                        row = self.inspect({mesh.path: mesh})['entries'][0]
                        self.assertEqual(row['status'], 'ready', row)
                        self.assertEqual(row['action'], 'repair', row)
                        self.assertEqual(row['repair'], ['Cloth'])
                        slot.material_interface = object()  # Preserve an artist's nonempty UE binding.
                        row = self.inspect({mesh.path: mesh})['entries'][0]
                        self.assertEqual(row['action'], 'unchanged', row)
                        slot.material_interface = None
                        slot.get_editor_property = lambda prop: 'Unmapped'
                        row = self.inspect({mesh.path: mesh})['entries'][0]
                        self.assertNotIn('repair', row)  # No mapping: do not guess by position.

    def test_manually_moved_asset_is_found_without_recreating_it(self):
        moved = Asset(self.entry['key'], '/Game/Test/Moved.Moved', self.entry)
        row = self.inspect({moved.path: moved}, {self.entry['key']: [moved]})['entries'][0]
        self.assertEqual(row['action'], 'unchanged')
        self.assertEqual(row['path'], moved.path)

    def test_weapon_duplicate_without_metadata_warns_even_when_unchanged_and_blocks_new_mesh(self):
        path = module.WEAPON_ROOT + 'Sword/Sword004_Pojiu/Mesh/StaticMesh/SM_Sword004_Pojiu'
        peer = path.replace('/SM_', '/SK_')
        self.entry.update(kind='staticMesh', config={'family': 'weapon'}, name='SM_Sword004_Pojiu',
                          targetPath=path, materials={}, externalMaterials={})
        self.records[self.entry['key']] = {**self.entry, 'path': path}
        mesh = Asset(self.entry['key'], path, self.entry)
        mesh.get_editor_property = lambda prop: []
        copy = Asset('', peer, {})
        with patch.object(module.unreal, 'StaticMesh', Asset, create=True), \
             patch.object(module, 'lod_policy_report', return_value=None), patch.object(module, 'lod_reset_pending', return_value=False):
            clean = self.inspect({path: mesh, peer: mesh})
            self.assertNotIn('weaponStaticPeer', clean['entries'][0])
            checked = self.inspect({path: mesh, peer: copy})
            row = checked['entries'][0]
            self.assertEqual((row['status'], row['action'], row['path']), ('ready', 'unchanged', path), row)
            self.assertIn(peer, row['submissionWarnings'][0])
            self.assertNotEqual(clean['inspectToken'], checked['inspectToken'])
            self.entry['fingerprint'] = 'changed'
            self.entry['sourceHash'] = 'updated'
            row = self.inspect({path: mesh, peer: copy})['entries'][0]
            self.assertEqual((row['action'], row['path']), ('updated', path), row)
            self.assertIn(peer, row['submissionWarnings'][0])
            for records in (self.records, {}):
                self.records = records
                row = self.inspect({peer: copy})['entries'][0]
                self.assertEqual(row['status'], 'blocked', row)
                self.assertIn(peer, row['message'])
            unclaimed = Asset('', path, {})
            self.assertEqual(self.inspect({path: unclaimed, peer: copy})['entries'][0]['status'], 'blocked')

    def test_weapon_static_peer_excludes_rig_body_redirect_and_distinct_variant(self):
        target = '/Game/Test/Weapon/StaticMesh/SM_WP_Minion_01_Axe_Blockout'
        entry = {'targetPath': target, 'kind': 'staticMesh', 'config': {'family': 'monster'}}
        peer = target.replace('/SM_', '/SK_')
        self.assertEqual(module.weapon_static_peer(entry, target), peer)
        self.assertFalse(module.weapon_static_peer(entry, '/Game/Test/Mesh/StaticMesh/SM_Minion'))
        self.assertFalse(module.weapon_static_peer(dict(entry, kind='skeletalMesh'), peer))
        with patch.object(module.unreal, 'StaticMesh', Asset, create=True):
            for alt in (object(), Asset('', target, {}), Asset('', peer + '_Other', {})):
                with patch.object(module, 'load', return_value=alt):
                    row = {}
                    module.check_weapon_static_target(entry, row, None, {}, set())
                    self.assertEqual(row, {})
            with self.assertRaisesRegex(RuntimeError, '同时指定'):
                module.check_weapon_static_target(entry, {}, None, {}, {peer.casefold()})

    def test_new_character_layout_does_not_move_existing_weapon(self):
        entry = {'kind': 'skeletalMesh', 'name': 'SK_WP_VillagerBell_Bell',
                 'targetPath': '/Game/Characters/Monster/Villager/Weapon/SK_WP_VillagerBell_Bell',
                 'skeletonPath': '/Game/Characters/Monster/Villager/Weapon/SKEL_WP_VillagerBell_Bell',
                 'config': {'family': 'monster'}}
        previous = {'name': 'SK_VillagerBell_Bell',
                    'targetPath': '/Game/Characters/Monster/Villager/Weapon/Mesh/SkeletalMesh/SK_VillagerBell_Bell',
                    'skeletonPath': '/Game/Characters/Monster/Villager/Weapon/Mesh/SkeletalMesh/SKEL_VillagerBell_Bell'}
        module.preserve_existing_character_layout(entry, previous)
        self.assertEqual(entry['targetPath'], previous['targetPath'])
        self.assertEqual(entry['skeletonPath'], previous['skeletonPath'])
        renamed = {**entry, 'targetPath': '/Game/Characters/Monster/Renamed/Weapon/SK_WP_Renamed_Bell'}
        module.preserve_existing_character_layout(renamed, previous)
        self.assertIn('/Renamed/', renamed['targetPath'])

    def test_hero_sibling_does_not_create_in_another_outfit(self):
        root = module.ROOT + 'Male_01/Mesh/M01_Example'
        branch = '/Mesh/SkeletalMesh/SK_M01_Example_Head'
        self.assertFalse(module.associated_directory_is_local(root + branch, root + '1' + branch))
        self.assertTrue(module.associated_directory_is_local(root + branch, root + '/Legacy' + branch))
        entry = {'kind': 'skeletalMesh', 'targetPath': root + branch,
                 'ownerRename': {'fromRoot': root + '1', 'toRoot': root, 'previousMeshPath': root + '1' + branch}}
        self.assertEqual(module.previous_suit_mesh(entry), root + '1' + branch)
        entry['ownerRename']['previousMeshPath'] = root + '2' + branch
        self.assertEqual(module.previous_suit_mesh(entry), '')

    def test_refresh_only_missing_local_packages_within_character_content(self):
        from unittest.mock import Mock
        registry = Mock()
        paths = types.SimpleNamespace(project_content_dir=lambda: 'D:/Content/', convert_relative_path_to_full=lambda p:p)
        helpers = types.SimpleNamespace(get_asset_registry=lambda: registry)
        with patch.object(module.unreal, 'Paths', paths, create=True), \
             patch.object(module.unreal, 'AssetRegistryHelpers', helpers, create=True), \
             patch.object(module.EAL, 'does_asset_exist', lambda p: p.endswith('Known'), create=True), \
             patch.object(module.os.path, 'isfile', lambda p: 'Absent' not in p):
            module.rescan_local_suit_files(['/Game/Characters/A/MI_Known', '/Game/Characters/A/MI_Fresh.MI_Fresh',
                                           '/Game/Characters/A/MI_Fresh', '/Game/Characters/A/Absent',
                                           module.TEMPLATE + 'MI_Suit', '/Game/MaterialLibrary/Other',
                                           '/Game/Characters/../Other', '/Engine/MI_Other'])
        registry.scan_files_synchronous.assert_called_once_with([
            'D:/Content/Characters/A/MI_Fresh.uasset',
            'D:/Content/MaterialLibrary/Character/MI_Suit_ComplexShading/MI_Suit.uasset'], True)

    def test_new_resource_uses_uniquely_associated_directory(self):
        canonical = self.entry['targetPath'].rsplit('/', 1)[0]
        self.records = {'other': {'associationCanonicalPath':canonical+'/T_Other',
                                 'associationExistingPath':'/Game/Test/Textures/T_Other'}}
        result = self.inspect({})
        self.assertEqual(result['entries'][0]['action'], 'added')
        self.assertEqual(result['entries'][0]['targetPath'], '/Game/Test/Textures/T_Test_Head_D')

    def test_conflicting_associated_directories_are_not_guessed(self):
        canonical = self.entry['targetPath'].rsplit('/', 1)[0]
        self.records = {str(i): {'associationCanonicalPath':canonical+'/T_Other',
                                'associationExistingPath':f'/Game/Test{i}/T_Other'} for i in range(2)}
        original = self.entry['targetPath']
        self.assertEqual(self.inspect({})['entries'][0]['targetPath'], original)

    def test_created_sibling_repeat_keeps_inherited_directory(self):
        canonical = self.entry['targetPath'].rsplit('/', 1)[0]
        inherited = '/Game/Test/Textures/T_Test_Head_D'
        saved = {**self.entry, 'targetPath':inherited,'path':inherited}
        self.records = {self.entry['key']:saved, 'sibling':{'associationCanonicalPath':canonical+'/T_Other','associationExistingPath':'/Game/Test/Textures/T_Other'}}
        obj = Asset(self.entry['key'],inherited,saved)
        result = self.inspect({inherited:obj})
        self.assertEqual(result['entries'][0]['action'],'unchanged')
        self.assertEqual(result['entries'][0]['targetPath'],inherited)

    def test_confirmed_location_is_authoritative_for_every_character_resource(self):
        import copy
        families = ['suit', 'face', 'hair', 'monster', 'npc', 'weapon', 'item']
        kinds = ['texture', 'material', 'staticMesh', 'skeletalMesh']
        for family in families:
            for kind in kinds + (['groom'] if family == 'hair' else []):
                for count in (0, 1, 2):
                    with self.subTest(family=family, kind=kind, indexedCopies=count):
                        key = family + ':' + kind + ':main'
                        entry = {'key':key, 'kind':kind, 'name':'AnyResource', 'targetPath':module.ROOT + family + '/Canonical/AnyResource',
                                 'fingerprint':'old', 'config':{'family':family}, 'materials':{}, 'textures':{}, 'externalMaterials':{}, 'skeletonPath':'', 'skeletonPath':''}
                        original = Asset('', module.ROOT + family + '/Legacy/AnyResource', {})
                        original.get_editor_property = lambda name: []
                        copies = [Asset(key, module.ROOT + family + '/Copy' + str(i) + '/AnyResource', entry) for i in range(count)]
                        for obj in copies: obj.get_editor_property = lambda name: []
                        self.records = {key:{**copy.deepcopy(entry), 'path':original.path, 'associationExistingPath':original.path,
                                             'associationCanonicalPath':entry['targetPath'], 'linkRevision':'verified', 'linkOnly':True, 'pathOnly':True}}
                        self.job = {'suits':[{'assetId':family, 'entries':[copy.deepcopy(entry)]}]}
                        objects = {obj.path:obj for obj in [original] + copies}
                        tags = [copy.deepcopy(obj.tags) for obj in copies]
                        with patch.object(module, 'material_parameters', return_value={}), patch.object(module, 'current_material_values', return_value={}):
                            row = self.inspect(objects, {key:copies})['entries'][0]
                        self.assertEqual(row['status'], 'ready', row)
                        self.assertEqual(row['path'], original.path)
                        self.assertEqual(row['targetPath'], original.path)
                        self.assertEqual([obj.tags for obj in copies], tags)

    def test_project_links_resolve_copies_in_a_fresh_workspace_without_saved_cache(self):
        import json, tempfile
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            path = root / 'Config/AssetHive/Links.json'
            path.parent.mkdir(parents=True)
            original = Asset('', '/Game/Legacy/Linked.Linked', {})
            duplicate = Asset(self.entry['key'], '/Game/Copy/Linked.Linked', self.entry)
            linked = {**self.entry, 'path':original.path, 'targetPath':original.path.split('.')[0],
                      'associationExistingPath':original.path, 'associationCanonicalPath':self.entry['targetPath'],
                      'linkRevision':'project-confirmed', 'linkOnly':True, 'pathOnly':True}
            path.write_text(json.dumps({self.entry['key']:linked}), encoding='utf8')
            with patch.object(module, 'registry_path', return_value=str(root / 'Saved/AssetHive/SuitImports.json')), \
                 patch.object(module.unreal, 'Paths', types.SimpleNamespace(project_dir=lambda:directory), create=True):
                self.records = module.read_registry()
                row = self.inspect({original.path:original, duplicate.path:duplicate}, {self.entry['key']:[duplicate]})['entries'][0]
            self.assertEqual(row['status'], 'ready', row)
            self.assertEqual(row['path'], original.path)
            self.assertFalse((root / 'Saved').exists())

    def test_confirmed_location_link_resolves_copies_without_changing_them(self):
        original = Asset(self.entry['key'], '/Game/Legacy/T_Test.T_Test', self.entry)
        duplicate = Asset(self.entry['key'], '/Game/Copy/T_Test.T_Test', self.entry)
        before = dict(duplicate.tags)
        self.records[self.entry['key']].update(path=original.path, associationExistingPath=original.path,
            associationCanonicalPath=self.entry['targetPath'], linkRevision='confirmed', linkOnly=True)
        row = self.inspect({original.path: original, duplicate.path: duplicate}, {self.entry['key']: [duplicate, original]})['entries'][0]
        self.assertEqual(row['status'], 'ready', row)
        self.assertEqual(row['path'], original.path)
        self.assertEqual(duplicate.tags, before)

    def test_consumed_location_link_keeps_resolving_on_repeat_send(self):
        original = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        duplicate = Asset(self.entry['key'], '/Game/Copy/T_Test.T_Test', self.entry)
        self.records[self.entry['key']].update(associationExistingPath=original.path,
            associationCanonicalPath=self.entry['targetPath'], linkRevision='already-consumed')
        row = self.inspect({original.path: original}, {self.entry['key']: [original, duplicate]})['entries'][0]
        self.assertEqual(row['status'], 'ready', row)
        self.assertEqual(row['action'], 'unchanged', row)

    def test_missing_or_reassigned_link_cannot_choose_another_duplicate(self):
        linked = '/Game/Legacy/T_Test.T_Test'
        original = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        duplicate = Asset(self.entry['key'], '/Game/Copy/T_Test.T_Test', self.entry)
        self.records[self.entry['key']].update(path=linked, associationExistingPath=linked,
            associationCanonicalPath=self.entry['targetPath'], linkRevision='confirmed', linkOnly=True)
        for foreign in (None, Asset('someone-else', linked, {})):
            row = self.inspect({linked: foreign}, {self.entry['key']: [original, duplicate]})['entries'][0]
            self.assertEqual(row['status'], 'blocked', row)
            self.assertEqual(set(row['identityCandidates']), {original.path, duplicate.path})
            self.assertIn(duplicate.path, row['message'])

    def test_ordinary_receipt_or_unconfirmed_link_does_not_choose_duplicate(self):
        original = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        duplicate = Asset(self.entry['key'], '/Game/Copy/T_Test.T_Test', self.entry)
        self.records[self.entry['key']].update(associationExistingPath=original.path,
            associationCanonicalPath=self.entry['targetPath'])
        row = self.inspect({original.path: original}, {self.entry['key']: [original, duplicate]})['entries'][0]
        self.assertEqual(row['status'], 'blocked', row)

    def test_registry_duplicate_rows_redirectors_and_stale_tags_are_not_objects(self):
        original = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        alias = Asset(self.entry['key'], original.path.upper(), self.entry)
        distinct = Asset(self.entry['key'], '/Game/Copy/T_Test.T_Test', self.entry)
        def data(obj, redirect=False):
            return types.SimpleNamespace(get_tag_value=lambda _: self.entry['key'], get_asset=lambda: obj,
                                         is_redirector=lambda: redirect)
        rows = [data(original), data(alias), data(None), data(Asset('changed', '/Game/Stale', {})),
                data(distinct, True), data(distinct)]
        registry = types.SimpleNamespace(get_assets_by_path=lambda *a, **kw: rows)
        helper = types.SimpleNamespace(get_asset_registry=lambda: registry)
        with patch.object(module.unreal, 'AssetRegistryHelpers', helper, create=True):
            self.assertEqual(module.owned_objects([self.entry['key']])[self.entry['key']], [original, distinct])

    def test_duplicate_identity_and_destination_collision_are_blocked(self):
        original = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        duplicate = Asset(self.entry['key'], '/Game/Test/Copy.Copy', self.entry)
        row = self.inspect({original.path: original}, {self.entry['key']: [original, duplicate]})['entries'][0]
        self.assertEqual(row['status'], 'blocked')
        old_path = original.path
        self.entry['targetPath'] += '_Renamed'
        collision = Asset('someone-else', self.entry['targetPath'], {})
        row = self.inspect({old_path: original, collision.path: collision})['entries'][0]
        self.assertEqual(row['status'], 'blocked')

    def test_library_removal_keeps_ue_object(self):
        self.job['suits'][0]['entries'] = []
        row = self.inspect({})['entries'][0]
        self.assertEqual(row['action'], 'retained')

    def test_reinspection_invalidates_old_confirmation(self):
        self.job['inspectToken'] = 'stale'
        with patch.object(module, 'inspect', return_value={'inspectToken': 'new'}):
            with self.assertRaisesRegex(RuntimeError, '重新检查'):
                module.apply_job(self.job)

    def test_only_overlapping_material_edits_conflict(self):
        saved = {'config': {'parentPath': 'parent'}, 'textures': {'D': 'old-d', 'N': 'normal'}, 'appliedMaterial': {'parent': 'parent', 'textures': {'D': '/old', 'N': '/normal'}}}
        current = {'parent': 'parent', 'textures': {'D': '/hand-tuned', 'N': '/normal', 'A': ''}}
        entry = {'config': {'parentPath': 'parent'}, 'textures': {'D': 'old-d', 'N': 'normal', 'A': 'new-mask'}}
        self.assertEqual(module.material_conflicts(current, saved, entry), [])
        entry['textures']['D'] = 'new-d'
        self.assertEqual(module.material_conflicts(current, saved, entry), ['D'])

    def test_all_material_channels_survive_final_update_and_later_user_edits_are_preserved(self):
        channels = ['A', 'D', 'E', 'N', 'ORM']
        entry = {'config': {'parentPath': 'parent'}, 'textures': {c: 'key-' + c for c in channels}}
        textures = {key: Asset('', '/Game/' + key, {}) for key in entry['textures'].values()}
        values = {'UserDetail': Asset('', '/Game/Keep', {})}
        def setter(obj, name, texture):
            values[name] = texture
        with patch.object(module, 'material_parameters', return_value={c: 'VT_' + c for c in channels}), \
             patch.object(module.MEL, 'set_material_instance_texture_parameter_value', side_effect=setter, create=True) as write, \
             patch.object(module.MEL, 'get_material_instance_texture_parameter_value', side_effect=lambda obj, name: values.get(name), create=True), \
             patch.object(module.MEL, 'update_material_instance', create=True):
            module.apply_material_textures(object(), entry, {}, textures)
            self.assertEqual(write.call_count, 5)
            for channel, key in entry['textures'].items():
                self.assertIs(values['VT_' + channel], textures[key])
            self.assertIn('UserDetail', values)
            values['VT_D'] = Asset('', '/Game/ArtistOverride', {})
            write.reset_mock()
            module.apply_material_textures(object(), entry, entry, textures)
            write.assert_not_called()

    def test_material_batch_detects_lost_earlier_channels_instead_of_reporting_success(self):
        entry = {'config': {'parentPath': 'parent'}, 'textures': {'D': 'color', 'ORM': 'orm'}}
        textures = {key: Asset('', '/Game/' + key, {}) for key in entry['textures'].values()}
        values = {}
        def lossy_setter(obj, name, texture):
            values.clear(); values[name] = texture
        with patch.object(module, 'material_parameters', return_value={'D': 'Diffuse', 'ORM': 'ORM'}), \
             patch.object(module.MEL, 'set_material_instance_texture_parameter_value', side_effect=lossy_setter, create=True), \
             patch.object(module.MEL, 'get_material_instance_texture_parameter_value', side_effect=lambda obj, name: values.get(name), create=True), \
             patch.object(module.MEL, 'update_material_instance', create=True), self.assertRaisesRegex(RuntimeError, 'Diffuse'):
            module.apply_material_textures(object(), entry, {}, textures)

    def test_bone_names_follow_fbx_importer_not_three_animation_sanitizing(self):
        self.assertEqual(module.imported_bone_name('namespace:Bip001 L.Hand'), 'bip001-l_hand')
        self.assertEqual(module.imported_bone_name(''), '')

    def test_status_observes_delete_and_restore_without_import_or_save(self):
        original = Asset(self.entry['key'], self.entry['targetPath'], self.entry)
        for exists in (True, False, True):
            library = types.SimpleNamespace(query_character_status_assets=lambda keys, paths: __import__('json').dumps(
                {'assets': [{'key': original.tags[module.KEY], 'path': original.path}] if exists else []}))
            with patch.object(module, 'read_registry', return_value=self.records), patch.object(module.unreal, 'AssetHiveModelCatalogLibrary', library, create=True), patch.object(module, 'import_file') as importer, patch.object(module, 'write_registry') as writer:
                row = module.suit_status(self.job)['entries'][0]
                self.assertEqual(row['present'], exists)
                self.assertEqual(bool(row['path']), exists)
                importer.assert_not_called()
                writer.assert_not_called()


    def test_weapon_reuses_existing_master_and_non_virtual_parameters(self):
        parent = types.SimpleNamespace()
        entry = {'config': {'family': 'weapon', 'parentPath': module.WEAPON_TEMPLATE}, 'textures': {'D': 'color', 'N': 'normal', 'ORM': 'orm', 'E': 'emissive'}}
        with patch.object(module, 'load', return_value=parent), patch.object(module.unreal, 'Material', types.SimpleNamespace, create=True), patch.object(module.MEL, 'get_texture_parameter_names', return_value=['Diffuse', 'Normal', 'ORM', 'OpacityMasked', 'Emissive', 'VT_Diffuse'], create=True), patch.object(module.MEL, 'get_static_switch_parameter_names', return_value=['Use VT', 'Use OpacityMasked', 'Use Emissive'], create=True):
            self.assertIs(module.weapon_parent(entry), parent)
            self.assertEqual(module.material_parameters(parent, entry), {'D': 'Diffuse', 'N': 'Normal', 'ORM': 'ORM', 'A': 'OpacityMasked', 'E': 'Emissive'})
        with patch.object(module, 'load', return_value=None), patch.object(module.unreal, 'Material', types.SimpleNamespace, create=True):
            with self.assertRaises(RuntimeError):
                module.weapon_parent(entry)

    def test_weapon_instance_switches_reparent_and_preserve_later_ue_edits(self):
        values = {'Use VT': True, 'Use OpacityMasked': False}
        def setter(obj, name, value):
            values[name] = value
            return False  # Current engine writes successfully but always returns False.
        entry = {'config': {'family': 'weapon', 'parentPath': module.WEAPON_TEMPLATE, 'virtualTexture': False, 'useOpacityMasked': True}, 'textures': {'A': 'mask'}}
        with patch.object(module.MEL, 'set_material_instance_static_switch_parameter_value', side_effect=setter, create=True) as write, patch.object(module.MEL, 'get_material_instance_static_switch_parameter_value', side_effect=lambda obj, name: values[name], create=True):
            module.configure_weapon_instance(object(), entry, {'config': {'parentPath': '/old/generated'}})
            self.assertEqual(values, {'Use VT': False, 'Use OpacityMasked': True})
            write.reset_mock()
            module.configure_weapon_instance(object(), entry, entry)
            write.assert_not_called()

    def test_emissive_mapping_texture_settings_and_switch_preserve_later_ue_edits(self):
        parent = types.SimpleNamespace()
        body = {'config': {'family': 'monster', 'materialRole': 'monsterCloth', 'parentPath': module.MONSTER_CLOTH_TEMPLATE}, 'textures': {'E': 'emissive'}}
        weapon = {'config': {'family': 'monster', 'materialRole': 'monsterWeapon', 'parentPath': module.MONSTER_WEAPON_TEMPLATE}, 'textures': {'E': 'emissive'}}
        with patch.object(module.MEL, 'get_texture_parameter_names', return_value=['VT_Emissive', 'Emissive'], create=True):
            self.assertEqual(module.material_parameters(parent, body)['E'], 'VT_Emissive')
            self.assertEqual(module.material_parameters(parent, weapon)['E'], 'Emissive')

        class Texture:
            def __init__(self):
                self.values = {}
            def get_editor_property(self, name):
                return self.values.get(name)
            def set_editor_properties(self, values):
                self.values.update(values)
        texture = Texture()
        with patch.object(module.unreal, 'TextureCompressionSettings', types.SimpleNamespace(TC_NORMALMAP='normal', TC_DEFAULT='default', TC_MASKS='masks'), create=True), \
             patch.object(module.unreal, 'TextureGroup', types.SimpleNamespace(TEXTUREGROUP_CHARACTER_NORMAL_MAP='normal-group', TEXTUREGROUP_CHARACTER_SPECULAR='specular-group', TEXTUREGROUP_CHARACTER='character-group'), create=True), \
             patch.object(module.unreal, 'TextureMipGenSettings', types.SimpleNamespace(TMGS_FROM_TEXTURE_GROUP='mips'), create=True), \
             patch.object(module.unreal, 'TextureLossyCompressionAmount', types.SimpleNamespace(TLCA_DEFAULT='lossy'), create=True), \
             patch.object(module.unreal, 'TextureAddress', types.SimpleNamespace(TA_WRAP='wrap'), create=True):
            module.apply_texture(texture, {'channel': 'E', 'config': {'virtualTexture': True}})
        self.assertEqual(texture.values['compression_settings'], 'default')
        self.assertTrue(texture.values['srgb'])

        values = {'Use Emissive': False}
        def setter(obj, name, value):
            values[name] = value
        with patch.object(module.MEL, 'set_material_instance_static_switch_parameter_value', side_effect=setter, create=True) as write, \
             patch.object(module.MEL, 'get_material_instance_static_switch_parameter_value', side_effect=lambda obj, name: values[name], create=True):
            module.configure_emissive_instance(object(), body, {'config': body['config'], 'textures': {}})
            self.assertTrue(values['Use Emissive'])
            values['Use Emissive'] = False  # Artist disables it later in UE.
            write.reset_mock()
            module.configure_emissive_instance(object(), body, body)
            write.assert_not_called()

    def test_monster_cloth_and_skin_use_verified_shared_masters(self):
        parent = types.SimpleNamespace()
        cloth = {'config': {'family': 'monster', 'materialRole': 'monsterCloth', 'parentPath': module.MONSTER_CLOTH_TEMPLATE,
                            'virtualTexture': True, 'useOpacityMasked': False}, 'textures': {'D': 'd', 'E': 'e'}}
        skin = {'config': {'family': 'monster', 'materialRole': 'monsterSkin', 'parentPath': module.MONSTER_SKIN_TEMPLATE,
                           'virtualTexture': True, 'useOpacityMasked': True}, 'textures': {'D': 'd', 'A': 'a', 'E': 'e'}}
        names = ['VT_Diffuse', 'VT_Emissive', 'Diffuse_VT', 'OpacityMasked_VT', 'Emissive_VT']
        switches = ['Use VT', 'Use OpacityMasked', 'Use Emissive']
        with patch.object(module, 'load', return_value=parent), patch.object(module.unreal, 'Material', types.SimpleNamespace, create=True), \
             patch.object(module.MEL, 'get_texture_parameter_names', return_value=names, create=True), \
             patch.object(module.MEL, 'get_static_switch_parameter_names', return_value=switches, create=True):
            self.assertIs(module.monster_parent(cloth), parent)
            self.assertIs(module.monster_parent(skin), parent)
            self.assertEqual(module.material_parameters(parent, cloth), {'D': 'VT_Diffuse', 'E': 'VT_Emissive'})
            self.assertEqual(module.material_parameters(parent, skin), {'D': 'Diffuse_VT', 'A': 'OpacityMasked_VT', 'E': 'Emissive_VT'})

        values = {'Use VT': False, 'Use OpacityMasked': False}
        def setter(obj, name, value):
            values[name] = value
        with patch.object(module.MEL, 'set_material_instance_static_switch_parameter_value', side_effect=setter, create=True) as write, \
             patch.object(module.MEL, 'get_material_instance_static_switch_parameter_value', side_effect=lambda obj, name: values[name], create=True):
            module.configure_monster_instance(object(), skin, {'config': {'parentPath': '/old'}})
            self.assertEqual(values, {'Use VT': True, 'Use OpacityMasked': True})
            values['Use OpacityMasked'] = False
            write.reset_mock()
            module.configure_monster_instance(object(), skin, skin)
            write.assert_not_called()

    def test_old_assethive_owner_can_be_confirmed_without_deleting_ue_object(self):
        old_key = 'deleted-owner:texture:head:D'
        old_entry = {**self.entry, 'key': old_key, 'assetId': 'deleted-owner', 'path': '/Game/Old/T_Test_Head_D'}
        old_object = Asset(old_key, old_entry['path'], old_entry)
        self.records = {old_key: old_entry}
        row = self.inspect({old_object.path: old_object}, {old_key: [old_object]})['entries'][0]
        self.assertEqual(row['status'], 'conflict')
        self.assertEqual(row['action'], 'adopt')
        self.assertEqual(row['oldKey'], old_key)
        self.assertEqual(row['path'], old_object.path)

    def test_confirmed_deleted_owner_reassociates_without_reimport_or_move(self):
        old_key = 'deleted-owner:texture:head:D'
        old_entry = {**self.entry, 'key': old_key, 'assetId': 'deleted-owner'}
        moved = Asset(old_key, '/Game/Artists/MovedTexture', old_entry)
        self.records = {old_key: {**old_entry, 'path': moved.path}}
        self.job['deletedOwnerIds'] = ['deleted-owner']
        checked = self.inspect({moved.path: moved}, {old_key: [moved]})
        row = checked['entries'][0]
        self.assertEqual((row['status'], row['action']), ('ready', 'relinked'))
        self.assertEqual(row['path'], moved.path)
        self.job['inspectToken'] = checked['inspectToken']
        with patch.object(module, 'inspect', return_value=checked), patch.object(module, 'read_registry', return_value=self.records), \
             patch.object(module, 'load', return_value=moved), patch.object(module, 'save') as save, \
             patch.object(module, 'write_registry'), patch.object(module, 'import_file') as importer, \
             patch.object(module.EAL, 'rename_asset', create=True) as rename:
            result = module.apply_job(self.job)
        self.assertEqual(result['entries'][0]['status'], 'success')
        importer.assert_not_called()
        rename.assert_not_called()
        save.assert_called_once()
        self.assertNotIn(old_key, self.records)
        self.assertIn(self.entry['key'], self.records)

    def test_deleted_owner_proof_does_not_override_a_different_resource_or_ambiguity(self):
        self.job['deletedOwnerIds'] = ['old']
        wrong = Asset('old:texture:body:D', self.entry['targetPath'], {**self.entry, 'name': 'Other'})
        self.assertEqual(self.inspect({wrong.path: wrong})['entries'][0]['status'], 'blocked')
        key = 'old:texture:head:D'
        old = {**self.entry, 'key': key, 'assetId': 'old'}
        self.records = {key: old}
        copies = [Asset(key, '/Game/Copy1', old), Asset(key, '/Game/Copy2', old)]
        self.assertEqual(self.inspect({}, {key: copies})['entries'][0]['status'], 'blocked')


    def test_monster_weapon_uses_dedicated_master_and_regular_parameters(self):
        monster = {'config': {'family': 'monster', 'materialRole': 'monsterWeapon', 'parentPath': module.MONSTER_WEAPON_TEMPLATE}, 'textures': {'D': 'd', 'N': 'n', 'ORM': 'orm'}}
        player = {'config': {'family': 'weapon', 'parentPath': module.WEAPON_TEMPLATE}, 'textures': {'D': 'd'}}
        parent = Asset('', '/Game/Existing', {})
        with patch.object(module.unreal, 'Material', Asset, create=True), patch.object(module, 'load', return_value=parent), patch.object(module.MEL, 'get_texture_parameter_names', return_value=['Diffuse', 'Normal', 'ORM', 'VT_Diffuse'], create=True), patch.object(module.MEL, 'get_static_switch_parameter_names', return_value=['Use VT', 'Use OpacityMasked'], create=True):
            self.assertIs(module.weapon_parent(monster), parent)
            self.assertIs(module.weapon_parent(player), parent)
            self.assertEqual(module.material_parameters(parent, monster)['D'], 'Diffuse')
            self.assertEqual(module.material_parameters(parent, {'config': {'family': 'monster'}})['D'], 'VT_Diffuse')
            monster['config']['parentPath'] = module.WEAPON_TEMPLATE
            with self.assertRaises(RuntimeError):
                module.weapon_parent(monster)
            player['config']['parentPath'] = module.MONSTER_WEAPON_TEMPLATE
            with self.assertRaises(RuntimeError):
                module.weapon_parent(player)

    def test_weapon_physics_reuses_assigned_asset_and_does_not_change_suits(self):
        entry = {'key': 'weapon:mesh', 'kind': 'skeletalMesh', 'config': {'family': 'weapon', 'ownSkeleton': True, 'createPhysicsAsset': True, 'physicsAssetPath': '/Game/Weapon/SK_Test_Physics'}}
        existing = Asset('user-owned', '/Game/Shared/Physics.Physics', {})
        mesh = types.SimpleNamespace(get_editor_property=lambda name: existing)
        with patch.object(module, 'load') as loader, patch.object(module, 'save') as writer, patch.object(module.unreal, 'PhysicsAsset', Asset, create=True), patch.object(module.EAL, 'rename_asset', create=True) as rename:
            self.assertTrue(module.weapon_physics_enabled(entry))
            self.assertIs(module.weapon_physics_for_import(entry, mesh), existing)
            module.save_weapon_physics(entry, mesh, existing)
            loader.assert_not_called()
            writer.assert_not_called()
            rename.assert_not_called()
        self.assertFalse(module.weapon_physics_enabled({'kind': 'skeletalMesh', 'config': {'createPhysicsAsset': True}}))

    def test_new_weapon_physics_is_named_and_missing_physics_is_reported(self):
        entry = {'key': 'weapon:mesh', 'kind': 'skeletalMesh', 'config': {'family': 'weapon', 'ownSkeleton': True, 'createPhysicsAsset': True, 'physicsAssetPath': '/Game/Weapon/SK_Test_Physics'}}
        created = Asset('', '/Game/Weapon/SK_Test_PhysicsAsset.SK_Test_PhysicsAsset', {})
        mesh = types.SimpleNamespace(get_editor_property=lambda name: created)
        with patch.object(module, 'save') as writer, patch.object(module.unreal, 'PhysicsAsset', Asset, create=True), patch.object(module.EAL, 'rename_asset', return_value=True, create=True) as rename:
            module.save_weapon_physics(entry, mesh, None)
            rename.assert_called_once_with(created.path, entry['config']['physicsAssetPath'])
            writer.assert_called_once_with(created, {'key': 'weapon:mesh:physics', 'kind': 'weaponPhysics'})
            with patch.object(module, 'load', return_value=None), patch.object(module.unreal, 'SkeletalMeshEditorSubsystem', types.SimpleNamespace(create_physics_asset=lambda *args: None), create=True), self.assertRaises(RuntimeError):
                module.save_weapon_physics(entry, types.SimpleNamespace(get_editor_property=lambda name: None, get_path_name=lambda: '/Game/Weapon/SK_Test.SK_Test'), None)


if __name__ == '__main__':
    unittest.main()

class VtSwitchRepairTests(unittest.TestCase):
    def test_actual_switch_repaired_before_texture_assignment_for_all_families(self):
        for family in ['suit','monster','npc','weapon','item']:
            state = {'enabled':False}
            events = []
            entry = {'config':{'family':family,'virtualTexture':True},'textures':{'D':'diffuse'}}
            def switch(obj,name,value):
                events.append('switch')
                state['enabled']=value
            with patch.object(module.MEL,'get_static_switch_parameter_names',return_value=['Use VT'],create=True), patch.object(module.MEL,'get_material_instance_static_switch_parameter_value',side_effect=lambda *a: state['enabled'],create=True), patch.object(module.MEL,'set_material_instance_static_switch_parameter_value',side_effect=switch,create=True), patch.object(module.MEL,'update_material_instance',side_effect=lambda *a: events.append('update'),create=True):
                self.assertTrue(module.material_vt_switch_mismatch(object(),entry))
                self.assertTrue(module.ensure_material_vt_switch(object(),entry))
                self.assertEqual(events,['switch','update'])
                self.assertFalse(module.ensure_material_vt_switch(object(),entry))

    def test_non_vt_exception_and_direct_vt_parent(self):
        entry={'config':{'virtualTexture':False},'textures':{'Height':'height'}}
        with patch.object(module.MEL,'get_static_switch_parameter_names',return_value=['Use VT'],create=True), patch.object(module.MEL,'get_material_instance_static_switch_parameter_value',return_value=False,create=True):
            self.assertFalse(module.ensure_material_vt_switch(object(),entry))
        with patch.object(module.MEL,'get_static_switch_parameter_names',return_value=[],create=True):
            self.assertFalse(module.ensure_material_vt_switch(object(),entry))
