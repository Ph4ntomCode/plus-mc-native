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
  * its two side heads fire on their own 10-19-tick clocks, from 2.2 above the
    feet and 1.3 blocks out — the main head's leave from the eye — so the spawn
    points of a window's skulls are what says they are there;
  * a side head can target a living mob: with the player 31 blocks out (past
    the heads' 30-block re-check) a `WITHER_FRIENDS` zombie alone in the seek
    box is left alone; the player returns beside the wither to have a sheep
    summoned into its ring, then leaves again; the sheep is fired on while the
    zombie stays; the side skull's launch is checked against the sheep's
    synced mid-eye and the sheep's remove_entities follows;
  * a wounded wither climbs back up its bar in single hearts, one a second —
    `WitherBoss.mobTick`'s passive regeneration — which is why the two heals
    below are read as one 5-heart jump among single hearts rather than as a
    total;
  * a skull that *kills* heals the wither 5.0 — the bar rises by 1/60 of its
    300 — which is `WitherSkullEntity.onEntityHit`'s other branch. Both sides of
    it are driven: a sheep a side head aims at (the mob sink, where the hit is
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
from craft_test import Bot, drain as _drain, varint, wait_listening  # noqa: E402
from nbt_component import rd_nbt_component  # noqa: E402
from wire_client import rd_varint, read_lp_vec3  # noqa: E402

PROTO = 777
HOST = "127.0.0.1"

CB_ADD_ENTITY = 0x01
CB_BOSS_EVENT = 0x09
CB_DAMAGE_EVENT = 0x19
CB_HURT_ANIMATION = 0x2B
CB_EXPLODE = 0x24
CB_ENTITY_POSITION_SYNC = 0x23
CB_REMOVE_ENTITIES = 0x4E
CB_UPDATE_ATTRIBUTES = 0x86
CB_SET_HEALTH = 0x6A
SB_ATTACK = 0x01
SB_CHAT_COMMAND = 0x07
SB_SET_CARRIED_ITEM = 0x36

ET_SHEEP = 114
ET_ZOMBIE = 154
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


SEEN = []  # every packet drained this run, for the current player health


def drain(bot, seconds):
    packets = _drain(bot, seconds)
    SEEN.extend(packets)
    return packets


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


def spawns_of(packets, entity_type):
    """Every Add Entity of `entity_type` as (eid, x, y, z), in order."""
    out = []
    for pid, body in packets:
        if pid != CB_ADD_ENTITY:
            continue
        eid, i = rd_varint(body, 0)
        i += 16
        type_id, i = rd_varint(body, i)
        if type_id == entity_type:
            out.append((eid,) + struct.unpack(">ddd", body[i:i + 24]))
    return out


def spawn_of(packets, entity_type):
    """The first Add Entity of `entity_type` as (eid, x, y, z), or None."""
    found = spawns_of(packets, entity_type)
    return found[0] if found else None


def add_entity_index(packets, entity_id):
    """The packet index of `entity_id`'s Add Entity, or None."""
    for index, (pid, body) in enumerate(packets):
        if pid != CB_ADD_ENTITY:
            continue
        eid, _pos = rd_varint(body, 0)
        if eid == entity_id:
            return index
    return None


def read_position_sync(body):
    """sync_entity_position: [varint eid][varint path = LINEAR 0][f64 x y z]
    [f32 yRot][f32 xRot][bool onGround]."""
    eid, pos = rd_varint(body, 0)
    path_type, pos = rd_varint(body, pos)
    assert path_type == 0, f"position_sync path type {path_type}"
    x, y, z = struct.unpack(">ddd", body[pos:pos + 24])
    pos += 24
    yaw, pitch = struct.unpack(">ff", body[pos:pos + 8])
    pos += 8
    ground = bool(body[pos])
    pos += 1
    assert pos == len(body), f"position_sync: {len(body) - pos} trailing byte(s)"
    return {"entity": eid, "x": x, "y": y, "z": z,
            "yaw": yaw, "pitch": pitch, "ground": ground}


def spawn_rotations(packets, entity_type):
    """Every Add Entity of `entity_type` with its rotation and launch velocity:
    (eid, x, y, z, pitch, yaw, head, vx, vy, vz)."""
    out = []
    for pid, body in packets:
        if pid != CB_ADD_ENTITY:
            continue
        eid, i = rd_varint(body, 0)
        i += 16
        type_id, i = rd_varint(body, i)
        if type_id != entity_type:
            continue
        x, y, z = struct.unpack(">ddd", body[i:i + 24])
        (vx, vy, vz), i = read_lp_vec3(body, i + 24)
        pitch, yaw, head = body[i], body[i + 1], body[i + 2]
        out.append((eid, x, y, z, pitch, yaw, head, vx, vy, vz))
    return out


def side_head_skull(skulls):
    """A skull that left from a side head, if the window has one.

    The main head shoots from the eye — 0.85 of the wither's 3.5-block height,
    ~2.98 up its own column — and a side head from 2.2 above the feet, 1.3
    blocks out (`getHeadY`/`getHeadX`). The wither stands still through the
    volley, so comparing the skulls of one window against its highest (the main
    head's) is a fixed offset: ~0.78 lower and 1.3 to the side.
    """
    if len(skulls) < 2:
        return None
    main = max(skulls, key=lambda s: s[2])
    for skull in skulls:
        if 0.55 < main[2] - skull[2] < 1.0 and \
                1.0 < math.hypot(skull[1] - main[1], skull[3] - main[3]) < 1.6:
            return skull
    return None


def hurt_entities(packets):
    """Every entity the window's hurt_animation (0x2B) names."""
    out = []
    for pid, body in packets:
        if pid != CB_HURT_ANIMATION:
            continue
        eid, _pos = rd_varint(body, 0)
        out.append(eid)
    return out


def last_position(packets, entity_id):
    """The last synced position of `entity_id`, as a dict, or None."""
    found = None
    for pid, body in packets:
        if pid != CB_ENTITY_POSITION_SYNC:
            continue
        sync = read_position_sync(body)
        if sync["entity"] == entity_id:
            found = sync
    return found


def read_remove_entities(body):
    """remove_entities (0x4E): [varint count][varint eid]..."""
    count, pos = rd_varint(body, 0)
    ids = []
    for _ in range(count):
        eid, pos = rd_varint(body, pos)
        ids.append(eid)
    assert pos == len(body), f"remove_entities: {len(body) - pos} trailing byte(s)"
    return ids


def read_set_health(body):
    """[f32 health][varint food][f32 saturation]."""
    health = struct.unpack(">f", body[0:4])[0]
    food, pos = rd_varint(body, 4)
    saturation = struct.unpack(">f", body[pos:pos + 4])[0]
    assert pos + 4 == len(body), f"set_health: {len(body) - pos - 4} trailing byte(s)"
    return round(health, 4), food, round(saturation, 4)


def bar_values(packets, uuid):
    """The boss bar's progress ops for `uuid`, in the order they arrived."""
    return [e["progress"] for e in boss_events(packets)
            if e["uuid"] == uuid and e["op"] == 2]


def bar_jumps(packets, uuid, baseline):
    """Every step the bar took after `baseline`, in health points.

    `sync_boss_bars` publishes one op per tick whose progress moved, so a
    difference here is one tick's change: the wither's passive 1.0, the skull's
    5.0, or 6.0 on the tick the two land together.
    """
    values = [baseline] + bar_values(packets, uuid)
    return [(b - a) * 300.0 for a, b in zip(values, values[1:])]


def track_bar(packets, uuid, baseline):
    """Carry `baseline` over the bar ops a drain outside a window swallowed.

    A step can only be told from a rate if the baseline is the value just
    before the window's first op, so every drain between the two has to move it
    forward rather than throw it away.
    """
    values = bar_values(packets, uuid)
    return values[-1] if values else baseline


def assert_one_heal(jumps, what):
    """The window is single hearts plus exactly one jump of the skull's five."""
    fives = [j for j in jumps if j in (5, 6)]
    assert len(fives) == 1, f"{what}: the bar's jumps were {jumps}, wanted one of 5 or 6"
    rest = list(jumps)
    rest.remove(fives[0])
    assert all(j == 1 for j in rest), f"{what}: the bar's jumps were {jumps}"
    return fives[0]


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
        # The zombie the side heads must refuse is undead, so daylight would
        # burn it and its hurt_animation would hide a real skull hit. Freeze the
        # clock at night for the whole fight.
        command(bot, "/time set night")
        drain(bot, 0.2)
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
        # skull leaves, which used to be missing entirely. The explode follows
        # the damage event by a drain; a loaded box can delay that queue past a
        # few ticks, so give the wire a second.
        packets += drain(bot, 1.0)
        blasts = [b for pid, b in packets if pid == CB_EXPLODE]
        assert blasts, "a landed wither skull must explode where it stopped"
        step(f"volley: the skull's impact exploded ({len(blasts)} packet(s))")

        # --- 4b. the side heads --------------------------------------------
        # `WitherBoss.mobTick`'s skullCooldowns loop: two heads with their own
        # targets, re-checked every 10-19 ticks and fired 40-59 ticks apart. The
        # main head's 40 ticks alone cannot put three skulls in the air inside
        # one window, and theirs leave from a place the main head's never do.
        # Three heads keep the player under fire, so the wait runs behind
        # resistance; the kill step below drops it with the wound.
        command(bot, f"/effect give {bot.name} minecraft:resistance 999 4")
        command(bot, f"/effect give {bot.name} minecraft:regeneration 999 4")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: len(spawns_of(p, ET_WITHER_SKULL)) >= 3 and
            side_head_skull(spawns_of(p, ET_WITHER_SKULL)) is not None)
        assert ok, ("the side heads must add skulls of their own: "
                    f"{spawns_of(packets, ET_WITHER_SKULL)}")
        skulls = spawns_of(packets, ET_WITHER_SKULL)
        side = side_head_skull(skulls)
        main = max(skulls, key=lambda s: s[2])
        step(f"side heads: {len(skulls)} skulls, one at y {side[2]:.2f} "
             f"{math.hypot(side[1] - main[1], side[3] - main[3]):.2f} out from the main "
             f"head's y {main[2]:.2f}")

        # --- 4c. a side head can target a mob ------------------------------
        # The side heads scan players *and* living mobs; WITHER_FRIENDS is the
        # exclusion, and the zombie is a real member of the pack's tag. This
        # server's /summon puts a mob in a small ring around the summoner, so
        # the zombie is summoned while the player still stands beside the
        # wither; the player then goes 31 blocks out — past the heads' 30-block
        # re-check — leaving the zombie alone in the 20-block seek box. With no
        # other candidate the exclusion has no random pick to hide behind: a head
        # that ignored WITHER_FRIENDS would acquire, fire and hurt the zombie, so
        # a zombie with no hurt_animation in the window is the proof. The sheep is
        # summoned after that; the side head must then pick it and aim a skull at
        # its synced mid-eye.
        command(bot, "/summon minecraft:zombie")
        # Let the ring's placement settle: a short fall from the summon point is
        # a hurt_animation of its own and would read as a skull hit.
        settle = drain(bot, 0.5)
        quiet_zombie = spawn_of(settle, ET_ZOMBIE)
        assert quiet_zombie is not None, "the zombie must be summoned and Add Entity"
        # Ten above the wither's feet clears the hill the 31-block spot sits on;
        # the player falls onto it instead of suffocating inside it.
        command(bot, f"/tp {bot.name} {spawned[1]:.1f} {spawned[2] + 10:.1f} "
                     f"{spawned[3] + 31:.1f}")
        # Five seconds cover the head's longest clock (the 40-59 tick interval a
        # shot in 4b bought) plus the two 10-19 tick checks that would acquire
        # and fire on the zombie. The 16-check idle blue skull is about twelve
        # seconds away, so a side skull here cannot be an idle one.
        quiet = drain(bot, 5.0)
        quiet_skulls = spawns_of(quiet, ET_WITHER_SKULL)
        assert quiet_zombie[0] not in hurt_entities(quiet), (
            "a WITHER_FRIENDS zombie must not be a side head's target: "
            f"hurt {hurt_entities(quiet)}, skulls {quiet_skulls}")
        quiet_removed = [eid for pid, body in quiet if pid == CB_REMOVE_ENTITIES
                         for eid in read_remove_entities(body)]
        assert quiet_zombie[0] not in quiet_removed

        # `/summon`'s ring is around the player and `/tp` has no entity form, so
        # the player comes back beside the wither for the sheep and leaves again
        # before the wait. The sheep is then inside the wither's seek box and
        # the player is not a candidate when a head picks.
        command(bot, f"/tp {bot.name} {spawned[1] + 3:.1f} {spawned[2] + 1:.1f} "
                     f"{spawned[3]:.1f}")
        # A /tp of another player is a queued action, so the summon must wait
        # for it: otherwise the ring is still at the player's 31-block spot.
        drain(bot, 0.5)
        command(bot, "/summon minecraft:sheep")
        ok, packets = poll(bot, metrics_path,
                           lambda p: spawn_of(p, ET_SHEEP) is not None)
        assert ok, "the sheep must be summoned and Add Entity"
        sheep = spawn_of(packets, ET_SHEEP)
        command(bot, f"/tp {bot.name} {spawned[1]:.1f} {spawned[2] + 10:.1f} "
                     f"{spawned[3] + 31:.1f}")
        seen = packets
        after_tp = drain(bot, 0.5)

        def mob_target_ready(p):
            everything = seen + after_tp + p
            return any(sheep[0] in read_remove_entities(body)
                       for pid, body in everything if pid == CB_REMOVE_ENTITIES)

        ok, packets = poll(bot, metrics_path, mob_target_ready)
        packets = seen + after_tp + packets
        removals = [read_remove_entities(b) for pid, b in packets
                    if pid == CB_REMOVE_ENTITIES]
        assert ok, ("a side head must target a mob where no player is in reach: "
                    f"sheep {spawn_of(packets, ET_SHEEP)}, "
                    f"zombie {spawn_of(packets, ET_ZOMBIE)}, "
                    f"skulls {spawns_of(packets, ET_WITHER_SKULL)}, "
                    f"removed {removals}")
        sheep = spawn_of(packets, ET_SHEEP)
        zombie = quiet_zombie
        assert zombie[0] not in [eid for ids in removals for eid in ids], (
            "a WITHER_FRIENDS zombie must not be a side head's target")
        killed_at = next(i for i, (pid, body) in enumerate(packets)
                         if pid == CB_REMOVE_ENTITIES and
                         sheep[0] in read_remove_entities(body))
        # The wither strolls while the player is out, so the head that fired
        # cannot be named from the skull's height. Name it twice: a side head's
        # muzzle is 1.3 blocks out from the wither's own last sync (the main
        # head's is on its x/z), and its aim is the sheep's mid-eye. The sheep
        # can die on its first skull before it ever moves, so its Add Entity
        # position is the first sync; a later position sync wins.
        rotations = {r[0]: r for r in spawn_rotations(packets, ET_WITHER_SKULL)}
        best = None
        for skull in spawns_of(packets[:killed_at], ET_WITHER_SKULL):
            launch = rotations[skull[0]]
            skull_at = add_entity_index(packets, skull[0])
            wither_at = last_position(packets[:skull_at], wither_eid)
            if wither_at is None:
                wither_at = {"x": spawned[1], "y": spawned[2], "z": spawned[3]}
            muzzle = math.hypot(skull[1] - wither_at["x"], skull[3] - wither_at["z"])
            if not 0.7 < muzzle < 1.9:
                continue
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
                best = (cos, skull, wither_at, sync)
        assert best is not None, "the sheep must die to a side head's skull, not the main head's"
        cos, side, _launch_at, _sheep_at = best
        # The muzzle already names the side head; 0.99 leaves room for a sheep
        # that walked between its last sync and the launch.
        assert cos > 0.99, (
            "no side head's skull points at the sheep's synced mid-eye: best cos "
            f"{cos:.4f} at {side[1]:.1f},{side[2]:.1f},{side[3]:.1f}, "
            f"skulls {spawns_of(packets[:killed_at], ET_WITHER_SKULL)}")
        step(f"mob target: a side head's skull at {side[1]:.1f},{side[2]:.1f},{side[3]:.1f} "
             f"launched at sheep {sheep[0]} (cos {cos:.4f}); zombie {zombie[0]} stays")

        # --- 5. the bar off full, then the passive regeneration -------------
        # `WitherBoss.mobTick`'s else branch ends with `if (this.age % 20 == 0)
        # this.heal(1.0F)`: one health a second for a living wither, fighting or
        # not. The bar is a diff of the live health, so each heart arrives as its
        # own op — a step of two hearts would be some other path, and the
        # 5-heart jump the kill proofs below look for could not be told from a
        # rate. A heal at 300 is invisible, so the wither is taken off its bar
        # first; every check from here reads the bar from there.
        command(bot, f"/effect give {bot.name} minecraft:resistance 999 4")
        drain(bot, 0.3)
        command(bot, f"/mobs hurt {wither_eid} 290")
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(e["op"] == 2 and e["uuid"] == wither["uuid"] and
                          e["progress"] < 0.99 for e in boss_events(p)))
        assert ok, (f"/mobs hurt must take the wither off its full bar: "
                    f"{[e for e in boss_events(packets) if e['uuid'] == wither['uuid']][-3:]}")
        before = bar_values(packets, wither["uuid"])[-1]
        ok, packets = poll(
            bot, metrics_path,
            lambda p: len(bar_values(p, wither["uuid"])) >= 3)
        assert ok, f"a wounded wither must regenerate: the bar stayed at {before:.4f}"
        jumps = [round(j) for j in bar_jumps(packets, wither["uuid"], before)]
        assert jumps and all(j == 1 for j in jumps), (
            f"the passive regeneration is one health a second, not {jumps}")
        before = track_bar(packets, wither["uuid"], before)
        step(f"regen: the wounded wither climbed {len(jumps)} whole heart(s) back up the bar")

        # --- 6. a skull that kills a *mob* heals the wither ------------------
        # The other side of the same branch, where the server answers at all: a
        # mob's hit is applied in the tick, so `hurt_mob`'s `died` is known there
        # and the heal rides on it. A sheep is the victim that makes it exact —
        # 8 health against the skull's 8, so the hit is what kills it. The
        # player is left 31 blocks out, past the side heads' re-check, so the
        # sheep is the only candidate and a side head aims at its mid-eye; the
        # main head still fires at the player inside its 40-block range. The
        # player then leaves, so the sheep's blast is 31 blocks away from them;
        # Resistance V (the command's amplifier 4), regeneration and absorption
        # cover that fire. The effects are cleared again before the player is
        # left at five.
        command(bot, f"/effect give {bot.name} minecraft:resistance 999 4")
        command(bot, f"/effect give {bot.name} minecraft:regeneration 999 4")
        command(bot, f"/effect give {bot.name} minecraft:absorption 999 4")
        ok, opening = poll(bot, metrics_path,
                           lambda p: last_position(p, wither_eid) is not None)
        assert ok, "the wither's position must be synced before the sheep"
        before = track_bar(opening, wither["uuid"], before)
        # The wither has walked while the player was out, so the return waits
        # for its own synced position rather than using the summon column. Once
        # the player is back in reach and sight the main head stops and fires
        # from there.
        at = last_position(opening, wither_eid)
        wx, wy, wz = at["x"], at["y"], at["z"]
        command(bot, f"/tp {bot.name} {wx + 3:.1f} {wy + 1:.1f} {wz:.1f}")
        settle = drain(bot, 0.8)
        before = track_bar(settle, wither["uuid"], before)
        command(bot, "/summon minecraft:sheep")
        ok, packets = poll(bot, metrics_path,
                           lambda p: spawn_of(p, ET_SHEEP) is not None)
        assert ok, "the sheep must be summoned and Add Entity"
        sheep = spawn_of(packets, ET_SHEEP)
        before = track_bar(packets, wither["uuid"], before)
        wither_now = last_position(opening + settle + packets, wither_eid)
        wx, wy, wz = ((wither_now["x"], wither_now["y"], wither_now["z"])
                      if wither_now is not None else (wx, wy, wz))
        # Leave the player past the side heads' 30-block re-check so the sheep
        # is the only candidate and a side head aims at it directly. The main
        # head still fires at the player inside its 40-block range; the side
        # head's mid-eye aim is what makes this kill exact, rather than a skull
        # meant for the player crossing a 1.3-tall box at a grazing angle.
        command(bot, f"/tp {bot.name} {wx:.1f} {wy + 10:.1f} {wz + 31:.1f}")
        step(f"mob kill: sheep {sheep[0]} at {sheep[1]:.1f},{sheep[2]:.1f},{sheep[3]:.1f}, "
             f"player out at {wx:.1f},{wy + 10:.1f},{wz + 31:.1f}, bar {before:.4f}")
        jumps = []
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(round(j) in (5, 6)
                          for j in jumps + bar_jumps(p, wither["uuid"], before)))
        assert ok, ("a skull that kills a mob must heal its wither 5.0: before "
                    f"{before:.4f}, after "
                    f"{bar_values(packets, wither['uuid'])[-4:]}; "
                    f"sheep {sheep}, hits {damage_events(packets)[-4:]}, "
                    f"health {[read_set_health(b) for pid, b in packets if pid == CB_SET_HEALTH][-3:]}")
        jumps += [round(j) for j in bar_jumps(packets, wither["uuid"], before)]
        healed_mob = track_bar(packets, wither["uuid"], before)
        five = assert_one_heal(jumps, "the sheep's killing blow")
        step(f"mob kill: the sheep's killing blow moved the bar {five:.0f} of 300 "
             f"({before:.4f} -> {healed_mob:.4f}, jumps {jumps})")
        before = healed_mob
        # The killing blow has to be the skull's own 8 at five health, not a
        # stray hit at four: wait for the session's last reported health to be
        # back near full, then clear the effects and leave exactly five.
        command(bot, f"/effect give {bot.name} minecraft:resistance 999 4")
        command(bot, f"/effect give {bot.name} minecraft:regeneration 999 4")
        def topped_up(_window):
            health = [read_set_health(b)[0] for pid, b in SEEN
                      if pid == CB_SET_HEALTH]
            return bool(health) and health[-1] >= 18.0
        ok, packets = poll(bot, metrics_path, topped_up)
        assert ok, ("the player must be topped up before the killing blow: "
                    f"health {[read_set_health(b)[0] for pid, b in SEEN if pid == CB_SET_HEALTH][-4:]}")
        before = track_bar(packets, wither["uuid"], before)
        # Back beside the wither: the skull that kills the player is the main
        # head's, and the 31-block out spot is past its sight line over the
        # crater. The resistance still holds through this return, so a skull
        # that lands before the effects are cleared is not the killing blow.
        at = last_position(SEEN, wither_eid)
        bx, by, bz = (at["x"], at["y"], at["z"]) if at is not None else (wx, wy, wz)
        command(bot, f"/tp {bot.name} {bx + 3:.1f} {by + 1:.1f} {bz:.1f}")
        returned = drain(bot, 0.8)
        before = track_bar(returned, wither["uuid"], before)
        # Read the health after the return: the point of the /damage below is
        # to leave five, and a hit or a regen during the return moves it.
        healths = [read_set_health(b)[0] for pid, b in SEEN
                   if pid == CB_SET_HEALTH]
        health = healths[-1] if healths else 20.0
        step(f"kill: the player is topped up to {health:.2f}, bar {before:.4f}")
        # Five leaves the skull's own 8 as the killing blow — the session drains
        # the projectile hit before the blast the same tick's impact queued, which
        # is `WitherSkull.onHitEntity` then `onHit` — with room for the saturation
        # regen the wait allows (a full bar heals about 0.8 in that time).
        command(bot, f"/effect clear {bot.name}")
        command(bot, f"/damage {bot.name} {max(health - 5.0, 0.0):.4f}")
        jumps = []
        ok, packets = poll(
            bot, metrics_path,
            lambda p: any(round(j) in (5, 6)
                          for j in jumps + bar_jumps(p, wither["uuid"], before)))
        assert ok, ("a skull that kills must heal its wither 5.0: before "
                    f"{before:.4f}, after "
                    f"{bar_values(packets, wither['uuid'])[-4:]}; "
                    f"skulls {len([1 for pid, _b in packets if pid == CB_ADD_ENTITY])}, "
                    f"hits {damage_events(packets)[-4:]}, "
                    f"health {[read_set_health(b) for pid, b in packets if pid == CB_SET_HEALTH][-4:]}")
        jumps += [round(j) for j in bar_jumps(packets, wither["uuid"], before)]
        healed = track_bar(packets, wither["uuid"], before)
        # 5 of the wither's 300 health is 1/60 of the bar.
        five = assert_one_heal(jumps, "the player's killing blow")
        step(f"kill: a skull's killing blow moved the bar {five:.0f} of 300 "
             f"({before:.4f} -> {healed:.4f}, jumps {jumps})")

        command(bot, "/mobs kill")
        drain(bot, 0.5)
        step("OK wither fight: shield, blast, boss bar, skull volley, side-head mob "
             "target and both kill heals")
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
