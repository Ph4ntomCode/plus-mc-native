#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Desktop controls against a real required pack, HTTP server and launcher core."""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from launcher_test import client_pack, CountingHandler, DATA, HOST, serve, start_server, stop_server, wait_listening
from mod_package_test import host_target, make_key, run, verify
from launcher_flows_test import package_for
from world_mesh_test import make_install, run_client
import wire_client as wire


BIOMES = """minecraft:badlands
minecraft:bamboo_jungle
minecraft:basalt_deltas
minecraft:beach
minecraft:birch_forest
minecraft:cherry_grove
minecraft:cold_ocean
minecraft:crimson_forest
minecraft:dappled_forest
minecraft:dark_forest
minecraft:deep_cold_ocean
minecraft:deep_dark
minecraft:deep_frozen_ocean
minecraft:deep_lukewarm_ocean
minecraft:deep_ocean
minecraft:desert
minecraft:dripstone_caves
minecraft:end_barrens
minecraft:end_highlands
minecraft:end_midlands
minecraft:eroded_badlands
minecraft:flower_forest
minecraft:forest
minecraft:frozen_ocean
minecraft:frozen_peaks
minecraft:frozen_river
minecraft:grove
minecraft:ice_spikes
minecraft:jagged_peaks
minecraft:jungle
minecraft:lukewarm_ocean
minecraft:lush_caves
minecraft:mangrove_swamp
minecraft:meadow
minecraft:mushroom_fields
minecraft:nether_wastes
minecraft:ocean
minecraft:old_growth_birch_forest
minecraft:old_growth_pine_taiga
minecraft:old_growth_spruce_taiga
minecraft:pale_garden
minecraft:plains
minecraft:river
minecraft:savanna
minecraft:savanna_plateau
minecraft:small_end_islands
minecraft:snowy_beach
minecraft:snowy_plains
minecraft:snowy_slopes
minecraft:snowy_taiga
minecraft:soul_sand_valley
minecraft:sparse_jungle
minecraft:stony_peaks
minecraft:stony_shore
minecraft:sulfur_caves
minecraft:sunflower_plains
minecraft:swamp
minecraft:taiga
minecraft:the_end
minecraft:the_void
minecraft:warm_ocean
minecraft:warped_forest
minecraft:windswept_forest
minecraft:windswept_gravelly_hills
minecraft:windswept_hills
minecraft:windswept_savanna
minecraft:wooded_badlands
"""


def minimal_data_root(root: Path) -> Path:
    data = root / "vanilla"
    version = data / "26.3"
    registries = version / "clientconfig" / "registries"
    registries.mkdir(parents=True)
    (registries / "worldgen_biome.txt").write_text(BIOMES)
    (version / "version.json").write_text(json.dumps({
        "id": "26.3", "name": "26.3", "world_version": 1,
        "protocol_version": 777, "stable": True,
    }) + "\n")
    return data



def main():
    cli, greeter, server, engine, driver, client = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="plusmc-desktop-") as folder:
        root = Path(folder)
        data_root = DATA if wire.vanilla_data_ready(DATA) else minimal_data_root(root)
        target = host_target(cli)
        private, public = make_key(cli, root, "author")
        key = root / "player's trusted key.pem"
        shutil.copyfile(public, key)
        package = package_for(cli, root, target, greeter, private, "1.0.0")
        changed_root = root / "changed-src"
        changed_root.mkdir()
        changed_package = package_for(cli, changed_root, target, greeter, private, "1.0.0",
                                      mod_id="com.example.modtest.changed")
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
        changed_served = root / "changed-served"
        changed_served.mkdir()
        changed_exported = client_pack(cli, changed_package, public)
        shutil.copyfile(changed_exported, changed_served / "changed.pmcmod")
        changed_http, changed_http_port = serve(changed_served)
        changed_mods = root / "changed-mods"
        changed_mods.mkdir()
        shutil.copyfile(changed_package, changed_mods / "changed.pmcmod")
        author = verify(cli, package, "--key", public).stdout.split(
            "author sha256: ")[1].splitlines()[0]
        hash_digest = hashlib.sha256(exported.read_bytes()).hexdigest()
        changed_hash = hashlib.sha256(changed_exported.read_bytes()).hexdigest()
        root_private, root_public = make_key(cli, root, "catalog-root")
        catalog = root / "catalog.json"
        revoked_catalog = root / "revoked-catalog.json"
        entries = [
            {"id": "com.example.modtest", "version": "1.0.0", "author": author,
             "sha256": hash_digest},
            {"id": "com.example.modtest.changed", "version": "1.0.0", "author": author,
             "sha256": changed_hash},
        ]
        def write_catalog(path, **changes):
            document = dict(schema=1, expires=4102444800, packages=entries,
                            revoked_authors=[], revoked_archives=[])
            document.update(changes)
            path.write_text(json.dumps(document), encoding="utf-8")
            run([cli, "sign", "--key", root_private, "--in", path,
                 "--out", str(path) + ".sig"])
        write_catalog(catalog)
        write_catalog(revoked_catalog, revoked_authors=[author])
        try:
            proc, log = start_server(server, root / "config", mods, public, "--mods-required",
                                     "--mods-url", f"http://{HOST}:{http_port}/addon.pmcmod",
                                     data=data_root)
            try:
                port = wait_listening(proc, log)
                optional, optional_log = start_server(
                    server, root / "optional", mods, public, "--mods-url",
                    f"http://{HOST}:{http_port}/addon.pmcmod", data=data_root)
                changed_proc = changed_log = None
                try:
                    optional_port = wait_listening(optional, optional_log)
                    changed_proc, changed_log = start_server(
                        server, root / "changed-config", changed_mods, public, "--mods-required",
                        "--mods-url", f"http://{HOST}:{changed_http_port}/changed.pmcmod",
                        data=data_root)
                    changed_port = wait_listening(changed_proc, changed_log)
                    changed_profile = root / "player's cache" / f"{HOST}_{changed_port}"
                    changed_profile.mkdir(parents=True, exist_ok=True)
                    (changed_profile / ".plusmc-policy.json").write_text(json.dumps({
                        "schema": 1,
                        "floors": [{"id": "com.example.modtest", "version": "1.0.0",
                                    "signer": author, "sha256": "f" * 64}],
                        "members": ["com.example.modtest"],
                    }), encoding="utf-8")
                    subprocess.run([driver, root, engine, str(port), key, hash_digest,
                                    str(optional_port), str(catalog), str(root_public),
                                    str(revoked_catalog), str(changed_port), changed_hash,
                                    author], env=env, check=True, timeout=100)
                finally:
                    assert stop_server(optional) == 0
                    if changed_proc is not None:
                        assert stop_server(changed_proc) == 0
                session = output.read_text(errors="replace")
                print(session, flush=True)
                assert "Pack: hi" in session and "2 frame(s)" in session, session
                assert re.search(r"world:  [1-9]\d* chunks, .* [1-9]\d* triangles from "
                                 + re.escape(f"{HOST}:{port},"), session), session
                # The revoked-catalog probe now refuses before downloading; the
                # valid-catalog probe downloads nothing, and the three install
                # attempts download the changed pack once each.
                assert CountingHandler.requests == ["/addon.pmcmod"] + ["/changed.pmcmod"] * 3, \
                    CountingHandler.requests
            finally:
                assert stop_server(proc) == 0
        finally:
            http.shutdown()
            http.server_close()
            changed_http.shutdown()
            changed_http.server_close()


if __name__ == "__main__":
    sys.exit(main())
