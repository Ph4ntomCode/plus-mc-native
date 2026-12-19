#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Only a live installation can supply preview textures."""

from __future__ import annotations

import json
import os
import zipfile
import sys
import tempfile
from pathlib import Path

from PIL import Image

TOOLS = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS))

from block_textures import BlockTextures, find_texture_source  # noqa: E402


def write_tree(root: Path) -> None:
    minecraft = root / "assets" / "minecraft"
    for kind in ("blockstates", "models/block", "textures/block"):
        (minecraft / kind).mkdir(parents=True, exist_ok=True)
    (minecraft / "blockstates" / "test_block.json").write_text(json.dumps({
        "variants": {"": {"model": "minecraft:block/test_block"}}
    }))
    (minecraft / "models" / "block" / "test_block.json").write_text(json.dumps({
        "textures": {"all": "minecraft:block/test_block"}
    }))
    Image.new("RGBA", (16, 16), (10, 20, 30, 255)).save(
        minecraft / "textures" / "block" / "test_block.png")


def check_source(source: Path) -> None:
    textures = BlockTextures(source)
    try:
        appearance = textures.appearance("minecraft:test_block")
        assert len(appearance.parts) == 1
        assert len(appearance.parts[0].elements) == 1
        assert textures.corpus("block") == ["block/test_block.png"]
        image = textures.texture("block/test_block")
        assert image is not None
        assert image.getpixel((0, 0)) == (10, 20, 30, 255)
    finally:
        textures.close()


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="plusmc-assets-") as tmp:
        root = Path(tmp)
        write_tree(root)
        jar = root / "versions/test/test.jar"
        jar.parent.mkdir(parents=True)
        with zipfile.ZipFile(jar, "w") as archive:
            for path in (root / "assets").rglob("*.*"):
                archive.write(path, path.relative_to(root))
        from asset_cache_test import write_profile
        index = root / "assets/indexes/7.json"
        index.parent.mkdir()
        index.write_text('{"objects":{}}')
        write_profile(jar, index)
        os.environ.pop("PLUSMC_CLIENT_JAR", None)
        os.environ["PLUSMC_MINECRAFT_DIR"] = str(root)
        check_source(jar)
        for tree in (root, root / "assets"):
            try:
                check_source(tree)
            except ValueError:
                continue
            raise AssertionError("accepted a detached asset tree")
        repo = root / "repo"
        write_tree(repo / "data/vanilla/26.3")
        assert find_texture_source(repo) == jar.resolve()
        jar.write_bytes(jar.read_bytes() + b" ")
        try:
            find_texture_source(repo)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted a jar with a mismatched profile")
        jar.unlink()
        assert find_texture_source(repo) is None

    print("Installed texture source and detached tree refusal passed")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
