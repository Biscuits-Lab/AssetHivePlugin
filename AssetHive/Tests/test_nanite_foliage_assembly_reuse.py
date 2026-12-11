import sys,unittest,types,tempfile,json
from unittest.mock import patch
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'Content/Python'))
try:
    from pxr import Usd,UsdGeom,UsdShade,UsdSkel,Sdf,Gf
except ImportError:
    Usd=None
from assethive_nf_assembly_reuse import prototype_fingerprint,schedule_obsolete_cleanup,cleanup_obsolete_parts,has_authored_source_parts

class CleanupSafety(unittest.TestCase):
    def test_authoring_provenance_supports_older_export_clients(self):
        with tempfile.TemporaryDirectory() as tmp:
            file=Path(tmp)/'Plant.usda';variants=[{'file':str(file)}]
            self.assertFalse(has_authored_source_parts(variants))
            file.with_name('Plant_BindingReport.json').write_text(json.dumps({'assembly_source_parts':[{'prototype':'/Plant/Part','source':'/Game/Branch'}]}))
            self.assertTrue(has_authored_source_parts(variants))
            self.assertFalse(has_authored_source_parts(variants+[{'file':str(Path(tmp)/'Other.usda')}]))
    def test_headless_does_not_delete_in_import_frame(self):
        ue=types.SimpleNamespace(SystemLibrary=types.SimpleNamespace(get_command_line=lambda:'-run=pythonscript'),log=lambda _:None)
        with patch.dict(sys.modules,unreal=ue),patch('assethive_nf_assembly_reuse.cleanup_obsolete_parts') as cleanup:
            schedule_obsolete_cleanup(['/Game/Plant/OldPart'],'/Game/Plant')
            cleanup.assert_not_called()
    def test_editor_cleanup_is_deferred(self):
        callbacks=[]
        ue=types.SimpleNamespace(SystemLibrary=types.SimpleNamespace(get_command_line=lambda:''),
            register_slate_post_tick_callback=lambda cb:callbacks.append(cb) or 12,unregister_slate_post_tick_callback=lambda _:None)
        with patch.dict(sys.modules,unreal=ue),patch('assethive_nf_assembly_reuse.cleanup_obsolete_parts') as cleanup:
            schedule_obsolete_cleanup(['/Game/Plant/OldPart'],'/Game/Plant');cleanup.assert_not_called()
            callbacks[0](0);cleanup.assert_called_once_with(('/Game/Plant/OldPart',),'/Game/Plant')
    def test_external_reference_protects_entire_dependency_chain(self):
        refs={'/Game/Plant/Mesh':['/Game/OutsideUser'],'/Game/Plant/Skel':['/Game/Plant/Mesh']}
        reg=types.SimpleNamespace(get_referencers=lambda p,_:refs.get(p,[]))
        ue=types.SimpleNamespace(AssetRegistryHelpers=types.SimpleNamespace(get_asset_registry=lambda:reg),AssetRegistryDependencyOptions=lambda **_:None,
            load_asset=lambda _:self.fail('Protected assets must not load for deletion'))
        with patch.dict(sys.modules,unreal=ue):
            result=cleanup_obsolete_parts(list(refs),'/Game/Plant')
        self.assertEqual(result['removed'],[]);self.assertEqual(result['retained'],sorted(refs))

@unittest.skipIf(Usd is None,'Requires USD runtime (also verified in UE)')
class PrototypeIdentity(unittest.TestCase):
    def make(self,name='A'):
        s=Usd.Stage.CreateInMemory();UsdGeom.Xform.Define(s,'/'+name)
        root=UsdSkel.Root.Define(s,'/'+name+'/Part').GetPrim()
        mesh=UsdGeom.Mesh.Define(s,root.GetPath().AppendChild('Mesh'))
        mesh.CreatePointsAttr([(0,0,0),(1,0,0),(0,1,0)]);mesh.CreateFaceVertexCountsAttr([3]);mesh.CreateFaceVertexIndicesAttr([0,1,2])
        uv=UsdGeom.PrimvarsAPI(mesh).CreatePrimvar('st',Sdf.ValueTypeNames.TexCoord2fArray,UsdGeom.Tokens.vertex);uv.Set([(0,0),(1,0),(0,1)])
        sk=UsdSkel.Skeleton.Define(s,root.GetPath().AppendChild('Skeleton'));sk.CreateJointsAttr(['Root']);sk.CreateBindTransformsAttr([Gf.Matrix4d(1)]);sk.CreateRestTransformsAttr([Gf.Matrix4d(1)])
        UsdSkel.BindingAPI.Apply(root).CreateSkeletonRel().SetTargets([sk.GetPath()])
        mat=UsdShade.Material.Define(s,'/'+name+'/Mat');UsdShade.MaterialBindingAPI.Apply(mesh.GetPrim()).Bind(mat)
        return s,root.GetPath(),{str(mat.GetPath()):'/Game/MI'},mesh
    def test_namespace_only_shares(self):
        a=self.make('A');b=self.make('B');self.assertEqual(prototype_fingerprint(*a[:3]),prototype_fingerprint(*b[:3]))
    def test_uv_change_separates(self):
        a=self.make();old=prototype_fingerprint(*a[:3]);UsdGeom.PrimvarsAPI(a[3]).GetPrimvar('st').Set([(0,0),(.5,0),(0,1)])
        self.assertNotEqual(old,prototype_fingerprint(*a[:3]))
    def test_material_change_separates(self):
        a=self.make();old=prototype_fingerprint(*a[:3]);a[2]['/A/Mat']='/Game/OtherMI';self.assertNotEqual(old,prototype_fingerprint(*a[:3]))
    def test_uv2_and_skin_are_identity(self):
        a=self.make();old=prototype_fingerprint(*a[:3]);UsdGeom.PrimvarsAPI(a[3]).CreatePrimvar('st2',Sdf.ValueTypeNames.TexCoord2fArray,UsdGeom.Tokens.vertex).Set([(0,0),(.1,0),(0,.1)])
        self.assertNotEqual(old,prototype_fingerprint(*a[:3]))
        old=prototype_fingerprint(*a[:3]);UsdGeom.PrimvarsAPI(a[3]).CreatePrimvar('skel:jointWeights',Sdf.ValueTypeNames.FloatArray,UsdGeom.Tokens.vertex).Set([1,.5,.5])
        self.assertNotEqual(old,prototype_fingerprint(*a[:3]))
    def test_geometry_and_skeleton_changes_separate(self):
        a=self.make();old=prototype_fingerprint(*a[:3]);a[3].GetPointsAttr().Set([(0,0,0),(2,0,0),(0,1,0)]);self.assertNotEqual(old,prototype_fingerprint(*a[:3]))
        a=self.make();old=prototype_fingerprint(*a[:3]);UsdSkel.Skeleton(a[0].GetPrimAtPath('/A/Part/Skeleton')).GetJointsAttr().Set(['Other']);self.assertNotEqual(old,prototype_fingerprint(*a[:3]))
    def test_external_rig_is_ineligible(self):
        a=self.make();UsdSkel.BindingAPI(a[0].GetPrimAtPath(a[1])).GetSkeletonRel().SetTargets(['/External/Skeleton']);self.assertIsNone(prototype_fingerprint(*a[:3]))
    def test_animation_is_ineligible(self):
        a=self.make();a[3].GetPointsAttr().Set([(0,0,0),(2,0,0),(0,1,0)],1);self.assertIsNone(prototype_fingerprint(*a[:3]))
    def test_ancestor_transform_is_ineligible(self):
        a=self.make();UsdGeom.Xform(a[0].GetPrimAtPath('/A')).AddTranslateOp().Set((0,0,1));self.assertIsNone(prototype_fingerprint(*a[:3]))

if __name__=='__main__':unittest.main()
