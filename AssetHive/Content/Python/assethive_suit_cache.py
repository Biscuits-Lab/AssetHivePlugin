"""Bounded editor-session caches shared by isolated runpy jobs.

Only keep file digests and serialized FBX bone lists. Never retain a UObject,
project association, import decision, or cloth inspection result between jobs.
"""

import hashlib
import json
import os
import re


source_hashes = {}
skeleton_source_bones = {}


def desktop_texture_hashes(path, expected, stat):
    # Only read local, file-backed evidence. A caller-provided MD5 is not
    # proof. A different path, file identity, version or machine falls back.
    root = os.environ.get('ASSETHIVE_CHARACTER_INSPECTION_CACHE')
    if not root and os.name == 'nt' and os.environ.get('LOCALAPPDATA'):
        root = os.path.join(os.environ['LOCALAPPDATA'], 'AssetHive', 'CharacterInspection', 'v3')
    if not root or not stat.st_ino or not re.fullmatch('[a-f0-9]{64}', expected or ''):
        return None
    filename = 'file-' + hashlib.sha256(path.encode('utf8')).hexdigest() + '.json'
    try:
        with open(os.path.join(root, filename), encoding='utf8') as stream:
            data = json.load(stream)
        saved, proof = data['value'], data['texture']
        if saved['sourcePath'] != path or saved['sourceHash'] != expected:
            return None
        born = getattr(stat, 'st_birthtime_ns', stat.st_ctime_ns)
        if proof['stamp'] != list(map(str, (stat.st_size, stat.st_ino, born, stat.st_mtime_ns))):
            return None
        if re.fullmatch('[a-f0-9]{32}', proof['md5']):
            return expected, proof['md5']
    except (OSError, KeyError, ValueError, TypeError):
        pass
    return None
