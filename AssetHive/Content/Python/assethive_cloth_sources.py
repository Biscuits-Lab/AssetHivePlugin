"""Versioned cloth sources and explicit project-pipeline apply for one linked SK."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import tempfile

from assethive_sk_inventory import read_mesh, read_sim_only


def file_hash(path, algorithm='sha256'):
    digest = hashlib.new(algorithm)
    with open(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def stage(saved, package, files):
    # Same UTF-8 package digest as the editor's SK context menu.
    folder = saved / 'AssetHive' / 'Cloth' / hashlib.md5(package.encode('utf8')).hexdigest()
    if not folder.resolve().is_relative_to(saved.resolve()):
        raise RuntimeError('布料源目录超出当前工程')
    folder.mkdir(exist_ok=True, parents=True)
    identity = sorted((f['name'], f['sha256']) for f in files)
    stamp = hashlib.sha256(json.dumps(identity).encode()).hexdigest()[:24]
    target = folder / stamp
    if not target.resolve().is_relative_to(folder.resolve()):
        raise RuntimeError('无效的布料源目录')
    reused = target.is_dir()
    if not reused:
        temp = Path(tempfile.mkdtemp(dir=folder))
        try:
            for item in files:
                dst = temp / item['name']
                shutil.copyfile(item['source'], dst)
                if file_hash(dst) != item['sha256']:
                    raise RuntimeError('布料源在发送时发生变化，请重试')
            os.rename(temp, target)
        finally:
            if temp.exists():
                shutil.rmtree(temp)
    for item in files:
        if file_hash(target / item['name']) != item['sha256']:
            raise RuntimeError('本地同版本布料源有修改，已保留 · ' + item['name'])
    return target, reused


def collision_package(base, name, sk, exists):
    body, _, part = name[3:].rpartition('_')
    subject, _, slot = sk[3:].rpartition('_')
    has_slot = subject and slot.casefold() in ('upbody', 'downbody', 'arm', 'head', 'hair')
    if not body:
        body = subject if has_slot else sk.removeprefix('SK_')
    folder = base + '/Collision/PHYS_'
    path = folder + body + '_Cloth_' + part
    # Some deliveries include the SK slot in the CA name only. Always
    # prefer an existing exact match before using that shorter convention.
    if has_slot and not exists(path):
        if body.casefold() == sk[3:].casefold():
            return folder + subject + '_Cloth_' + part
        if name[3:].casefold() == sk[3:].casefold() and exists(folder + subject + '_Cloth'):
            return folder + subject + '_Cloth'
    return path


def apply_sources(obj, report, dest, sources, points, api, previous=None, save_model=None):
    package = obj.get_path_name().split('.')[0]
    parent = package.rsplit('/', 1)[0]
    base = (parent.rsplit('/', 1)[0] if parent.lower().endswith('/skeletalmesh') else parent) + '/ClothSim'
    rows = []
    for item in sources:
        source = dest / item['name']
        name = source.stem
        info = read_sim_only(str(source))
        matches = [b['ca'].split('.')[0] for b in report['bindings']
                   if (b.get('ca') or '').split('/')[-1].split('.')[0].lower() == name.lower()]
        if len(matches) > 1:
            raise RuntimeError('多个同名 CA，已保留原关联 · ' + name)
        target = matches[0] if matches else base + '/' + name
        phys = collision_package(base, name, obj.get_name(), api.EAL.does_asset_exist)
        rows.append(dict(package=target, source=str(source), md5=info['md5'], phys=phys,
                         active=[key for key, value in info['sets'].items() if value['active']]))
    request = dict(files=rows, pointFile=str(dest / points['name']) if points else '',
                   partOfMeshImport=save_model is not None)
    library = api.unreal.AssetHiveModelCatalogLibrary
    result = json.loads(library.process_character_cloth(obj, json.dumps(request)))
    if result.get('error'):
        raise RuntimeError(result['error'])
    after = read_mesh(obj, library)
    # Check all pre-existing bindings, including other CAs and higher LODs.
    def assignments(mesh):
        return {(level['index'], section['index']): (section['guid'], section.get('clothLod'))
                for level in mesh['levels'] for section in level['sections'] if section.get('guid')}
    before = previous or report
    if not assignments(before).items() <= assignments(after).items():
        raise RuntimeError('原有分区绑定发生变化，未保存')
    links = {(b['guid'], b.get('ca')): b.get('phys') for b in after['bindings']}
    physics = result.get('physicsStates', {})
    for binding in before['bindings']:
        key = binding['guid'], binding.get('ca')
        allow_fill = (not binding.get('phys') and physics.get((key[1] or '').split('.')[0]) in ('created', 'linked'))
        if key not in links or (not allow_fill and links[key] != binding.get('phys')):
            raise RuntimeError('原有 CA 或碰撞关联发生变化，未保存')
    new_physics = {}
    save = []
    for row in rows:
        target = row['package']
        state = result['states'].get(target)
        bindings = [b for b in after['bindings'] if (b.get('ca') or '').split('.')[0] == target]
        if state not in ('created', 'updated', 'bound', 'same') or len(bindings) != 1:
            raise RuntimeError('没有得到唯一的 CA 绑定 · ' + target)
        binding = bindings[0]
        sections = [s for s in after['levels'][0]['sections'] if s.get('guid') == binding['guid']]
        if (not binding.get('sim0') or not sections or binding.get('sourceMd5', '').lower() != row['md5']
                or any(not s['vertices'] or s['vertices'] != s['mappingCount'] for s in sections)):
            raise RuntimeError('CA 源版本、模拟数据或分区映射不完整 · ' + target)
        collision = physics.get(target)
        if state == 'created' and not binding.get('phys'):
            raise RuntimeError('新 CA 未关联 PHYS，请检查项目布料模板和插件版本 · ' + target)
        if collision in ('created', 'linked'):
            if (binding.get('phys') or '').split('.')[0] != row['phys']:
                raise RuntimeError('布料碰撞资产与绑定不一致，未保存 · ' + target)
            if collision == 'created':
                new_physics[row['phys']] = api.EAL.load_asset(row['phys'])
        if state in ('created', 'updated') or collision in ('created', 'linked'):
            save.append(api.EAL.load_asset(target))
    if result['changed'] and not save_model:
        save.append(obj)
    # A saved CA must never reference an unsaved, newly generated PHYS.
    for asset in [*new_physics.values(), *save]:
        if not asset or not api.EAL.save_loaded_asset(asset, only_if_is_dirty=False):
            raise RuntimeError('布料未完整保存，请检查 P4 写入状态 · ' + str(asset))
    if save_model:
        save_model(obj)
    dirty = {p.get_name() for p in api.unreal.EditorLoadingAndSavingUtils.get_dirty_content_packages()}
    if dirty.intersection([package, *new_physics] + [row['package'] for row in rows]):
        raise RuntimeError('SK、CA 或新建 PHYS 仍有未保存的编辑，请保存后重试')
    return after, result


def run(job, api, model=None, previous_report=None, save_model=None):
    suits = job.get('suits', [])
    if len(suits) != 1 or len(suits[0].get('entries', [])) != 1:
        raise RuntimeError('请选择一个 SK 发送布料源')
    entry = suits[0]['entries'][0]
    key, asset_id = entry['key'], suits[0]['assetId']
    path = entry.get('path') or ''
    if not re.fullmatch(r'/Game/(?:[^/.:\\]+/)*[^/.:\\]+(?:\.[^/.:\\]+)?', path):
        raise RuntimeError('缺少已关联的 UE SK')
    obj = model if model is not None else api.EAL.load_asset(path)
    if not isinstance(obj, api.unreal.SkeletalMesh):
        raise RuntimeError('请先发送或关联骨骼模型')
    actual = obj.get_path_name()
    package = actual.split('.')[0]
    previous = str(api.EAL.get_metadata_tag(obj, api.KEY) or '')
    if (path.lower() not in (package.lower(), actual.lower()) or (model is None and previous and previous != key)
            or not key.startswith(asset_id + ':') or (not previous and obj.get_name().lower() != entry['sk'].lower())):
        raise RuntimeError('UE 目标已变化，请刷新 SK 关联')
    sources = entry['sources']
    seen = set()
    if not sources:
        raise RuntimeError('未选择布料源')
    for item in sources:
        name = item['name']
        source = Path(item['source'])
        if (not re.fullmatch(r'CA_[a-z0-9_]+\.usd[ac]?', name, re.I | re.ASCII)
                or not source.is_absolute() or name != source.name or source.stem.lower() in seen
                or not re.fullmatch(r'[a-f0-9]{64}', item['sha256'])):
            raise RuntimeError('布料命名、格式或来源无效 · ' + name)
        seen.add(source.stem.lower())
    report = read_mesh(obj, api.unreal.AssetHiveModelCatalogLibrary)
    saved = Path(api.unreal.Paths.convert_relative_path_to_full(api.unreal.Paths.project_saved_dir()))
    points = entry.get('pointSource') if job.get('autoBind') else None
    if points:
        source = Path(points['source'])
        if (not source.is_absolute() or points['name'] != source.name or source.name.lower() != entry['sk'].lower() + '.fbx'
                or not re.fullmatch(r'[a-f0-9]{64}', points['sha256'])):
            raise RuntimeError('需要对应 SK 的配套标记 FBX')
    dest, reused = stage(saved, package, sources + ([points] if points else []))
    applied = {}
    if job.get('autoBind'):
        report, applied = apply_sources(obj, report, dest, sources, points, api, previous_report, save_model)
    files = []
    for item in sources:
        name = item['name']
        matches = [b for b in report['bindings']
                   if (b.get('ca') or '').split('/')[-1].split('.')[0].lower() == Path(name).stem.lower()]
        row = dict(name=name, sha256=item['sha256'], state='ambiguous' if matches else 'unlinked')
        if len(matches) == 1:
            binding = matches[0]
            md5 = binding.get('sourceMd5')
            state = 'linked' if not md5 else ('same' if md5.lower() == file_hash(dest / name, 'md5') else 'different')
            row.update(ca=binding['ca'], phys=binding.get('phys'),
                       physicsState=applied.get('physicsStates', {}).get(binding['ca'].split('.')[0]),
                       state=applied.get('states', {}).get(binding['ca'].split('.')[0], state),
                       sections=[s['index'] for s in report['levels'][0]['sections'] if s.get('guid') == binding['guid']])
        files.append(row)
    result = dict(assetId=asset_id, key=key, path=actual, revision=entry['revision'], files=files, directory=dest.name)
    if applied:
        result.update(applied=True, recovered=applied['recovered'], pointSource=points['name'] if points else '')
    # Publish only a complete manifest, leaving previous immutable snapshots readable.
    snapshot = json.dumps(result, ensure_ascii=False, indent=2).encode('utf8')
    manifest = dest.parent / 'current.json'
    if not manifest.is_file() or manifest.read_bytes() != snapshot:
        with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as stream:
            stream.write(snapshot)
        try:
            os.replace(stream.name, manifest)
        finally:
            Path(stream.name).unlink(missing_ok=True)
    api.unreal.log('AssetHive · ' + obj.get_name() + ' · ' + ', '.join(f['name'] for f in files))
    return {'entries': [dict(result, reused=reused, directory=str(dest))]}
