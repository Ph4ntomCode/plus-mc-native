#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Desktop controls against a real required pack, HTTP server and launcher core."""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from launcher_test import client_pack, CountingHandler, HOST, serve, start_server, stop_server, wait_listening
from mod_package_test import host_target, make_key
from launcher_flows_test import package_for
from world_mesh_test import make_install, run_client
import wire_client as wire


def main():
    cli, greeter, server, engine, driver, client = (Path(arg).resolve() for arg in sys.argv[1:])
    data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
    if not wire.require_vanilla_data(data):
        return 77
    with tempfile.TemporaryDirectory(prefix="plusmc-desktop-") as folder:
        root = Path(folder)
        target = host_target(cli)
        private, public = make_key(cli, root, "author")
        key = root / "player's trusted key.pem"
        shutil.copyfile(public, key)
        package = package_for(cli, root, target, greeter, private, "1.0.0")
        install, cache, output = root / "install", root / "assets", root / "client.log"
        make_install(install)
        prepared = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"],
                              {"PLUSMC_MINECRAFT_DIR": str(install)})
        assert prepared.returncode == 0, prepared
        env = dict(os.environ, HOME=str(root), SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy",
                   PLUSMC_MINECRAFT_DIR=str(install),
                   PLUSMC_ASSET_CACHE=str(cache), PLUSMC_TEST_CLIENT=str(client),
                   PLUSMC_TEST_OUTPUT=str(output), PLUSMC_MICROSOFT_CLIENT_ID="")
        mods = root / "mods"
        mods.mkdir()
        shutil.copyfile(package, mods / "addon.pmcmod")
        served = root / "served"
        served.mkdir()
        exported = client_pack(cli, package, public)
        shutil.copyfile(exported, served / "addon.pmcmod")
        http, http_port = serve(served)
        try:
            proc, log = start_server(server, root / "config", mods, public, "--mods-required",
                                     "--mods-url", f"http://{HOST}:{http_port}/addon.pmcmod")
            try:
                port = wait_listening(proc, log)
                optional, optional_log = start_server(
                    server, root / "optional", mods, public, "--mods-url",
                    f"http://{HOST}:{http_port}/addon.pmcmod")
                try:
                    optional_port = wait_listening(optional, optional_log)
                    subprocess.run([driver, root, engine, str(port), key,
                                    hashlib.sha256(exported.read_bytes()).hexdigest(), str(optional_port)],
                                   env=env, check=True, timeout=100)
                finally:
                    assert stop_server(optional) == 0
                session = output.read_text(errors="replace")
                print(session, flush=True)
                assert "Pack: hi" in session and "2 frame(s)" in session, session
                assert re.search(r"world:  [1-9]\d* chunks, .* [1-9]\d* triangles from "
                                 + re.escape(f"{HOST}:{port},"), session), session
                assert CountingHandler.requests == ["/addon.pmcmod"], CountingHandler.requests
            finally:
                assert stop_server(proc) == 0
        finally:
            http.shutdown()
            http.server_close()


if __name__ == "__main__":
    sys.exit(main())
