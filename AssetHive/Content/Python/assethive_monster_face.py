"""Plan local monster materials without editing the character library."""
import hashlib
import json
import re

EYE = '/Game/MaterialLibrary/Character/Common/M_Char_EyeBall'
PUBLIC_EYE = '/Game/MaterialLibrary/Character/MI_Eye/MI_Char_Eye_CustomIris'
PUBLIC_EYES = {PUBLIC_EYE, '/Game/MaterialLibrary/Character/MI_Eye/MI_Char_LacriMIalfluid',
               '/Game/MaterialLibrary/Character/MI_Eye/MI_Char_EyeOcclusion'}
SKIN = '/Game/MaterialLibrary/Character/Common/M_Char_Monster_skin'
EYE_PARAMETERS = {'D': 'iris_c', 'N': 'iris_N', 'ScleraD': 'sclera_D', 'ScleraN': 'sclera_N',
                  'Reflection': 'EnvReflection_Tex'}


def _public_oral(path):
    match = re.fullmatch(r'/Game/Characters/Hero/Asset_PJZ/(?P<gender>Male|Female)_01/Mesh/SK_(?P=gender)01/Materials/MI_(?P=gender)01_oral',
                         path.split('.')[0], re.I)
    return match[1].capitalize() + '01' if match else ''


def implicit_slots(entry):
    # Older desktop builds also put auto-matched public eyes in explicitSlots.
    # An actual artist choice has its own exclusion and must stay explicit.
    if entry.get('config', {}).get('family') not in ('monster', 'npc'):
        return set()
    result = set()
    for slot in set(entry.get('sharedMaterialSlots', [])) - set(entry.get('publicMaterialExclusions', [])):
        path = entry.get('externalMaterials', {}).get(slot, '')
        if path.split('.')[0] in PUBLIC_EYES or (
                entry['config']['family'] == 'monster' and _public_oral(path)):
            result.add(slot)
    return result


def was_default(saved, slot, current):
    return (slot in saved.get('sharedMaterialSlots', []) and slot not in saved.get('publicMaterialExclusions', [])
            and (current.split('.')[0] in PUBLIC_EYES or bool(_public_oral(current))))


def _resources(owner, root, body):
    subject = root.rsplit('/', 1)[-1] + ('_' + body + '_Oral' if body else '_EyeBall')
    key = owner + ':face:' + (body.lower() + 'oral' if body else 'eyeball')
    config = {'version': 1, 'family': 'monster', 'virtualTexture': True}
    material = {'kind': 'material', 'name': 'MI_' + subject, 'key': key + ':material',
                'targetPath': root + '/Mesh/Material/MI_' + subject, 'textures': {},
                'config': dict(config, materialRole='monsterEye', parentPath=EYE)}
    if body:
        # Public oral masks are sRGB. The skin shader requires linear VT masks.
        mask = 'T_' + subject + '_ORM'
        yield {'kind': 'texture', 'name': mask, 'key': key + ':texture', 'channel': 'ORM',
               'targetPath': root + '/Mesh/Texture/' + mask, 'config': dict(config, monsterOralBody=body)}
        material['textures']['ORM'] = key + ':texture'
        material['config'] = dict(config, monsterOralBody=body, materialRole='monsterSkin',
                                  useOpacityMasked=False, parentPath=SKIN)
    yield material


def prepare(suit, saved_entry):
    """Resolve only automatic defaults after verifying live rig and static bindings."""
    additions = {}
    for mesh in suit['entries']:
        if (mesh.get('kind') not in ('staticMesh', 'skeletalMesh')
                or mesh.get('config', {}).get('family') != 'monster'
                or mesh.get('materialSourceMode', mesh['config'].get('materialMode', 'formal')) != 'formal'):
            continue
        root, sep, branch = mesh['targetPath'].rpartition('/Mesh/')
        if not sep or not branch.startswith(('SkeletalMesh/', 'StaticMesh/')):
            continue
        for slot in sorted(implicit_slots(mesh)):
            path = mesh['externalMaterials'][slot].split('.')[0]
            body = _public_oral(path)
            if not body and path != PUBLIC_EYE:
                continue
            if any(rule['from'].split('.')[0].lower() == path.lower() for rule in mesh.get('publicMaterialRules', [])):
                continue
            saved = saved_entry(mesh['key'], mesh['targetPath']) or {}
            current = saved.get('externalMaterials', {}).get(slot)
            if (current and saved.get('materialSourceMode', saved.get('config', {}).get('materialMode', 'formal')) == 'formal'
                    and not was_default(saved, slot, current)):
                mesh['externalMaterials'][slot] = current
                continue
            resources = list(_resources(suit['assetId'], root, body))
            for item in resources:
                item['fingerprint'] = hashlib.sha256(json.dumps(item, sort_keys=True).encode()).hexdigest()
                additions[item['key']] = item
            material = resources[-1]
            mesh['externalMaterials'].pop(slot)
            mesh.setdefault('materials', {})[slot] = material['key']
            for binding in mesh.get('materialBindings', []):
                if binding['slot'] == slot:
                    binding.update(origin='library', path=material['targetPath'])
    return list(additions.values())


def oral_map(entry, channel, api):
    body = entry['config']['monsterOralBody']
    if body not in ('Male01', 'Female01') or entry['config'].get('family') != 'monster':
        raise RuntimeError('无效的怪物口腔材质来源')
    path = f'/Game/Characters/Hero/Asset_PJZ/{body[:-2]}_01/Mesh/SK_{body}/Textures/T_{body}_oral_{channel}'
    texture = api.load(path)
    if not isinstance(texture, api.unreal.Texture2D) or not texture.get_editor_property('virtual_texture_streaming'):
        raise RuntimeError('请同步口腔虚拟贴图 ' + path)
    return texture


def default_maps(parent, entry, api):
    config = entry['config']
    if config.get('materialRole') == 'monsterEye':
        if config.get('family') != 'monster' or api.template_source(entry) != EYE or not isinstance(parent, api.unreal.Material):
            raise RuntimeError('请检查怪物眼球母材质 ' + EYE)
        names = {str(name) for name in api.MEL.get_texture_parameter_names(parent)}
        if set(entry['textures']) - EYE_PARAMETERS.keys():
            raise RuntimeError('眼球贴图通道与母材质不匹配')
        maps = {}
        for channel, param in EYE_PARAMETERS.items():
            if param not in names:
                raise RuntimeError('眼球母材质缺少参数 ' + param)
            if channel not in entry['textures']:
                maps[channel] = api.MEL.get_material_default_texture_parameter_value(parent, param)
                if not maps[channel]:
                    raise RuntimeError('眼球母材质缺少默认贴图 ' + param)
        return maps
    if config.get('monsterOralBody'):
        if (config.get('materialRole') != 'monsterSkin' or set(entry['textures']) != {'ORM'}
                or not {'Diffuse_VT', 'Normal_VT', 'ORM_VT'}.issubset(map(str, api.MEL.get_texture_parameter_names(parent)))):
            raise RuntimeError('请检查怪物口腔母材质与贴图')
        return {channel: oral_map(entry, channel, api) for channel in ('D', 'N')}
    return {}
