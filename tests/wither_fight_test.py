#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 4 — the wither's encounter over the real wire protocol.

The boss bar test proves the HUD; this one proves the *fight* around it:

  * a summoned wither starts at 1 health under a 220-tick spawn shield, so its
    fresh bar is near empty rather than full;
  * the shield refuses damage: a diamond sword's swings during it produce no
    `damage_event` and no change to the bar;
  * the shield ends in `WitherBoss`'s power-7 blast — an `explode` packet at the
    wither — and the bar has filled to 1.0;
  * after it, the wither stands at range and looses a skull every 40 ticks:
    Add Entity carries `minecraft:wither_skull` (type 151), the player takes a
    `damage_event` from it, and the skull's own `onHit` leaves an `explode`
    where it stopped;
  * a skull that *kills* heals the wither 5.0 — the bar rises by 1/60 of its
    300 — which is `WitherSkullEntity.onEntityHit`'s other branch. Both sides of
    it are driven: a sheep in the skull's path (the mob sink, where the hit is
    applied in the tick) and then the player themselves (the queued hit).

The half-health armour is not driven here — reaching 150 damage through a sword
would make this a minute-long fight — and is pinned by `plusmc-mob-test`'s
`test_wither_encounter` and `test_wither_armour_phase` (the threshold, the
4-to-8 armour step and the projectile refusal).

The player is a spectator for the spawn blast (a power-7 explosion at two
blocks would otherwise kill them) and switches back to survival for the volley,
so the skull's damage is real. The world is generated so the blast has terrain
to rearrange.

Run: wither_fight_test.py /path/to/plusmc
"""

import math
import os
import struct
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import wire_client  # noqa: E402
from craft_test import Bot, drain, varint, wait_listening  # noqa: E402
from nbt_component import rd_nbt_component  # noqa: E402
from wire_client import rd_varint  # noqa: E402

PROTO = 777
HOST = "127.0.0.1"

CB_ADD_ENTITY = 0x01
CB_BOSS_EVENT = 0x09
CB_DAMAGE_EVENT = 0x19
CB_EXPLODE = 0x24
CB_UPDATE_ATTRIBUTES = 0x86
CB_SET_HEALTH = 0x6A
SB_ATTACK = 0x01
SB_CHAT_COMMAND = 0x07
SB_SET_CARRIED_ITEM = 0x36

ET_SHEEP = 114
ET_WITHER = 149
ET_WITHER_SKULL = 151

# The shield's 220 ticks and the volley's 40 are counted by `tick_mobs` on the
# server's loop, not by this process's packets, so a deadline in seconds here
# only measures the machine: a loaded `ctest -j32` suite once starved that loop
# long enough that this wait hung for 23 minutes instead of failing. The wait
# therefore runs on progress, as `t1-config`'s batch after the creative move and
# the translated take do: a delivered packet (a keep-alive is not one — its 60 s
# cadence would otherwise restart the clock even with the world loop dead) or a
# fresh reading of the server's tick count (`--metrics-file`) restarts the
# clock, and STALL seconds with neither is a real stall. STALL_TICKS caps the
# wait in that same count — 180 s of healthy world time, sixteen times the
# shield — so a server that keeps ticking but never fires the event fails with a
# reading rather than at ctest's own timeout.
SLOWDOWN = float(os.environ.get("PLUSMC_TEST_SLOWDOWN", "1") or 1.0)
POLL = 0.2
STALL = 60.0 * SLOWDOWN
STALL_TICKS = 3600


def step(msg):
    print(msg, flush=True)


def command(bot, text):
    assert text.startswith("/")
    bot.send(SB_CHAT_COMMAND, varint(len(text) - 1) + text[1:].encode())


def poll(bot, metrics_path, predicate):
    """Drain until `predicate(packets)` is truthy, or the server stalls.

    `packets` is everything drained so far, so a later packet can complete a
    match that began in an earlier drain. Returns `(matched, packets)`; a False
    is either no progress for `STALL` seconds or `STALL_TICKS` world ticks, and
    the caller's message says which step ran out.
    """
    packets = []
    baseline = last_ticks = wire_client.server_ticks(metrics_path)
    progress = time.monotonic()
    while True:
        batch = drain(bot, POLL)
        if batch:
            packets += batch
            if any(pid != wire_client.CB_KEEP_ALIVE for pid, _ in batch):
                progress = time.monotonic()
            if predicate(packets):
                return True, packets
        ticks = wire_client.server_ticks(metrics_path)
        if ticks is not None:
            if baseline is None:
                baseline = last_ticks = ticks  # the first record is the baseline
                progress = time.monotonic()
            elif ticks > last_ticks:
                last_ticks = ticks
                progress = time.monotonic()
            if last_ticks - baseline >= STALL_TICKS:
                return False, packets
        if time.monotonic() - progress >= STALL:
            return False, packets


def parse_boss(body):
    uuid = body[0:16]
    op, i = rd_varint(body, 16)
    out = {"uuid": uuid, "op": op}
    if op in (0, 3):
        out["title"], i = rd_nbt_component(body, i)
    if op in (0, 2):
        out["progress"] = struct.unpack(">f", body[i:i + 4])[0]
        i += 4
    if op in (0, 4):
        out["color"], i = rd_varint(body, i)
        out["overlay"], i = rd_varint(body, i)
    if op in (0, 5):
        out["flags"] = body[i]
        i += 1
    assert i == len(body), f"boss_event op {op}: {len(body) - i} trailing byte(s)"
    return out


def boss_events(packets):
    return [parse_boss(b) for p, b in packets if p == CB_BOSS_EVENT]


def spawn_of(packets, entity_type):
    """The first Add Entity of `entity_type` as (eid, x, y, z)."""
    for pid, body in packets:
        if pid != CB_ADD_ENTITY:
            continue
        eid, i = rd_varint(body, 0)
        i += 16
        type_id, i = rd_varint(body, i)
        if type_id == entity_type:
            x, y, z = struct.unpack(">ddd", body[i:i + 24])
            return eid, x, y, z
    return None


def read_set_health(body):
    """[f32 health][varint food][f32 saturation]."""
    health = struct.unpack(">f", body[0:4])[0]
    food, pos = rd_varint(body, 4)
    saturation = struct.unpack(">f", body[pos:pos + 4])[0]
    assert pos + 4 == len(body), f"set_health: {len(body) - pos - 4} trailing byte(s)"
    return round(health, 4), food, round(saturation, 4)


def damage_events(packets):
    out = []
    for pid, body in packets:
        if pid != CB_DAMAGE_EVENT:
            continue
        entity, i = rd_varint(body, 0)
        type_id, i = rd_varint(body, i)
        out.append((entity, type_id))
    return out


def main():
    if len(sys.argv) < 2 and not wire_client.replaying():
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1]) if len(sys.argv) > 1 else ""
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    root = tempfile.mkdtemp(prefix="plusmc-wither-fight-")
    metrics_path = os.path.join(root, "metrics.jsonl")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"

    proc = None
    bot = None
    try:
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--motd", "wither fight",
             "--offline-mode", "--gamemode", "0", "--data", data_root,
             "--worldgen", "42", "--metrics-file", metrics_path],
            wait_listening, env=env)
        step(f"server listening on {port}")

        bot = Bot("WitherBot", port)
        wire_client.record(bot, note="wither fight: shield, blast, boss bar and skull volley")
        bot.join()
        bot.start_reader()
        # A generated world's join burst (chunks ahead of the spawn) is longer
        # than the void world's, so wait for the attributes rather than assuming
        # 1.2 s is enough.
        ok, packets = poll(
            bot, metrics_path, lambda p: any(pid == CB_UPDATE_ATTRIBUTES for pid, _ in p))
        assert ok, "the join must send update_attributes"
        eid = next(rd_varint(body, 0)[0] for pid, body in packets
                   if pid == CB_UPDATE_ATTRIBUTES)
        step(f"joined as entity {eid}")

        # --- 1. the shield starts the bar near empty ------------------------
        command(bot, "/summon minecraft:wither 1")
        ok, packets = poll(bot, metrics_path, lambda p: any(
            e["op"] == 0 and e["title"] == "Wither" for e in boss_events(p)))
        assert ok, f"/summon wither must add its bar: {boss_events(packets)}"
        wither = next(e for e in boss_events(packets)
                      if e["op"] == 0 and e["title"] == "Wither")
        # The world may have advanced a few shield ticks before the ADD lands;
        # 0.05 still leaves it far below the full bar the shield fills to.
        assert wither["progress"] < 0.05, (
            f"the spawn shield starts the bar at 1/300, not {wither['progress']}")
        spawned = spawn_of(packets, ET_WITHER)
        assert spawned is not None, "the wither must also Add Entity"
        wither_eid = spawned[0]
        step(f"wither: bar added at {wither['progress']:.4f}, entity {wither_eid}")

        # --- 2. the shield refuses a sword --------------------------------
        command(bot, f"/give {bot.name} minecraft:diamond_sword 1")
        drain(bot, 0.4)
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">h", 0))
        drain(bot, 0.2)
        attack_packets = []
        for _ in range(6):
            bot.send(SB_ATTACK, varint(wither_eid))
            attack_packets += drain(bot, 0.15)
        hits = [d for d in damage_events(attack_packets) if d[0] == wither_eid]
        assert not hits, f"a shielding wither must refuse every hit, got {hits}"
        step("shield: six sword swings produced no damage_event")

        # --- 3. the shield ends in the blast and the bar is full ------------
        # Stay a non-spectator: `check_despawn` excludes spectators, so a boss
        # with no non-spectator player would be discarded before its blast. A
        # power-7 explosion at two blocks is survived under resistance 5, which
        # is cleared again before the skull volley so that damage is real.
        command(bot, f"/effect give {bot.name} minecraft:resistance 999 4")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(e["op"] == 2 and e["uuid"] == wither["uuid"] and
                          e["progress"] > 0.999 for e in boss_events(p)))
        assert ok, ("the spawn shield must fill the bar within 220 ticks: "
                    f"{[e for e in boss_events(packets) if e['uuid'] == wither['uuid']][-3:]}")
        blasts = [b for pid, b in packets if pid == CB_EXPLODE]
        # The explode may have landed in an earlier drain of the same poll; the
        # bar reaching 1.0 is the shield's own deadline, and the blast is emitted
        # on that tick.
        assert blasts or any(pid == CB_EXPLODE for pid, _ in packets), \
            "the shield must end in an explode packet"
        step(f"blast: the shield ended with {len(blasts)} explode packet(s), bar full")

        # --- 4. the skull volley -------------------------------------------
        # The point-blank blast's knockback throws the player far enough that a
        # later skull is out of range, so come back beside the wither (whose
        # summon position the Add Entity named) and drop the resistance that
        # would null the skull's 8 damage.
        command(bot, f"/tp {bot.name} {spawned[1] + 3:.1f} {spawned[2] + 1:.1f} {spawned[3]:.1f}")
        command(bot, f"/effect clear {bot.name} minecraft:resistance")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: spawn_of(p, ET_WITHER_SKULL) is not None and
            any(e == eid for e, _t in damage_events(p)))
        assert spawn_of(packets, ET_WITHER_SKULL) is not None, \
            "after the shield the wither must spawn a wither_skull entity"
        skull = spawn_of(packets, ET_WITHER_SKULL)
        step(f"volley: wither_skull entity {skull[0]} spawned at "
             f"{skull[1]:.1f},{skull[2]:.1f},{skull[3]:.1f}")
        hits = [d for d in damage_events(packets) if d[0] == eid]
        assert hits, f"the skull volley must land a damage_event on the player: {hits}"
        step(f"volley: the skull's damage_event reached the player: {hits[0]}")
        # `WitherSkull.onHit`: `Level.explode(this, x, y, z, 1.0F, false, MOB)`.
        # The shield's power-7 packet came in the previous poll, so any explode
        # that arrived with this hit is the skull's own — the blast a landed
        # skull leaves, which used to be missing entirely.
        blasts = [b for pid, b in packets if pid == CB_EXPLODE]
        assert blasts, "a landed wither skull must explode where it stopped"
        step(f"volley: the skull's impact exploded ({len(blasts)} packet(s))")

        # --- 5. the bar off full, once, for both kill proofs ----------------
        # `WitherSkullEntity.onEntityHit`'s other branch: the 8.0 that lands and
        # leaves its victim *dead* heals the skull's living owner 5.0
        # (`livingEntity.heal(5.0F)`). A heal at 300 is invisible, so the wither
        # is taken off its bar first; both checks below read the bar from there.
        command(bot, f"/effect clear {bot.name}")
        drain(bot, 0.3)
        command(bot, f"/mobs hurt {wither_eid} 290")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(e["op"] == 2 and e["uuid"] == wither["uuid"] and
                          e["progress"] < 0.99 for e in boss_events(p)))
        assert ok, (f"/mobs hurt must take the wither off its full bar: "
                    f"{[e for e in boss_events(packets) if e['uuid'] == wither['uuid']][-3:]}")
        before = [e["progress"] for e in boss_events(packets)
                  if e["uuid"] == wither["uuid"] and e["op"] == 2][-1]

        # --- 6. a skull that kills a *mob* heals the wither ------------------
        # The other side of the same branch, where the server answers at all: a
        # mob's hit is applied in the tick, so `hurt_mob`'s `died` is known there
        # and the heal rides on it. A sheep is the victim that makes it exact —
        # 8 health against the skull's 8, so the hit is what kills it — and the
        # skull has to reach it before the player, so the player stands 1.2
        # blocks beyond the sheep on the wither's own line (the wither aims at
        # the player's chest, 0.65 above the wither's feet-line here, and the
        # sheep's 1.3-tall box is under that line where it crosses).
        # The sheep's own blast lands a block from the player, so the victim of
        # the *next* step has to be kept alive through it: resistance IV takes
        # it to a fifth. It is cleared again before the player is left at five.
        command(bot, f"/effect give {bot.name} minecraft:resistance 999 4")
        drain(bot, 0.2)
        command(bot, "/summon minecraft:sheep")
        ok, packets = poll(bot, metrics_path,
                           lambda p: spawn_of(p, ET_SHEEP) is not None)
        assert ok, "the sheep must be summoned and Add Entity"
        sheep = spawn_of(packets, ET_SHEEP)
        dx, dy, dz = sheep[1] - spawned[1], sheep[2] - spawned[2], sheep[3] - spawned[3]
        length = max(1e-6, math.sqrt(dx * dx + dy * dy + dz * dz))
        px = sheep[1] + dx / length * 1.2
        py = sheep[2] + dy / length * 1.2
        pz = sheep[3] + dz / length * 1.2
        command(bot, f"/tp {bot.name} {px:.2f} {py:.2f} {pz:.2f}")
        step(f"mob kill: sheep {sheep[0]} at {sheep[1]:.1f},{sheep[2]:.1f},{sheep[3]:.1f}, "
             f"player at {px:.1f},{py:.1f},{pz:.1f}, bar {before:.4f}")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(e["op"] == 2 and e["uuid"] == wither["uuid"] and
                          e["progress"] > before + 0.005 for e in boss_events(p)))
        assert ok, ("a skull that kills a mob must heal its wither 5.0: before "
                    f"{before:.4f}, after "
                    f"{[e['progress'] for e in boss_events(packets) if e['uuid'] == wither['uuid']][-4:]}; "
                    f"sheep {sheep}, hits {damage_events(packets)[-4:]}, "
                    f"health {[read_set_health(b) for pid, b in packets if pid == CB_SET_HEALTH][-3:]}")
        healed_mob = [e["progress"] for e in boss_events(packets)
                      if e["uuid"] == wither["uuid"] and e["op"] == 2][-1]
        assert abs((healed_mob - before) - 5.0 / 300.0) < 2e-3, (before, healed_mob)
        step(f"mob kill: the sheep's killing blow healed the bar {before:.4f} -> {healed_mob:.4f}")
        before = healed_mob
        command(bot, f"/effect clear {bot.name}")
        drain(bot, 0.3)
        # The effects are cleared, so the health read below cannot drift. Five
        # leaves the skull's own 8 as the killing blow — the session drains the
        # projectile hit before the blast the same tick's impact queued, which is
        # `WitherSkull.onHitEntity` then `onHit` — with room for the saturation
        # regen the wait allows (a full bar heals about 0.8 in that time; eight
        # of health would survive the hit and be finished by the blast).
        ok, packets = poll(bot, metrics_path,
                           lambda p: any(pid == CB_SET_HEALTH for pid, _ in p))
        assert ok, "the player's health must be on the wire after a skull hit"
        health = [read_set_health(b) for pid, b in packets if pid == CB_SET_HEALTH][-1][0]
        step(f"kill: player health on the wire is {health}, bar {before:.4f}")
        command(bot, f"/damage {bot.name} {max(health - 5.0, 0.0):.4f}")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(pid == CB_SET_HEALTH for pid, _ in p))
        assert ok, "the /damage must sync the player's health"
        left = [read_set_health(b) for pid, b in packets if pid == CB_SET_HEALTH][-1][0]
        step(f"kill: /damage left the player at {left}")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(e["op"] == 2 and e["uuid"] == wither["uuid"] and
                          e["progress"] > before + 0.005 for e in boss_events(p)))
        assert ok, ("a skull that kills must heal its wither 5.0: before "
                    f"{before:.4f}, after "
                    f"{[e['progress'] for e in boss_events(packets) if e['uuid'] == wither['uuid']][-4:]}; "
                    f"skulls {len([1 for pid, _b in packets if pid == CB_ADD_ENTITY])}, "
                    f"hits {damage_events(packets)[-4:]}, "
                    f"health {[read_set_health(b) for pid, b in packets if pid == CB_SET_HEALTH][-4:]}")
        healed = [e["progress"] for e in boss_events(packets)
                  if e["uuid"] == wither["uuid"] and e["op"] == 2][-1]
        # 5 of the wither's 300 health is 1/60 of the bar.
        assert abs((healed - before) - 5.0 / 300.0) < 2e-3, (before, healed)
        step(f"kill: a skull's killing blow healed the bar {before:.4f} -> {healed:.4f}")

        command(bot, "/mobs kill")
        drain(bot, 0.5)
        step("OK wither fight: shield, blast, boss bar, skull volley and both kill heals")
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
