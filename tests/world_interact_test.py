#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Block interaction on the real client path (14C).

`docs/PHASE14.md` §4's 14C starts with placing and breaking a block. This test
drives the client's own click path end to end against a real server:

  * the crosshair's pick (the shared voxel clip) finds the block under the
    player, with the face ordinal the dig packet carries;
  * the dig removes it: the server's own Block Update comes back, the client
    applies it to the store, and the incremental mesh equals a from-scratch
    mesh of the same columns;
  * the placement refills that hole through the same path — the pick through the
    hole, `use_item_on` against the block below it, the server's update, the
    cell back to a solid block;
  * both round trips are measured (send to applied cell), and the final frame is
    still textured terrain.

Run: world_interact_test.py <plusmc-client> <plusmc>
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
from asset_atlas_test import read_ppm  # noqa: E402
from world_mesh_test import (BLOCK_TEXTURES, GRASS_TOP, HOST, make_install,  # noqa: E402
                             run_client, sky_colour, wait_listening)

VIEW_DISTANCE = 3


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: world_interact_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-interact-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache = root / "cache"
        made = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"],
                          {"PLUSMC_MINECRAFT_DIR": str(install)})
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        print(f"  prepared {prepared['files']} files into {cache}")
        installed_env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        if not wire_client.require_vanilla_data(data):
            return 77
        log: list[str] = []
        proc = None
        try:
            proc, port = wire_client.start_server(
                [str(server), "--host", HOST, "--port", "0", "--motd", "block interaction",
                 "--offline-mode", "--gamemode", "1", "--data", str(data),
                 "--worldgen", "42", "--dimension", "overworld",
                 "--view-distance", str(VIEW_DISTANCE)],
                lambda p: wait_listening(p, log),
                env={"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"},
                text=True)
            print(f"  server listening on {port}")

            image = root / "interact.ppm"
            started = time.time()
            made = run_client(client, ["--world-interact", str(image), "--host", HOST,
                                       "--port", str(port), "--cache", str(cache),
                                       "--json"], installed_env)
            elapsed = time.time() - started
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            if os.environ.get("PLUSMC_WORLD_DEBUG"):
                print(made.stderr[:4000])
            report = json.loads(made.stdout)
            assert report["ok"] is True, report
            assert report["world"] is True, report
            assert not report["world_error"], report
            assert report["atlas_tiles"] == len(BLOCK_TEXTURES), report
            print(f"  {report['interact_picks']} picks, "
                  f"broke {report['interact_broken']} at "
                  f"({report['interact_cell'][0]},{report['interact_cell'][1]},"
                  f"{report['interact_cell'][2]}) in "
                  f"{report['interact_break_ms']:.0f} ms, placed "
                  f"{report['interact_placed']} in {report['interact_place_ms']:.0f} ms, "
                  f"{report['interact_updates']} updates / {report['interact_acks']} acks "
                  f"in {elapsed:.1f} s")
        finally:
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    proc.kill()

        # A creative session owns its inventory: the client seeds four hotbar
        # slots, and an empty hand could not place at all.
        assert report["hotbar_seeded"] == 4, report
        # The click path: one pick to break, one to place (the second ray goes
        # through the hole).
        assert report["interact_picks"] == 2, report
        assert report["interact_breaks"] == 1, report
        assert report["interact_places"] == 1, report
        # The server agreed twice: a block update for the dig and one for the
        # placement, and one sequence ack each.
        assert report["interact_updates"] >= 2, report
        assert report["interact_acks"] >= 2, report
        # What the world actually held, from both sides: a real block went away
        # and the seeded stone came back in its place.
        assert report["interact_broken"] not in ("", "minecraft:air"), report
        assert report["interact_placed"] == "minecraft:stone", report
        assert report["interact_broken"] != report["interact_placed"], report
        # Measured, not asserted as a target: both round trips are reported and
        # have to be real numbers under the five-second wait.
        assert 0.0 < report["interact_break_ms"] < 5000.0, report
        assert 0.0 < report["interact_place_ms"] < 5000.0, report
        # The cell was remeshed in place: the incremental mesh is what a
        # from-scratch mesh of the same store would produce.
        assert report["interact_mesh_matches_rebuild"] is True, report
        assert report["interact_quads_before"] > 20000, report
        assert report["world_quads"] > 20000, report
        # The frame is drawn from the streamed, edited world, textured from the
        # prepared cache.
        width, height, pixels = read_ppm(image)
        assert (width, height) == (640, 360), (width, height)
        rows = [sky_colour(y, height) for y in range(height)]
        terrain = sum(
            1 for y in range(height // 2, height) for x in range(width)
            if pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] != rows[y])
        assert terrain > width * height // 8, f"only {terrain} terrain pixels: a hole?"
        colours = {tuple(pixels[i:i + 3]) for i in range(0, len(pixels), 3)}
        assert GRASS_TOP in colours, "the edited surface is not textured grass"
        print(f"  frame: {terrain} terrain pixels, {len(colours)} colours at "
              f"({report['camera'][0]:.2f},{report['camera'][2]:.2f})")

    print("world interact: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
