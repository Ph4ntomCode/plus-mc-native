#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Real-asset client world smoke with both native client mod samples.

Builds `rust-hud` and `cpp-hud` with the mod build CLI, prepares a read-only
asset cache from an installed Minecraft version, starts the real server with
generated terrain, and runs `plusmc-client --world-smoke` with both mods
loaded. The test checks:

  * the report shows a real vanilla world frame with two loaded mods;
  * both mods drew their opaque overlay into the rendered world frame (the
    shared magenta panel plus each sample's own marker colour);
  * each mod received SERVER_JOIN with the local player name after its
    enable callback, then world-frame callbacks, then SERVER_LEAVE with the
    same name, all before its disable callback;
  * the server recorded the same player joining and leaving.

Assets come from `--assets <install-root-or-jar>`, `PLUSMC_MINECRAFT_DIR`, or
the client's normal install discovery. Without an installed Minecraft version
or `data/vanilla` the test exits 77 (skip); CI has no game assets.

Run: client_real_world_mods_test.py <plusmc-client> <plusmc> <plusmc-mod> <repo>
                                    [--assets <path>] [--evidence <dir>]
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from client_ppm import CPP_MARKER, OVERLAY, RUST_MARKER, pixel, read_ppm  # noqa: E402
import plugin_test  # noqa: E402

HOST = "127.0.0.1"
MODS = ("rust-hud", "cpp-hud")


def run(arguments, env=None, timeout=300):
    return subprocess.run([str(argument) for argument in arguments], capture_output=True,
                          text=True, timeout=timeout, env=env)


def install_root_for(assets: Path) -> Path:
    return assets.parent.parent.parent if assets.is_file() else assets


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("client", type=Path)
    parser.add_argument("server", type=Path)
    parser.add_argument("mod_cli", type=Path)
    parser.add_argument("root", type=Path)
    parser.add_argument("--assets", type=Path,
                        help="Minecraft install root (containing versions/) or version jar")
    parser.add_argument("--evidence", type=Path,
                        help="Copy the rendered frame, report and logs into this directory")
    parser.add_argument("--name", default="ModBot")
    args = parser.parse_args()

    client = args.client.resolve()
    server = args.server.resolve()
    mod_cli = args.mod_cli.resolve()
    repo = args.root.resolve()
    env = dict(os.environ)
    env.update({"SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"})
    data_root = repo / "data" / "vanilla"
    if not data_root.is_dir():
        print("SKIP: data/vanilla is missing; the real-asset server cannot start",
              flush=True)
        return 77

    with tempfile.TemporaryDirectory(prefix="plusmc-real-world-mods-") as temporary:
        workspace = Path(temporary)

        # 1. Index the installed game into a private cache. Nothing is copied
        # into or changed in the game tree.
        cache = workspace / "cache"
        prepare = [client, "--prepare-assets", "--cache", str(cache), "--json"]
        if args.assets is not None:
            assets = args.assets.resolve()
            assert assets.exists(), f"asset path does not exist: {assets}"
            prepare[2:2] = ["--assets", str(assets)]
            env["PLUSMC_MINECRAFT_DIR"] = str(install_root_for(assets))
        made = run(prepare, env=env, timeout=180)
        if made.returncode != 0:
            output = made.stdout + made.stderr
            if args.assets is None and ("no Minecraft install" in output or
                                        "no client jar" in output):
                print("SKIP: no installed Minecraft version for the real-asset smoke",
                      flush=True)
                return 77
            raise AssertionError(f"asset preparation failed ({made.returncode}):\n{output}")
        prepared = json.loads(made.stdout.strip().splitlines()[-1])
        assert prepared.get("ok") is True, prepared
        assert prepared.get("version"), prepared
        print(f"  prepared assets: version {prepared['version']}, "
              f"{prepared['files']} files, {prepared['bytes']} bytes")

        # 2. Build both sample client mods with the real mod build CLI.
        build_out = workspace / "mod-build"
        for sample in ("client-rust", "client-cpp"):
            built = run([mod_cli, "build", repo / "examples" / sample, "--root", str(repo),
                         "--targets", "host", "--out", str(build_out)], env=env,
                        timeout=600)
            assert built.returncode == 0, (
                f"plusmc-mod build {sample} failed ({built.returncode}):\n"
                f"{built.stdout}{built.stderr}")
        host_target = run([mod_cli, "host"], env=env, timeout=30)
        assert host_target.returncode == 0 and host_target.stdout.strip(), host_target
        target = host_target.stdout.strip().splitlines()[-1].strip()
        mods_dir = workspace / "mods"
        for name in MODS:
            staged = build_out / target / name
            manifest = staged / "+mc-client.toml"
            libraries = [path for path in staged.iterdir()
                         if path.suffix in (".dll", ".dylib", ".so")]
            assert manifest.is_file() and len(libraries) == 1, (
                f"unexpected build output for {name}: {list(staged.iterdir())}")
            shutil.copytree(staged, mods_dir / name)
        print(f"  built client mods for {target}: {', '.join(MODS)}")

        # 3. Start the real server on generated terrain and run the world smoke.
        server_log = workspace / "server.log"
        proc = None
        try:
            proc, port = plugin_test.start(
                server, data_root,
                ["--worldgen", "42", "--dimension", "overworld", "--view-distance", "3"],
                str(server_log),
                {"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"})
            print(f"  server listening on {port}")
            image = workspace / "world-mods.ppm"
            result = run([client, "--world-smoke", image, "--host", HOST, "--port", str(port),
                          "--cache", str(cache), "--mods", str(mods_dir),
                          "--name", args.name, "--frames", "2", "--json"],
                         env=env, timeout=300)
            assert result.returncode == 0, (
                f"client world smoke failed ({result.returncode}):\n"
                f"{result.stdout}{result.stderr}")
        finally:
            if proc is not None:
                _code, server_text = plugin_test.stop(proc, str(server_log))
            else:
                server_text = ""

        report = json.loads(result.stdout.strip().splitlines()[-1])
        assert report.get("ok") is True, report
        assert report.get("world") is True and not report.get("world_error"), report
        assert report.get("assets") == "vanilla", report
        assert report.get("frames") == 2, report
        assert report.get("frame_stable") is True, report
        assert report.get("world_chunks", 0) >= 49, report
        assert report.get("world_sections", 0) > 0, report
        assert report.get("world_quads", 0) > 0, report
        assert report.get("world_triangles", 0) > 0, report
        assert report.get("mods_loaded") == 2, report
        assert report.get("mod_frames") == 2, report
        assert report.get("mod_ticks", 0) >= 1, report
        assert report.get("distinct_colours", 0) > 64, report

        # Order the logged callbacks once: load, enable, join, all frame logs,
        # leave, disable for each mod.
        stderr = result.stderr
        lines = stderr.splitlines()
        lifecycle = {
            "cpp-hud": [
                "client-mods: [cpp-hud] info: cpp-hud load",
                "client-mods: [cpp-hud] info: cpp-hud enable",
                f"client-mods: [cpp-hud] info: cpp-hud server join: {args.name}",
                f"client-mods: [cpp-hud] info: cpp-hud server leave: {args.name}",
                "client-mods: [cpp-hud] info: cpp-hud disable",
            ],
            "rust-hud": [
                "client-mods: [rust-hud] info: rust-hud loaded",
                "client-mods: [rust-hud] info: rust-hud enabled",
                f"client-mods: [rust-hud] info: rust-hud server join: {args.name}",
                f"client-mods: [rust-hud] info: rust-hud server leave: {args.name}",
                "client-mods: [rust-hud] info: rust-hud disabled",
            ],
        }

        def position(line: str) -> int:
            matches = [index for index, text in enumerate(lines) if text == line]
            assert len(matches) == 1, (
                f"expected one log line {line!r}, found {len(matches)}:\n{stderr[-3000:]}")
            return matches[0]

        for mod, required in lifecycle.items():
            load_at, enable_at, join_at, leave_at, disable_at = (
                position(line) for line in required)
            assert load_at < enable_at < join_at < leave_at < disable_at, (
                mod, load_at, enable_at, join_at, leave_at, disable_at)
            frames = [index for index, text in enumerate(lines)
                      if text.startswith(f"client-mods: [{mod}] info: {mod}") and
                      " frame" in text]
            assert frames, f"{mod} had no world-frame log:\n{stderr[-3000:]}"
            assert all(join_at < index < leave_at for index in frames), (
                f"{mod} frame callback did not run between join and leave: "
                f"frames at {frames}, join {join_at}, leave {leave_at}")
            # cpp-hud logs every world frame (two in this batch); rust-hud logs
            # its first world frame once. Every expected callback must be present
            # and must occur before the leave callback.
            expected_frames = 2 if mod == "cpp-hud" else 1
            assert len(frames) == expected_frames, (mod, frames)
        assert f"{args.name} joined the game" in server_text, server_text[-1500:]
        assert f"{args.name} disconnected" in server_text, server_text[-1500:]

        # 4. The saved frame is the real world with both mods' overlay on top:
        # the shared magenta panel, each sample's own marker colour, and text.
        width, height, pixels = read_ppm(image)
        assert (width, height) == (640, 360), (width, height)
        assert pixel(pixels, width, 12, 12) == OVERLAY, pixel(pixels, width, 12, 12)
        assert pixel(pixels, width, 35, 35) == OVERLAY, pixel(pixels, width, 35, 35)
        assert pixel(pixels, width, 11, 11) != OVERLAY, pixel(pixels, width, 11, 11)
        assert pixel(pixels, width, 15, 47) == RUST_MARKER, pixel(pixels, width, 15, 47)
        assert pixel(pixels, width, 27, 47) == CPP_MARKER, pixel(pixels, width, 27, 47)
        white = any(pixel(pixels, width, x, y) == (255, 255, 255)
                    for y in range(14, 36) for x in range(40, 170))
        assert white, "client mod overlay text missing from the rendered world frame"

        if args.evidence is not None:
            evidence = args.evidence.resolve()
            evidence.mkdir(parents=True, exist_ok=True)
            shutil.copy2(image, evidence / "world-mods.ppm")
            (evidence / "client.json").write_text(json.dumps(report, indent=2) + "\n",
                                                  encoding="utf-8")
            (evidence / "client.stderr.log").write_text(stderr, encoding="utf-8")
            (evidence / "server.log").write_text(server_text, encoding="utf-8")

        print(f"  world: {report['world_chunks']} chunks, {report['world_sections']} sections, "
              f"{report['world_quads']} quads, {report['world_triangles']} triangles, "
              f"{report['distinct_colours']} colours")
        print(f"  mods: loaded={report['mods_loaded']} frames={report['mod_frames']} "
              f"ticks={report['mod_ticks']}")
        for mod in MODS:
            print(f"  {mod}: join/leave received for {args.name}, frame drawn between them")
        print("PASS real-asset client world smoke with Rust and C++ client mods")
    return 0


if __name__ == "__main__":
    sys.exit(main())
