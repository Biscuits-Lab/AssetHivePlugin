import copy, importlib.util, pathlib, sys, types, unittest
from unittest.mock import patch
sys.modules.setdefault('unreal', types.ModuleType('unreal'))
spec=importlib.util.spec_from_file_location('shared_references',pathlib.Path(__file__).parents[1]/'Content/Python/assethive_shared_references.py')
module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)

class Obj:
    def __init__(self,path,kind,**props):self.path=path;self.kind=kind;self.props=props;self.owner=''
    def get_class(self):return types.SimpleNamespace(get_name=lambda:self.kind)
    def get_editor_property(self,name):return self.props.get(name,[] if name=='texture_parameter_values' else None)
    def set_editor_property(self,name,value):self.props[name]=value

class SharedReferenceTests(unittest.TestCase):
    def setUp(self):
        self.old=Obj('/Game/Old/MI','MaterialInstanceConstant');self.new=Obj('/Game/New/MI','MaterialInstanceConstant')
        slot=lambda mat:types.SimpleNamespace(material_slot_name='Body',material_interface=mat)
        self.sm=Obj('/Game/Mesh/SM','StaticMesh',static_materials=[slot(self.old)])
        self.sk=Obj('/Game/Mesh/SK','SkeletalMesh',materials=[slot(self.old)])
        self.objects={o.path:o for o in [self.old,self.new,self.sm,self.sk]};self.saved=[]
        self.api=types.SimpleNamespace(KEY='owner',load=self.objects.get,object_path=lambda o:o.path if o else '',owned_objects=lambda keys:{},receipt=lambda o:{},
            EAL=types.SimpleNamespace(get_metadata_tag=lambda o,k:o.owner,find_package_referencers_for_asset=lambda *a,**k:[self.sm.path,self.sk.path],
                save_loaded_asset=lambda obj,**kw:self.saved.append(obj.path) or True,checkout_loaded_asset=lambda obj:True))
        self.entry={'key':'new:mi','kind':'material','targetPath':self.new.path,'sharedReferenceKeys':['new:mi','old:mi']}
        self.previous={'associationReferencePaths':[self.old.path,self.new.path]}

    def test_shared_send_rebinds_and_saves_both_mesh_kinds_and_repeat_is_empty(self):
        updates=module.plan(self.entry,self.previous,{},self.api)
        self.assertEqual(len(updates),2)
        module.apply(updates,self.new,self.entry,{},self.api)
        self.assertIs(self.sm.props['static_materials'][0].material_interface,self.new)
        self.assertIs(self.sk.props['materials'][0].material_interface,self.new)
        self.assertEqual(set(self.saved),{self.sm.path,self.sk.path})
        self.assertEqual(module.plan(self.entry,self.previous,{},self.api),[])

    def test_texture_alias_updates_only_matching_override(self):
        self.old.kind=self.new.kind='Texture2D';self.entry['kind']='texture'
        param=lambda name,value:types.SimpleNamespace(parameter_info=types.SimpleNamespace(name=name),parameter_value=value)
        unrelated=Obj('/Game/Other/T','Texture2D')
        mi=Obj('/Game/MI/User','MaterialInstanceConstant',texture_parameter_values=[param('D',self.old),param('N',unrelated)])
        self.objects[mi.path]=mi;self.api.EAL.find_package_referencers_for_asset=lambda *a,**k:[mi.path]
        updates=module.plan(self.entry,self.previous,{},self.api)
        module.apply(updates,self.new,self.entry,{},self.api)
        self.assertIs(mi.props['texture_parameter_values'][0].parameter_value,self.new)
        self.assertIs(mi.props['texture_parameter_values'][1].parameter_value,unrelated)

    def test_loaded_cache_resolves_reloaded_objects_by_path(self):
        self.api.EAL.find_package_referencers_for_asset=lambda *a,**k:[]
        with patch.multiple(module.unreal, ObjectIterator=lambda cls:[self.sm] if cls=='SM' else [],
                            StaticMesh='SM', SkeletalMesh='SK', MaterialInstanceConstant='MI', create=True):
            self.assertEqual(len(module.plan(self.entry,self.previous,{},self.api)),1)
        replacement=Obj(self.sm.path,'StaticMesh',static_materials=[types.SimpleNamespace(material_slot_name='Body',material_interface=self.new)])
        self.objects[self.sm.path]=replacement
        self.sm.get_class=lambda:(_ for _ in ()).throw(RuntimeError('ObjectInstance is null'))
        self.assertEqual(module.plan(self.entry,self.previous,{},self.api),[])

    def test_loaded_users_are_found_before_registry_dependencies_refresh(self):
        self.api.EAL.find_package_referencers_for_asset=lambda *a,**k:[]
        with patch.multiple(module.unreal, ObjectIterator=lambda cls:[self.sm,self.sk] if cls=='SM' else [],
                            StaticMesh='SM', SkeletalMesh='SK', MaterialInstanceConstant='MI', create=True):
            updates=module.plan(self.entry,self.previous,{},self.api)
        self.assertEqual({row['path'] for row in updates},{self.sm.path,self.sk.path})

    def test_foreign_ownership_blocks_before_changes(self):
        self.old.owner='someone_else'
        with self.assertRaisesRegex(RuntimeError,'归属'):module.plan(self.entry,self.previous,{},self.api)
        self.assertEqual(self.saved,[])

    def test_confirmed_alias_location_does_not_require_association_again(self):
        records={'old:mi':{'kind':'material','path':self.old.path+'.MI','pathOnly':True}}
        updates=module.plan(self.entry,{},records,self.api)
        self.assertEqual(len(updates),2)
        self.old.owner='another:mi'
        with self.assertRaisesRegex(RuntimeError,'归属'):module.plan(self.entry,{},records,self.api)

    def test_unconfirmed_record_is_not_proof_for_unowned_copy(self):
        records={'old:mi':{'kind':'material','path':self.old.path}}
        with self.assertRaisesRegex(RuntimeError,'尚未确认'):module.plan(self.entry,{},records,self.api)

    def test_changed_binding_is_not_overwritten(self):
        updates=module.plan(self.entry,self.previous,{},self.api)
        other=Obj('/Game/Other/MI','MaterialInstanceConstant')
        self.sk.props['materials'][0].material_interface=other
        with self.assertRaisesRegex(RuntimeError,'检查后'):module.apply(updates,self.new,self.entry,{},self.api)
        self.assertIs(self.sk.props['materials'][0].material_interface,other)

    def test_save_failure_is_not_reported_as_success(self):
        updates=module.plan(self.entry,self.previous,{},self.api)
        self.api.EAL.save_loaded_asset=lambda *a,**k:False
        with self.assertRaisesRegex(RuntimeError,'保存失败'):module.apply(updates,self.new,self.entry,{},self.api)
        self.assertEqual(len(module.plan(self.entry,self.previous,{},self.api)),2)

    def test_locked_file_stops_preflight_before_checkout(self):
        updates=module.plan(self.entry,self.previous,{},self.api)
        control=types.SimpleNamespace(is_enabled=lambda:True,is_available=lambda:True,
            query_file_states=lambda *a,**k:[types.SimpleNamespace(is_checked_out_other=True,filename='SK.uasset')])
        with patch.object(module.unreal,'SourceControl',control,create=True),patch.object(module,'filename',lambda value:value):
            with self.assertRaisesRegex(RuntimeError,'占用'):module.preflight(updates,self.api)
        self.assertEqual(self.saved,[])

if __name__=='__main__':unittest.main()
