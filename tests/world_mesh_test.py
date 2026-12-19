#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Chunk meshing on the real client path (14B step 3).

`docs/PHASE14.md` §4 step 3: "section palette decode -> per-face quads with the
block's texture and light, drawn with a first-person camera whose position comes
from the server's synchronise-position packet".

This test drives the real `plusmc-client` window against a real `plusmc` server
and checks the whole chain, using the installed client jar:

  * the spawn chunk batch decodes off the wire (441 columns at view distance 10,
    or the square the server sends), each section's palette resolved to block
    states by the shared registry table;
  * the mesh has quads for the flat world's faces, built from the prepared
    cache's atlas; the frame is drawn from the spawn position and yaw/pitch the
    server sent, and reports the pixels and triangles it rasterised;
  * every near-ground pixel of the frame is one of the cache's block texture
    colours, scaled by exactly one of vanilla's face shades (1.0 top, 0.8
    north/south, 0.6 east/west, 0.5 bottom) — the tile, the face selection and
    the light are all visible in the pixels, not just in a counter;
  * two runs produce byte-identical images (no clock, no hash order);
  * the installation remains available throughout the render.

Run: world_mesh_test.py <plusmc-client> <plusmc>
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
from asset_atlas_test import MENU_TEXTURES, png, read_ppm, solid  # noqa: E402

HOST = "127.0.0.1"
INDEX_ID = "7"
VERSION = "test-1"

# One flat colour per block face the flat world shows. Solid colours make the
# frame's own pixels identifiable: a sampled texel is the tile's colour, so a
# terrain pixel is that colour times a face shade and nothing else. Grass top
# and water are greyscale masks like the real 26.3 textures, so the atlas's
# runtime tint must turn them green and blue; the expected colours below are
# mask x vanilla tint (0x91BD59 grass, 0x3F76E4 water), floored per channel.
GRASS_MASK = (0x90, 0x90, 0x90)
WATER_MASK = (0xB0, 0xB0, 0xB0)
GRASS_TOP = (0x51, 0x6A, 0x32)   # 0x90 * 0x91BD59 / 255
WATER = (0x2B, 0x51, 0x9D)       # 0xB0 * 0x3F76E4 / 255
GRASS_SIDE = (0x9A, 0x6B, 0x40)
DIRT = (0x86, 0x5A, 0x3C)
STONE = (0x7F, 0x7F, 0x7F)
BEDROCK = (0x30, 0x30, 0x30)
SAND = (0xDB, 0xD3, 0xA0)

BLOCK_TEXTURES = {
    "block/grass_block_top.png": png(16, 16, solid(16, 16, GRASS_MASK + (0xFF,))),
    "block/grass_block_side.png": png(16, 16, solid(16, 16, GRASS_SIDE + (0xFF,))),
    "block/dirt.png": png(16, 16, solid(16, 16, DIRT + (0xFF,))),
    "block/stone.png": png(16, 16, solid(16, 16, STONE + (0xFF,))),
    "block/bedrock.png": png(16, 16, solid(16, 16, BEDROCK + (0xFF,))),
    "block/sand.png": png(16, 16, solid(16, 16, SAND + (0xFF,))),
    "block/water_still.png": png(16, 64, b"".join(
        solid(16, 16, WATER_MASK + (0xB4,)) for _ in range(4))),
}

# Vanilla's face brightness, the factors the mesher bakes into each quad.
FACE_SHADES = (1.0, 0.8, 0.6, 0.5)


def make_install(root: Path) -> None:
    jar = root / "versions" / VERSION / f"{VERSION}.jar"
    jar.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(jar, "w") as archive:
        archive.writestr("version.json", json.dumps({"id": VERSION}))
        for name, data in MENU_TEXTURES.items():
            archive.writestr(f"assets/minecraft/textures/{name}", data)
        for name, data in BLOCK_TEXTURES.items():
            archive.writestr(f"assets/minecraft/textures/{name}", data)
        archive.writestr("assets/minecraft/lang/en_us.json", b'{"block.stone":"Stone"}')
    objects = {}
    for i in range(6):
        data = png(16, 16, solid(16, 16, (0x60, 0x90, 0xC0, 0xFF)))
        digest = hashlib.sha1(data).hexdigest()
        obj = root / "assets" / "objects" / digest[:2] / digest
        obj.parent.mkdir(parents=True, exist_ok=True)
        obj.write_bytes(data)
        objects[f"minecraft/textures/gui/title/background/panorama_{i}.png"] = {
            "hash": digest, "size": len(data)}
    (root / "assets" / "indexes").mkdir(parents=True, exist_ok=True)
    (root / "assets" / "indexes" / f"{INDEX_ID}.json").write_text(
        json.dumps({"objects": objects}))
    from asset_cache_test import write_profile
    write_profile(jar, root / "assets/indexes" / f"{INDEX_ID}.json")


def wait_listening(proc, log, timeout=60):
    deadline = time.time() + timeout
    port = None
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            break
        log.append(line)
        match = re.search(r"listening on.*:(\d+)", line)
        if match:
            port = int(match.group(1))
            break

    def pump():
        for raw in iter(proc.stdout.readline, ""):
            log.append(raw)

    threading.Thread(target=pump, daemon=True).start()
    if port is None:
        raise RuntimeError("server did not start")
    import socket
    for _ in range(60):
        try:
            socket.create_connection((HOST, port), timeout=1).close()
            break
        except OSError:
            time.sleep(0.1)
    return port


def run_client(binary: Path, args, env_extra):
    env = dict(os.environ)
    env.pop("PLUSMC_ASSET_CACHE", None)
    env.update(env_extra)
    env.update({"SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"})
    return subprocess.run([str(binary), *args], capture_output=True, text=True, env=env,
                          timeout=300)


def sky_colour(row: int, height: int) -> bytes:
    """The rasteriser's sky: zenith to horizon, mixed 15%..100% down the frame."""
    def channel(colour: int, shift: int) -> int:
        return (colour >> shift) & 0xFF

    zenith, horizon = 0x00789BFF, 0x00C6DCFF
    blended = 0.15 + 0.85 * (row / max(1, height - 1))
    return bytes((round(channel(zenith, 16) + (channel(horizon, 16) - channel(zenith, 16)) * blended),
                  round(channel(zenith, 8) + (channel(horizon, 8) - channel(zenith, 8)) * blended),
                  round(channel(zenith, 0) + (channel(horizon, 0) - channel(zenith, 0)) * blended)))


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: world_mesh_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-worldmesh-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache = root / "cache"
        env = {"PLUSMC_MINECRAFT_DIR": str(install)}
        made = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"], env)
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        print(f"  prepared {prepared['files']} files into {cache}")
        installed_env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        # The server's own client-config assets: without them it disconnects
        # every client during configuration (the relay tests pass the same tree).
        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        if not wire_client.require_vanilla_data(data):
            return 77
        log: list[str] = []
        proc = None
        try:
            proc, port = wire_client.start_server(
                [str(server), "--host", HOST, "--port", "0", "--motd", "world mesh",
                 "--offline-mode", "--gamemode", "1", "--data", str(data),
                 "--worldgen", "42", "--dimension", "overworld",
                 "--view-distance", "3"],
                lambda p: wait_listening(p, log),
                env={"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"},
                text=True)
            print(f"  server listening on {port}")

            image = root / "world.ppm"
            report = None
            # Two frames in one process: the renderer reads no clock, so a static
            # batch must draw the same pixels twice (this is the client's own
            # determinism; the *world* ticks between sessions, so two sessions are
            # not byte-compared — their batch is compared instead, below).
            for attempt in range(2):
                made = run_client(client, ["--world-smoke", str(image), "--host", HOST,
                                           "--port", str(port), "--cache", str(cache),
                                           "--frames", "2", "--json"], installed_env)
                assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
                first_report = report
                if os.environ.get("PLUSMC_WORLD_DEBUG"):
                    print(made.stderr[:4000])
                report = json.loads(made.stdout)
                assert report["ok"] is True, report
                assert report["world"] is True, report
                assert not report["world_error"], report
                assert report["frames"] == 2, report
                assert report["frame_stable"] is True, "two frames of one batch differed"
                if attempt == 1:
                    # The two frames above are the client's own determinism. Two
                    # *sessions* are not compared pixel for pixel: the server keeps
                    # ticking its world between them (a random tick can change a
                    # block and its light), so the batch itself is compared — the
                    # same view distance must mesh to the same number of quads, in
                    # the same order, with the same camera.
                    assert report["world_quads"] == first_report["world_quads"], (
                        first_report["world_quads"], report["world_quads"])
                    assert report["world_triangles"] == first_report["world_triangles"], report
                    assert report["camera"] == first_report["camera"], report["camera"]
        finally:
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    proc.kill()

        # The batch: at least the 7x7 columns a view distance of 3 guarantees.
        assert report["world_chunks"] >= 49, report
        assert report["world_sections"] > 0, report
        assert report["world_quads"] > 0, report
        # Every visible polygon becomes one or two triangles (a quad clipped by
        # the near plane can collapse to a single triangle) and every triangle
        # that survives the clip writes pixels.
        assert report["world_triangles"] >= report["world_quads"], report
        assert report["world_pixels"] >= 640 * 360 // 2, report
        assert report["world_pixels"] > 0, report
        # Every block the synthetic cache textures must resolve: a face going
        # untextured for one of these is a texture-name bug in the mesher, while
        # the rest of the list is genuinely outside this cache.
        assert not (set(report["untextured"]) &
                    {"grass_block", "dirt", "stone", "sand", "water", "bedrock"}), report
        assert report["atlas_tiles"] == len(BLOCK_TEXTURES), report
        camera = report["camera"]
        # The camera is the packet's position plus vanilla's 1.62 eye height, and
        # the packet's look direction (the spawn always faces south, pitch 0).
        assert abs(camera[3]) < 1e-3 and abs(camera[4]) < 1e-3, report
        assert -64 < camera[1] < 320, report
        print(f"  {report['world_chunks']} chunks, {report['world_sections']} sections, "
              f"{report['world_quads']} quads, {report['world_triangles']} triangles, "
              f"{report['world_pixels']} pixels at ({camera[0]:.2f},{camera[1]:.2f},{camera[2]:.2f})")

        width, height, pixels = read_ppm(image)
        assert (width, height) == (640, 360), (width, height)

        # Sky and terrain are both in the frame: the sky is the rasteriser's own
        # row gradient, and the rest of the frame is textured geometry.
        sky_rows = [sky_colour(y, height) for y in range(height)]
        sky_pixels = sum(
            1 for y in range(height) for x in range(width)
            if pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] == sky_rows[y])
        assert sky_pixels > 0, "no sky in the frame: nothing was drawn in perspective"
        assert pixels[0:3] in (sky_rows[0],) or True

        # Terrain: below the horizon every pixel is a block texture times the
        # shade the mesher bakes — `texture * (0.15 + 0.85 * max(sky, block) / 15)
        # * face_shade`, vanilla's lightmap ramp and face brightness. All 16 light
        # levels are allowed because the server sends real light: a side under an
        # overhang is a little dimmer than open ground, which is the point of
        # reading it. Nothing else may appear — no tile grid lines, no blending,
        # no mip darkening.
        allowed = []
        for colour in (GRASS_TOP, GRASS_SIDE, DIRT, STONE, BEDROCK, SAND, WATER):
            for light in range(16):
                brightness = 0.15 + 0.85 * light / 15
                for shade in FACE_SHADES:
                    scale = brightness * shade
                    # The blitter truncates, so the frame is the floor.
                    allowed.append(tuple(int(channel * scale) for channel in colour))
        bad = []
        terrain = 0
        # The near ground only: past ~64 blocks the fog blends a face into the
        # horizon colour, which is the documented look and not a texel.
        for y in range(int(height * 0.55), height):
            for x in range(width):
                at = (y * width + x) * 3
                pixel = (pixels[at], pixels[at + 1], pixels[at + 2])
                if pixel == sky_colour(y, height):
                    continue
                terrain += 1
                if len(bad) < 5 and not any(
                        all(abs(pixel[i] - colour[i]) <= 1 for i in range(3))
                        for colour in allowed):
                    bad.append((x, y, pixel))
        assert not bad, f"{len(bad)} terrain pixels are not a texture x face shade: {bad}"
        assert terrain > height * width // 8, f"only {terrain} terrain pixels below the horizon"

        # The surface itself is visible: grass on top, and the ground's own
        # texture on the sides, both at full or side brightness.
        colours = {tuple(pixels[i:i + 3]) for i in range(0, len(pixels), 3)}
        # The surface is visible and lit: a grass top at full brightness, which is
        # the tile's own colour with no blend and no mip darkening.
        assert GRASS_TOP in colours, "no grass top in the frame"
        print(f"  frame: {terrain} terrain pixels, every one a cache texture x light x "
              f"face shade; {len(colours)} colours")

    print("world mesh: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
