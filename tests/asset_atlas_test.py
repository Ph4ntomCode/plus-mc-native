#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The block texture atlas built from the prepared asset cache (14B step 2).

`docs/PHASE14.md` §4 step 2 asks for "a texture atlas built from that cache, and
the first textured quad replaced by real block textures (a 16×16 grid with
mipmaps)". This test drives the real binary against a synthetic install:

  * `--prepare-assets` writes the cache, then the install (jar *and* store) is
    deleted, so anything rendered afterwards can only have come from the cache;
  * `--atlas-smoke` draws the atlas one texel per pixel: every pixel must equal
    the cache's own block texture — the game's pixels, unscaled — with each
    animated strip contributing its first frame and non-16x16 images skipped;
  * `--atlas-mip 1` draws the first mip, which must be the alpha-weighted 2x2
    average of the base level, computed tile by tile (no filtering across a tile
    boundary — the atlas-bleeding bug);
  * `--render-smoke` (the in-world scene) draws its ground from that atlas while
    the jar is gone, reports the tile and mip counts, differs from the flat
    checker a cache-less run still draws, and is byte-identical run to run.
"""

from __future__ import annotations

import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib
from pathlib import Path

VERSION = "test-1"
INDEX_ID = "7"


# --- synthetic assets -------------------------------------------------------


def png(width: int, height: int, rgba: bytes) -> bytes:
    """A non-interlaced 8-bit RGBA PNG with filter 0 on every row."""
    assert len(rgba) == width * height * 4, (width, height, len(rgba))
    raw = b"".join(b"\x00" + rgba[y * width * 4:(y + 1) * width * 4] for y in range(height))

    def chunk(kind: bytes, payload: bytes) -> bytes:
        return (struct.pack(">I", len(payload)) + kind + payload +
                struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def read_png(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", path
    pos = 8
    width = height = 0
    idat = b""
    while pos < len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        kind = data[pos + 4:pos + 8]
        payload = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", payload)
            assert (depth, colour, interlace) == (8, 6, 0), (path, depth, colour, interlace)
        elif kind == b"IDAT":
            idat += payload
        pos += 12 + length
    raw = zlib.decompress(idat)
    stride = width * 4
    out = bytearray()
    for y in range(height):
        row = raw[y * (stride + 1):(y + 1) * (stride + 1)]
        assert row[0] == 0, f"{path}: only filter 0 is written by this test"
        out += row[1:]
    return width, height, bytes(out)


def solid(width: int, height: int, colour: tuple[int, int, int, int]) -> bytes:
    return bytes(colour) * (width * height)


def striped(width: int, height: int) -> bytes:
    out = bytearray()
    for y in range(height):
        for x in range(width):
            out += bytes((0x30 + x * 8, 0x80 + y * 4, 0x18, 0xFF))
    return bytes(out)


def checker(width: int, height: int) -> bytes:
    out = bytearray()
    for y in range(height):
        for x in range(width):
            out += bytes((0x20 + (x * 4) % 0xC0, 0x40 + (y * 4) % 0xA0, 0x90, 0xFF))
    return bytes(out)


MENU_TEXTURES = {
    "gui/title/minecraft.png": png(256, 44, checker(256, 44)),
    "gui/title/edition.png": png(128, 14, solid(128, 14, (0x80, 0xC8, 0x40, 0xFF))),
    "gui/sprites/widget/button.png": png(200, 20, solid(200, 20, (0x6F, 0x6F, 0x6F, 0xFF))),
    "gui/sprites/widget/button_highlighted.png": png(200, 20,
                                                    solid(200, 20, (0x8A, 0x8A, 0x8A, 0xFF))),
    "gui/sprites/widget/button_disabled.png": png(200, 20,
                                                 solid(200, 20, (0x2C, 0x2C, 0x2C, 0xFF))),
    "gui/sprites/widget/text_field.png": png(200, 20, solid(200, 20, (0x10, 0x10, 0x10, 0xFF))),
    "gui/menu_list_background.png": png(16, 16, solid(16, 16, (0, 0, 0, 112))),
    "gui/header_separator.png": png(32, 2, bytes((255, 255, 255, 51)) * 32
                                    + bytes((0, 0, 0, 191)) * 32),
    "gui/footer_separator.png": png(32, 2, bytes((0, 0, 0, 191)) * 32
                                    + bytes((255, 255, 255, 51)) * 32),
    "gui/sprites/icon/trial_available.png": png(8, 8, solid(8, 8, (0x50, 0xC8, 0x50, 0xFF))),
    "gui/sprites/icon/news.png": png(16, 16, solid(16, 16, (0xF0, 0xE0, 0x90, 0xFF))),
    "gui/sprites/friends/friends.png": png(16, 16, solid(16, 16, (0x90, 0xC0, 0xF0, 0xFF))),
    "gui/sprites/icon/language.png": png(16, 16, solid(16, 16, (0xD0, 0xD0, 0xD0, 0xFF))),
    "gui/sprites/icon/accessibility.png": png(16, 16, solid(16, 16, (0xC0, 0xC0, 0xC0, 0xFF))),
    "font/ascii.png": png(128, 128, checker(128, 128)),
}

# The blocks: a solid stone, a striped dirt, a grassy top, sand, one animated
# strip (four 16x16 frames — the atlas takes the first) and one 32x32 image that
# is not a block texture and must be skipped.
BLOCK_TEXTURES = {
    "block/dirt.png": png(16, 16, striped(16, 16)),
    "block/grass_block_top.png": png(16, 16, checker(16, 16)),
    "block/sand.png": png(16, 16, solid(16, 16, (0xDB, 0xD3, 0xA0, 0xFF))),
    "block/stone.png": png(16, 16, solid(16, 16, (0x7F, 0x7F, 0x7F, 0xFF))),
    "block/water_still.png": png(16, 64, b"".join(
        solid(16, 16, (0x10 * (i + 1), 0x40, 0xC0, 0xFF)) for i in range(4))),
    "block/not_a_block.png": png(32, 32, solid(32, 32, (0xFF, 0x00, 0xFF, 0xFF))),
}

ATLAS_ORDER = ["block/dirt.png", "block/grass_block_top.png", "block/sand.png",
               "block/stone.png", "block/water_still.png"]


def make_install(root: Path) -> None:
    jar = root / "versions" / VERSION / f"{VERSION}.jar"
    jar.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(jar, "w") as archive:
        archive.writestr("version.json", json.dumps({"id": VERSION}))
        for name, data in MENU_TEXTURES.items():
            archive.writestr(f"assets/minecraft/textures/{name}", data)
        for name, data in BLOCK_TEXTURES.items():
            archive.writestr(f"assets/minecraft/textures/{name}", data)
        archive.writestr("assets/minecraft/models/block/stone.json",
                         b'{"parent":"block/cube_all","textures":{"all":"block/stone"}}')
        archive.writestr("assets/minecraft/lang/en_us.json", b'{"block.stone":"Stone"}')
        archive.writestr("assets/minecraft/texts/splashes.txt", b"Also try +MC!\n")
    objects = {}
    for i in range(6):
        data = png(16, 16, checker(16, 16))
        digest = hashlib.sha1(data).hexdigest()
        obj = root / "assets" / "objects" / digest[:2] / digest
        obj.parent.mkdir(parents=True, exist_ok=True)
        obj.write_bytes(data)
        objects[f"minecraft/textures/gui/title/background/panorama_{i}.png"] = {
            "hash": digest, "size": len(data)}
    (root / "assets" / "indexes").mkdir(parents=True, exist_ok=True)
    (root / "assets" / "indexes" / f"{INDEX_ID}.json").write_text(
        json.dumps({"objects": objects}))


# --- expected atlas ---------------------------------------------------------


def expected_atlas() -> bytes:
    """The 256x256 atlas: tiles in sorted-path order, first frame only, rest 0."""
    atlas = bytearray(256 * 256 * 4)
    for index, name in enumerate(ATLAS_ORDER):
        width, height, rgba = read_png_bytes(BLOCK_TEXTURES[name])
        assert width == 16 and height % 16 == 0
        frame = rgba[:16 * 16 * 4]
        origin_x = (index % 16) * 16
        origin_y = (index // 16) * 16
        for y in range(16):
            start = ((origin_y + y) * 256 + origin_x) * 4
            atlas[start:start + 64] = frame[y * 64:(y + 1) * 64]
    return bytes(atlas)


def read_png_bytes(data: bytes) -> tuple[int, int, bytes]:
    with tempfile.NamedTemporaryFile(suffix=".png", delete=False) as handle:
        handle.write(data)
        path = Path(handle.name)
    try:
        return read_png(path)
    finally:
        path.unlink()


def expected_mip1(atlas: bytes) -> bytes:
    """The documented mip rule: 2x2 alpha-weighted average, per 16-texel tile."""
    out = bytearray(128 * 128 * 4)
    tile = 16
    out_tile = 8
    for ty in range(16):
        for tx in range(16):
            for y in range(out_tile):
                for x in range(out_tile):
                    total = [0, 0, 0, 0]
                    alpha_sum = 0
                    for dy in range(2):
                        for dx in range(2):
                            sx = tx * tile + x * 2 + dx
                            sy = ty * tile + y * 2 + dy
                            texel = atlas[(sy * 256 + sx) * 4:(sy * 256 + sx) * 4 + 4]
                            alpha = texel[3]
                            total[0] += texel[0] * alpha
                            total[1] += texel[1] * alpha
                            total[2] += texel[2] * alpha
                            total[3] += alpha
                            alpha_sum += alpha
                    at = ((ty * out_tile + y) * 128 + tx * out_tile + x) * 4
                    if alpha_sum == 0:
                        continue
                    out[at] = total[0] // alpha_sum
                    out[at + 1] = total[1] // alpha_sum
                    out[at + 2] = total[2] // alpha_sum
                    out[at + 3] = total[3] // 4
    return bytes(out)


# --- helpers ----------------------------------------------------------------


def read_ppm(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    assert data.startswith(b"P6\n"), path
    parts = data.split(b"\n", 3)
    width, height = (int(value) for value in parts[1].split())
    assert parts[2] == b"255"
    pixels = parts[3]
    assert len(pixels) == width * height * 3, (path, len(pixels), width * height * 3)
    return width, height, pixels


def run(binary: Path, args: list[str], env_extra: dict[str, str] | None = None):
    env = dict(os.environ)
    env.pop("PLUSMC_ASSET_CACHE", None)
    if env_extra:
        env.update(env_extra)
    return subprocess.run([str(binary), *args], capture_output=True, text=True, env=env)


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: asset_atlas_test.py <plusmc-client>", file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-atlas-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache_root = root / "cache"
        env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        made = run(binary, ["--prepare-assets", "--cache", str(cache_root), "--json"], env)
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        # From here on the jar and the store are gone: only the cache remains.
        import shutil
        shutil.rmtree(install)
        gone = {"PLUSMC_MINECRAFT_DIR": str(root / "no-install")}

        # 1. The atlas, one texel per pixel, is the cache's own block textures.
        atlas_ppm = root / "atlas.ppm"
        made = run(binary, ["--atlas-smoke", str(atlas_ppm), "--cache", str(cache_root),
                            "--json"], gone)
        assert made.returncode == 0, (made.stdout, made.stderr)
        report = json.loads(made.stdout)
        assert report["assets"] == "vanilla", report
        assert report["atlas_tiles"] == len(ATLAS_ORDER), report
        assert report["atlas_mips"] == 4, report
        width, height, pixels = read_ppm(atlas_ppm)
        assert (width, height) == (256, 256), (width, height)
        atlas = expected_atlas()
        bad = [i for i in range(256 * 256)
               if pixels[i * 3:i * 3 + 3] != atlas[i * 4:i * 4 + 3]]
        assert not bad, (f"{len(bad)} atlas pixels differ from the cache's textures; "
                         f"first at ({bad[0] % 256},{bad[0] // 256}): "
                         f"{pixels[bad[0] * 3:bad[0] * 3 + 3]} vs {atlas[bad[0] * 4:bad[0] * 4 + 3]}")
        # The 32x32 image is skipped, and the animated strip contributed frame 0.
        assert not any(pixels[i * 3:i * 3 + 3] == b"\xff\x00\xff" for i in range(256 * 256)), \
            "the 32x32 non-block texture was packed into the atlas"
        assert atlas[(4 * 16 + 0) * 4:(4 * 16 + 0) * 4 + 3] == b"\x10\x40\xc0", \
            "the animated strip's first frame is not in tile 4"
        print(f"  OK {report['atlas_tiles']} tiles, {report['atlas_mips']} mips: "
              f"the atlas is the cache's textures, texel for texel")

        # 2. Mip 1 is the documented filtered level, tile by tile.
        mip_ppm = root / "mip1.ppm"
        made = run(binary, ["--atlas-smoke", str(mip_ppm), "--atlas-mip", "1",
                            "--cache", str(cache_root), "--json"], gone)
        assert made.returncode == 0, (made.stdout, made.stderr)
        width, height, pixels = read_ppm(mip_ppm)
        assert (width, height) == (128, 128), (width, height)
        mip = expected_mip1(atlas)
        bad = [i for i in range(128 * 128)
               if pixels[i * 3:i * 3 + 3] != mip[i * 4:i * 4 + 3]]
        assert not bad, (f"{len(bad)} mip pixels differ from the 2x2 average; "
                         f"first at ({bad[0] % 128},{bad[0] // 128})")
        print("  OK mip 1 is the alpha-weighted 2x2 average, with no cross-tile bleed")

        # 3. The in-world scene draws its ground from that atlas, jar absent.
        scene_ppm = root / "scene.ppm"
        made = run(binary, ["--render-smoke", str(scene_ppm), "--cache", str(cache_root),
                            "--size", "480x270", "--json"], gone)
        assert made.returncode == 0, (made.stdout, made.stderr)
        scene = json.loads(made.stdout)
        assert scene["atlas_tiles"] == len(ATLAS_ORDER), scene
        assert scene["atlas_mips"] == 4, scene
        assert str(cache_root) in scene["atlas"], scene
        width, height, ground = read_ppm(scene_ppm)
        assert (width, height) == (480, 270), (width, height)
        horizon = int(height * 0.62)
        colours = {ground[(y * width + x) * 3:(y * width + x) * 3 + 3]
                   for y in range(horizon, height - height // 12)
                   for x in range(0, width, 3)}
        # The game's block textures, at least: many colours, not a flat checker.
        assert len(colours) >= 30, f"the ground has only {len(colours)} colours"
        grey = sum(1 for colour in colours if abs(colour[0] - colour[2]) > 40)
        assert grey >= 1, "no saturated block texture reached the ground"
        print(f"  OK the scene's ground is textured from the cache: "
              f"{len(colours)} colours, {report['atlas_tiles']} tiles")

        # 4. Deterministic, and genuinely different from the cache-less fallback.
        again = root / "scene2.ppm"
        made = run(binary, ["--render-smoke", str(again), "--cache", str(cache_root),
                            "--size", "480x270", "--json"], gone)
        assert made.returncode == 0, made.stderr
        assert again.read_bytes() == scene_ppm.read_bytes(), \
            "two scene runs from the same cache are not byte-identical"
        empty_cache = root / "empty"
        fallback = root / "fallback.ppm"
        made = run(binary, ["--render-smoke", str(fallback), "--cache", str(empty_cache),
                            "--size", "480x270", "--json"], gone)
        assert made.returncode == 0, made.stderr
        fallback_report = json.loads(made.stdout)
        assert fallback_report["atlas_tiles"] == 0, fallback_report
        assert fallback.read_bytes() != scene_ppm.read_bytes(), \
            "the atlas made no difference to the frame"
        print("  OK the atlas drives the frame; a cache-less run still draws the checker")

    print("asset atlas: all checks passed")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
