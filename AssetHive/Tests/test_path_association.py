import copy
import importlib.util
import json
import pathlib
import sys
import tempfile
import types
import unittest
from unittest.mock import patch


class PathAssociationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.owner = ''
        self.records = {}
        self.links = {}
        self.writes = []
        obj = types.SimpleNamespace(get_path_name=lambda: '/Game/Legacy/Test.Test')
        api = types.SimpleNamespace(read_registry=lambda: self.records, load=lambda path: obj if path else None,
                                    object_path=lambda value: value.get_path_name() if value else '', KEY='key',
                                    EAL=types.SimpleNamespace(get_metadata_tag=lambda o,k: self.owner),
                                    same_ue_package=lambda a,b: str(a).split('.')[0] == str(b).split('.')[0])
        def prepare(job,api):
            for suit in job['suits']:
                for entry in suit['entries']:
                    entry['associationExistingPath'] = '/Game/Legacy/Test'
        def atomic(file,value):
            file.parent.mkdir(parents=True,exist_ok=True);file.write_text(json.dumps(value))
        store = types.SimpleNamespace(check_dir=lambda token:pathlib.Path(self.temp.name)/token,
                                     atomic_json=atomic,read_links=lambda:copy.deepcopy(self.links),
                                     write_links=lambda links:self.writes.append(copy.deepcopy(links)))
        with patch.dict(sys.modules, {'assethive_suit_import':api,'assethive_association_sync':types.SimpleNamespace(prepare=prepare),'assethive_link_only':store}):
            spec=importlib.util.spec_from_file_location('path_association',pathlib.Path(__file__).parents[1]/'Content/Python/assethive_path_association.py')
            self.module=importlib.util.module_from_spec(spec);spec.loader.exec_module(self.module)

    def job(self):
        return {'suits':[{'assetId':'asset','entries':[{'key':'asset:mesh','name':'Test','kind':'staticMesh','targetPath':'/Game/New/Test','sourceHash':'new','validationError':'bad LOD','unresolvedMaterials':['unknown']}]}]}

    def test_different_source_and_lod_material_errors_do_not_block_location(self):
        checked=self.module.inspect(self.job());self.assertEqual(checked['entries'][0]['status'],'ready')
        result=self.module.apply({'inspectToken':checked['inspectToken']});self.assertEqual(result['entries'][0]['status'],'success')
        record=self.writes[0]['asset:mesh'];self.assertTrue(record['pathOnly']);self.assertNotIn('sourceHash',record);self.assertNotIn('fingerprint',record)

    def test_existing_baseline_is_preserved_without_rewrite(self):
        self.records={'asset:mesh':{'path':'/Game/Legacy/Test.Test','sourceHash':'old'}}
        checked=self.module.inspect(self.job());self.assertIn('版本不同',checked['entries'][0]['message'])
        result=self.module.apply({'inspectToken':checked['inspectToken']})
        self.assertEqual(result['entries'][0]['status'],'unchanged')
        saved=self.writes[0]['asset:mesh']
        self.assertEqual(saved['sourceHash'],'old')
        self.assertEqual(saved['key'],'asset:mesh')
        self.assertEqual(saved['kind'],'staticMesh')
        self.assertEqual(saved['associationExistingPath'],'/Game/Legacy/Test')
        self.assertEqual(saved['associationCanonicalPath'],'/Game/New/Test')
        self.assertTrue(saved['linkRevision'])
        self.assertNotIn('fingerprint',saved)
        self.links=self.writes[0]
        self.records=self.links
        self.writes.clear()
        checked=self.module.inspect(self.job())
        self.module.apply({'inspectToken':checked['inspectToken']})
        self.assertEqual(self.writes,[])  # A confirmed repeat does not churn revisions.


    def test_repeat_association_retains_newly_proven_shared_locations(self):
        self.records={'asset:mesh':{'path':'/Game/Legacy/Test.Test','sourceHash':'old','associationReferencePaths':['/Game/Legacy/Test']}}
        job=self.job();job['suits'][0]['entries'][0]['associationReferencePaths']=['/Game/Other/Copy']
        checked=self.module.inspect(job)
        self.module.apply({'inspectToken':checked['inspectToken']})
        self.assertEqual(self.writes[0]['asset:mesh']['associationReferencePaths'],['/Game/Legacy/Test','/Game/Other/Copy'])
        self.assertEqual(self.writes[0]['asset:mesh']['sourceHash'],'old')

    def test_changed_ownership_cannot_be_associated(self):
        checked=self.module.inspect(self.job());self.owner='another:mesh'
        with self.assertRaisesRegex(RuntimeError,'归属已变化'):self.module.apply({'inspectToken':checked['inspectToken']})
        self.assertEqual(self.writes,[])

    def test_link_retains_real_skeleton_and_physics_for_later_send(self):
        job=self.job();entry=job['suits'][0]['entries'][0]
        entry.update(kind='skeletalMesh',skeletonPath='/Game/Existing/Skeleton',config={'physicsAssetPath':'/Game/Existing/Physics'})
        checked=self.module.inspect(job)
        self.module.apply({'inspectToken':checked['inspectToken']})
        record=self.writes[0]['asset:mesh']
        self.assertEqual(record['linkedSkeletonPath'], '/Game/Existing/Skeleton')
        self.assertEqual(record['config']['physicsAssetPath'], '/Game/Existing/Physics')


if __name__ == '__main__':unittest.main()
