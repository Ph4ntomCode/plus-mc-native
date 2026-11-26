#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The prepared asset cache, end to end, without Mojang data.

Phase 14B's first unit (`docs/PHASE14.md` §4, `docs/NATIVE-CLIENT.md` §3): the
client never parses the vanilla jar at startup, so preparation reads the player's
own copy once into a versioned, hash-indexed cache under the user's directory, and
the frame loop reads only that cache. There is no generated fallback: an absent,
incomplete or edited cache makes a menu run exit non-zero and name what is wrong
(`docs/VANILLA_CLIENT_UI.md` §6).

A synthetic install (client jar + asset index/object store) exercises the whole
path against the real binary:

  * `--prepare-assets` writes `<root>/<version>/cache.json` plus `assets/**`, with
    one SHA-1 per file — checked here against `hashlib`;
  * a jar entry that climbs out of the tree is skipped, not written;
  * the cache is self-contained: with the jar and store deleted, `--menu-smoke`
    still reports `assets: vanilla` and renders;
  * editing one cached byte makes the run exit non-zero and says which file and
    which digest disagreed;
  * with no cache and no install the run exits non-zero and names
    `--prepare-assets`; neither writes an image or draws substitute art.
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


def png(width: int, height: int, rgba: bytes) -> bytes:
    """A non-interlaced 8-bit RGBA PNG (what client/png.cpp accepts)."""
    assert len(rgba) == width * height * 4, (width, height, len(rgba))
    raw = b"".join(b"\x00" + rgba[y * width * 4:(y + 1) * width * 4] for y in range(height))

    def chunk(kind: bytes, payload: bytes) -> bytes:
        return (struct.pack(">I", len(payload)) + kind + payload +
                struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def solid(width: int, height: int, colour: tuple[int, int, int, int]) -> bytes:
    return bytes(colour) * (width * height)


def checker(width: int, height: int) -> bytes:
    out = bytearray()
    for y in range(height):
        for x in range(width):
            out += bytes((0x20 + (x * 4) % 0xC0, 0x40 + (y * 4) % 0xA0, 0x90, 0xFF))
    return bytes(out)


# The title screen's own files, at vanilla's dimensions, plus the content the
# cache is for: a block texture, its model and a language file.
TEXTURES = {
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
    "block/stone.png": png(16, 16, solid(16, 16, (0x7F, 0x7F, 0x7F, 0xFF))),
}


def make_jar(path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("version.json", json.dumps({"id": VERSION}))
        for name, data in TEXTURES.items():
            archive.writestr(f"assets/minecraft/textures/{name}", data)
        archive.writestr("assets/minecraft/models/block/stone.json",
                         b'{"parent":"block/cube_all","textures":{"all":"block/stone"}}')
        archive.writestr("assets/minecraft/lang/en_us.json", b'{"block.stone":"Stone"}')
        archive.writestr("assets/minecraft/texts/splashes.txt",
                         b"Also try +MC!\nNow with fewer JVMs!\n")
        # A malicious name must be skipped, not written outside the tree.
        archive.writestr("assets/../escape.txt", b"bad")


def make_store(root: Path) -> None:
    objects: dict[str, dict] = {}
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


def run(binary: Path, args: list[str], env_extra: dict[str, str] | None = None):
    env = dict(os.environ)
    env.pop("PLUSMC_ASSET_CACHE", None)
    if env_extra:
        env.update(env_extra)
    return subprocess.run([str(binary), *args], capture_output=True, text=True, env=env)


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: asset_cache_test.py <plusmc-client>", file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-asset-cache-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_jar(install / "versions" / VERSION / f"{VERSION}.jar")
        make_store(install)
        cache_root = root / "cache"
        env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        # 1. Prepare: versioned, hash-indexed, under the requested root.
        made = run(binary, ["--prepare-assets", "--cache", str(cache_root), "--json"], env)
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        report = json.loads(made.stdout)
        assert report["ok"] is True, report
        assert report["version"] == VERSION, report
        assert report["assetIndex"] == INDEX_ID, report
        # 13 textures, the model, the language file, the splashes, six faces.
        assert report["files"] == len(TEXTURES) + 3 + 6, report
        cache = Path(report["cache"])
        assert cache == cache_root / VERSION, (cache, cache_root)
        manifest = json.loads((cache / "cache.json").read_text())
        assert manifest["format"] == 1 and manifest["version"] == VERSION, manifest
        assert manifest["assetIndex"] == INDEX_ID, manifest
        print(f"  OK prepared {len(manifest['files'])} files into {cache}")

        # 2. Every manifest entry is the file it names: size and SHA-1.
        for entry in manifest["files"]:
            data = (cache / entry["path"]).read_bytes()
            assert len(data) == entry["size"], entry
            assert hashlib.sha1(data).hexdigest() == entry["sha1"], entry
        paths = {entry["path"] for entry in manifest["files"]}
        assert "assets/minecraft/textures/block/stone.png" in paths, paths
        assert "assets/minecraft/models/block/stone.json" in paths, paths
        assert "assets/minecraft/lang/en_us.json" in paths, paths
        assert "assets/minecraft/textures/gui/title/background/panorama_5.png" in paths
        assert "assets/escape.txt" not in paths and not (cache / "escape.txt").exists()
        assert not (root / "escape.txt").exists(), "the traversal entry escaped the cache"
        assert any("escape.txt" in warning for warning in report["warnings"]), report
        print("  OK every entry matches its digest; the traversal entry was skipped")

        # 3. The frame loop reads the cache, not the jar: delete the install and
        #    the title screen still renders with the vanilla art.
        gone = {"PLUSMC_MINECRAFT_DIR": str(root / "no-install")}
        before = run(binary, ["--menu-smoke", str(root / "a.ppm"), "--cache",
                              str(cache_root), "--size", "320x240", "--json"], env)
        assert before.returncode == 0, before.stderr
        first = json.loads(before.stdout)
        assert first["assets"] == "vanilla", first
        assert str(cache) in first["assets_source"], first
        import shutil
        shutil.rmtree(install)
        after = run(binary, ["--menu-smoke", str(root / "b.ppm"), "--cache",
                             str(cache_root), "--size", "320x240", "--json"], gone)
        assert after.returncode == 0, after.stderr
        second = json.loads(after.stdout)
        assert second["assets"] == "vanilla", second
        assert (root / "a.ppm").read_bytes() == (root / "b.ppm").read_bytes(), \
            "the cached run is not byte-identical once the jar is gone"
        print("  OK the cache alone renders the title screen, byte-identically")

        # 4. One edited byte fails hash validation: the menu refuses to draw,
        #    names the file, and writes no image.
        wordmark = cache / "assets/minecraft/textures/gui/title/minecraft.png"
        original = wordmark.read_bytes()
        wordmark.write_bytes(original[:-1] + b"\x00")
        broken = run(binary, ["--menu-smoke", str(root / "c.ppm"), "--cache",
                             str(cache_root), "--size", "320x240", "--json"], gone)
        assert broken.returncode != 0, (broken.returncode, broken.stdout)
        third = json.loads(broken.stdout)
        assert third["ok"] is False, third
        assert "minecraft.png" in third["error"], third
        assert not (root / "c.ppm").exists(), "a refused menu run wrote an image"
        wordmark.write_bytes(original)
        print("  OK an edited cache refuses the menu run, names the file and writes nothing")

        # 5. A missing manifest is a missing cache: refuse, don't draw.
        (cache / "cache.json").unlink()
        absent = run(binary, ["--menu-smoke", str(root / "d.ppm"), "--cache",
                             str(cache_root), "--size", "320x240", "--json"], gone)
        assert absent.returncode != 0, (absent.returncode, absent.stdout)
        fourth = json.loads(absent.stdout)
        assert fourth["ok"] is False, fourth
        assert "prepare-assets" in fourth["error"], fourth
        assert not (root / "d.ppm").exists(), "a refused menu run wrote an image"
        print("  OK no cache and no install refuses the run, naming --prepare-assets")

        # 6. `--assets` is authoritative: a path that does not exist is an error,
        #    not a reason to read some other install.
        bad = run(binary, ["--prepare-assets", "--assets", str(root / "nope"),
                           "--cache", str(cache_root), "--json"])
        assert bad.returncode == 1, (bad.returncode, bad.stdout)
        assert "no Minecraft install at" in json.loads(bad.stdout)["error"], bad.stdout
        print("  OK an explicit --assets path is not silently replaced")

    print("asset cache: all checks passed")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
