import copy
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'Content/Python'))
from assethive_skeleton_policy import conflict, validate_batch


class SkeletonPolicyTests(unittest.TestCase):
    def fixture(self):
        source = [{'name': 'root', 'parent': ''}, {'name': 'helper', 'parent': 'right'}]
        target = {'root': '', 'helper': 'left'}
        entry = {'key': 'a:skeletalMesh:main', 'kind': 'skeletalMesh', 'name': 'SK_A', 'sourceHash': 'v1',
                 'skeletonPath': '/Game/Shared/SKEL', 'bones': source,
                 'targetBones': [{'name': k, 'parent': v} for k, v in target.items()]}
        return entry, source, target

    def test_confirmation_is_bound_to_file_target_and_actual_hierarchy(self):
        entry, source, target = self.fixture()
        initial = conflict(entry, source, target, source[1:])
        self.assertFalse(initial['confirmed'])
        self.assertEqual(initial['changes'][0]['oldParent'], 'left')
        self.assertEqual(initial['changes'][0]['newParent'], 'right')
        entry['skeletonHierarchyApproval'] = initial['token']
        self.assertTrue(conflict(entry, source, target, source[1:])['confirmed'])
        for field, value in [('sourceHash', 'v2'), ('skeletonPath', '/Game/Other/SKEL'), ('key', 'another')]:
            other = {**entry, field: value}
            self.assertFalse(conflict(other, source, target, source[1:])['confirmed'])
        self.assertFalse(conflict(entry, source, {**target, 'unrelated': 'root'}, source[1:])['confirmed'])

    def test_batch_cannot_request_two_parents_for_one_bone_on_one_skeleton(self):
        entry, _, _ = self.fixture()
        second = copy.deepcopy(entry)
        second.update(name='SK_B', key='b:skeletalMesh:main')
        validate_batch([entry, second])
        second['bones'][1]['parent'] = 'left'
        with self.assertRaisesRegex(RuntimeError, 'SK_A.*SK_B'):
            validate_batch([entry, second])
        second['skeletonPath'] = '/Game/Other/SKEL'
        validate_batch([entry, second])
