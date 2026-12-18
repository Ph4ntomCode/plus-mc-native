#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Server-authoritative position on the real client path (14C-5).

The frame loop's reconcile path only runs when a `player_position` packet
arrives *after* the loop has started. A normal session never sees one: plus-mc
sends the packet on a teleport, and the join teleport lands before the loop
begins, so the path used to be compile-verified only. This run drives the loop
itself (`--world-reconcile`) on a fixed 1/60 s walk, reporting at 20 Hz, while
the client asks the server's own `/tp` command to move it mid-play twice:

  * the first teleport lands while the history still holds the client's own
    input, so the client folds the packet (plus-mc sends it absolute, with no
    relative bits), rewinds to the tick the last report described and replays
    its input over the server's position: the correction is taken, and the
    result moves off the raw packet by the input the server had not seen;
  * the second lands after 150 ticks without a report, so the tick the last
    report described has fallen out of the 64-tick history: the client snaps to
    the server's state and drops the velocity it was carrying — a correction is
    not motion, so keeping it would fling the player out of place.

What it does not cover: a packet with relative fields set, because plus-mc's
teleport writer always sends an empty relative set. The fold's arithmetic is
pinned by `plusmc-client-player-test` (`check_reconciliation`).

Run: position_reconcile_test.py <plusmc-client> <plusmc>
"""

from __future__ import annotations

import json
import math
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
from world_mesh_test import (BLOCK_TEXTURES, HOST, make_install,  # noqa: E402
                             run_client, wait_listening)

VIEW_DISTANCE = 3


def distance(a, b) -> float:
    return math.dist(tuple(a), tuple(b))


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: position_reconcile_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-reconcile-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache = root / "cache"
        made = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"],
                          {"PLUSMC_MINECRAFT_DIR": str(install)})
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        # From here on the client cannot read the install: the atlas it draws
        # came from the prepared cache.
        installed_env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        if not wire_client.require_vanilla_data(data):
            return 77
        log: list[str] = []
        proc = None
        try:
            proc, port = wire_client.start_server(
                [str(server), "--host", HOST, "--port", "0", "--motd", "reconcile",
                 "--offline-mode", "--gamemode", "1", "--data", str(data),
                 "--worldgen", "42", "--dimension", "overworld",
                 "--view-distance", str(VIEW_DISTANCE)],
                lambda p: wait_listening(p, log),
                env={"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"},
                text=True)
            print(f"  server listening on {port}")

            image = root / "reconcile.ppm"
            made = run_client(client, ["--world-reconcile", str(image), "--host", HOST,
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

            # Both teleports really arrived mid-play and the run ended from its
            # own loop rather than the frame cap.
            assert report["reconcile_packets"] == 2, report
            assert report["reconcile_final"] is True, report

            packet = report["reconcile_packet"]
            folded = report["reconcile_folded"]
            before = report["reconcile_before"]
            after = report["reconcile_after"]
            # plus-mc's teleport carries an empty relative set, so the fold is
            # identity — and the packet really is the /tp target, not the old
            # position (the client walked away from it before the correction).
            assert report["reconcile_relative_bits"] == 0, report
            assert distance(packet, folded) < 1e-9, (packet, folded)
            correction = distance(before, folded)
            assert correction > 20.0, (before, folded)

            # The first correction: the client rewound to the server's tick and
            # replayed its own input, so the result is near the packet but not on
            # it — the replay moved the player by the input the server had not
            # seen yet.
            assert report["reconcile_replayed"] == 1, report
            replayed_input = distance(after, folded)
            assert replayed_input > 0.05, (after, folded)
            assert replayed_input < 20.0, (after, folded)
            print(f"  /tp #1: packet {tuple(round(v, 2) for v in packet)}, correction "
                  f"{correction:.1f} blocks, replayed {replayed_input:.2f} blocks of "
                  f"own input")

            # The second correction fell outside the history: a snap, and the
            # velocity the client was carrying (a fall) is dropped with it.
            assert report["reconcile_snapped"] == 1, report
            assert report["reconcile_velocity_before"] > 0.5, report
            assert report["reconcile_velocity_after"] == 0.0, report
            print(f"  /tp #2: snap dropped velocity "
                  f"{report['reconcile_velocity_before']:.1f} -> "
                  f"{report['reconcile_velocity_after']:.1f}")
            assert image.exists() and image.stat().st_size > 0
        finally:
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=20)
                except Exception:  # noqa: BLE001 - best-effort teardown
                    proc.kill()

    print("position reconcile: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())