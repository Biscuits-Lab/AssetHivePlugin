"""Project-local USD sources. Never edit or reimport the artist's assets."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import tempfile

from assethive_sk_inventory import read_mesh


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


def run(job, api):
    suits = job.get('suits', [])
    if len(suits) != 1 or len(suits[0].get('entries', [])) != 1:
        raise RuntimeError('请选择一个 SK 发送布料源')
    entry = suits[0]['entries'][0]
    key, asset_id = entry['key'], suits[0]['assetId']
    path = entry.get('path') or ''
    if not re.fullmatch(r'/Game/(?:[^/.:\\]+/)*[^/.:\\]+(?:\.[^/.:\\]+)?', path):
        raise RuntimeError('缺少已关联的 UE SK')
    obj = api.EAL.load_asset(path)
    if not isinstance(obj, api.unreal.SkeletalMesh):
        raise RuntimeError('请先发送或关联骨骼模型')
    actual = obj.get_path_name()
    package = actual.split('.')[0]
    previous = str(api.EAL.get_metadata_tag(obj, api.KEY) or '')
    if (path.lower() not in (package.lower(), actual.lower()) or (previous and previous != key)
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
    dest, reused = stage(saved, package, sources)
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
            row.update(ca=binding['ca'], phys=binding.get('phys'), state=state,
                       sections=[s['index'] for s in report['levels'][0]['sections'] if s.get('guid') == binding['guid']])
        files.append(row)
    result = dict(assetId=asset_id, key=key, path=actual, revision=entry['revision'], files=files, directory=dest.name)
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
