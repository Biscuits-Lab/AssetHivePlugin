import sys
import pathlib
import types
import unittest
from unittest.mock import patch
sys.path.insert(0, str(pathlib.Path(__file__).parents[1] / 'Content/Python'))
import assethive_existing_materials as module
import assethive_auto_association as automatic


class ExistingMaterialTests(unittest.TestCase):
    def test_dual_vt_parent_selects_current_sampler_and_new_channel_applies_once(self):
        class Material: pass
        for use_vt in (True, False):
            saved={'key':'owner:material','textures':{'D':'diffuse'}}
            api=types.SimpleNamespace(unreal=types.SimpleNamespace(MaterialInstanceConstant=Material),
                receipt=lambda *args:saved,base_material_parameters=lambda obj:{},
                MEL=types.SimpleNamespace(get_texture_parameter_names=lambda obj:['Emissive_VT','Emissive'],
                    get_static_switch_parameter_names=lambda obj:['Use VT','IS_VT'],
                    get_material_instance_static_switch_parameter_value=lambda obj,name:use_vt if name=='Use VT' else not use_vt,
                    get_material_instance_texture_parameter_value=lambda *args:object()))
            entry={'textures':{'E':'new_emissive'}}
            binding=module.missing_texture_bindings(Material(),entry,api)
            self.assertEqual(binding,{'E':{'key':'new_emissive','parameter':'Emissive_VT' if use_vt else 'Emissive','confirmed':True}})
            saved['textures']['E']='new_emissive'
            self.assertEqual(module.missing_texture_bindings(Material(),entry,api),{})

    def test_confirmed_shared_emissive_applies_once_and_preserves_other_artist_settings(self):
        class Material: pass
        obj=Material(); old=object(); new=object(); values={'Diffuse_VT':old,'Emissive_VT':old}
        switches={'Use Emissive':False,'ArtistSwitch':True}; saved={}
        api=types.SimpleNamespace(unreal=types.SimpleNamespace(MaterialInstanceConstant=Material),
            receipt=lambda *args:saved,base_material_parameters=lambda obj:{'D':'Diffuse_VT'},
            MEL=types.SimpleNamespace(get_texture_parameter_names=lambda obj:list(values),
                get_material_instance_texture_parameter_value=lambda obj,name:values[name],
                set_material_instance_texture_parameter_value=lambda obj,name,value:values.update({name:value}),
                get_static_switch_parameter_names=lambda obj:list(switches),
                set_material_instance_static_switch_parameter_value=lambda obj,name,value:switches.update({name:value})))
        entry={'textures':{'D':'diffuse','E':'emissive'},'confirmedTextureAdditions':{'E':'approval1'}}
        bindings=module.missing_texture_bindings(obj,entry,api)
        self.assertEqual(list(bindings),['E'])
        module.apply_missing(obj,bindings,{'emissive':new},api)
        self.assertIs(values['Emissive_VT'],new);self.assertIs(values['Diffuse_VT'],old)
        self.assertEqual(switches,{'Use Emissive':True,'ArtistSwitch':True})
        saved.update(confirmedTextureAdditions=entry['confirmedTextureAdditions'])
        values['Emissive_VT']=old;switches['Use Emissive']=False
        self.assertEqual(module.missing_texture_bindings(obj,entry,api),{})

    def test_confirmed_shared_channels_use_actual_parent_parameters(self):
        class Material: pass
        for channel, parameter in [('Opacity','VT_Alpha'),('A','OpacityMasked_VT'),('SS','SSS_VT'),('Root','VT_Root')]:
            with self.subTest(channel=channel):
                api=types.SimpleNamespace(unreal=types.SimpleNamespace(MaterialInstanceConstant=Material),
                    receipt=lambda *args:{},base_material_parameters=lambda obj:{},
                    MEL=types.SimpleNamespace(get_texture_parameter_names=lambda obj:[parameter],
                        get_material_instance_texture_parameter_value=lambda *args:object()))
                entry={'textures':{channel:'map'},'confirmedTextureAdditions':{channel:'approved'}}
                self.assertEqual(module.missing_texture_bindings(Material(),entry,api),
                    {channel:{'key':'map','parameter':parameter,'confirmed':True}})

    def test_verified_slot_alias_keeps_shared_material_owner_but_rejects_later_foreign_owner(self):
        class Material: pass
        obj=Material();obj.owner='asset:old-material'
        api=types.SimpleNamespace(unreal=types.SimpleNamespace(Material=Material,MaterialInstanceConstant=Material),
            KEY='owner',EAL=types.SimpleNamespace(get_metadata_tag=lambda obj,key:obj.owner),
            receipt=lambda obj:{},legacy_export_matches=lambda *args:False,
            object_path=lambda obj:'/Game/MI_Shared',same_ue_package=lambda a,b:a==b)
        entry={'key':'asset:new-material','kind':'material'}
        previous={'path':'/Game/MI_Shared','linkOnly':True,'linkRevision':'verified','preservedMaterialOwner':obj.owner}
        self.assertTrue(module.known(entry,obj,previous,api))
        obj.owner='other:material'
        self.assertFalse(module.known(entry,obj,previous,api))

    def test_existing_slots_keep_artist_materials_and_new_slots_remain_additive(self):
        material = object()
        mesh = types.SimpleNamespace(get_editor_property=lambda prop: [
            types.SimpleNamespace(material_slot_name='Body', material_interface=material),
            types.SimpleNamespace(material_slot_name='OldExtra', material_interface=material)])
        api = types.SimpleNamespace(receipt=lambda obj:{'config':{'materialMode':'blockout'}},
            object_path=lambda obj:'/Game/Artist/MI_Custom', slot_name=lambda slot:slot.material_slot_name)
        for kind in ('staticMesh','skeletalMesh'):
            entry={'kind':kind, 'materials':{'Body':'replace','NewSlot':'new'},'config':{'materialMode':'blockout'}}
            module.preserve_slots(entry,mesh,api)
            self.assertEqual(entry['materials'],{'NewSlot':'new'})
            self.assertEqual(entry['externalMaterials'],{'Body':'/Game/Artist/MI_Custom','OldExtra':'/Game/Artist/MI_Custom'})
        entry={'kind':'staticMesh','materials':{'Body':'formal'},'config':{'materialMode':'formal'}}
        module.preserve_slots(entry,mesh,api)
        self.assertEqual(entry['materials'],{'Body':'formal'})

    def test_new_texture_fills_only_supported_empty_parameter_and_rechecks_artist_edits(self):
        class Material: pass
        material=Material(); values={'Diffuse':object(),'Normal':None}
        calls=[]
        api=types.SimpleNamespace(unreal=types.SimpleNamespace(MaterialInstanceConstant=Material),
            base_material_parameters=lambda obj:{'D':'Diffuse','N':'Normal'},
            MEL=types.SimpleNamespace(get_texture_parameter_names=lambda obj:list(values),
                get_material_instance_texture_parameter_value=lambda obj,name:values[name],
                set_material_instance_texture_parameter_value=lambda obj,name,value:calls.append((name,value))))
        entry={'textures':{'D':'diffuse','N':'normal','ShadingMask':'unsupported'}}
        bindings=module.missing_texture_bindings(material,entry,api)
        self.assertEqual(bindings,{'N':{'key':'normal','parameter':'Normal'}})
        texture=object();module.apply_missing(material,bindings,{'normal':texture},api)
        self.assertEqual(calls,[('Normal',texture)])
        values['Normal']=object();module.apply_missing(material,bindings,{'normal':texture},api)
        self.assertEqual(len(calls),1)

    def test_background_recovers_moved_identity_and_prefers_known_original_over_copy(self):
        import assethive_link_only as store
        links={}
        api=types.SimpleNamespace(same_ue_package=lambda a,b:bool(a and b and a.split('.')[0].lower()==b.split('.')[0].lower()))
        records={'one':{'kind':'texture','path':'/Game/Original','assetId':'a'},
                 'two':{'kind':'material','path':'/Game/Missing','assetId':'a'},
                 'three':{'path':'/Game/Foreign','assetId':'a'}}
        snapshot={'assets':[{'key':'one','path':'/Game/Copy.Copy'}, {'key':'one','path':'/Game/Original.Original'},
                            {'key':'two','path':'/Game/Moved.Moved'}, {'key':'other','path':'/Game/Foreign.Foreign'}]}
        with patch.object(store,'read_links',return_value=links), patch.object(store,'write_links') as writer:
            found=automatic.recover_status(records,snapshot,api)
            self.assertEqual(found,{'one':'/Game/Original.Original','two':'/Game/Moved.Moved'})
            writer.assert_called_once()
            self.assertNotIn('three',links)
            writer.reset_mock();automatic.recover_status(records,snapshot,api);writer.assert_not_called()

    def test_auto_association_keeps_good_matches_when_another_is_ambiguous_and_never_claims_source_equal(self):
        import assethive_link_only as store
        import assethive_association_sync as resolver
        links={};obj=object()
        api=types.SimpleNamespace(read_registry=lambda:{},load=lambda path:obj,
            KEY='owner', EAL=types.SimpleNamespace(get_metadata_tag=lambda obj,key:''),
            object_path=lambda value:'/Game/Original.Original',same_ue_package=lambda a,b:bool(a and a==b))
        entries=[{'key':'one','kind':'material','name':'MI_One','targetPath':'/Game/New','sourceHash':'incoming'},
                 {'key':'two','kind':'material','name':'MI_Two','targetPath':'/Game/Other'}]
        def resolve(job,api):
            for entry in job['suits'][0]['entries']:entry['associationExistingPath']='/Game/Original'
            job['suits'][0]['entries'][1]['associationError']='ambiguous'
        with patch.object(resolver,'prepare',side_effect=resolve), patch.object(store,'read_links',return_value=links),patch.object(store,'write_links'):
            automatic.prepare({'suits':[{'assetId':'a','entries':entries}]},api)
        self.assertEqual(list(links),['one'])
        self.assertNotIn('sourceHash',links['one'])
        self.assertNotIn('associationExistingPath',entries[0])
