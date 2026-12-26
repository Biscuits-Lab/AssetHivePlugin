import hashlib
import json
import tempfile
import unittest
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
        eal = SimpleNamespace(load_asset=lambda path: Mesh(), get_metadata_tag=lambda obj, tag: self.entry['key'])
        self.api = SimpleNamespace(unreal=ue, EAL=eal, KEY=module.KEY)

    def send(self):
        return cloth.run(self.job, self.api)['entries'][0]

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
