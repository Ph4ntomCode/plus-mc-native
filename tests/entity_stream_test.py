#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Entities on the real client path (14C, the entities slice).

The server's relay pairs a viewer with the entities it tracks: Add Entity when
the relationship starts, Entity Position Sync for its position, Remove Entities
when it ends. This test watches the client's own store take that stream end to
end, twice, against a real server and real connections:

  * **A pig's whole life.** A second connection (the summoner) summons a real pig
    four blocks away and a little above the ground, so the server's physics moves
    it and the relay has a position to sync. The client — already running and
    waiting, which is what makes the wait a measurement rather than a guess —
    takes the Add Entity, stops waiting, turns to it, takes a position sync, and
    draws its first frame with the pig on it. The summoner then kills it
    (`/mobs kill`); the client's second frame is drawn only after the Remove
    Entities has landed, so the difference between the two images is the
    billboard the pig owned.
  * **Another player.** A real second client joins and stands twelve blocks
    away; this client joins afterwards, so the server's join burst pairs it with
    that peer's player entity through the same relay. The client draws it, at the
    player type id, and the pixels of its colour are in the frame.

The world is the committed flat capture, natural spawning is off, so every
entity under test is one this script created.

Run: entity_stream_test.py <plusmc-client> <plusmc>
"""

from __future__ import annotations

import json
import os
import struct
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
import mob_visibility_test as mobs  # noqa: E402
from asset_atlas_test import read_ppm  # noqa: E402
from world_mesh_test import (BLOCK_TEXTURES, HOST, make_install, run_client,  # noqa: E402
                             sky_colour, wait_listening)

VIEW_DISTANCE = 3
WAIT_MS = 30000
# Phase A's `PLUSMC_PLAYER_TRACKING_RANGE`: the summoner has to stand beside the
# pig, so the player relay must never pair it with the client. 0 is *not* that
# value — main.cpp parses 1..32768, so "0" is out of range and silently keeps the
# default 48 — and one block is the parser's floor, far under the ~6.5 blocks
# that separate the client from the summon. The hysteresis goes to 0 with it so
# the drop range is the same block and a pair cannot be kept either. Set
# PLUSMC_ENTITY_TEST_RANGE=48 to watch the gate fail: the summoner's own
# movement then pairs it and the store holds two entities.
PHASE_A_PLAYER_RANGE = int(os.environ.get("PLUSMC_ENTITY_TEST_RANGE", "1"))
# Four blocks east of the summoner and three above the capture's surface
# (`tests/mob_visibility_test.py` PLATFORM), so the pig falls and the relay has
# a position to send. 101 is 777's pig and 159 its player
# (`src/world/mob_table.h`, `src/protocol/ids.h`).
SUMMON_SPOT = (8.5, -57.0, 14.5)
PLAYER_SPOT = (8.5, -60.0, 20.5)
PIG_TYPE = 101
PLAYER_TYPE = 159


def start_server(server: Path, root: Path, data: Path, log: list[str],
                 player_range: int | None = None, hysteresis: int | None = None):
    """A server on the flat capture, with natural spawning off.

    `player_range` is `PLUSMC_PLAYER_TRACKING_RANGE`, in blocks. It cannot be 0:
    main.cpp clamps it to 1..32768 and an out-of-range value leaves the 48-block
    default in place, so "off" is the parser's floor of one block (see
    `PHASE_A_PLAYER_RANGE`), with `PLUSMC_PLAYER_TRACKING_HYSTERESIS=0` so the
    drop range is the same one block and a pair cannot be kept either.
    """
    world = root / "world"
    region = world / "dimensions" / "minecraft" / "overworld" / "region"
    region.mkdir(parents=True)
    shutil.copyfile(Path(__file__).resolve().parent / "fixtures" / "r.0.0.mca",
                    region / "r.0.0.mca")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_MOB_SPAWNING"] = "0"
    if player_range is not None:
        env["PLUSMC_PLAYER_TRACKING_RANGE"] = str(player_range)
    if hysteresis is not None:
        env["PLUSMC_PLAYER_TRACKING_HYSTERESIS"] = str(hysteresis)
    return wire_client.start_server(
        [str(server), "--host", HOST, "--port", "0", "--motd", "entities",
         "--offline-mode", "--gamemode", "1", "--data", str(data),
         "--world", str(world), "--no-flat-world", "--view-distance", str(VIEW_DISTANCE)],
        lambda p: wait_listening(p, log), env=env, text=True)


def stop(proc) -> None:
    if proc is None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=20)
    except subprocess.TimeoutExpired:
        proc.kill()


def pixels_of(pixels: bytes, rgb: tuple[int, int, int]) -> int:
    return sum(1 for i in range(0, len(pixels), 3) if tuple(pixels[i:i + 3]) == rgb)


def terrain_of(pixels: bytes, width: int, height: int) -> int:
    rows = [sky_colour(y, height) for y in range(height)]
    return sum(
        1 for y in range(height // 2, height) for x in range(width)
        if pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] != rows[y])


def run_client_mode(client: Path, port: int, cache: Path, image: Path, env: dict) -> dict:
    made = run_client(client, ["--world-entities", str(image), "--host", HOST,
                               "--port", str(port), "--cache", str(cache), "--json",
                               "--entity-wait-ms", str(WAIT_MS)], env)
    assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
    return json.loads(made.stdout)


def first_frame(client: Path, port: int, cache: Path, root: Path, env: dict):
    """Phase A: a pig arrives, is drawn, then is killed and the frame is redrawn."""
    gone_image = root / "pig-gone.ppm"
    image = root / "pig.ppm"
    started = time.time()
    # The client runs first and blocks in its own wait: the Add Entity it needs
    # is produced by the summon below, seconds later.
    watching = subprocess.Popen(
        [str(client), "--world-entities", str(image), "--host", HOST,
         "--port", str(port), "--cache", str(cache), "--json",
         "--entity-removed", str(gone_image), "--entity-wait-ms", str(WAIT_MS)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        env={**os.environ, **env})
    bot = mobs.Bot("Summoner", port)
    try:
        bot.join()
        mobs.drain(bot, 0.5)
        mobs.command(bot, f"tp {SUMMON_SPOT[0]} {SUMMON_SPOT[1]} {SUMMON_SPOT[2]}")
        feedback = mobs.command(bot, "summon pig 1", timeout=1.0)
        print(f"  summoned at {SUMMON_SPOT}: {mobs.feedback(feedback)!r}")
        # The client writes its first frame before it starts waiting for the
        # removal, so the kill waits for that image instead of a stopwatch: the
        # first picture is the one with the pig on it whatever the machine's
        # speed, and the second is drawn only once the store is empty.
        # The whole image, header included ("P6\n640 360\n255\n" is 15 bytes):
        # a file that has not finished being written is not the frame yet.
        expected_bytes = 640 * 360 * 3 + 15
        frame_deadline = time.time() + 60.0
        written_at = None
        while time.time() < frame_deadline:
            if image.exists() and image.stat().st_size >= expected_bytes:
                written_at = time.time() - started
                break
            time.sleep(0.02)
        assert written_at is not None, (
            f"the client never wrote its first frame to {image} "
            f"({image.stat().st_size if image.exists() else 0} bytes)")
        print(f"  first frame written after {written_at:.2f} s; killing now")
        # The race the slow join produced, made deterministic: while the client
        # is settled beside the summoner, the summoner moves. `move_player_pos`
        # (0x1e: x, y, z f64, on-ground u8) is the relay's own trigger — a
        # `/tp` is not, because a command writes the position without running
        # the mover's relay — so with the default 48-block range this is what
        # pairs the summoner's player entity into the store next to the pig.
        bot.send(0x1E, struct.pack(">dddB", SUMMON_SPOT[0], SUMMON_SPOT[1],
                                   SUMMON_SPOT[2] + 0.05, 1))
        mobs.drain(bot, 0.2)
        killed = mobs.command(bot, "mobs kill", timeout=1.0)
        print(f"  killed: {mobs.feedback(killed)!r}")
        out, err = watching.communicate(timeout=180)
    finally:
        if watching.poll() is None:
            watching.kill()
            watching.communicate()
        bot.close()
    elapsed = time.time() - started
    assert out, (err, log[-5:])
    if os.environ.get("PLUSMC_WORLD_DEBUG"):
        print(err[:4000])
    return json.loads(out), image, gone_image, elapsed


def second_frame(client: Path, port: int, cache: Path, root: Path, env: dict):
    """Phase B: a real second client is the entity this one is paired with."""
    image = root / "player.ppm"
    report = run_client_mode(client, port, cache, image, env)
    return report, image


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: entity_stream_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-entities-") as tmp:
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

        # --- A. the pig's whole life -------------------------------------
        log: list[str] = []
        proc = None
        try:
            proc, port = start_server(server, root / "a", data, log,
                                      player_range=PHASE_A_PLAYER_RANGE,
                                      hysteresis=0)
            print(f"  server A listening on {port} "
                  f"(player tracking {PHASE_A_PLAYER_RANGE} block(s))")
            report, image, gone_image, elapsed = first_frame(
                client, port, cache, root, installed_env)
        finally:
            stop(proc)

        assert report["ok"] is True, report
        assert report["world"] is True, report
        assert not report["world_error"], report
        assert report["atlas_tiles"] == len(BLOCK_TEXTURES), report
        print(f"  pig: {report['entity_spawns']} spawned, "
              f"held {report['entity_held']} {report['entity_held_types']}, "
              f"{report['entity_moves']} syncs, "
              f"nearest type {report['entity_nearest_type']} at "
              f"{report['entity_nearest_distance']:.2f} blocks after "
              f"{report['entity_wait_ms']:.0f} ms; killed after "
              f"{report['entity_removed_wait_ms']:.0f} ms, "
              f"{report['entity_held_after_removal']} held "
              f"{report['entity_held_after_removal_types']}, second frame "
              f"{report['entity_removed_billboards']} billboard(s) / "
              f"{report['entity_removed_pixels']} pixels, {elapsed:.1f} s")

        # The relay paired this client with the summoned pig, and with nothing
        # else: natural spawning was off and the summoner joined afterwards (a
        # join burst pairs the peer that is already there, not one that arrives
        # later — phase B is the other direction).
        assert report["entity_spawns"] == 1, report
        assert report["entity_held"] == 1, report
        # The list names what was held, not just how many: a second pairing would
        # show up here as its own type id.
        assert report["entity_held_types"] == [PIG_TYPE], report
        assert report["entity_nearest_type"] == PIG_TYPE, report
        assert 0.5 < report["entity_nearest_distance"] < 48.0, report
        assert report["entity_moves"] >= 1, report
        assert report["entity_wait_ms"] < WAIT_MS, report
        assert report["entity_data"] >= 1, report

        # The kill really ended the relationship: Remove Entities arrived, the
        # store went back to empty, and the second frame was drawn after that.
        assert report["entity_removals"] >= 1, report
        assert report["entity_removed_seen"] is True, report
        assert report["entity_held_after_removal"] == 0, report
        # Nothing survived the kill, so the post-removal list is empty: a
        # survivor would name its own type id here.
        assert report["entity_held_after_removal_types"] == [], report
        assert report["entity_removed_wait_ms"] < WAIT_MS, report

        # Frame one has the pig on it.
        assert report["entity_billboards"] == 1, report
        assert report["entity_pixels"] > 200, report
        colour = report["entity_colour"]
        rgb = ((colour >> 16) & 0xFF, (colour >> 8) & 0xFF, colour & 0xFF)
        width, height, pixels = read_ppm(image)
        assert (width, height) == (640, 360), (width, height)
        drawn = pixels_of(pixels, rgb)
        assert drawn > 200, (drawn, rgb, report["entity_pixels"])
        assert terrain_of(pixels, width, height) > width * height // 8
        print(f"  frame 1: {drawn} entity pixels of {rgb} over "
              f"{terrain_of(pixels, width, height)} terrain pixels")

        # Frame two does not: no billboard, none of the pig's colour, and the
        # world is still there (the frame was redrawn, not blanked).
        assert report["entity_removed_billboards"] == 0, report
        assert report["entity_removed_pixels"] == 0, report
        width2, height2, pixels2 = read_ppm(gone_image)
        assert (width2, height2) == (width, height), (width2, height2)
        assert pixels_of(pixels2, rgb) == 0, (pixels_of(pixels2, rgb), rgb)
        assert terrain_of(pixels2, width2, height2) > width2 * height2 // 8
        assert pixels2 != pixels, "the second frame is a redraw, not a copy"
        print(f"  frame 2: {pixels_of(pixels2, rgb)} entity pixels, "
              f"{terrain_of(pixels2, width2, height2)} terrain pixels")

        # --- B. another real client's player -----------------------------
        log = []
        proc = None
        peer = None
        try:
            proc, port = start_server(server, root / "b", data, log)
            print(f"  server B listening on {port}")
            peer = mobs.Bot("Peer", port)
            peer.join()
            mobs.drain(peer, 0.5)
            mobs.command(peer, f"tp {PLAYER_SPOT[0]} {PLAYER_SPOT[1]} {PLAYER_SPOT[2]}")
            player_report, player_image = second_frame(
                client, port, cache, root, installed_env)
        finally:
            if peer is not None:
                peer.close()
            stop(proc)

        assert player_report["ok"] is True, player_report
        assert not player_report["world_error"], player_report
        # The peer is a real client, paired through the same relay: its entity
        # carries the player type, not the pig's, and it is where it stood.
        assert player_report["entity_spawns"] == 1, player_report
        assert player_report["entity_held"] == 1, player_report
        assert player_report["entity_held_types"] == [PLAYER_TYPE], player_report
        assert player_report["entity_nearest_type"] == PLAYER_TYPE, player_report
        assert 0.5 < player_report["entity_nearest_distance"] < 48.0, player_report
        print(f"  player: held {player_report['entity_held']} "
              f"{player_report['entity_held_types']}, "
              f"type {player_report['entity_nearest_type']} at "
              f"{player_report['entity_nearest_distance']:.2f} blocks, "
              f"{player_report['entity_billboards']} billboard(s), "
              f"{player_report['entity_pixels']} pixels")
        assert player_report["entity_billboards"] == 1, player_report
        assert player_report["entity_pixels"] > 200, player_report
        player_colour = player_report["entity_colour"]
        assert player_colour != colour, (player_colour, colour)
        player_rgb = ((player_colour >> 16) & 0xFF, (player_colour >> 8) & 0xFF,
                      player_colour & 0xFF)
        pw, ph, player_pixels = read_ppm(player_image)
        assert (pw, ph) == (640, 360), (pw, ph)
        assert pixels_of(player_pixels, player_rgb) > 200, pixels_of(player_pixels, player_rgb)
        assert terrain_of(player_pixels, pw, ph) > pw * ph // 8
        print(f"  frame 3: {pixels_of(player_pixels, player_rgb)} player pixels of "
              f"{player_rgb} over {terrain_of(player_pixels, pw, ph)} terrain pixels")

    print("entity stream: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
