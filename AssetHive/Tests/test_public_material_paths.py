import unittest
from unittest.mock import patch
from test_suit_import import module

class Material:
    def __init__(self,path): self.path=path
    def get_path_name(self): return self.path

class PublicMaterialPaths(unittest.TestCase):
    base='/Game/Characters/Hero/Asset_PJZ/Female_01/Mesh/SK_Female01/Materials/'
    def resolve(self,path,assets):
        with patch.object(module.EAL,'does_asset_exist',side_effect=lambda p:p in assets,create=True), patch.object(module.EAL,'load_asset',side_effect=lambda p:assets.get(p),create=True), patch.object(module.EAL,'list_assets',return_value=list(assets),create=True), patch.object(module.unreal,'MaterialInterface',Material,create=True):
            return module.load(path)
    def test_body_and_hand_renamed_to_default_number(self):
        for role in ['body','hand']:
            for suffix in ['01','_01']:
                target=self.base+'MI_Female01_'+role+suffix
                obj=Material(target+'.'+target.rsplit('/',1)[-1])
                self.assertIs(self.resolve(self.base+'MI_Female01_'+role,{target:obj}),obj)
    def test_object_path_and_exact_material_still_preferred(self):
        old=self.base+'MI_Female01_body';new=old+'01'
        obj=Material(old); replacement=Material(new)
        self.assertIs(self.resolve(old,{old:obj,new:replacement}),obj)
        self.assertIs(self.resolve(old+'.MI_Female01_body',{new:replacement}),replacement)
    def test_no_arbitrary_variant_or_wrong_type(self):
        old=self.base+'MI_Female01_body'
        self.assertIsNone(self.resolve(old,{old+'02':Material(old+'02')}))
        self.assertIsNone(self.resolve(old,{old+'01':object()}))
    def test_ambiguous_alias_does_not_choose(self):
        old=self.base+'MI_Female01_hand'
        self.assertIsNone(self.resolve(old,{old+'01':Material(old+'01'),old+'_01':Material(old+'_01')}))
    def test_other_character_and_numbered_names_do_not_fallback(self):
        for old in ['/Game/Monsters/Materials/MI_Female01_body',self.base+'MI_Male01_body',self.base+'MI_Female01_body02']:
            self.assertIsNone(self.resolve(old,{old+'01':Material(old+'01')}))

if __name__=='__main__': unittest.main()
