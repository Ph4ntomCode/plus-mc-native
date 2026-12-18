#!/usr/bin/env python3
"""End-to-end smoke test for plusmc-vanilla-data.

Builds two tiny fixture jars (a flat jar and a modern bundler jar with a nested
server jar), runs the tool against each, and asserts the metadata-only output.

Usage: vanilla_data_smoke.py /path/to/plusmc-vanilla-data
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import zipfile

TOOL = pathlib.Path(sys.argv[1]).resolve()

VERSION_JSON = (
    '{\n  "id": "9.9",\n  "name": "9.9",\n  "world_version": 42,\n'
    '  "protocol_version": 999,\n  "stable": true\n}\n'
).encode()
RECIPE = b'{"type": "minecraft:crafting_shapeless", "group": "smoke-test"}\n'


def make_inner_bytes() -> bytes:
    buf = tempfile.SpooledTemporaryFile()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("version.json", VERSION_JSON)
        z.writestr("pack.mcmeta", b'{"pack": {"description": "t", "pack_format": 107}}\n')
        z.writestr("data/minecraft/recipe/smoke_item.json", RECIPE)
    buf.seek(0)
    return buf.read()


def run_tool(jar: pathlib.Path, out: pathlib.Path):
    proc = subprocess.run(
        [str(TOOL), "--jar", str(jar), "--out", str(out)],
        capture_output=True,
        text=True,
        timeout=120,
    )
    if proc.returncode != 0:
        raise SystemExit(f"tool failed ({proc.returncode}):\n{proc.stdout}\n{proc.stderr}")


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="plusmc-smoke-") as td:
        root = pathlib.Path(td)

        # 1) Flat (non-bundler) jar.
        installation = root / "server"
        installation.mkdir()
        flat_jar = installation / "flat.jar"
        with zipfile.ZipFile(flat_jar, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("version.json", VERSION_JSON)
            z.writestr("data/minecraft/recipe/smoke_item.json", RECIPE)
        out_flat = root / "out-flat"
        run_tool(flat_jar, out_flat)
        assert [f.relative_to(out_flat).as_posix() for f in out_flat.rglob("*") if f.is_file()] == ["9.9/compatibility.json"]
        idx = json.loads((out_flat / "9.9" / "compatibility.json").read_text())
        assert idx == {"id": "9.9", "protocol_version": 999, "world_version": 42}, idx
        original = flat_jar.read_bytes()
        for target in (installation, installation / "subdirectory" / "metadata"):
            denied = subprocess.run([str(TOOL), "--jar", str(flat_jar), "--out", str(target)],
                                    capture_output=True)
            assert denied.returncode and list(installation.iterdir()) == [flat_jar]
            assert flat_jar.read_bytes() == original
        for link in (os.link, os.symlink):
            target = root / link.__name__ / "9.9" / "compatibility.json"
            target.parent.mkdir(parents=True)
            try:
                link(flat_jar, target)
            except OSError:
                if os.name == "nt" and link is os.symlink:
                    continue
                raise
            denied = subprocess.run([str(TOOL), "--jar", str(flat_jar), "--out",
                                     str(target.parents[1])], capture_output=True)
            assert denied.returncode and flat_jar.read_bytes() == original
        print("flat jar and linked output refusal: OK")

        # 2) Bundler jar (26.x style): real server nested under META-INF/versions/.
        inner = make_inner_bytes()
        bundler = installation / "server-bundler.jar"
        with zipfile.ZipFile(bundler, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("META-INF/MANIFEST.MF", b"Manifest-Version: 1.0\n")
            z.writestr("META-INF/versions/9.9/server-9.9.jar", inner)
            z.writestr("net/minecraft/bundler/Main.class", b"\xca\xfe\xba\xbe")
        out_bundle = root / "out-bundle"
        before = bundler.read_bytes()
        sentinel = installation / "server-bundler-nested.jar"
        sentinel.write_bytes(b"untouched")
        run_tool(bundler, out_bundle)
        assert sentinel.read_bytes() == b"untouched" and bundler.read_bytes() == before
        assert [f.relative_to(out_bundle).as_posix() for f in out_bundle.rglob("*") if f.is_file()] == ["9.9/compatibility.json"]
        idx = json.loads((out_bundle / "9.9" / "compatibility.json").read_text())
        assert idx == {"id": "9.9", "protocol_version": 999, "world_version": 42}, idx
        print("bundler jar: OK")

    print("PASS")


if __name__ == "__main__":
    main()
