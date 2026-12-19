#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the distributed Frost package through the launcher and client."""
import zipfile
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tests'))
import launcher_flows_test as flows


def main():
    server, launcher, client, distribution = (Path(x).resolve() for x in sys.argv[1:])
    package = distribution / 'frost.pmcmod'
    key = distribution / 'frost.pub.pem'
    exported = distribution / 'frost.pmcpack'
    revision = flows.sha256(exported)
    with zipfile.ZipFile(package) as full, zipfile.ZipFile(exported) as pack:
        assert pack.namelist() == ['mod.json', 'mod.sig']
        assert all(pack.read(name) == full.read(name) for name in pack.namelist())
    with tempfile.TemporaryDirectory(prefix='plusmc-frost-install-') as folder:
        root = Path(folder)
        cache = root / 'player profiles'
        http, url = flows.publish(root, exported, 'frost')
        try:
            mods = flows.mods_for(root, package, 'frost')
            proc, log = flows.start(server, root, 'frost', mods, key, url, 0, required=True)
            try:
                port = flows.wait_listening(proc, log)
                assert 'plugins: enabled frost' in log.read_text(errors='replace')
                flows.CountingHandler.requests.clear()
                probe = flows.launch(launcher, port, cache, '--inspect', '--json')
                assert probe.returncode == 0, probe
                offer = json.loads(probe.stdout)
                assert offer['required'] and offer['revision'] == revision, offer
                assert offer['packs'] == [dict(id='org.plusmc.example.frost', version='1.0.0',
                                               size=exported.stat().st_size, sha256=revision)], offer
                assert not flows.CountingHandler.requests and flows.active(cache, port) is None
                profile = flows.profile_path(cache, port) / revision
                sessions = []
                for _ in range(2):
                    result = flows.launch(launcher, port, cache, '--accept', '--key', str(key),
                                          '--expect-revision', revision, '--launch', str(client),
                                          '--launch-arg', '--no-chat', '--launch-arg', '--json')
                    assert result.returncode == 0, result
                    joined = next(json.loads(line) for line in result.stdout.splitlines()
                                  if line.startswith('{') and '"joined"' in line)
                    assert joined['ok'] and joined['joined'] and joined['chunks'] > 0, joined
                    sessions.append(joined['chunks'])
                    assert flows.active(cache, port) == revision
                    assert not (profile / 'server').exists() and not (profile / '+mc-plugin.toml').exists()
                    assert flows.sha256(profile / '.plusmc-archive') == revision
                    assert flows.CountingHandler.requests == ['/addon.pmcmod']
                removed = flows.launch(launcher, port, cache, '--remove', '--key', str(key))
                assert removed.returncode == 0 and not profile.exists(), removed
                assert flows.active(cache, port) is None
            finally:
                code = flows.stop_server(proc)
                assert code == 0, code
        finally:
            http.shutdown()
            http.server_close()
    print(json.dumps(dict(status='passed', required=True, chunks_per_join=sessions,
                          downloads=len(flows.CountingHandler.requests), removed=True,
                          package_sha256=flows.sha256(package), client_pack_sha256=revision,
                          client_pack_bytes=exported.stat().st_size, client_files=['mod.json', 'mod.sig'],
                          public_key_sha256=flows.sha256(key),
                          server_sha256=flows.sha256(server), client_sha256=flows.sha256(client),
                          launcher_sha256=flows.sha256(launcher), runner_sha256=flows.sha256(Path(__file__))),
                     indent=2))


if __name__ == '__main__':
    main()
