#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Per-shape collision on the real client path (14C-6..14C-11).

A client that treats every `blocksMotion()` block as a full cube is wrong for
the shapes vanilla gives its own code: a slab is half a cell, a stair's step is
at its own height, and a fence is a 0.25-wide post (1.5 tall for collision).
`--world-shapes` drives the frame loop itself on a fixed 1/60 s step while the
server owns the geometry: the client asks the server's own `/setblock` for a
bottom slab, a straight stair, a stone block level with the stair's top and a
fence on it, all hanging in the air, then `/tp`s above the slab and lets the
loop fall and walk.

  * the fall lands on the slab's own top — half a block above its base, where a
    cube would have put the feet a whole block up;
  * the walk crosses from the slab onto the stair's base at the same height, and
    then climbs the step, another half block up, ending with the feet a whole
    block above the stair's base just past the step's face. The command can
    only set a block's default state, so the stair faces north and the walk
    goes backwards. Without auto-step the walk would stop at the step's face
    with the feet still at the base's half, which is what 14C-6 saw;
  * the walk then crosses onto the stone (level with the step's top) and stops
    at the fence's post: the feet stay a whole block above the base, but the
    stop is 0.925 into the fence's cell rather than the cell's face at 1.3,
    because the post is the 6..10 px column in the middle, not a cube;
  * with the fence taken away and two more stones laid north, the walk goes on
    into a pane's post, stopping 0.8625 into the pane's cell — 0.1375 short of
    its near face, the post's 7-px face less the 0.3 half-width; a pane is a
    whole block tall, so no step;
  * the pane is swapped for a closed gate, and the walk stops at its 4-px
    plane, 0.925 into the gate's cell instead of 1.3 — the plane is centred, so
    it stops where a fence's post would: a closed gate is a thin plane across
    the cell (and 1.5 tall, so it is not stepped either);
  * the gate is swapped for a shut door and the loop teleports onto a stone
    behind it: the command can only set the door's default state, a north-facing
    lower half whose 3-px panel stands against the cell's south face. The
    southward walk crosses the cell's boundary — 13 px of empty cell before the
    panel — and stops 0.5125 in, where a cube's face at that boundary would have
    stopped it 0.3 outside, 0.8125 short. The panel fills its cell, so it is not
    stepped;
  * the door is then taken away and a chest set beyond it, on the stone the
    door stood on: the walk goes on north into the chest's 14-px box, which
    vanilla insets 1 px from every side but the floor, and stops 1.2375 into
    its cell — 1 px past where a cube's face at the cell boundary (1.3) would
    have stopped it. Fourteen pixels is above the 0.6 step, so it is not
    climbed.

The boxes themselves — every stair variant, a fence's post and arms, a wall's
post, arms and `up=false` shape, a pane's cross, a gate's plane and empty open
state, a door's four facings, both halves and both hinges of an open leaf, and
a chest's box — are pinned by `plusmc-client-player-test` (`check_shapes`) against
the game's own collision data; this run pins the ones the server actually sent,
through the client's own store and step.

Run: block_shapes_test.py <plusmc-client> <plusmc>
"""

from __future__ import annotations

import json
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
from world_mesh_test import (BLOCK_TEXTURES, HOST, make_install,  # noqa: E402
                             run_client, wait_listening)

VIEW_DISTANCE = 3


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: block_shapes_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-shapes-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache = root / "cache"
        made = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"],
                          {"PLUSMC_MINECRAFT_DIR": str(install)})
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        installed_env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        if not wire_client.require_vanilla_data(data):
            return 77
        log: list[str] = []
        proc = None
        try:
            proc, port = wire_client.start_server(
                [str(server), "--host", HOST, "--port", "0", "--motd", "block shapes",
                 "--offline-mode", "--gamemode", "1", "--data", str(data),
                 "--worldgen", "42", "--dimension", "overworld",
                 "--view-distance", str(VIEW_DISTANCE)],
                lambda p: wait_listening(p, log),
                env={"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"},
                text=True)
            print(f"  server listening on {port}")

            image = root / "shapes.ppm"
            made = run_client(client, ["--world-shapes", str(image), "--host", HOST,
                                       "--port", str(port), "--cache", str(cache),
                                       "--json"], installed_env)
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            report = json.loads(made.stdout)
            assert report["ok"] is True, report
            assert report["world"] is True, report
            assert not report["world_error"], report
            assert report["atlas_tiles"] == len(BLOCK_TEXTURES), report
            print(f"  {report['frames']} frames, {report['stream_positions_sent']} "
                  f"position packets sent, {report['world_chunks']} chunks held")

            # The run ended from its own loop once the walk had stopped.
            assert report["shape_final"] is True, report
            cell = report["shape_cell"]
            base = cell[1]
            slab_y = report["shape_slab_y"] - base
            step_y = report["shape_step_y"] - base
            step_z = report["shape_step_z"] - cell[2]
            fence_cell = report["shape_fence_cell"]
            fence_y = report["shape_fence_y"] - base
            fence_z = report["shape_fence_z"] - fence_cell[2]
            pane_cell = report["shape_pane_cell"]
            pane_y = report["shape_pane_y"] - base
            pane_z = report["shape_pane_z"] - pane_cell[2]
            gate_cell = report["shape_gate_cell"]
            gate_y = report["shape_gate_y"] - base
            gate_z = report["shape_gate_z"] - gate_cell[2]
            door_cell = report["shape_door_cell"]
            door_y = report["shape_door_y"] - base
            door_z = report["shape_door_z"] - door_cell[2]
            chest_cell = report["shape_chest_cell"]
            chest_y = report["shape_chest_y"] - base
            chest_z = report["shape_chest_z"] - chest_cell[2]

            # The slab's own top: half a block up, not the cube's whole one.
            assert 0.45 < slab_y < 0.55, (slab_y, report)
            # The stair's base is the same half block as the slab, so crossing
            # onto it is free; the step is a further 0.5, which the auto-step
            # climbs. The feet therefore end a whole block above the stair's
            # base, on the step's own top.
            assert 0.95 < step_y < 1.05, (step_y, report)
            # The step occupies the north half of the stair's cell (the default
            # facing), and the climb happens when the box's centre reaches 0.8
            # into the cell; the lifted move carries it a little past that, onto
            # the step's top.
            assert 0.6 < step_z < 0.85, (step_z, report)
            # The fence's post is 6..10 px into its cell, so the 0.6-wide box
            # stops with its centre 0.925 into the fence's cell, 0.375 short of
            # the cell face a cube would have stopped it at (1.3). The feet are
            # still on the stone, level with the stair's step: a 1.5-tall post
            # is not something the 0.6 step lifts the walk over.
            assert 0.9 < fence_z < 0.96, (fence_z, report)
            assert 0.95 < fence_y < 1.05, (fence_y, report)
            # The pane's post is 7..9 px into its cell, one whole block tall, so
            # the box stops with its centre 0.8625 into the pane's cell and the
            # feet stay on the stone.
            assert 0.83 < pane_z < 0.90, (pane_z, report)
            assert 0.95 < pane_y < 1.05, (pane_y, report)
            # A closed gate is a 4-px plane across the cell and 1.5 tall: the
            # centred plane stops the box 0.925 into the gate's cell (a cube:
            # 1.3), and it is not stepped.
            assert 0.9 < gate_z < 0.96, (gate_z, report)
            assert 0.95 < gate_y < 1.05, (gate_y, report)
            # The shut door's 3-px panel stands against the cell's south face,
            # 13 px in from the north one, so the walk from behind it crosses the
            # cell's boundary and stops 0.5125 in — a cube's face at that
            # boundary would have stopped it 0.3 outside. The feet stay on the
            # stone: the panel fills its cell, a whole block above the floor.
            assert 0.48 < door_z < 0.55, (door_z, report)
            assert 0.95 < door_y < 1.05, (door_y, report)
            # The chest's box is inset 1 px from every side but the floor, so
            # the walk stops with its centre 1.2375 into the cell: 1 px past the
            # cube's face at the boundary (1.3), which is what proves the box
            # is the chest's and not a cube's. Fourteen pixels is above the
            # step, so the feet stay on the stone.
            assert 1.2 < chest_z < 1.27, (chest_z, report)
            assert 0.95 < chest_y < 1.05, (chest_y, report)
            print(f"  slab top {slab_y:.2f} above its base, walk climbed the stair "
                  f"to z +{step_z:.2f} with feet {step_y:.2f} up, stopped at the "
                  f"fence at z +{fence_z:.2f}, the pane at z +{pane_z:.2f}, the "
                  f"closed gate at z +{gate_z:.2f}, the shut door at z "
                  f"+{door_z:.2f} and the chest at z +{chest_z:.2f}, feet "
                  f"{chest_y:.2f} up")
            assert image.exists() and image.stat().st_size > 0
        finally:
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=20)
                except Exception:  # noqa: BLE001 - best-effort teardown
                    proc.kill()

    print("block shapes: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
