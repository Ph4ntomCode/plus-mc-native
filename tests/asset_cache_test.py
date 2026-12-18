#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that assets are borrowed read-only and require an installation."""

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


def write_profile(jar: Path, index: Path) -> Path:
    profile = jar.with_suffix(".json")
    profile.write_text(json.dumps({
        "downloads": {"client": {"sha1": hashlib.sha1(jar.read_bytes()).hexdigest()}},
        "assetIndex": {"id": index.stem, "sha1": hashlib.sha1(index.read_bytes()).hexdigest()},
    }))
    return profile


def run(binary: Path, args: list[str], env_extra: dict[str, str] | None = None):
    env = dict(os.environ)
    env.pop("PLUSMC_ASSET_CACHE", None)
    if env_extra:
        env.update(env_extra)
    env.setdefault("SDL_VIDEODRIVER", "dummy")
    env.setdefault("SDL_AUDIODRIVER", "dummy")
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
        jar = install / "versions" / VERSION / f"{VERSION}.jar"
        profile = write_profile(jar, install / "assets/indexes" / f"{INDEX_ID}.json")
        cache_root = root / "cache"
        env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        def snapshot():
            return {f: hashlib.sha256(f.read_bytes()).digest() for f in install.rglob("*") if f.is_file()}
        initial = snapshot()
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
        assert manifest["format"] == 2 and manifest["version"] == VERSION, manifest
        assert manifest["assetIndex"] == INDEX_ID, manifest
        print(f"  OK prepared {len(manifest['files'])} files into {cache}")

        # 2. Every manifest entry is the file it names: size and SHA-1.
        for entry in manifest["files"]:
            if "/panorama_" in entry["path"]:
                digest = entry["sha1"]
                data = (install / "assets" / "objects" / digest[:2] / digest).read_bytes()
            else:
                with zipfile.ZipFile(manifest["sourceJar"]) as archive:
                    data = archive.read(entry["path"])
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

        args = ["--menu-smoke", str(root / "a.ppm"), "--cache", str(cache_root),
                "--size", "320x240", "--json"]
        before = run(binary, args, env)
        assert before.returncode == 0, before.stderr
        assert manifest["sourceJar"] in json.loads(before.stdout)["assets_source"]
        assert snapshot() == initial
        denied = run(binary, ["--prepare-assets", "--cache", str(install / "index"), "--json"], env)
        assert denied.returncode and not (install / "index").exists(), denied
        valid = profile.read_bytes()
        profile.unlink()
        assert run(binary, args, env).returncode, "accepted a detached jar without a profile"
        for key in ("downloads", "assetIndex"):
            invalid = json.loads(valid)
            target = invalid[key]["client"] if key == "downloads" else invalid[key]
            target["sha1"] = "0" * 40
            profile.write_text(json.dumps(invalid))
            assert run(binary, args, env).returncode, f"ignored {key} mismatch on warm start"
        profile.write_bytes(valid)
        assert snapshot() == initial
        assert list(f for f in cache_root.rglob("*") if f.is_file()) == [cache / "cache.json"]
        args[1] = str(root / "b.ppm")
        assert run(binary, args + ["--assets", str(root / "absent")], env).returncode != 0
        obj = next((install / "assets" / "objects").glob("*/*"))
        original = obj.read_bytes()
        obj.write_bytes(b"x" * len(original))
        broken = run(binary, args, env)
        assert broken.returncode and "panorama_" in broken.stdout and not Path(args[1]).exists()
        obj.write_bytes(original)
        wordmark = next(e for e in manifest["files"] if e["path"].endswith("/minecraft.png"))
        wordmark["sha1"] = "0" * 40
        (cache / "cache.json").write_text(json.dumps(manifest))
        broken = run(binary, args, env)
        assert broken.returncode and "minecraft.png" in broken.stdout, broken
        # Even a complete legacy tree must never stand in for a missing installation.
        for entry in manifest["files"]:
            path = cache / entry["path"]
            path.parent.mkdir(exist_ok=True, parents=True)
            with zipfile.ZipFile(manifest["sourceJar"]) as archive:
                path.write_bytes(original if "/panorama_" in entry["path"] else archive.read(entry["path"]))
        manifest["format"] = 1
        (cache / "cache.json").write_text(json.dumps(manifest))
        assert run(binary, args, env).returncode == 0
        assert json.loads((cache / "cache.json").read_text())["format"] == 2
        install.rename(root / "disconnected")
        args[1] = str(root / "missing.ppm")
        for fmt in (2, 1):
            if fmt == 1:
                (cache / "cache.json").write_text(json.dumps(manifest))
            absent = run(binary, args, env)
            assert absent.returncode and "prepare-assets" in absent.stdout and not Path(args[1]).exists()
        print("  OK only metadata persisted, verified live bytes, refused legacy copies")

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
