#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 4 — a wither side head sees a mob across a tick-region edge.

`tick_mobs_regions` runs one slice of the mob population per tick region. A
wither's side heads read another mob without a stored link: they scan a
twenty-block box for a target and keep it out to thirty. The partition unions
every wither with the living mobs inside that reach, so the scan and the
retained lookup stay in one slice. Without the union a mob one block across a
region edge is invisible to the heads.

This test pins that union on the wire: one chunk per tick region
(`PLUSMC_TICK_REGIONS=1`), a wither at its spawn, and a sheep put two blocks
across a region edge at least four blocks away (an x edge, or the -z edge the
wither does not walk across). The margin stops the launch chunk from flipping
into the sheep's chunk when the wither stands on another edge. The player is
creative and 31 blocks out, so it is never a target and the sheep is the only
candidate. The skull that kills the sheep must leave from a side head's
1.3-block muzzle and point at the sheep's synced mid-eye (cos > 0.99). Its
launch position — taken from the skull's own 1.3-block muzzle and the synced
body yaw, not a position that can be three ticks stale — must be in a
different tick chunk from the sheep's position at that launch (its last sync,
or its Add Entity when it never moved), and the last body sync before the
launch must still be at least four blocks from the chosen edge. The 0.99 aim
threshold leaves room for a sheep that walked after its last sync; the
1.3-block muzzle and the four-block edge margin leave no room for the launch
to fall in the sheep's chunk.

Run: wither_region_test.py /path/to/plusmc
"""

import math
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import wire_client  # noqa: E402
from craft_test import Bot, wait_listening  # noqa: E402
from wither_fight_test import (  # noqa: E402
    CB_ENTITY_POSITION_SYNC, CB_EXPLODE, CB_REMOVE_ENTITIES,
    CB_UPDATE_ATTRIBUTES, ET_SHEEP, ET_WITHER, ET_WITHER_SKULL,
    add_entity_index, command, drain, last_position, poll, read_position_sync,
    read_remove_entities, spawn_of, spawn_rotations, spawns_of)

HOST = "127.0.0.1"

# The smallest distance the sheep's edge may be from the wither. The launch
# point is the skull's muzzle walked back to the body (good to about a block),
# or a position sync that can be a few ticks old. A closer edge would let
# either error put the launch in the sheep's chunk.
EDGE_MARGIN = 4.0


def step(msg):
    print(msg, flush=True)


def tick_chunk(x, z):
    """The tick chunk a position belongs to; one chunk is one region here."""
    return (math.floor(x / 16.0), math.floor(z / 16.0))


def main():
    if len(sys.argv) < 2 and not wire_client.replaying():
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        print(f"   or: PLUSMC_REPLAY=transcript.jsonl {sys.argv[0]}"
              "  (no binary needed)", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1]) if len(sys.argv) > 1 else ""
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    root = tempfile.mkdtemp(prefix="plusmc-wither-region-")
    metrics_path = os.path.join(root, "metrics.jsonl")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    # One chunk per tick region: the sheep is put in the next region's slice.
    env["PLUSMC_TICK_REGIONS"] = "1"
    # The natural spawner would put other mobs in the side heads' seek box.
    env["PLUSMC_MOB_SPAWNING"] = "0"

    proc = None
    bot = None
    try:
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--motd", "wither region",
             "--offline-mode", "--gamemode", "1", "--data", data_root,
             "--worldgen", "42", "--metrics-file", metrics_path],
            wait_listening, env=env)
        step(f"server listening on {port}")

        bot = Bot("WitherRegionBot", port)
        wire_client.record(bot, note="wither region: a side head's mob across a tick-region edge")
        bot.join()
        bot.start_reader()
        ok, _packets = poll(
            bot, metrics_path, lambda p: any(pid == CB_UPDATE_ATTRIBUTES for pid, _ in p))
        assert ok, "the join must send update_attributes"

        # The wither lands in the summon ring two blocks east of the player at
        # the spawn column `wither-fight` already uses, so the ground is good.
        command(bot, "/summon minecraft:wither 1")
        ok, packets = poll(bot, metrics_path,
                           lambda p: spawn_of(p, ET_WITHER) is not None)
        assert ok, "/summon wither must Add Entity"
        spawned = spawn_of(packets, ET_WITHER)
        wither_eid = spawned[0]
        step(f"wither {wither_eid} at {spawned[1]:.1f},{spawned[2]:.1f},{spawned[3]:.1f}")

        # The spawn shield holds the whole AI for 220 ticks and ends in the
        # power-7 blast, which is also the first moment a side head can look
        # for a mob.
        ok, packets = poll(bot, metrics_path,
                           lambda p: any(pid == CB_EXPLODE for pid, _ in p))
        assert ok, "the spawn shield must end in an explode packet"
        packets += drain(bot, 0.3)
        at = last_position(packets, wither_eid)
        wx, wy, wz = ((at["x"], at["y"], at["z"]) if at is not None else spawned[1:])

        # Two blocks into the next region, across an edge the launch cannot be
        # confused about. The x edges and the -z edge are the ones the wither
        # does not walk across: its only target would be the player, which is
        # creative and so not targetable, and the +z line is where it would walk
        # if it ever had one. A wither that sits on an edge uses another safe
        # edge of its chunk instead, so the four-block margin always holds.
        chunk_x = math.floor(wx / 16.0) * 16.0
        chunk_z = math.floor(wz / 16.0) * 16.0
        edges = [(wx - chunk_x, "x", -1.0),
                 (chunk_x + 16.0 - wx, "x", 1.0),
                 (wz - chunk_z, "z", -1.0)]
        safe = [edge for edge in edges if edge[0] >= EDGE_MARGIN]
        assert safe, (f"the wither at {wx:.1f},{wz:.1f} must stand at least "
                      f"{EDGE_MARGIN:.0f} blocks from an edge it does not walk across")
        edge_distance, axis, sign = min(safe)
        step(f"edge: {axis}{'+' if sign > 0 else '-'} is {edge_distance:.1f} blocks "
             "from the wither, the nearest safe edge")
        if axis == "x":
            edge_coord = chunk_x + (16.0 if sign > 0 else 0.0)
            sheep_x = edge_coord + sign * 2.0
            sheep_z = wz
        else:
            edge_coord = chunk_z  # the -z edge is the only z candidate
            sheep_x = wx
            sheep_z = edge_coord + sign * 2.0
        # `/summon` puts the mob two blocks east of the summoner, so the player
        # stands two blocks west of the sheep's spot.
        player_x, player_z = sheep_x - 2.0, sheep_z
        # Two above the wither's feet: the ring's spawn cell is then air even
        # when the ground rises, so the sheep is not nudged back over the edge.
        command(bot, f"/tp {bot.name} {player_x:.1f} {wy + 2.0:.1f} {player_z:.1f}")
        drain(bot, 0.5)
        command(bot, "/summon minecraft:sheep")
        ok, packets = poll(bot, metrics_path,
                           lambda p: spawn_of(p, ET_SHEEP) is not None)
        assert ok, "the sheep must be summoned and Add Entity"
        sheep = spawn_of(packets, ET_SHEEP)
        assert tick_chunk(sheep[1], sheep[3]) != tick_chunk(wx, wz), (
            "the sheep must land in another tick region: wither "
            f"{tick_chunk(wx, wz)} at {wx:.1f},{wz:.1f}, sheep "
            f"{tick_chunk(sheep[1], sheep[3])} at {sheep[1]:.1f},{sheep[3]:.1f}")
        # Out past the side heads' 30-block re-check. The creative player is not
        # a target, so the sheep is the only candidate a head can pick.
        command(bot, f"/tp {bot.name} {wx:.1f} {wy + 10:.1f} {wz + 31:.1f}")
        seen = packets
        after_tp = drain(bot, 0.5)

        def sheep_gone(p):
            return any(sheep[0] in read_remove_entities(body)
                       for pid, body in seen + after_tp + p
                       if pid == CB_REMOVE_ENTITIES)

        ok, packets = poll(bot, metrics_path, sheep_gone)
        packets = seen + after_tp + packets
        removals = [read_remove_entities(b) for pid, b in packets
                    if pid == CB_REMOVE_ENTITIES]
        assert ok, ("a side head must target the sheep across the region edge: "
                    f"sheep {spawn_of(packets, ET_SHEEP)}, "
                    f"skulls {spawns_of(packets, ET_WITHER_SKULL)}, "
                    f"removed {removals}")
        sheep = spawn_of(packets, ET_SHEEP)
        killed_at = next(i for i, (pid, body) in enumerate(packets)
                         if pid == CB_REMOVE_ENTITIES and
                         sheep[0] in read_remove_entities(body))
        # The killing skull must come from a side head's muzzle and point at the
        # sheep's synced mid-eye. The sheep can die on its first skull before it
        # ever moves, so its Add Entity position is the first sync; a later
        # position sync wins.
        rotations = {r[0]: r for r in spawn_rotations(packets, ET_WITHER_SKULL)}
        best = None
        for skull in spawns_of(packets[:killed_at], ET_WITHER_SKULL):
            launch = rotations[skull[0]]
            skull_at = add_entity_index(packets, skull[0])
            wither_at = last_position(packets[:skull_at], wither_eid)
            if wither_at is None:
                wither_at = {"x": spawned[1], "y": spawned[2], "z": spawned[3],
                             "yaw": None}
            muzzle = math.hypot(skull[1] - wither_at["x"], skull[3] - wither_at["z"])
            if not 0.7 < muzzle < 1.9:
                continue
            # The launch point is 1.3 blocks from the wither's x/z along one of
            # the two head bearings (`bodyYaw + 180` and `bodyYaw + 360`). The
            # sync carries the body yaw, so the skull names the wither's chunk
            # without trusting a position that can be three ticks stale; take
            # the head whose point is nearest the sync and fall back to the
            # sync only when the yaw has clearly moved on.
            launch_x, launch_z = wither_at["x"], wither_at["z"]
            if wither_at["yaw"] is not None:
                candidates = []
                for head in (0, 1):
                    theta = (wither_at["yaw"] + 180.0 * head) / 57.29577951308232
                    cx = skull[1] - math.cos(theta) * 1.3
                    cz = skull[3] - math.sin(theta) * 1.3
                    candidates.append((math.hypot(cx - wither_at["x"],
                                                  cz - wither_at["z"]), cx, cz))
                error, launch_x, launch_z = min(candidates)
                if error > 1.0:
                    launch_x, launch_z = wither_at["x"], wither_at["z"]
            sync = {"x": sheep[1], "y": sheep[2], "z": sheep[3]}
            for pid, body in packets[:skull_at]:
                if pid != CB_ENTITY_POSITION_SYNC:
                    continue
                got = read_position_sync(body)
                if got["entity"] == sheep[0]:
                    sync = got
            aim_y = sync["y"] + 1.3 * 0.85 * 0.5
            tx, ty, tz = sync["x"] - skull[1], aim_y - skull[2], sync["z"] - skull[3]
            vx, vy, vz = launch[7], launch[8], launch[9]
            cos = ((vx * tx + vy * ty + vz * tz) /
                   (math.hypot(vx, vy, vz) * math.hypot(tx, ty, tz)))
            if best is None or cos > best[0]:
                best = (cos, skull, (launch_x, launch_z), sync,
                        (wither_at["x"], wither_at["z"]))
        assert best is not None, "the sheep must die to a side head's skull"
        cos, side, launch_at, sheep_at, launch_pos = best
        # The muzzle already names the side head; 0.99 leaves room for a sheep
        # that walked between its last sync and the launch.
        assert cos > 0.99, (
            "no side head's skull points at the sheep's synced mid-eye: best cos "
            f"{cos:.4f} at {side[1]:.1f},{side[2]:.1f},{side[3]:.1f}, "
            f"skulls {spawns_of(packets[:killed_at], ET_WITHER_SKULL)}")
        # The walk back to the body is good to a block; this sync is the body's
        # own position at the launch. It has to stay on the wither's side of
        # the edge by the same margin, or a drift would make the chunk
        # comparison pass for the wrong reason.
        launch_side = ((launch_pos[0] - edge_coord) if axis == "x"
                       else (launch_pos[1] - edge_coord)) * sign
        assert launch_side <= -EDGE_MARGIN, (
            "the wither drifted toward or across the sheep's edge before the "
            f"launch: edge {axis} {edge_coord:.1f}, launch "
            f"{launch_pos[0]:.1f},{launch_pos[1]:.1f}, margin {EDGE_MARGIN:.0f}")
        assert tick_chunk(sheep_at["x"], sheep_at["z"]) != tick_chunk(*launch_at), (
            "the side head must see the sheep across the region edge: wither "
            f"{tick_chunk(*launch_at)} at "
            f"{launch_at[0]:.1f},{launch_at[1]:.1f}, sheep "
            f"{tick_chunk(sheep_at['x'], sheep_at['z'])} at "
            f"{sheep_at['x']:.1f},{sheep_at['z']:.1f}")
        step(f"cross-region: a side head's skull at {side[1]:.1f},{side[2]:.1f},"
             f"{side[3]:.1f} killed sheep {sheep[0]} (cos {cos:.4f}); wither "
             f"region {tick_chunk(*launch_at)}, sheep region "
             f"{tick_chunk(sheep_at['x'], sheep_at['z'])}; launch "
             f"{abs(launch_side):.1f} blocks from the {axis} edge")

        command(bot, "/mobs kill")
        drain(bot, 0.3)
        step("OK wither region: a side head acquired, aimed at and killed a mob "
             "one tick region away")
        return 0
    finally:
        if bot is not None:
            bot.close()
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except Exception:
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
