import pathlib
import sys
import unittest
from types import SimpleNamespace

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'Content/Python'))
import assethive_material_handoff as handoff
import assethive_monster_face as face


class MonsterFaceTests(unittest.TestCase):
    eye = 'MI_Male01_eye'
    tear = 'MI_Male01_eyeEdge'
    mouth = 'MI_Male01_oral'
    tear_path = '/Game/MaterialLibrary/Character/MI_Eye/MI_Char_LacriMIalfluid'
    mouth_path = '/Game/Characters/Hero/Asset_PJZ/Male_01/Mesh/SK_Male01/Materials/MI_Male01_oral'
    root = '/Game/Characters/Monster/2_MiniBoss/Cart/Mesh/'

    def mesh(self, rig=True):
        kind = 'skeletalMesh' if rig else 'staticMesh'
        name = ('SK_' if rig else 'SM_') + 'Cart_01'
        slots = {self.eye: face.PUBLIC_EYE, self.tear: self.tear_path, self.mouth: self.mouth_path}
        m = dict(key='cart:' + kind + ':01', kind=kind, name=name, sourceHash='delivery',
                 targetPath=self.root + ('SkeletalMesh/' if rig else 'StaticMesh/') + name,
                 config={'family': 'monster'}, externalMaterials=slots, sharedMaterialSlots=list(slots), materials={})
        if rig:
            m['materialHandoff'] = dict(version=2, slots=list(slots), explicitSlots=list(slots),
                                        sourceMaterialRoot=self.root + 'Material/Rig')
        return m

    def plan(self, meshes, saved=None, **options):
        suit = dict(assetId='cart', entries=meshes)
        handoff.prepare(dict(suits=[suit], **options), lambda key, path: (saved or {}).get(key),
                        lambda key: None, lambda *args: self.fail('No geometry matching for v2'))
        return [row for row in suit['entries'] if row['kind'] in ('material', 'texture')]

    def test_static_and_rig_share_instances_and_private_mask_only(self):
        sm, sk = self.mesh(False), self.mesh()
        entries = self.plan([sm, sk])
        self.assertEqual(len(entries), 3)
        self.assertEqual(sk['materials'], sm['materials'])
        self.assertEqual(sk['externalMaterials'], {self.tear: self.tear_path})
        by_key = {row['key']: row for row in entries}
        eye, mouth = [by_key[sk['materials'][slot]] for slot in (self.eye, self.mouth)]
        self.assertEqual(eye['config']['parentPath'], face.EYE)
        self.assertEqual(mouth['config']['parentPath'], face.SKIN)
        self.assertEqual(by_key[mouth['textures']['ORM']]['channel'], 'ORM')
        self.assertTrue(all(row['targetPath'].startswith(self.root) for row in entries))

    def test_older_desktop_automatic_selection_recovers_live_static_instances(self):
        sm, sk = self.mesh(False), self.mesh()
        previous = self.mesh()
        actual = {name: self.root + 'Material/' + name + '_Inst' for name in sk['externalMaterials']}
        sm['externalMaterials'] = actual
        self.assertEqual(self.plan([sk], {sk['key']: previous, sm['key']: sm}), [])
        self.assertEqual(sk['externalMaterials'], actual)
        self.assertTrue(all(row['origin'] == 'static' for row in sk['materialBindings']))

    def test_artist_override_and_current_rig_are_not_automatically_replaced(self):
        sk, saved = self.mesh(), self.mesh()
        saved['externalMaterials'][self.eye] = self.root + 'Material/MI_Artist_Inst'
        sk['publicMaterialExclusions'] = [self.tear, self.mouth]
        self.assertEqual(self.plan([sk], {sk['key']: saved}), [])
        self.assertEqual(sk['externalMaterials'][self.eye], saved['externalMaterials'][self.eye])
        self.assertEqual(sk['externalMaterials'][self.mouth], self.mouth_path)
        self.assertEqual([row['origin'] for row in sk['materialBindings']], ['existing', 'selected', 'selected'])

    def test_no_automatic_creation_for_blockout_link_npc_or_public_override(self):
        for mode in ('blockout', 'npc', 'associationSync', 'linkOnly', 'override'):
            sm = self.mesh(False)
            if mode == 'blockout':
                sm['config']['materialMode'] = 'blockout'
            if mode == 'npc':
                sm['config']['family'] = 'npc'
            if mode == 'override':
                sm['publicMaterialRules'] = [{'from': path, 'to': '/Game/Custom/MI'} for path in sm['externalMaterials'].values()]
            self.assertEqual(self.plan([sm], **{mode: True}), [], mode)

    def test_iris_maps_override_only_their_channels_and_missing_parameters_block(self):
        names = list(face.EYE_PARAMETERS.values())
        api = SimpleNamespace(unreal=SimpleNamespace(Material=str), template_source=lambda e: face.EYE,
                              MEL=SimpleNamespace(get_texture_parameter_names=lambda p: names,
                                                  get_material_default_texture_parameter_value=lambda p, n: 'T_' + n))
        e = {'config': {'family': 'monster', 'materialRole': 'monsterEye'}, 'textures': {'D': 'color', 'N': 'normal'}}
        self.assertEqual(face.default_maps(face.EYE, e, api),
                         dict(ScleraD='T_sclera_D', ScleraN='T_sclera_N', Reflection='T_EnvReflection_Tex'))
        names.remove('iris_c')
        with self.assertRaisesRegex(RuntimeError, 'iris_c'):
            face.default_maps(face.EYE, e, api)
