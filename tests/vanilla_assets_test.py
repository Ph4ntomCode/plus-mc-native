#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Audit a synthetic installed profile and verify metadata-only output."""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
from unittest.mock import patch
import sys
import tempfile
import zipfile
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS))

from installed_pack import installed_pack  # noqa: E402
from check_game_resources import installed_digests, inspect_file  # noqa: E402
from vanilla_assets import audit_assets, safe_asset_rel  # noqa: E402


def make_jar(path: Path) -> None:
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("data/minecraft/test/sub/entry.json", b"{}")
        archive.writestr("version.json", json.dumps({"id": "test-1"}))
        archive.writestr("assets/minecraft/textures/block/stone.png", b"jar-stone")
        archive.writestr("assets/minecraft/models/block/stone.json",
                         b'{"parent":"block/cube_all"}')
        archive.writestr("assets/minecraft/lang/en_us.json", b'{"stone":"Stone"}')
        archive.writestr("assets/realms/lang/en_us.json", b'{"realms":"Realms"}')
        # A malicious name must be skipped, not written outside the tree.
        archive.writestr("assets/../escape.txt", b"bad")


def add_object(root: Path, logical: str, data: bytes) -> dict:
    digest = hashlib.sha1(data).hexdigest()
    path = root / "objects" / digest[:2] / digest
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return logical, {"hash": digest, "size": len(data)}


def make_assets(root: Path) -> None:
    objects = {}
    for logical, entry in (
        add_object(root, "minecraft/sounds/random/click.ogg", b"OggS-click"),
        # The store is authoritative: this overrides the jar's stone texture.
        add_object(root, "minecraft/textures/block/stone.png", b"store-stone"),
        add_object(root, "icons/icon_16x16.png", b"icon"),
    ):
        objects[logical] = entry
    objects["minecraft/sounds/missing.ogg"] = {"hash": "0" * 40, "size": 10}
    (root / "indexes").mkdir(parents=True)
    (root / "indexes" / "7.json").write_text(json.dumps({"objects": objects}))


def check_generators(root: Path) -> None:
    def run(name, *args):
        return subprocess.run([sys.executable, TOOLS / f"gen_{name}_table.py", *args],
                              cwd=root, capture_output=True, text=True)

    for name in ("animal_food", "collision", "entity_tracking", "mob", "random_tick"):
        result = run(name)
        assert result.returncode and "Decompiled game inputs are disabled" in result.stderr, name
    for name, option in (("potion", "--java-dir"), ("fire", "--decomp"),
                         ("biome_spawn", "--biomes"), ("block_item", "--blocks-java")):
        extra = ["--tsv", "local.tsv"] if name == "block_item" else []
        result = run(name, option, "legacy", *extra)
        assert result.returncode == 2 and option in result.stderr, result.stderr
    assert not list(root.iterdir())

    report = {state: {"serverbound": {"minecraft:test": {"protocol_id": 0}}}
              for state in ("handshake", "status", "login", "configuration", "play")}
    (root / "packets.json").write_text(json.dumps(report))
    result = run("protocol", "--packets-json", "packets.json", "--header", "ids.h", "--tsv", "ids.tsv")
    assert result.returncode == 0, result.stderr
    assert (root / "ids.tsv").read_text().count("minecraft:test") == len(report)
    assert 'kServerboundPlayPackets' in (root / "ids.h").read_text()
    (root / "potions.tsv").write_text("name\tid\teffect\tduration\tamplifier\nminecraft:test\t0\t-\t0\t0\n")
    result = run("potion", "--tsv", "potions.tsv", "--header", "potion.h")
    assert result.returncode == 0, result.stderr
    assert 'kPotionCount = 1' in (root / "potion.h").read_text()


def main() -> int:
    assert safe_asset_rel("minecraft/sounds/a.ogg") == "minecraft/sounds/a.ogg"
    assert safe_asset_rel("../escape") is None
    assert safe_asset_rel("minecraft/../escape") is None
    assert safe_asset_rel("/absolute") is None
    assert safe_asset_rel("minecraft\\escape") is None

    with tempfile.TemporaryDirectory(prefix="plusmc-assets-") as tmp:
        root = Path(tmp)
        check_generators(root)
        jar = root / "game/versions/test/client-test.jar"
        jar.parent.mkdir(parents=True)
        make_jar(jar)
        game_assets = root / "game/assets"
        make_assets(game_assets)
        from asset_cache_test import write_profile
        index = game_assets / "indexes/7.json"
        write_profile(jar, index)
        with patch.dict(os.environ, PLUSMC_MINECRAFT_DIR=str(root / "game"), PLUSMC_CLIENT_JAR=""):
            original = {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}
            pack = installed_pack("test")
            with pack.archive:
                assert not list((pack / "test").glob("*.json"))
                entry, = (pack / "test").rglob("*.json")
                assert entry.read_text() == "{}" and entry.parent.name == "sub"
                try:
                    pack / "../outside"
                except ValueError:
                    pass
                else:
                    raise AssertionError("accepted datapack traversal")
            assert original == {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}
            try:
                installed_pack("missing")
            except SystemExit:
                pass
            else:
                raise AssertionError("substituted another game version")
        digests = installed_digests(jar)
        renamed = root / "unrelated.bin"
        for declaration in (b"constexpr WgPieceBlock blocks[5] = {};", b"WgFossilBlock data[] = {};",
                            b"WgPieceJigsaw joints[4] = {};", b"uint16_t kWgPiecePaletteStates[2];"):
            renamed.write_bytes(declaration)
            assert list(inspect_file(renamed, "src/world/test.h", set())) == ["src/world/test.h"]
        renamed.write_bytes(b"jar-stone")
        assert list(inspect_file(renamed, renamed.name, digests)) == [renamed.name]
        with zipfile.ZipFile(renamed, "w") as archive:
            archive.writestr("a/b.bin", b"OggS-click")
            archive.writestr("Assets/Minecraft/other.bin", b"original")
            archive.writestr("assets/mod/ok.bin", b"original")
        assert list(inspect_file(renamed, renamed.name, digests)) == [
            "unrelated.bin!a/b.bin", "unrelated.bin!Assets/Minecraft/other.bin"]
        assert list(inspect_file(renamed, renamed.name, set())) == [
            "unrelated.bin!Assets/Minecraft/other.bin"]
        out = root / "out"

        result = audit_assets(
            client_jar=jar,
            assets_dir=game_assets,
            index_id="7",
            out=out,
            repo=root,
        )
        assert result["version"] == "test-1", result
        assert result["assetIndex"] == "7", result
        assert result["indexAvailable"] is True, result
        assert result["fromJar"] == 4, result
        assert result["fromIndex"] == 3, result
        assert result["files"] == 6, result
        assert result["missingCount"] == 1, result
        assert result["missingObjects"][0] == "minecraft/sounds/missing.ogg", result
        assert result["skippedCount"] == 1, result

        assert list(out.iterdir()) == [out / "_manifest.json"]
        manifest = json.loads((out / "_manifest.json").read_text())
        assert manifest["files"] == 6 and manifest["missingCount"] == 1, manifest

        jar_only = audit_assets(
            client_jar=jar,
            assets_dir=None,
            index_id=None,
            out=root / "jar-only",
            repo=root,
        )
        assert jar_only["indexAvailable"] is False, jar_only
        assert jar_only["files"] == 4, jar_only
        assert list((root / "jar-only").iterdir()) == [root / "jar-only" / "_manifest.json"]

        for dest in (root / "game/report", root / "report"):
            if dest.name == "report" and dest.parent == root:
                index.write_bytes(index.read_bytes() + b" ")
            try:
                audit_assets(client_jar=jar, assets_dir=game_assets, index_id="7", out=dest)
            except ValueError:
                assert not dest.exists()
                continue
            raise AssertionError("accepted an in-game output path or mismatched index")

    print("ok: jar + index audit, precedence, missing object and traversal checks")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
