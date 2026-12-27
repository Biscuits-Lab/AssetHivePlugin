import hashlib
import json
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path
from types import SimpleNamespace

from test_suit_import import module  # Add the plugin's Python path.
import assethive_cloth_sources as cloth


class Mesh:
    def get_name(self):
        return 'SK_Upper'

    def get_path_name(self):
        return '/Game/SK_Upper.SK_Upper'


class ClothSources(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.file = self.base / 'CA_Cape.usd'
        self.file.write_bytes(b'#usda 1.0\n')
        self.src = dict(name=self.file.name, source=str(self.file), sha256=cloth.file_hash(self.file))
        self.entry = dict(key='hero:skeletalMesh:upper', path=Mesh().get_path_name(), sk='SK_Upper',
                          revision=1, sources=[self.src])
        self.job = dict(suits=[dict(assetId='hero', entries=[self.entry])])
        self.report = dict(path=Mesh().get_path_name(), levels=[dict(sections=[])], bindings=[
            dict(guid='cape', ca='/Game/CA_Cape.CA_Cape', phys='/Game/PHYS_Cape',
                 sourceMd5=hashlib.md5(self.file.read_bytes()).hexdigest())])
        paths = SimpleNamespace(project_saved_dir=lambda: str(self.base / 'Saved'),
                                convert_relative_path_to_full=lambda p: p)
        library = SimpleNamespace(inspect_character_sk=lambda obj: json.dumps(self.report))
        ue = SimpleNamespace(Paths=paths, SkeletalMesh=Mesh, AssetHiveModelCatalogLibrary=library, log=lambda text: None)
        eal = SimpleNamespace(load_asset=lambda path: Mesh(), get_metadata_tag=lambda obj, tag: self.entry['key'],
                              does_asset_exist=lambda path: False)
        self.api = SimpleNamespace(unreal=ue, EAL=eal, KEY=module.KEY)

    def send(self):
        return cloth.run(self.job, self.api)['entries'][0]

    def auto(self, *, state='same', save=True, count=10, guid='cape', physics='kept', reference=None):
        self.job['autoBind'] = True
        self.report['levels'][0].update(index=0, sections=[dict(index=1, guid='cape', vertices=10, mappingCount=10)])
        self.report['bindings'][0]['sim0'] = True
        self.saved = []
        def process(model, request):
            file = json.loads(request)['files'][0]
            self.assertEqual(file['package'], '/Game/CA_Cape')
            self.assertEqual(file['active'], ['Ribbon'])
            self.report['levels'][0]['sections'][0].update(mappingCount=count, guid=guid)
            self.report['bindings'][0]['guid'] = guid
            if reference is not None:
                self.report['bindings'][0]['phys'] = reference
            elif physics in ('created', 'linked'):
                self.report['bindings'][0]['phys'] = file['phys'] + '.' + file['phys'].split('/')[-1]
            return json.dumps(dict(states={file['package']: state}, physicsStates={file['package']: physics},
                                   changed=state != 'same' or physics in ('created', 'linked'), recovered=False))
        self.api.unreal.AssetHiveModelCatalogLibrary.process_character_cloth = process
        self.api.unreal.EditorLoadingAndSavingUtils = SimpleNamespace(get_dirty_content_packages=lambda: [])
        self.api.EAL.save_loaded_asset = lambda obj, **kwargs: self.saved.append(obj) is None and save
        sim = dict(sets=dict(Ribbon=dict(active=True), Armor=dict(active=False)), md5=self.report['bindings'][0]['sourceMd5'])
        with patch.object(cloth, 'read_sim_only', return_value=sim):
            return self.send()

    def test_same_does_not_save_and_update_saves_ca_then_sk(self):
        result = self.auto()
        self.assertTrue(result['applied'])
        self.assertEqual(result['files'][0]['sections'], [1])
        self.assertEqual(self.saved, [])
        self.assertEqual(self.auto(state='updated')['files'][0]['state'], 'updated')
        self.assertEqual(len(self.saved), 2)

    def test_bad_mapping_or_replaced_guid_cannot_publish(self):
        with self.assertRaisesRegex(RuntimeError, '映射不完整'):
            self.auto(count=9)
        with self.assertRaisesRegex(RuntimeError, '绑定发生变化'):
            self.auto(guid='other')
        self.assertFalse(list(self.base.rglob('current.json')))

    def test_missing_collision_is_saved_before_ca_and_sk_only_once(self):
        self.report['bindings'][0]['phys'] = ''
        self.api.EAL.load_asset = lambda path: Mesh() if path == Mesh().get_path_name() else path
        result = self.auto(physics='created')
        self.assertEqual(result['files'][0]['physicsState'], 'created')
        self.assertEqual(self.saved[:2], ['/Game/ClothSim/Collision/PHYS_Upper_Cloth_Cape', '/Game/CA_Cape'])
        self.assertIsInstance(self.saved[2], Mesh)
        self.assertEqual(self.auto()['files'][0]['physicsState'], 'kept')
        self.assertEqual(self.saved, [])

    def test_existing_collision_is_linked_without_writing_it(self):
        self.report['bindings'][0]['phys'] = ''
        self.api.EAL.load_asset = lambda path: Mesh() if path == Mesh().get_path_name() else path
        self.assertEqual(self.auto(state='created', physics='linked')['files'][0]['physicsState'], 'linked')
        self.assertEqual(len(self.saved), 2)
        self.assertEqual(self.saved[0], '/Game/CA_Cape')
        with self.assertRaisesRegex(RuntimeError, '碰撞关联发生变化'):
            self.auto(state='updated', reference='/Game/Other')
        self.assertEqual(self.saved, [])

    def test_missing_or_mismatched_physics_cannot_publish(self):
        self.report['bindings'][0]['phys'] = ''
        with self.assertRaisesRegex(RuntimeError, '未关联 PHYS'):
            self.auto(state='created', physics='none')
        with self.assertRaisesRegex(RuntimeError, '碰撞资产与绑定不一致'):
            self.auto(physics='created', reference='/Game/Other')
        self.assertFalse(list(self.base.rglob('current.json')))

    def test_collision_naming_with_and_without_skeletal_slot(self):
        def package(name, exists=lambda path: False):
            return cloth.collision_package('/Game/ClothSim', name, 'SK_M01_Suit_Upbody', exists).split('/')[-1]
        self.assertEqual(package('CA_M01_Suit_Cape'), 'PHYS_M01_Suit_Cloth_Cape')
        self.assertEqual(package('CA_Cape'), 'PHYS_M01_Suit_Cloth_Cape')
        self.assertEqual(package('CA_M01_Suit_Upbody_Robe'), 'PHYS_M01_Suit_Cloth_Robe')
        self.assertEqual(package('CA_M01_Suit_Upbody_Robe', lambda path: True), 'PHYS_M01_Suit_Upbody_Cloth_Robe')
        self.assertEqual(package('CA_M01_Suit_Upbody', lambda path: path.endswith('_Cloth')), 'PHYS_M01_Suit_Cloth')

    def test_save_failure_and_mismatched_companion_do_not_publish(self):
        with self.assertRaisesRegex(RuntimeError, '未完整保存'):
            self.auto(state='updated', save=False)
        self.entry['pointSource'] = self.src
        with self.assertRaisesRegex(RuntimeError, '配套标记'):
            self.send()
        self.assertFalse(list(self.base.rglob('current.json')))

    def test_keep_unbound_and_refresh_without_reimport(self):
        first = self.send()
        self.assertFalse(first['reused'])
        self.assertEqual(first['files'][0]['state'], 'same')
        self.assertEqual(first['files'][0]['sections'], [])
        self.report['levels'][0]['sections'].append(dict(index=2, guid='cape'))
        again = self.send()
        self.assertTrue(again['reused'])
        self.assertEqual(again['files'][0]['sections'], [2])
        self.assertEqual(first['directory'], again['directory'])

    def test_reject_wrong_owner_and_path(self):
        self.api.EAL.get_metadata_tag = lambda obj, key: 'different'
        with self.assertRaisesRegex(RuntimeError, '目标已变化'):
            self.send()
        self.api.EAL.get_metadata_tag = lambda obj, key: ''
        self.src['name'] = '../CA_Cape.usd'
        with self.assertRaisesRegex(RuntimeError, '无效'):
            self.send()
        self.assertFalse((self.base / 'Saved').exists())

    def test_bad_copy_does_not_publish_or_mutate_previous_version(self):
        old = Path(self.send()['directory'])
        current = old.parent / 'current.json'
        content = current.read_bytes()
        self.src['sha256'] = '0' * 64
        with self.assertRaisesRegex(RuntimeError, '变化'):
            self.send()
        self.assertEqual(content, current.read_bytes())
        self.assertEqual(self.file.read_bytes(), (old / self.file.name).read_bytes())
        self.file.write_bytes(b'#usda 1.0\n# changed')
        self.src['sha256'] = cloth.file_hash(self.file)
        updated = self.send()
        self.assertNotEqual(updated['directory'], str(old))
        self.assertEqual(updated['files'][0]['state'], 'different')
        self.assertTrue(old.exists())
