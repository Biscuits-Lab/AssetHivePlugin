import copy
import importlib.util
import pathlib
import sys
import unittest
from types import SimpleNamespace as NS
from unittest.mock import patch


spec = importlib.util.spec_from_file_location('removals',
    pathlib.Path(__file__).parents[1] / 'Content/Python/assethive_resource_removals.py')
removals = importlib.util.module_from_spec(spec)
spec.loader.exec_module(removals)
ROOT = '/Game/Characters/Monster/Fixture'
T = 'fixture:texture:hat:E'
M = 'fixture:material:hat'
S = 'fixture:staticMesh:hat'


class Asset:
    def __init__(self, name, key, cls, kind, **fields):
        self.path = ROOT + '/' + name + '.' + name
        self.key = key
        self.cls = cls
        self.stamp = dict(key=key, kind=kind, **fields)
        self.props = {}

    def get_editor_property(self, prop):
        return self.props[prop]

    def set_editor_property(self, prop, value):
        self.props[prop] = value

    def get_class(self):
        return NS(get_name=lambda: self.cls)

    def get_path_name(self):
        return self.path


class RemovalTests(unittest.TestCase):
    def test_item_removals_stay_inside_the_confirmed_asset_directory(self):
        root = '/Game/Items/ItemResource/Eat_001'
        path = root + '/Texture/T_Food.T_Food'
        self.assertTrue(removals.within_root(path, root))
        self.assertFalse(removals.within_root(path, '/Game/Items/ItemResource'))
        self.assertFalse(removals.within_root(path, root + '2'))
        self.assertFalse(removals.within_root(path.replace('ItemResource', 'Other'), root.replace('ItemResource', 'Other')))
        self.assertFalse(removals.within_root(root + '/../Other/T_Food', root))

    def setUp(self):
        self.tex = Asset('T_Hat_E', T, 'Texture2D', 'texture', sourceHash='abc', channel='E',
                         sourcePath='Texture/T_Hat_Emissive.tga')
        self.mi = Asset('MI_Hat', M, 'MaterialInstanceConstant', 'material', textures={'E': T, 'D': 'diffuse'},
                        appliedMaterial={'textures': {'E': self.tex.path, 'D': '/Game/Other'}})
        self.diffuse = NS(parameter_info=NS(name='VT_Diffuse'), parameter_value=NS(path='/Game/Other'))
        self.emissive = NS(parameter_info=NS(name='VT_Emissive'), parameter_value=self.tex)
        self.mi.props['texture_parameter_values'] = [self.diffuse, self.emissive]
        self.mesh = Asset('SM_Hat', S, 'StaticMesh', 'staticMesh', materials={'body': M})
        self.objects = {obj.path: obj for obj in (self.tex, self.mi, self.mesh)}
        self.records = {o.key: dict(copy.deepcopy(o.stamp), path=o.path, assetId='fixture') for o in self.objects.values()}
        self.links = copy.deepcopy(self.records)
        self.switch = True
        self.saved = []
        self.deleted = []
        self.dirty = []
        self.external = {}
        self.loading = False
        registry = NS(is_loading_assets=lambda: self.loading, scan_modified_asset_files=lambda paths: None)
        self.api = NS(KEY='key', object_path=lambda obj: obj.path if obj else '', receipt=lambda obj: obj.stamp,
            save=self.save, write_registry=lambda records: None, digest=repr, item_material_entry=lambda stamp: False,
            material_parameters=lambda obj, entry: {'E': 'VT_Emissive'},
            unreal=NS(collect_garbage=lambda: None, AssetRegistryHelpers=NS(get_asset_registry=lambda: registry),
                      EditorLoadingAndSavingUtils=NS(get_dirty_content_packages=lambda: self.dirty)),
            EAL=NS(load_asset=self.objects.get, does_asset_exist=self.objects.__contains__,
                   get_metadata_tag=lambda obj, key: obj.key, delete_loaded_asset=self.delete,
                   find_package_referencers_for_asset=lambda path, **kw: self.external.get(path, [])),
            MEL=NS(get_static_switch_parameter_names=lambda obj: ['Use Emissive'],
                   get_material_instance_static_switch_parameter_value=lambda obj, name: self.switch,
                   set_material_instance_static_switch_parameter_value=lambda obj, name, value: setattr(self, 'switch', value),
                   update_material_instance=lambda obj: None))
        self.store = NS(read_links=lambda: self.links, write_links=lambda links: None)
        self.shared = NS(preflight=lambda updates, api: None, filename=lambda path: path + '.uasset')
        self.job = dict(suits=[dict(assetId='fixture', entries=[dict(key=M, textures={'D': 'diffuse'})])],
                        removals=[self.item(T)], decisions={T: 'deleteUE'})
        self.mirow = dict(key=M, kind='material', path=self.mi.path, action='unchanged',
                          preserveExistingMaterial=True, status='ready', assetId='fixture')

    def item(self, key):
        return dict(self.records[key], root=ROOT, eventId='event')

    def inspect(self):
        rows = [] if self.job.get('removalOnly') else [dict(self.mirow), dict(key=T, action='retained')]
        return removals.inspect(self.job, rows, self.records, self.api)['entries']

    def save(self, obj, stamp):
        self.saved.append(obj.key)
        obj.stamp = stamp

    def delete(self, obj):
        self.deleted.append(obj.key)
        del self.objects[obj.path]
        return True

    def apply(self, rows):
        with patch.dict(sys.modules, assethive_link_only=self.store, assethive_shared_references=self.shared):
            removals.apply(self.job, rows, self.records, self.api)

    def test_hat_removes_only_its_override_switch_and_exact_file(self):
        rows = self.inspect()
        self.assertEqual([row['action'] for row in rows], ['unchanged', 'removeUE'])
        self.assertEqual(rows[-1]['removalBindings'][0]['switch'], 'Use Emissive')
        self.assertFalse(self.deleted or self.saved)
        self.assertTrue(self.switch)
        rows[0]['status'] = 'unchanged'
        self.apply(rows)
        self.assertEqual(rows[-1]['status'], 'success')
        self.assertFalse(self.switch)
        self.assertEqual(self.deleted, [T])
        self.assertEqual(self.saved, [M])
        self.assertEqual(self.mi.props['texture_parameter_values'], [self.diffuse])
        for records in (self.records, self.links):
            self.assertNotIn(T, records)
            self.assertEqual(records[M]['textures'], {'D': 'diffuse'})
            self.assertEqual(records[M]['appliedMaterial']['textures'], {'D': '/Game/Other'})

    def test_protect_foreign_shared_dirty_unstamped_replaced_or_still_used_assets(self):
        for reason in ('shared', 'external', 'dirty', 'artist', 'owner', 'wrongSource', 'active', 'wrongProject', 'loading'):
            with self.subTest(reason=reason):
                self.setUp()
                if reason == 'shared': self.job['removals'][0]['shared'] = True
                if reason == 'external': self.external[self.tex.path] = ['/Game/Other/Level']
                if reason == 'dirty': self.dirty.append(self.mi)
                if reason == 'artist': self.emissive.parameter_value = NS(path='/Game/ArtistTexture')
                if reason == 'owner': self.tex.key = ''
                if reason == 'wrongSource': self.tex.stamp['sourceHash'] = 'changed'
                if reason == 'active': self.job['suits'][0]['entries'][0]['textures']['E'] = T
                if reason == 'wrongProject': self.job['removals'][0]['root'] = '/Game/Characters/Other'
                if reason == 'loading': self.loading = True
                rows = self.inspect()
                self.assertEqual(rows[-1]['status'], 'protected')
                self.apply(rows)
                self.assertFalse(self.saved or self.deleted)

    def test_late_reference_and_failed_save_leave_texture_intact(self):
        rows = self.inspect()
        self.external[self.tex.path] = ['/Game/Other']
        self.apply(rows)
        self.assertEqual(rows[-1]['status'], 'failed')
        self.assertFalse(self.deleted or self.saved)
        self.external.clear()
        self.api.save = lambda *args: self.fail('save error')
        rows = self.inspect()
        self.apply(rows)
        self.assertEqual(rows[-1]['status'], 'failed')
        self.assertTrue(self.switch)
        self.assertIn(self.emissive, self.mi.props['texture_parameter_values'])
        self.assertIn(T, self.records)
        self.assertFalse(self.deleted)

    def test_package_removes_users_first_and_propagates_skips(self):
        self.job.update(suits=[], removalOnly=True, removals=[self.item(k) for k in (T, S, M)],
                        decisions={T: 'deleteUE', M: 'deleteUE', S: 'skip'})
        rows = self.inspect()
        self.assertEqual([r['key'] for r in rows], [S, M, T])
        self.apply(rows)
        self.assertFalse(self.deleted)
        self.job['decisions'][S] = 'deleteUE'
        self.apply(self.inspect())
        self.assertEqual(self.deleted, [S, M, T])
        self.assertFalse(self.links or self.records)

    def test_ue_success_with_existing_file_is_not_reported_as_deleted(self):
        self.job.update(suits=[], removalOnly=True, removals=[self.item(S)], decisions={S: 'deleteUE'})
        self.api.EAL.delete_loaded_asset = lambda obj: True
        rows = self.inspect()
        self.apply(rows)
        self.assertEqual(rows[0]['status'], 'failed')
        self.assertIn(S, self.records)
        self.assertIn(S, self.links)

    def test_skeletal_mesh_helpers_require_managed_tags_and_no_external_user(self):
        sk = Asset('SK_Hat', 'fixture:skeletalMesh:main', 'SkeletalMesh', 'skeletalMesh')
        skeleton = Asset('SKEL_Hat', sk.key + ':skeleton', 'Skeleton', 'weaponSkeleton')
        physics = Asset('PA_Hat', sk.key + ':physics', 'PhysicsAsset', 'weaponPhysics')
        sk.props.update(skeleton=skeleton, physics_asset=physics)
        sk.stamp.update(skeletonPath=skeleton.path, config={'physicsAssetPath': physics.path})
        self.external[skeleton.path] = ['/Game/Animation/Run']
        helpers = removals.owned_helpers(dict(root=ROOT, kind='skeletalMesh', key=sk.key, path=sk.path),
                                        sk, sk.stamp, self.records, self.api, set(), {})
        self.assertEqual([h['key'] for h in helpers], [physics.key])
