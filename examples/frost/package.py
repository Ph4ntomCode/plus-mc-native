#!/usr/bin/env python3
"""Build a host-specific Frost package using a new disposable demo signing key."""
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def package(cli, module, output):
    def run(*args):
        return subprocess.check_output([cli, *args], text=True).strip()

    host = run('host')
    output.mkdir(parents=True, exist_ok=True)
    archive = output / 'frost.pmcmod'
    public = output / 'frost.pub.pem'
    client = output / 'frost.pmcpack'
    if archive.exists() or public.exists() or client.exists():
        raise FileExistsError('Choose a fresh output directory to preserve the previous key and archive')
    with tempfile.TemporaryDirectory(prefix='frost-demo-') as tmp:
        root = Path(tmp)
        stage = root / 'stage'
        library = f'server/{host}/frost'
        target = library + module.suffix
        (stage / target).parent.mkdir(parents=True)
        shutil.copyfile(module, stage / target)
        manifest = Path(__file__).with_name('+mc-plugin.toml').read_text(encoding='utf-8')
        (stage / '+mc-plugin.toml').write_text(manifest.replace(
            'library = "frost"', f'library = "{library}"'), encoding='utf-8')
        metadata = {'schema': 2, 'id': 'org.plusmc.example.frost', 'name': 'Frost',
                    'version': '1.0.0', 'server': {'api': '>=1 <2', 'engine': '>=0.1.0 <1',
                    'targets': {host: {'module': target}}}}
        (stage / 'mod.json').write_text(json.dumps(metadata, indent=2) + '\n', encoding='utf-8')
        key = root / 'demo.pem'
        run('keygen', '--private', key, '--public', root / public.name)
        run('pack', '--dir', stage, '--out', root / archive.name, '--key', key)
        result = run('verify', root / archive.name, '--key', root / public.name)
        if 'status: ready' not in result or 'signature: signed' not in result:
            raise RuntimeError(result)
        run('client-pack', root / archive.name, '--key', root / public.name, '--out', root / client.name)
        run('verify', root / client.name, '--client', '--key', root / public.name)
        shutil.copyfile(root / client.name, client)
        shutil.copyfile(root / archive.name, archive)
        shutil.copyfile(root / public.name, public)
        print(result)


if __name__ == '__main__':
    if len(sys.argv) != 4:
        raise SystemExit('usage: package.py <plusmc-mod> <frost-module> <output-directory>')
    package(*(Path(arg).resolve() for arg in sys.argv[1:]))
