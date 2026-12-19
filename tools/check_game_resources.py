#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check project paths and ZIP members, optionally against installed file digests."""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess
import zipfile

from vanilla_assets import REPO, find_client_jar, safe_asset_rel


def installed_digests(jar):
    profile = jar.with_suffix('.json')
    index = json.loads(profile.read_bytes())['assetIndex']
    if not safe_asset_rel(index['id']) or '/' in index['id']:
        raise ValueError('Invalid index ID')
    index_file = jar.parents[2] / 'assets' / 'indexes' / (index['id'] + '.json')
    raw = index_file.read_bytes()
    if hashlib.sha1(raw).hexdigest() != index['sha1']:
        raise ValueError('Asset index disagrees with installed profile')
    digests = {obj['hash'] for obj in json.loads(raw)['objects'].values()}
    for source in (jar, profile, index_file):
        digests.add(hashlib.sha1(source.read_bytes()).hexdigest())
    with zipfile.ZipFile(jar) as archive:
        for item in archive.infolist():
            if item.file_size:
                digests.add(hashlib.sha1(archive.read(item)).hexdigest())
    return digests


def reserved(name):
    path = '/' + '/'.join(x for x in name.lower().replace(chr(92), '/').split('/') if x and x != '.')
    return path.endswith(('.jar', '.class')) or any(prefix in path for prefix in (
        '/assets/minecraft/', '/data/minecraft/', '/assets/objects/', '/assets/indexes/'))


# A whole-file digest cannot detect game layouts converted to C++ initializers.
LAYOUT_ARRAY = re.compile(rb"\b(?:WgPieceBlock|WgPieceJigsaw|WgFossilBlock)\s+\w+\s*\["
                          rb"|\bkWgPiecePaletteStates\s*\[")


def inspect_file(path, label, digests):
    if reserved(label):
        yield label
        return
    if label.startswith('src/world/') and label.endswith(('.h', '.cpp')):
        if LAYOUT_ARRAY.search(path.read_bytes()):
            yield label
            return
    with path.open('rb') as stream:
        magic = stream.read(4)
        if digests:
            stream.seek(0)
            digest = hashlib.sha1()
            for chunk in iter(lambda: stream.read(1024 * 1024), b''):
                digest.update(chunk)
            if digest.hexdigest() in digests:
                yield label
                return
    if magic == b'PK\x03\x04':
        with zipfile.ZipFile(path) as archive:
            for member in archive.infolist():
                if member.is_dir():
                    continue
                if reserved(member.filename) or (digests and hashlib.sha1(archive.read(member)).hexdigest() in digests):
                    yield f'{label}!{member.filename}'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', action='append', default=[],
                        help='also compare with this installed version, repeatable')
    parser.add_argument('--bundle', type=Path,
                        help='also inspect a packaged app, including ignored distribution files')
    args = parser.parse_args()
    digests = set()
    for version in args.version:
        jar = find_client_jar(version=version)
        if not jar:
            parser.error(f'Missing installation for {version}')
        digests.update(installed_digests(jar))
    names = subprocess.check_output(['git', 'ls-files', '-z', '--cached', '--others',
                                     '--exclude-standard'], cwd=REPO).split(b'\0')
    count = 0
    problems = []
    for name in filter(None, names):
        label = os.fsdecode(name)
        path = REPO / label
        if path.is_file() and not path.is_symlink():
            count += 1
            problems.extend(inspect_file(path, label, digests))
    print(f'Checked {count} project files against reserved paths and {len(digests)} installed digests.')
    if args.bundle is not None:
        if args.bundle.is_symlink() or not (args.bundle / 'Contents' / 'Info.plist').is_file():
            parser.error('Expected a local macOS .app directory')
        count = 0
        for path in args.bundle.rglob('*'):
            label = path.relative_to(args.bundle).as_posix()
            if path.is_symlink():
                problems.append(f'{label} (unexpected link)')
            elif path.is_file():
                count += 1
                problems.extend(inspect_file(path, label, digests))
        print(f'Checked {count} packaged files in {args.bundle}.')
    for label in problems:
        print(f'Review possible game resource: {label}')
    return int(bool(problems))


if __name__ == '__main__':
    raise SystemExit(main())
