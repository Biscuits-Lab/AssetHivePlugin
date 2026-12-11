"""Content-exact sharing of NF prototypes. Placement and wind belong to each owner."""
import hashlib
import re
import json
from pathlib import Path
from collections import defaultdict


def has_authored_source_parts(variants):
    if not variants:
        return False
    for variant in variants:
        file=Path(variant['file']);report=file.with_name(file.stem+'_BindingReport.json')
        if not report.is_file() or not json.loads(report.read_text(encoding='utf-8-sig')).get('assembly_source_parts'):
            return False
    return True


def prototype_fingerprint(stage, prototype, material_paths):
    """Hash all authored geometry/UV/skin/section data after normalizing paths.

    Unknown external dependencies, time samples and non-identity ancestors are
    deliberately ineligible. Never infer equality from names or triangle counts.
    """
    from pxr import Usd, UsdGeom, Sdf, Gf
    source = stage.GetPrimAtPath(prototype)
    parent = source.GetParent()
    if parent and UsdGeom.XformCache().GetLocalToWorldTransform(parent) != Gf.Matrix4d(1):
        return None
    canonical = Usd.Stage.CreateInMemory()
    root = Sdf.Path('/Prototype')
    if not Sdf.CopySpec(stage.GetRootLayer(), prototype, canonical.GetRootLayer(), root):
        return None
    def target(path):
        # CopySpec already remaps internal relationships to the destination.
        if path.HasPrefix(root):
            return path
        if path.HasPrefix(prototype):
            return path.ReplacePrefix(prototype, root)
        if str(path) in material_paths:
            # Material identity is included without constructing an invalid USD path.
            return Sdf.Path('/Materials/M_' + hashlib.sha256(material_paths[str(path)].encode()).hexdigest())
        return None
    for prim in canonical.Traverse():
        if prim.HasAuthoredReferences() or prim.HasAuthoredPayloads() or prim.HasAuthoredInherits():
            return None
        for prop in prim.GetProperties():
            if isinstance(prop, Usd.Attribute):
                if prop.GetNumTimeSamples():
                    return None
                paths = prop.GetConnections()
                if paths:
                    mapped = [target(p) for p in paths]
                    if any(p is None for p in mapped):
                        return None
                    prop.SetConnections(mapped)
            elif isinstance(prop, Usd.Relationship):
                mapped = [target(p) for p in prop.GetTargets()]
                if any(p is None for p in mapped):
                    return None
                prop.SetTargets(mapped)
    return hashlib.sha256(canonical.GetRootLayer().ExportToString().encode()).hexdigest()


def source_plan(asset, material_layout):
    from pxr import Usd, UsdGeom, UsdSkel, UsdShade
    result = {}
    for variant in asset['naniteFoliage']['variants']:
        source = Usd.Stage.Open(variant['file'])
        stage = Usd.Stage.Open(source.Flatten())
        materials = {str(p.GetPath()): material_layout[m['key']]['material']
                     for p in stage.Traverse() if p.IsA(UsdShade.Material)
                     for m in variant['materials'] if m['name'] == p.GetName()}
        roots = sorted((p.GetPath() for p in stage.Traverse() if p.IsA(UsdSkel.Root)), key=str)
        base = 'Env_Foliage_' + variant['objectStem']
        by_prim = {}
        for prim in stage.Traverse():
            if not prim.IsA(UsdGeom.PointInstancer):
                continue
            for prototype in UsdGeom.PointInstancer(prim).GetPrototypesRel().GetTargets():
                # Only whole skeletal prototypes can be shared by this route.
                if prototype not in roots:
                    continue
                fingerprint = prototype_fingerprint(stage, prototype, materials)
                if not fingerprint:
                    continue
                relative = str(prototype.GetParentPath().ReplacePrefix(stage.GetDefaultPrim().GetPath(), '/' + base))
                prepared = relative + '/' + base + '_Part_' + str(roots.index(prototype) + 1).zfill(2)
                by_prim[prepared] = fingerprint
        result[variant['name']] = by_prim
    return result


def authored_source_parts(variant):
    """Optional authoring provenance preserves the source's prototype table."""
    from pxr import Usd,UsdSkel
    file=Path(variant['file']);report=file.with_name(file.stem+'_BindingReport.json')
    if not report.is_file():
        return {}
    entries=json.loads(report.read_text(encoding='utf-8-sig')).get('assembly_source_parts',[])
    if not entries:
        return {}
    stage=Usd.Stage.Open(str(file));roots=sorted((p.GetPath() for p in stage.Traverse() if p.IsA(UsdSkel.Root)),key=str)
    base='Env_Foliage_'+variant['objectStem'];out={}
    for entry in entries:
        prim=stage.GetPrimAtPath(entry['prototype'])
        if not prim or prim.GetPath() not in roots or not entry.get('source'):
            raise ValueError('Assembly 原部件映射无效')
        path=str(prim.GetParent().GetPath().ReplacePrefix(stage.GetDefaultPrim().GetPath(),'/'+base))+'/'+base+'_Part_'+str(roots.index(prim.GetPath())+1).zfill(2)
        if path in out:
            raise ValueError('Assembly 原部件映射重复')
        out[path]=str(entry['source'])
    return out


def share_imported_parts(asset, folder, meshes, material_layout, preserve_existing_bindings=False):
    """Share exact matches only among the explicitly imported variants.

    Live material overrides also participate in the key. No skeleton, physics
    or material outside those parts is replaced. Return obsolete candidates;
    removal is performed only after saved-reference checks by the caller.
    """
    import unreal as ue
    plan = source_plan(asset, material_layout)
    from zion_assethive_nanite_foliage import plant_identifier
    identifier = plant_identifier(asset)
    groups = defaultdict(list)
    source_for_key = {}
    records = []
    for variant, mesh in meshes:
        sources = authored_source_parts(variant)
        data = mesh.get_editor_property('nanite_settings').get_editor_property('nanite_assembly_data')
        for index, part in enumerate(data.get_editor_property('parts')):
            obj = ue.load_asset(part.get_editor_property('mesh_object_path').export_text())
            if not isinstance(obj, ue.SkeletalMesh):
                continue
            userdata = next((x for x in obj.get_editor_property('asset_user_data')
                             if x and x.get_class().get_name() == 'UsdMeshAssetUserData'), None)
            if not userdata:
                continue
            primpaths = [str(p) for p in userdata.get_editor_property('prim_paths')]
            matches = {key for prim, key in plan[variant['name']].items()
                       if any(p == prim or p.startswith(prim + '/') for p in primpaths)}
            if len(matches) != 1:
                continue
            origins={origin for prim,origin in sources.items() if any(p == prim or p.startswith(prim+'/') for p in primpaths)}
            if len(origins)>1:
                raise RuntimeError('Assembly 原部件归属不唯一')
            origin=next(iter(origins),'')
            if preserve_existing_bindings and origin:
                suffix=re.sub(r'[^\w]','_',re.sub(r'^(?:SKM|SK|SM)_','',origin.rsplit('/',1)[-1].split('.')[0]))
                previous=ue.load_asset(folder+'/Assembly/SK_Env_Foliage_'+identifier+'_Part_'+suffix)
                if isinstance(previous,ue.SkeletalMesh):
                    slots=list(previous.get_editor_property('materials'))
                    if len(slots)==len(obj.get_editor_property('materials')):
                        obj.set_editor_property('materials',slots)
            binding = tuple((str(s.material_slot_name), s.material_interface.get_path_name() if s.material_interface else '')
                            for s in obj.get_editor_property('materials'))
            # Native build options and explicit material overrides must agree too.
            settings = obj.get_editor_property('nanite_settings').export_text()
            key = hashlib.sha256(repr((origin, next(iter(matches)), binding, settings)).encode()).hexdigest()
            source_for_key[key]=origin
            groups[key].append((variant['name'], mesh, index, obj))
    replacements = {}; moved = []; obsolete = []; publish_plans = []
    before_parts = {}
    for variant, mesh in meshes:
        before_parts[variant['name']] = [p.get_editor_property('mesh_object_path').export_text()
            for p in mesh.get_editor_property('nanite_settings').get_editor_property('nanite_assembly_data').get_editor_property('parts')]
    for key, uses in sorted(groups.items()):
        origin=source_for_key[key]
        if len({v for v, _, _, _ in uses}) < 2 and not origin:
            continue
        if origin and sum(value==origin for value in source_for_key.values())>1:
            # Different live overrides or converted data for one source must
            # stay separate, never invent a second canonical source prototype.
            continue
        canonical = uses[0][3]
        suffix=re.sub(r'^(?:SKM|SK|SM)_','',origin.rsplit('/',1)[-1].split('.')[0]) if origin else key[:16]
        suffix=re.sub(r'[^\w]','_',suffix)
        name = 'SK_Env_Foliage_' + identifier + '_Part_' + suffix
        target = folder + '/Assembly/' + name
        # Stable target may exist from an earlier mesh export. It is replaced by
        # the newly imported canonical only via the existing native publish path.
        plans = [(canonical, target)]
        skeleton = canonical.get_editor_property('skeleton')
        physics = canonical.get_editor_property('physics_asset')
        if skeleton:
            plans.append((skeleton, folder + '/Skel/SKEL_' + name[3:]))
        if physics:
            plans.append((physics, folder + '/PhyAssets/PHYS_' + name[3:]))
        publish_plans.extend(plans)
        for owner, mesh, index, obj in uses:
            replacements[(mesh.get_path_name(), index)] = canonical
            if obj != canonical and obj not in obsolete:
                obsolete.extend([obj, obj.get_editor_property('skeleton'), obj.get_editor_property('physics_asset')])
        records.append({'key':key,'source':origin,'canonicalBefore':canonical.get_path_name(),'path':target + '.' + name,'variants':sorted({v for v,_,_,_ in uses}), 'uses':len(uses)})
    obsolete_paths = [obj.get_path_name().split('.')[0] for obj in dict.fromkeys(obsolete)
                      if obj and obj not in {p[0] for p in publish_plans}]
    if publish_plans:
        from zion_assethive_nanite_foliage import publish_assets
        unique = {}
        for obj, path in publish_plans:
            if obj in unique and unique[obj] != path:
                raise RuntimeError('Assembly 骨架/物理资产跨多个原型共享，不能单独迁移')
            unique[obj] = path
        moved = publish_assets(list(unique.items()))
        from zion_assethive_nanite_foliage import save_asset
        for obj in moved:
            save_asset(obj)
    for _, mesh in meshes:
        settings = mesh.get_editor_property('nanite_settings').copy()
        assembly = settings.get_editor_property('nanite_assembly_data')
        parts = list(assembly.get_editor_property('parts')); paths = {}
        for index, part in enumerate(parts):
            replacement = replacements.get((mesh.get_path_name(), index))
            if replacement and part.get_editor_property('mesh_object_path').export_text() != replacement.get_path_name():
                paths[part.get_editor_property('mesh_object_path').export_text()] = replacement.get_path_name()
        if paths:
            # UE exposes Parts as read-only. Round-trip the detached native
            # struct, replacing only exact MeshObjectPath tokens, then assign
            # the settings once. Nodes, remaps and all build options survive.
            text = settings.export_text()
            updated = re.sub(r'MeshObjectPath="([^"]+)"', lambda m:'MeshObjectPath="'+paths.get(m[1],m[1])+'"',text)
            if updated == text or not settings.import_text(updated):
                raise RuntimeError('无法重建 Assembly 部件引用')
            mesh.set_editor_property('nanite_settings', settings)
    after_parts = {variant['name']: [p.get_editor_property('mesh_object_path').export_text()
        for p in mesh.get_editor_property('nanite_settings').get_editor_property('nanite_assembly_data').get_editor_property('parts')]
        for variant, mesh in meshes}
    return {'groups':records,'beforeParts':before_parts,'afterParts':after_parts,'objects':moved,'obsolete':obsolete_paths}


def cleanup_obsolete_parts(objects, folder):
    """Remove only our unreferenced duplicate packages; preserve outside users."""
    import unreal as ue
    registry = ue.AssetRegistryHelpers.get_asset_registry()
    options = ue.AssetRegistryDependencyOptions(include_hard_package_references=True, include_soft_package_references=True)
    pending = {p for obj in objects if (p := obj if isinstance(obj,str) else obj.get_path_name().split('.')[0]).startswith(folder.rstrip('/') + '/')}
    eligible = set(pending)
    while True:
        blocked = {p for p in eligible if {str(r) for r in (registry.get_referencers(p, options) or [])} - eligible - {p}}
        if not blocked:
            break
        eligible -= blocked
    # Resolve fresh wrappers only after rename/save GC has completed. A single
    # native batch also handles mesh/physics preview-reference cycles without
    # invalidating wrappers needed by subsequent per-object delete calls.
    loaded = []
    for package in sorted(eligible):
        obj=ue.load_asset(package)
        if obj and obj.get_path_name().split('.')[0]==package:
            loaded.append(obj)
        elif obj:
            eligible.remove(package)
    if loaded and not ue.EditorAssetLibrary.delete_loaded_assets(loaded):
        raise RuntimeError('无法清理已无外部引用的重复 Assembly 部件')
    return {'removed':sorted(eligible),'retained':sorted(pending-eligible)}


def schedule_obsolete_cleanup(paths, folder):
    """Delete after the importer has released USD/Python object wrappers.

    Headless batch callers consume the returned path list in their next cold
    process; never force-delete while import frames still own child userdata.
    """
    import unreal as ue
    paths=tuple(paths)
    if not paths:
        return
    if '-run=' in ue.SystemLibrary.get_command_line().lower():
        ue.log('Nanite Foliage: duplicate cleanup deferred to cold validation: '+str(len(paths)))
        return
    state={}
    def cleanup(_delta):
        ue.unregister_slate_post_tick_callback(state['handle'])
        try:
            cleanup_obsolete_parts(paths,folder)
        except Exception as error:
            ue.log_warning('Nanite Foliage: shared parts saved; duplicate cleanup retained: '+str(error))
    state['handle']=ue.register_slate_post_tick_callback(cleanup)
