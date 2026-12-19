#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the delivery boundary on loopback without changing system trust."""
import json
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tests'))
import launcher_flows_test as flows
from mods_advert_test import login


def main():
    server, previous, launcher, distribution = (Path(x).resolve() for x in sys.argv[1:])
    package = distribution / 'frost.pmcmod'
    export = distribution / 'frost.pmcpack'
    public = distribution / 'frost.pub.pem'
    checks = []
    with tempfile.TemporaryDirectory(prefix='plusmc-client-delivery-') as folder:
        root = Path(folder)
        mods = flows.mods_for(root, package, 'frost')
        served = root / 'public'
        served.mkdir()
        file = served / export.name
        shutil.copyfile(export, file)
        for case in ('legacy', 'oversized', 'untrusted-tls'):
            cache = root / ('cache-' + case)
            http, port = flows.serve(served)
            try:
                scheme = 'http'
                if case == 'untrusted-tls':
                    scheme = 'https'
                    shutil.copyfile(export, file)
                    pem, cert = root / 'key.pem', root / 'cert.pem'
                    subprocess.run(['openssl', 'req', '-new', '-x509', '-nodes', '-newkey',
                                    'rsa:2048', '-keyout', pem, '-out', cert, '-days', '1',
                                    '-subj', '/CN=127.0.0.1', '-addext', 'subjectAltName=IP:127.0.0.1'],
                                   check=True, capture_output=True)
                    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                    context.load_cert_chain(cert, pem)
                    http.socket = context.wrap_socket(http.socket, server_side=True)
                if case == 'oversized':
                    file.write_bytes(export.read_bytes() + b'x')
                url = f'{scheme}://127.0.0.1:{port}/{file.name}'
                binary = previous if case == 'legacy' else server
                proc, log = flows.start(binary, root, case, mods, public, url, 0, required=True)
                try:
                    game = flows.wait_listening(proc, log)
                    offer = login(game, 'decline')['probe']
                    expected = package if case == 'legacy' else export
                    assert offer['packs'][0]['sha256'] == flows.sha256(expected), offer
                    assert (offer.get('delivery') is None if case == 'legacy'
                            else offer['delivery'] == 'client-v1'), offer
                    flows.CountingHandler.requests.clear()
                    result = flows.launch(launcher, game, cache, '--accept', '--key', str(public))
                    assert result.returncode == 1 and flows.active(cache, game) is None, result
                    diagnostic = result.stderr.strip()
                    if case == 'legacy':
                        assert 'client-v1' in diagnostic, result
                    elif case == 'oversized':
                        assert 'download failed' in diagnostic, result
                    else:
                        assert 'certificate' in diagnostic.lower(), result
                    requests = list(flows.CountingHandler.requests)
                    assert requests == (['/' + file.name] if case == 'oversized' else []), requests
                    assert not cache.exists() or not list(cache.rglob('*'))
                    checks.append(dict(case=case, diagnostic=diagnostic, requests=requests,
                                       advertised_bytes=offer['packs'][0]['size'], activated=False))
                finally:
                    assert flows.stop_server(proc) == 0
            finally:
                http.shutdown()
                http.server_close()
    print(json.dumps(dict(status='passed', checks=checks, server_sha256=flows.sha256(server),
                          previous_server_sha256=flows.sha256(previous),
                          launcher_sha256=flows.sha256(launcher), runner_sha256=flows.sha256(Path(__file__))),
                     indent=2))


if __name__ == '__main__':
    main()
