#!/usr/bin/env python3
"""Render the signed component on the real SDL client and check HUD glyph pixels."""
import json
import os
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tests'))
import launcher_flows_test as flows
from world_mesh_test import make_install, read_ppm, run_client


def main():
    cli, greeter, server, launcher, client = (Path(a).resolve() for a in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix='plusmc-companion-hud-') as tmp:
        root = Path(tmp)
        install, cache, image = root / 'install', root / 'assets', root / 'world.ppm'
        make_install(install)
        result = run_client(client, ['--prepare-assets', '--cache', str(cache), '--json'],
                            {'PLUSMC_MINECRAFT_DIR': str(install)})
        assert result.returncode == 0, result
        private, public = flows.make_key(cli, root, 'author')
        package = flows.package_for(cli, root, flows.host_target(cli), greeter, private, '1.0.0')
        http, url = flows.publish(root, flows.client_pack(cli, package, public), 'hud')
        try:
            proc, log = flows.start(server, root, 'hud', flows.mods_for(root, package, 'hud'),
                                    public, url, 0, required=True)
            try:
                port = flows.wait_listening(proc, log)
                args = [arg for value in ['--world-smoke', str(image), '--cache', str(cache)]
                        for arg in ['--launch-arg', value]]
                result = flows.launch(launcher, port, root / 'profiles', '--accept', '--key', str(public),
                                      '--launch', str(client), *args,
                                      env=dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy'))
                assert result.returncode == 0 and 'Pack: hi' in result.stderr, result
                width, height, pixels = read_ppm(image)
                # Check the prefix P and both characters from the signed WASM payload.
                for index, rows in [(0, [30, 17, 17, 30, 16, 16, 16]),
                                    (6, [16, 16, 30, 17, 17, 17, 17]),
                                    (7, [4, 0, 12, 4, 4, 4, 14])]:
                    for dy in range(14):
                        for dx in range(10):
                            pos = ((8 + dy) * width + 8 + index * 12 + dx) * 3
                            expected = 255 if rows[dy // 2] & (16 >> (dx // 2)) else 36
                            assert pixels[pos:pos + 3] == bytes([expected] * 3), (index, dx, dy)
                print(json.dumps(dict(status='passed', message='Pack: hi', checked_pixels=420,
                                      width=width, height=height, driver='dummy',
                                      image_sha256=flows.sha256(image), client_sha256=flows.sha256(client),
                                      server_sha256=flows.sha256(server),
                                      runner_sha256=flows.sha256(Path(__file__))), indent=2))
            finally:
                assert flows.stop_server(proc) == 0
        finally:
            http.shutdown()
            http.server_close()


if __name__ == '__main__':
    main()
