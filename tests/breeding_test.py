#!/usr/bin/env python3
"""Integration test: Phase 4 milestone I (animal breeding) over the real wire protocol.

An `Animal` is an `AgeableMob` with a food tag, and this test drives the whole
Player -> animal -> child loop against a void world with a stone floor the test
itself lays (81 real `use_item_on` placements, exactly like mobs_test.py):

  * `/summon cow 2` answers with two Add Entity (0x01, type 30) and their health
    words (0x63, LivingEntity.DATA_HEALTH = index 9, a FLOAT),
  * the *range* gate is Player.isWithinEntityInteractionRange: the same right
    click from twenty-six blocks above is refused — no heart burst, no item
    spent — and lands once the player is back on the floor,
  * the *food* gate is `Animal.isFood`: a stone in the hand is refused the same
    way (no EntityEvent, no slot echo), and wheat is what fires,
  * a successful feeding on an adult at age 0 is `setInLove`: exactly one
    entity_event (0x22) with event 18 (the heart burst) and one
    container_set_slot (0x14) that really decrements the held stack,
  * a second feeding while it is still in love is refused (`canFallInLove` is
    `inLove <= 0`): no second burst and nothing spent,
  * the two in-love cows walk together and breed: the child's Add Entity, the
    `DATA_BABY_ID` bit (set_entity_data index 16, BOOLEAN serializer 8) that is
    the *only* thing that makes a client draw the small box, the child's health
    word, the parents' heart burst, and 1..7 experience orbs at the parent's
    position (which the player collects, moving the bar),
  * the parents are left on the 6000-tick post-breeding age, so a feeding on one
    of them a moment later is refused: the birth is not repeatable,
  * the *newborn* keeps to its *nearest* parent (`FollowParentGoal`): the parent
    it is not with is killed with the test's own sword swings and a fresh adult
    is summoned seven and a half blocks past the survivor (which is held still
    by a stone in its own head cell), so the child's two live candidates sit at
    distances the test chose; over forty seconds of world clock it lives in the
    nearer one's three-block ball — mean about a block, never once inside the
    farther one's — which is the shape the goal's stop-inside-three refusal
    makes, and which no-goal wandering on the same floor does not produce,
  * the *baby* is fed its way up: each feeding is
    `getSpeedUpSecondsWhenFeeding`'s floored tenth of what is left, the item is
    spent even when the feeding is worth nothing (`Mob.usePlayerItem` spends
    before `ageUp` runs), and the sixty-two feeds it takes to empty the stack
    stall the age below 200 ticks — the natural `++age` finishes the job and the
    server clears the bit with a second set_entity_data on that same index,
  * the grown-up child is an adult at age 0 that never was in love, so the same
    wheat now starts a love instead of an age-up: one more heart burst,
  * `/mobs` reports the three cows and never a fourth: the child is the
    *caller's* to create, and the cooldown is what keeps a pair to one birth.

The server runs with `PLUSMC_SURVIVAL_CLOCK=packet`, so the player's clock is
this test's own packets (one tick each); the *world* clock — the mobs' AI, the
birth, the orbs — is the server's real 50 ms tick, which is what the drains and
the waits pace. `PLUSMC_MOB_SPAWNING=0` keeps the natural spawner out of the
population the assertions count.

Run: breeding_test.py /path/to/plusmc
"""
import math
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nbt_component import chat_text  # noqa: E402
import wire_client  # noqa: E402
from wire_client import make_frame, read_packet  # noqa: E402

PROTO = 776
HOST = "127.0.0.1"

# minecraft:entity_type ids (src/world/mob_table.h).
ET_COW = 30
ET_EXPERIENCE_ORB = 49

ITEM_STONE = 1
ITEM_WHEAT = 980
ITEM_DIAMOND_SWORD = 964

# Clientbound packet ids.
CB_SPAWN_ENTITY = 0x01
CB_CONTAINER_SET_SLOT = 0x14
CB_ENTITY_EVENT = 0x22
CB_SET_ENTITY_DATA = 0x63
CB_ENTITY_POSITION_SYNC = 0x23
CB_REMOVE_ENTITIES = 0x4D
CB_SYSTEM_CHAT = 0x79
CB_UPDATE_ADVANCEMENTS = 0x82
CB_KEEP_ALIVE = 0x2C
CB_AWARD_STATS = 0x03

# Serverbound packet ids.
SB_ATTACK = 0x01
SB_CHAT_COMMAND = 0x07
SB_CLIENT_COMMAND = 0x0C
SB_INTERACT = 0x1A
SB_KEEP_ALIVE = 0x1C
SB_POSITION = 0x1E
SB_SET_CARRIED_ITEM = 0x35
SB_FLYING = 0x21
SB_SET_CREATIVE_SLOT = 0x38
SB_USE_ITEM_ON = 0x42

# Stat ids (src/world/stats.h): `StatType` CUSTOM is 8 in registry order, and
# `animals_bred` is the 34th entry of `BuiltInRegistries.CUSTOM_STAT`.
STAT_CUSTOM = 8
STAT_ANIMALS_BRED = 34

# Synched-entity-data ids (src/server/entity_packets.h).
HEALTH_INDEX = 9
FLOAT_SERIALIZER = 3
BABY_INDEX = 16
BOOLEAN_SERIALIZER = 8
ENTITY_EVENT_LOVE = 18
ENTITY_EVENT_DEATH = 3

# How far past the held parent the summoned adult goes in section 7: enough for
# their three-block balls to stand apart (the child can be inside one without
# being inside the other), and inside the eight-block scan from the child's own
# ball around that parent, so the two are candidates at the same time.
FAR_ADULT_DISTANCE = 7.5

FLOOR_Y = 63  # the mobs stand *on* this layer, so the player's feet are at 64
PLAYER_X = 0.5
PLAYER_Z = 0.5
# A height no interaction can reach (the gate is 3.0 + a 3.0 lag buffer from the
# eye to the entity's box) but that no packet from here can fall out of: the
# engine only moves a player on that player's own movement packets.
FAR_Y = 90.0

# The held stack of wheat: the first feeding, the second (refused), the other
# cow's, and then the sixty-two a stall needs — the stall is reached after ~50
# feeds (the feeding's worth is `floor(remaining / 200)` seconds) and every feed
# after it is spent for nothing, which is vanilla's own arithmetic.
WHEAT_STACK = 64


def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            b |= 0x80
        out.append(b)
        if not n:
            return bytes(out)


def rd_varint(buf, pos=0):
    val, shift = 0, 0
    while pos < len(buf):
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        shift += 7
        if not (b & 0x80):
            return val, pos
    return None, pos


def rd_string(buf, pos=0):
    ln, pos = rd_varint(buf, pos)
    return buf[pos:pos + ln].decode("utf-8"), pos + ln


def position(x, y, z):
    packed = (((x & 0x3FFFFFF) << 38) | ((z & 0x3FFFFFF) << 12) | (y & 0xFFF)) & 0xFFFFFFFFFFFFFFFF
    return struct.pack(">Q", packed)


# --- decoders ---------------------------------------------------------------

def read_spawn(body):
    """Add Entity: [varint eid][uuid 16][varint type][f64 x y z][LpVec3]
    [u8 pitch][u8 yaw][u8 head yaw][varint data]."""
    eid, pos = rd_varint(body, 0)
    uuid = body[pos:pos + 16]
    pos += 16
    etype, pos = rd_varint(body, pos)
    x, y, z = struct.unpack(">ddd", body[pos:pos + 24])
    pos += 24
    first = body[pos]
    if first == 0:
        pos += 1
    else:
        pos += 6
        if first & 0x4:
            _, pos = rd_varint(body, pos)
    pitch, yaw, head = body[pos], body[pos + 1], body[pos + 2]
    pos += 3
    data, pos = rd_varint(body, pos)
    assert pos == len(body), f"spawn_entity: {len(body) - pos} trailing byte(s)"
    return {"entity": eid, "uuid": uuid, "type": etype, "x": x, "y": y, "z": z,
            "pitch": pitch, "yaw": yaw, "head": head, "data": data}


def read_entity_data(body, wanted=None):
    """[varint eid] then [u8 index][varint serializer][value]... to 0xFF.

    The serializers this test reads are the FLOAT health word, the BOOLEAN baby
    bit, and the INT some other entity data carries; anything else is an error
    rather than a guess.
    """
    eid, pos = rd_varint(body, 0)
    if wanted is not None and eid != wanted:
        return None
    values = {}
    while True:
        index = body[pos]
        pos += 1
        if index == 0xFF:
            break
        serializer, pos = rd_varint(body, pos)
        if serializer == 0:  # BYTE (the shared-flags byte, Entity index 0)
            values[index] = body[pos]
            pos += 1
        elif serializer == FLOAT_SERIALIZER:
            values[index] = struct.unpack(">f", body[pos:pos + 4])[0]
            pos += 4
        elif serializer == 1:  # INT
            v, pos = rd_varint(body, pos)
            values[index] = v
        elif serializer == BOOLEAN_SERIALIZER:
            values[index] = body[pos] != 0
            pos += 1
        else:
            raise AssertionError(f"entity data index {index}: serializer {serializer}")
    assert pos == len(body), f"set_entity_data: {len(body) - pos} trailing byte(s)"
    return eid, values


def read_entity_event(body):
    assert len(body) == 5, f"entity_event body is {len(body)} bytes"
    return struct.unpack(">i", body[0:4])[0], body[4]


def tick(bot, count):
    """Advance the player's own survival clock by `count` game ticks.

    The server runs with `PLUSMC_SURVIVAL_CLOCK=packet`, so this clock *is* these
    packets — one tick each — while the world clock is the server's own 50 ms
    tick in real time. A swing's charge is the former (7.0 damage for a charged
    sword swing against 1.62 for a barely-moved one) and a mob's hurt window is
    the latter, which is why the kill loop below sends fourteen of these and then
    waits out a second of wall clock."""
    for _ in range(count):
        bot.send(SB_FLYING, bytes([1]))


def read_remove_entities(body):
    """remove_entities (0x4D): [varint count][varint eid]..."""
    count, pos = rd_varint(body, 0)
    ids = []
    for _ in range(count):
        eid, pos = rd_varint(body, pos)
        ids.append(eid)
    assert pos == len(body), f"remove_entities: {len(body) - pos} trailing byte(s)"
    return ids


def note_positions(packets, positions):
    """Record every entity_position_sync (0x23) a batch carries, so a step that
    has to stand next to a mob that has walked can find it again. Body:
    [varint eid][f64 x y z][f64 vx vy vz][f32 yaw][f32 pitch][bool onGround]."""
    for body in all_of(packets, CB_ENTITY_POSITION_SYNC):
        eid, pos = rd_varint(body, 0)
        x, y, z = struct.unpack(">ddd", body[pos:pos + 24])
        positions[eid] = (x, y, z)
    return positions


def read_set_slot(body):
    """container_set_slot (0x14): [varint container][varint state][i16 slot]
    then the stack — [varint count][varint item id][varint added][varint
    removed] (a wheat stack carries no components)."""
    cid, pos = rd_varint(body, 0)
    state, pos = rd_varint(body, pos)
    slot = struct.unpack(">h", body[pos:pos + 2])[0]
    pos += 2
    count, pos = rd_varint(body, pos)
    item = None
    if count > 0:
        item, pos = rd_varint(body, pos)
        added, pos = rd_varint(body, pos)
        for _ in range(added):
            _, pos = rd_varint(body, pos)
            _, pos = rd_varint(body, pos)  # a component's payload is not decoded
        removed, pos = rd_varint(body, pos)
        assert removed == 0, removed
    assert pos == len(body), f"container_set_slot: {len(body) - pos} trailing byte(s)"
    return {"container": cid, "state": state, "slot": slot, "count": count, "item": item}


def read_award_stats(body):
    """award_stats (0x03): [varint count], then per entry
    [varint stat type][varint value id][varint value] — `Stat.STREAM_CODEC` is
    the STAT_TYPE registry id dispatched to that type's own value registry, so
    a custom stat's entry reads (8, its CUSTOM_STAT id, count)."""
    count, pos = rd_varint(body, 0)
    out = []
    for _ in range(count):
        stype, pos = rd_varint(body, pos)
        sid, pos = rd_varint(body, pos)
        value, pos = rd_varint(body, pos)
        out.append((stype, sid, value))
    assert pos == len(body), f"award_stats: {len(body) - pos} trailing byte(s)"
    return out


def all_of(packets, pid):
    return [b for p, b in packets if p == pid]


def feedback(packets):
    """The literal SystemChats (command replies)."""
    out = []
    for body in all_of(packets, CB_SYSTEM_CHAT):
        try:
            out.append(chat_text(body))
        except AssertionError:
            pass
    return " ".join(out)


class Bot:
    def __init__(self, name, port):
        self.name = name
        self.sock = wire_client.transport(HOST, port, timeout=10)
        self.sock.settimeout(10)
        self.threshold = -1
        self.reader = wire_client.Reader(self.sock, self)
        self.entity_id = None

    def send(self, pid, body=b""):
        self.reader.send(pid, body)

    def recv(self):
        return read_packet(self.sock, self.threshold)

    def start_reader(self):
        self.reader.start()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def join(self):
        hs = (varint(0) + varint(PROTO) + varint(len(HOST)) + HOST.encode()
              + struct.pack(">H", 0) + varint(2))
        self.sock.sendall(make_frame(hs, -1))
        self.send(0x00, varint(len(self.name)) + self.name.encode() + b"\x00" * 16)
        while True:
            pid, body = self.recv()
            if pid == 0x03:
                self.threshold, _ = rd_varint(body)
            elif pid == 0x02:
                self.send(0x03)
                break
            else:
                raise AssertionError(f"unexpected login packet 0x{pid:02x}")
        while True:
            pid, body = self.recv()
            if pid == 0x0E:
                npacks, i = rd_varint(body)
                packs = []
                for _ in range(npacks):
                    ns, i = rd_string(body, i)
                    pk, i = rd_string(body, i)
                    ver, i = rd_string(body, i)
                    packs.append((ns, pk, ver))
                out = varint(len(packs))
                for ns, pk, ver in packs:
                    out += (varint(len(ns)) + ns.encode() + varint(len(pk)) + pk.encode()
                            + varint(len(ver)) + ver.encode())
                self.send(0x07, out)
            elif pid == 0x03:
                self.send(0x03)
                break
        while True:
            pid, _ = self.recv()
            if pid == 0x31:
                break
        for _ in range(400):
            pid, body = self.recv()
            if pid == CB_KEEP_ALIVE:
                self.send(SB_KEEP_ALIVE, body[:8])
            elif pid == 0x0B:
                batch, _ = rd_varint(body)
                self.send(0x0B, varint(batch))
                break
        return True

    def move_to(self, x, y, z, ground=1):
        self.send(SB_POSITION, struct.pack(">ddd", x, y, z) + bytes([ground]))


def drain(bot, timeout=1.5):
    """Every packet the reader thread queued in the next `timeout` seconds."""
    return wire_client.drain(bot, timeout)


def send_chat_command(bot, command):
    payload = command.encode()
    bot.send(SB_CHAT_COMMAND, varint(len(payload)) + payload)


def interact(bot, eid):
    """ServerboundInteractPacket (0x1a): [varint entity id][varint main hand]
    [LpVec3 location][bool usingSecondaryAction]. The location is the zero
    vector (one 0x00 byte), which is what a client sends when it has no click
    point to report, and what `Animal.mobInteract` never looks at."""
    bot.send(SB_INTERACT, varint(eid) + varint(0) + b"\x00" + bytes([0]))


def set_creative_slot(bot, slot, count, item):
    """ServerboundSetCreativeModeSlot (0x38): [i16 slot][ItemStack] with the
    delimited (untrusted) component patch — two zero varints for no changes."""
    bot.send(SB_SET_CREATIVE_SLOT,
             struct.pack(">h", slot) + varint(count) + varint(item) + b"\x00\x00")


def build_floor(bot, x_radius=13, z_radius=5, y=FLOOR_Y, rim=2):
    """Lays a stone platform with real `use_item_on` packets: clicking the cell
    below the target with face=up places one block above it.

    The platform is long in x and nine wide in z. The z span is what the
    player's own reach covers from one place — the click lands on the cell
    *below* the target, four blocks out at the ends — while the walk along x is
    what carries the player to the next row. The length is for the follow
    section: two parents that have to stroll some distance apart need the room.

    **The platform is walled, `rim` blocks high.** This world is empty, so the
    platform is the only ground in it and a mob that steps off the edge falls
    for good — a parent did exactly that once in a handful of runs, and its head
    cell came back "That position is outside the world" from the burial below.
    The stroll can reach the edge and a push never consults a path, so the edge
    is built up: the jump is `kMobJumpVelocity`, one block, and two stop it.
    Each rim cell is the platform's own edge cell one and two blocks up, which
    the same stance reaches — the click that lays the edge also lays the wall
    over it (the two ends take one extra pass per stance, skipping the corners
    the edge pass already did)."""
    set_creative_slot(bot, 36, 64, ITEM_STONE)
    time.sleep(0.2)
    placed = 0
    seq = 1

    def put(cx, cy, cz):
        """One `use_item_on`: click (cx, cy, cz) face up, place above it."""
        nonlocal placed, seq
        body = (varint(0) + position(cx, cy, cz) + varint(1)
                + struct.pack(">fff", 0.5, 0.0, 0.5) + bytes([0, 0]) + varint(seq))
        bot.send(SB_USE_ITEM_ON, body)
        seq += 1
        placed += 1

    x_edges = (-x_radius + 1, x_radius - 1)
    z_edges = (-z_radius + 1, z_radius - 1)
    for x in range(-x_radius + 1, x_radius):
        bot.move_to(x + 0.5, float(y + 1), 0.5)
        for z in range(-z_radius + 1, z_radius):
            put(x, y - 1, z)                      # the platform cell itself
        for z in z_edges:                         # the wall along both long edges
            for rise in range(1, rim + 1):
                put(x, y - 1 + rise, z)
        if x in x_edges:                          # ...and across both ends
            for z in range(-z_radius + 1, z_radius):
                if z in z_edges:
                    continue
                for rise in range(1, rim + 1):
                    put(x, y - 1 + rise, z)
    # One update per placement comes back, and the server works through them at
    # about a packet a tick, so wait for all of them rather than for a fixed
    # number of seconds.
    packets = []
    deadline = time.time() + 30.0
    while len(all_of(packets, 0x08)) < placed and time.time() < deadline:
        packets += drain(bot, 0.5)
    updates = all_of(packets, 0x08)  # block_update
    assert len(updates) == placed, (
        f"expected {placed} block updates for the floor, got {len(updates)}")
    return placed


START = time.time()


def step(text):
    print(f"[{time.time() - START:6.2f}s] {text}", flush=True)


def wait_listening(proc, timeout=20):
    deadline = time.time() + timeout
    port = None
    while time.time() < deadline:
        line = proc.stdout.readline().decode(errors="replace")
        if line:
            sys.stderr.write(line)
            m = re.search(r"listening on.*:(\d+)", line)
            if m:
                port = int(m.group(1))
                break

    def pump():
        for raw in iter(proc.stdout.readline, b""):
            sys.stderr.write(raw.decode(errors="replace"))

    threading.Thread(target=pump, daemon=True).start()
    if port is None:
        raise RuntimeError("server did not start")
    for _ in range(30):
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=1)
            s.close()
            break
        except OSError:
            time.sleep(0.1)
    return port


# How long a wait for a *world*-clock event is allowed before the test calls it
# a failure: a birth, a baby's growth bit, a mob strolling across the room. These
# events are driven by the server's own 50 ms world tick, which — unlike the
# player's clock — cannot be turned into packets (`PLUSMC_SURVIVAL_CLOCK=packet`
# moves the survival tick only), so a loaded machine advances fewer world ticks
# per real second and the same event takes longer in wall time. This is a bound
# on a *failure*, not the expected wait: each loop returns the moment the event
# lands (a birth is a couple of seconds quietly), so headroom costs nothing while
# a tight number turns "the box was busy" into a red suite. 90 s is several times
# the quiet case and absorbs a `ctest -j4` slice sharing four cores.
WORLD_EVENT_TIMEOUT = 90.0


def wait_for_cow_birth(bot, known_ids, positions, timeout=WORLD_EVENT_TIMEOUT):
    """Drain until a cow that is not one of `known_ids` spawns. Returns the
    packets seen, the child's spawn record, its entity data, the heart events,
    the experience orbs and the raw `update_advancements` bodies, and keeps
    `positions` up to date."""
    child = None
    data = []
    hearts = []
    orbs = []
    advances = []
    end = time.time() + timeout
    packets = []
    while time.time() < end and child is None:
        batch = drain(bot, 0.25)
        packets += batch
        note_positions(batch, positions)
        advances += all_of(batch, CB_UPDATE_ADVANCEMENTS)
        for body in all_of(batch, CB_SPAWN_ENTITY):
            spawn = read_spawn(body)
            if spawn["type"] == ET_COW and spawn["entity"] not in known_ids:
                child = spawn
            elif spawn["type"] == ET_EXPERIENCE_ORB:
                orbs.append(spawn)
        for body in all_of(batch, CB_ENTITY_EVENT):
            hearts.append(read_entity_event(body))
        for body in all_of(batch, CB_SET_ENTITY_DATA):
            got = read_entity_data(body)
            if got is not None:
                data.append(got)
    # A birth's packets can land in the same batch as the spawn; keep draining
    # briefly so the baby bit, the health word and the orbs are all seen.
    if child is not None:
        # The birth's advancement flush runs on the *survival* clock, which is
        # packet-driven (`PLUSMC_SURVIVAL_CLOCK=packet`), so a wait that only
        # drains would never see it: these three `SB_FLYING` are what let the
        # session drain the completion and flush it. They are sent *here*, after
        # the birth, rather than throughout the wait above: survival ticks also
        # shift the random stroll the follow check below samples, and that check
        # is a statistical band this test should not perturb.
        tick(bot, 3)
        batch = drain(bot, 0.6)
        packets += batch
        note_positions(batch, positions)
        advances += all_of(batch, CB_UPDATE_ADVANCEMENTS)
        for body in all_of(batch, CB_ENTITY_EVENT):
            hearts.append(read_entity_event(body))
        for body in all_of(batch, CB_SET_ENTITY_DATA):
            got = read_entity_data(body)
            if got is not None:
                data.append(got)
        for body in all_of(batch, CB_SPAWN_ENTITY):
            spawn = read_spawn(body)
            if spawn["type"] == ET_EXPERIENCE_ORB:
                orbs.append(spawn)
    return packets, child, data, hearts, orbs, advances


def wait_for_baby_bit(bot, child_id, want, positions, timeout=WORLD_EVENT_TIMEOUT):
    """Drain until a set_entity_data for `child_id` carries `DATA_BABY_ID`
    = `want`. Returns (seen, True) or (seen, None), with `positions` kept up to
    date."""
    seen = []
    end = time.time() + timeout
    while time.time() < end:
        batch = drain(bot, 0.25)
        seen += batch
        note_positions(batch, positions)
        for body in all_of(batch, CB_SET_ENTITY_DATA):
            got = read_entity_data(body, wanted=child_id)
            if got is not None and BABY_INDEX in got[1] and got[1][BABY_INDEX] is want:
                return seen, True
    return seen, None


def sample_follow(bot, child_id, parent_ids, positions, seconds=40.0, step_s=0.25):
    """Sample the child and both parents every `step_s` seconds of wall clock
    (the *world* clock is the server's real 50 ms tick here), reading the last
    position_sync each entity sent. Returns [(child_pos, {parent id: pos})].

    The window is longer than the server's own 30-second receive timeout
    (`net/tcp_server.cpp`, vanilla's netty ReadTimeoutHandler), so the player
    says where it stands every five seconds: it is standing still, and the same
    packet is what this test's own survival clock advances on."""
    samples = []
    end = time.time() + seconds
    last_said = time.time()
    while time.time() < end:
        if time.time() - last_said >= 5.0:
            bot.move_to(PLAYER_X, float(FLOOR_Y + 1), PLAYER_Z)
            last_said = time.time()
        note_positions(drain(bot, step_s), positions)
        if child_id not in positions:
            continue
        if any(pid not in positions for pid in parent_ids):
            continue
        child_pos = positions[child_id]
        samples.append((child_pos, {pid: positions[pid] for pid in parent_ids}))
    return samples


def gap(a, b):
    """Entity.distanceToSqr's measure, un-squared: feet centre to feet centre."""
    return ((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 + (a[2] - b[2]) ** 2) ** 0.5


def in_follow_scan(child_pos, parent_pos):
    """The goal's own query, conservatively: `getBoundingBox().inflate(8.0, 4.0,
    8.0)` against the parent's box. The box admits centres a little over eight
    blocks apart (the two half widths), so eight is still on the safe side; true
    only for a pair clearly inside, and a pair on the boundary is a skipped step
    rather than a mis-judged one."""
    return (abs(child_pos[0] - parent_pos[0]) <= 8.0 and
            abs(child_pos[2] - parent_pos[2]) <= 8.0 and
            abs(child_pos[1] - parent_pos[1]) <= 3.5)


def wait_for_candidate(bot, child_id, other_id, positions, timeout=WORLD_EVENT_TIMEOUT):
    """Wait until the child and `other_id` are in each other's scan.

    The child lives in a ball around the adult it is following, and the scan is
    a box eight blocks either way, so which side of that ball the child is on
    decides whether a second adult seven and a half blocks away is in play at
    all. It walks its ball constantly, so this is a matter of seconds; the
    player says where it stands every five seconds while it waits."""
    end = time.time() + timeout
    last_said = time.time()
    while time.time() < end:
        if time.time() - last_said >= 5.0:
            bot.move_to(PLAYER_X, float(FLOOR_Y + 1), PLAYER_Z)
            last_said = time.time()
        note_positions(drain(bot, 0.25), positions)
        if (child_id in positions and other_id in positions and
                in_follow_scan(positions[child_id], positions[other_id])):
            return positions[child_id]
    assert False, (f"the child never came within scan of eid {other_id}: "
                   f"{gap(positions[child_id], positions[other_id]):.2f} blocks")


def bury_heads(bot, parent_ids, positions, rounds=3):
    """Give each parent a stone in its own *head* cell and confirm it stopped.

    A wire test cannot move a mob (there is no `/tp @e`, and the player's own
    `/tp` moves nobody but the player), so the parents are taken out of the
    scene's motion instead: the block sits where the 1.4-high animal box always
    is, while the baby's own box (0.7 high) lives in the floor cell below and
    stays free. The cell comes from the parent's last position_sync and may be
    a fraction stale, so this buries, watches for two seconds, and re-buries
    any parent whose syncs are still moving (up to `rounds`). Returns
    {parent: head cell} once neither has moved."""
    buried = {}
    for _ in range(rounds):
        changed = 0
        for pid in parent_ids:
            pos = positions[pid]
            # The platform is the only ground in this world and it is walled, so
            # anything well below it has left the stage — say that in words
            # rather than letting `/setblock` answer "outside the world".
            assert pos[1] > FLOOR_Y - 8.0, (
                f"parent {pid} left the platform: y={pos[1]:.1f} is below the only "
                f"ground in this world (the rim is supposed to stop that)")
            cell = (math.floor(pos[0]), math.floor(pos[1]) + 1, math.floor(pos[2]))
            if buried.get(pid) == cell:
                continue
            send_chat_command(
                bot, f"setblock {cell[0]} {cell[1]} {cell[2]} minecraft:stone")
            buried[pid] = cell
            changed += 1
        packets = drain(bot, 0.8)
        assert feedback(packets).count("Changed the block") == changed, (
            f"every burial must land: {feedback(packets)}")
        before = {pid: positions[pid] for pid in parent_ids}
        note_positions(drain(bot, 2.0), positions)
        if all(gap(before[pid], positions[pid]) < 0.03 for pid in parent_ids):
            return buried
    assert False, (f"the harness could not hold the pair still after {rounds} rounds: "
                   f"{buried}, last positions {[positions[pid] for pid in parent_ids]}")


def main():
    if len(sys.argv) < 2 and not wire_client.replaying():
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        print(f"   or: PLUSMC_REPLAY=transcript.jsonl {sys.argv[0]}"
              "  (no binary needed)", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1]) if len(sys.argv) > 1 else ""
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix="plusmc-breeding-")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    # The player's clock is this test's own packets, one tick each; the world
    # clock (the mobs, the birth, the orbs) stays the server's real 50 ms tick.
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    # The natural spawner would add mobs to the population `/mobs` counts.
    env["PLUSMC_MOB_SPAWNING"] = "0"

    proc = None
    try:
        step(f"world dir: {world}")
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--motd", "breeding test",
             "--offline-mode", "--gamemode", "1", "--data", data_root, "--world", world,
             "--no-flat-world"], wait_listening, env=env)
        step(f"server listening on {port}")

        bot = Bot("BreedBot", port)
        wire_client.record(bot, note="breeding: feeding two cows, a birth, and a baby growing up")
        bot.join()
        packets = drain(bot, 1.2)
        for body in all_of(packets, 0x83):  # update_attributes carries the entity id
            bot.entity_id, _ = rd_varint(body, 0)
        assert bot.entity_id is not None, "the join must send update_attributes"
        step(f"  joined as entity {bot.entity_id}")

        for _ in range(3):
            bot.move_to(PLAYER_X, 64.0, PLAYER_Z)
            time.sleep(0.05)
        # 25 x-rows of nine platform cells, the two-high wall down both long
        # edges, and the wall across both ends (less the corners the edges did).
        expected_blocks = 25 * 9 + 25 * 2 * 2 + 2 * 7 * 2
        step(f"-> placing a stone floor, walled ({expected_blocks} real use_item_on packets)")
        placed = build_floor(bot)
        assert placed == expected_blocks, (placed, expected_blocks)
        for _ in range(2):
            bot.move_to(PLAYER_X, 64.0, PLAYER_Z)
            time.sleep(0.05)
        step(f"  OK floor: {placed} blocks placed (the wall included)")

        # Hotbar 0 is the wheat the animals are fed, hotbar 1 is the stone the
        # *wrong item* checks hold, and hotbar 2 is a second wheat stack for the
        # grown-up child (so the later step does not have to leave survival).
        # They go in while the player is still creative: `handleSetCreativeModeSlot`'s
        # whole body sits behind `hasInfiniteMaterials()`, so a survival client
        # cannot write a slot at all.
        step(f"-> hotbar 0 = {WHEAT_STACK} wheat, hotbar 1 = stone, hotbar 2 = wheat, "
             f"hotbar 3 = sword")
        set_creative_slot(bot, 36, WHEAT_STACK, ITEM_WHEAT)
        set_creative_slot(bot, 37, 64, ITEM_STONE)
        set_creative_slot(bot, 38, WHEAT_STACK, ITEM_WHEAT)
        # Hotbar 3 is the diamond sword the follow section kills a parent with:
        # seven damage a swing, so two hits, and `Player.attack`'s own tool.
        set_creative_slot(bot, 39, 1, ITEM_DIAMOND_SWORD)
        time.sleep(0.2)
        drain(bot, 0.4)
        positions = {}

        step("-> /gamemode survival")
        send_chat_command(bot, "gamemode survival")
        packets = drain(bot, 0.8)
        assert "survival" in feedback(packets).lower(), feedback(packets)

        # --- 1. /summon cow 2 -------------------------------------------------
        step("-> /summon cow 2")
        send_chat_command(bot, "summon cow 2")
        packets = drain(bot, 1.5)
        assert "Summoned 2 minecraft:cow" in feedback(packets), feedback(packets)
        cows = [read_spawn(b) for b in all_of(packets, CB_SPAWN_ENTITY)]
        cows = [c for c in cows if c["type"] == ET_COW]
        assert len(cows) == 2, f"expected two cows, got {[c['type'] for c in cows]}"
        healths = {}
        for body in all_of(packets, CB_SET_ENTITY_DATA):
            got = read_entity_data(body)
            if got is not None:
                healths[got[0]] = got[1]
        for cow in cows:
            assert healths.get(cow["entity"], {}).get(HEALTH_INDEX) == 10.0, (
                f"a cow's health word must be 10.0: {healths.get(cow['entity'])}")
        cow_a, cow_b = cows[0], cows[1]
        step(f"  OK cows: eid {cow_a['entity']} at x={cow_a['x']:.1f}, "
             f"eid {cow_b['entity']} at x={cow_b['x']:.1f} (health 10.0 each)")

        # --- 2. the range gate ------------------------------------------------
        # `handleInteract`'s `isWithinEntityInteractionRange(bounds, 3.0)`: from
        # 26 blocks above the floor the right click must do nothing at all — no
        # heart event, no slot echo, the stack untouched.
        step("-> /tp 0.5 90.5 0.5, then a right click from out of reach")
        send_chat_command(bot, "tp 0.5 90.5 0.5")
        drain(bot, 0.6)
        interact(bot, cow_a["entity"])
        packets = drain(bot, 0.8)
        events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        assert not any(e[1] == ENTITY_EVENT_LOVE for e in events), (
            f"an out-of-range interact must raise no heart event: {events}")
        assert not any(s["slot"] == 36 for s in slots), (
            f"an out-of-range interact must spend nothing: {slots}")
        step("  OK no heart burst, no item spent (the stack is a full 64)")

        step("-> /tp back to the floor")
        send_chat_command(bot, f"tp {PLAYER_X} 64.0 {PLAYER_Z}")
        drain(bot, 0.8)

        # --- 3. the food gate -------------------------------------------------
        # `Animal.mobInteract`'s `if (this.isFood(itemStack))`: a stone is not
        # food, and the packet is refused exactly as silently as the range one.
        step("-> hold stone, right click a cow: not food")
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">H", 1))
        drain(bot, 0.3)
        interact(bot, cow_a["entity"])
        packets = drain(bot, 0.8)
        events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        assert not any(e[1] == ENTITY_EVENT_LOVE for e in events), events
        assert not any(s["slot"] == 37 for s in slots), slots
        step("  OK no heart burst, no stone spent")

        # --- 4. feeding starts a love ----------------------------------------
        step("-> hold wheat, right click the first cow: setInLove")
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">H", 0))
        drain(bot, 0.3)
        interact(bot, cow_a["entity"])
        packets = drain(bot, 1.0)
        events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        hearts = [e for e in events if e[1] == ENTITY_EVENT_LOVE]
        assert hearts == [(cow_a["entity"], ENTITY_EVENT_LOVE)], (
            f"one heart burst for the fed cow: {events}")
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        held = [s for s in slots if s["slot"] == 36]
        assert held and held[-1]["count"] == WHEAT_STACK - 1 and held[-1]["item"] == ITEM_WHEAT, (
            f"the feeding must spend one wheat: {held}")
        step(f"  OK heart event 18 for eid {cow_a['entity']}, wheat {WHEAT_STACK} -> "
             f"{held[-1]['count']}")

        # `canFallInLove` is `inLove <= 0`: the second feeding is refused.
        step("-> right click it again while it is still in love")
        interact(bot, cow_a["entity"])
        packets = drain(bot, 0.8)
        events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        assert not any(e[1] == ENTITY_EVENT_LOVE for e in events), events
        assert not any(s["slot"] == 36 for s in slots), slots
        step("  OK refused: no second heart, nothing spent")

        step("-> the same feeding on the second cow")
        interact(bot, cow_b["entity"])
        packets = drain(bot, 1.0)
        events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        assert (cow_b["entity"], ENTITY_EVENT_LOVE) in events, (
            f"the second cow must answer with its own heart burst: {events}")
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        held = [s for s in slots if s["slot"] == 36]
        assert held and held[-1]["count"] == WHEAT_STACK - 2, f"two feedings spent: {held}"
        step(f"  OK both cows in love, wheat {WHEAT_STACK} -> {held[-1]['count']}")

        # --- 5. the birth -----------------------------------------------------
        # The pair walks together (`BreedGoal`'s own navigation) for thirty goal
        # ticks, breeds inside three blocks, and `finalizeSpawnChildFromBreeding`
        # spawns the child at the initiator, takes the parents' 6000-tick age,
        # resets both loves, raises the heart event and drops 1..7 experience.
        step("-> waiting for the pair to breed (world clock)")
        packets, child, data, hearts, orbs, advances = wait_for_cow_birth(
            bot, {cow_a["entity"], cow_b["entity"]}, positions)
        assert child is not None, "the two in-love cows never produced a child"
        assert abs(child["x"] - PLAYER_X) < 3.0 and abs(child["z"] - PLAYER_Z) < 3.0, child
        assert abs(child["y"] - 64.0) < 0.5, f"`snapTo(this)` at the parent's feet: {child}"
        assert len(orbs) >= 1, "the birth must drop 1..7 experience orbs"
        assert any(h[1] == ENTITY_EVENT_LOVE and
                   h[0] in (cow_a["entity"], cow_b["entity"]) for h in hearts), (
            f"the parents' heart burst: {hearts}")
        step(f"  OK child eid {child['entity']} at ({child['x']:.2f}, {child['y']:.2f}, "
             f"{child['z']:.2f}), {len(orbs)} orb(s), hearts {hearts}")

        # `finalizeSpawnChildFromBreeding`'s `CriteriaTriggers.BRED_ANIMALS`: the
        # player who fed the pair earns `minecraft:husbandry/breed_an_animal`
        # (its one condition-less `bred` criterion), which reaches the client as
        # an update_advancements flush on the birth tick.
        #
        # The body's ids are length-prefixed UTF-8, so the id appears in it
        # literally; walking the whole tree here would duplicate
        # advancement_wire_test.py's decoder, which is the thing that would rot
        # if there were two of it.
        assert advances, "the birth must flush update_advancements"
        assert any(b"minecraft:husbandry/breed_an_animal" in body for body in advances), (
            f"the breeding player must earn breed_an_animal: "
            f"{[len(b) for b in advances]}")
        step("  OK breed_an_animal advancement awarded to the feeding player")

        # ...and the same call's other cause-bound payout,
        # `cause.awardStat(Stats.ANIMALS_BRED)`. `awardStat` marks the counter
        # dirty; the statistics screen's own request (`client_command` 0x0c
        # action 1) is what pulls it out of the session as `award_stats`. This is
        # the only place the stat is checked end to end — the counter the
        # milestone's registry had a name for and nothing ever awarded.
        step("-> REQUEST_STATS: the birth's animals_bred counter")
        bot.send(SB_CLIENT_COMMAND, varint(1))
        packets = drain(bot, 1.5)
        stats = []
        for body in all_of(packets, CB_AWARD_STATS):
            stats.extend(read_award_stats(body))
        bred = [value for (stype, sid, value) in stats
                if stype == STAT_CUSTOM and sid == STAT_ANIMALS_BRED]
        assert bred and max(bred) >= 1, (
            f"the birth must award the animals_bred custom stat (8, 34): {stats}")
        step(f"  OK animals_bred = {max(bred)} on the award_stats reply")

        # `DATA_BABY_ID` is what makes the client draw the small box: Add
        # Entity's own `data` int is not synched data, so the bit arrives as its
        # own set_entity_data right behind the spawn.
        baby_words = [(eid, values) for eid, values in data
                      if eid == child["entity"] and BABY_INDEX in values]
        assert baby_words and baby_words[0][1][BABY_INDEX] is True, (
            f"the newborn's DATA_BABY_ID must be set: {data}")
        health_words = [(eid, values) for eid, values in data
                        if eid == child["entity"] and HEALTH_INDEX in values]
        assert health_words and health_words[0][1][HEALTH_INDEX] == 10.0, (
            f"the child's health word: {data}")
        step("  OK DATA_BABY_ID (index 16, BOOLEAN) set with the spawn, health 10.0")

        # --- 6. the parents are on cooldown ----------------------------------
        step("-> right click a parent: the 6000-tick age refuses the feeding")
        interact(bot, cow_a["entity"])
        packets = drain(bot, 0.8)
        events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        assert not any(e[1] == ENTITY_EVENT_LOVE for e in events), events
        assert not any(s["slot"] == 36 for s in slots), slots
        step("  OK refused: `canFallInLove` needs an age of 0, the parent's is 6000")

        # --- 7. the newborn keeps to its *nearest* parent ---------------------
        # `FollowParentGoal`: a baby takes the nearest *adult* of its own class
        # whose box touches its own inflated by (8, 4, 8), walks to it and stops
        # inside three blocks (`DONT_FOLLOW_IF_CLOSER_THAN`) — and the stroll is
        # what it does only while no such adult is in range.
        #
        # The pair starts this section on top of each other (they bred inside
        # three blocks of each other), and a question about the *nearest* adult
        # needs the two apart, so the section builds the distance it needs. A
        # wire test cannot move a mob — there is no `/tp @e`, and the player's
        # own `/tp` moves nobody but the player — so the scene is built out of
        # what it *can* do. One `setblock` in a mob's own *head* cell holds it
        # still: every move of its 1.4-high box overlaps that cell, while the
        # baby's own box (0.7 high, the baby dimension column) stays inside the
        # floor cell below and so stays free. The child's candidates are the
        # adults of its class on the platform, so the second parent is *killed*
        # (the wire's own attack, watched to its death event and its removal),
        # the survivor is held where it stands, and a fresh adult is *summoned*
        # where the test wants it: `/summon`'s ring puts a single mob two blocks
        # east of the player, which is what makes the player's `/tp` a placement
        # tool. What is left is exactly two candidates at distances the test
        # chose — the surviving parent, held where it stood, and the summoned
        # adult seven and a half blocks past it.
        #
        # The kill runs *before* either parent is buried, and that order is not
        # cosmetic: a stone in one parent's head cell can sit on the line
        # `handle_attack` walks from the player's eyes to a second parent
        # standing beside it — the pair bred within three blocks of each other
        # and can share a head cell outright — and the swing is then a miss for
        # every hit of the loop. (The player's own `/tp` to the swing spot can
        # land it inside that stone too.) Only the survivor needs holding, and
        # once it is the last adult left, the child has nowhere else to go.
        # The read side goes to the reader thread here: a minute and more of one
        # short window after another (and then the long one below) is exactly
        # what its queue is for, and the thread keeps the keep-alives answered
        # while the test just watches.
        bot.start_reader()
        # Seed every actor's position from its own spawn packet. The sort below
        # needs all three, and a parent whose first `position_sync` has not
        # landed yet — a loaded box can delay it past every drain above — would
        # otherwise raise `KeyError` instead of being ordered by where it
        # spawned. A later sync overwrites the seed the usual way.
        for actor in (cow_a, cow_b, child):
            positions.setdefault(actor["entity"], (actor["x"], actor["y"], actor["z"]))
        child_pos = positions[child["entity"]]
        held_id, doomed_id = sorted(
            (cow_a["entity"], cow_b["entity"]),
            key=lambda pid: gap(child_pos, positions[pid]))
        step(f"-> the child is with eid {held_id} "
             f"({gap(child_pos, positions[held_id]):.2f} blocks); killing the "
             f"other parent (eid {doomed_id}): one adult left")
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">H", 3))  # the sword
        drain(bot, 0.3)
        # The strength of a swing is the tick count since the last one against
        # the *held* item's delay (12.5 ticks for a sword), so the first blow
        # wants a moment to charge — it is `Player.attack`'s own 0.2..1.0 scale.
        time.sleep(0.8)
        died = removed = False
        healths = []
        for hits in range(1, 13):
            quarry = positions[doomed_id]
            # Stand where the parent's own last position_sync put it and swing in
            # the same breath: `handle_attack` walks a line of sight from the
            # player's eyes to the mob's, so a parent that strolls out from under
            # the swing is a miss — and its reach is measured from there too.
            send_chat_command(bot, f"tp {quarry[0]:.2f} {float(FLOOR_Y + 1):.3f} "
                                   f"{quarry[2]:.2f}")
            bot.send(SB_ATTACK, varint(doomed_id))
            packets = drain(bot, 0.25)
            # The charge: a sword wants 12.5 ticks of the player's own clock.
            tick(bot, 14)
            # The mob's hurt window is twenty ticks of the *world* clock, which
            # is real time here.
            time.sleep(0.7)
            packets += drain(bot, 0.35)
            # Keep the tracked positions fresh: the next swing's tp goes to the
            # parent's *last* sync, and a whole second of misses is easy to
            # accumulate against a parent that strolls.
            note_positions(packets, positions)
            for body in all_of(packets, CB_SET_ENTITY_DATA):
                word = read_entity_data(body, doomed_id)
                if word is not None and HEALTH_INDEX in word[1]:
                    healths.append(word[1][HEALTH_INDEX])
            hits_events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
            ids = []
            for body in all_of(packets, CB_REMOVE_ENTITIES):
                ids.extend(read_remove_entities(body))
            died = died or (doomed_id, ENTITY_EVENT_DEATH) in hits_events
            removed = removed or doomed_id in ids
            if died and removed:
                break
        assert healths and healths[-1] == 0.0, (
            f"the death must report zero health on the wire: {healths}")
        assert died and removed, (
            f"eid {doomed_id} did not die in {hits} hit(s): death event {died}, "
            f"remove_entities {removed}")
        positions.pop(doomed_id, None)
        # The wheat is wanted again: the next section feeds the child its stack.
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">H", 0))
        step(f"  OK eid {doomed_id} died in {hits} hit(s): health "
             f"{', '.join(f'{h:.2f}' for h in healths)}, entity_event "
             f"{ENTITY_EVENT_DEATH} and its remove_entities")

        step(f"-> holding the surviving parent (eid {held_id}) where it stands")
        held = bury_heads(bot, [held_id], positions)
        step(f"  OK eid {held_id} held still at {held[held_id]}, the child "
             f"{gap(positions[child['entity']], positions[held_id]):.2f} blocks away")

        step(f"-> summoning a second adult {FAR_ADULT_DISTANCE:.1f} blocks past the held one")
        anchor = positions[held_id]
        side = 1.0 if anchor[0] + FAR_ADULT_DISTANCE + 2.0 <= 12.0 else -1.0
        target = (anchor[0] + side * FAR_ADULT_DISTANCE, float(FLOOR_Y + 1), anchor[2])
        # One mob on the summon ring lands two blocks east of the player, so the
        # player's own tp is what places it.
        send_chat_command(bot, f"tp {target[0] - 2.0:.3f} {target[1]:.3f} {target[2]:.3f}")
        drain(bot, 0.4)
        # The stone goes into the landing spot's head cell *one packet after* the
        # spawn, never before it: a block already in place when a mob lands is
        # one `mob_place`'s own unstuck loop lifts the mob out of — the mob
        # steps up onto the stone and strolls off its top. Arriving a packet
        # later it is a ceiling instead, and it still beats the mob's first
        # step: a freshly placed mob cannot push itself sideways on its spawning
        # tick (`move_mob` accelerates only while `on_ground`, which that tick
        # is not yet), while both commands run back to back on the session
        # thread. This is what keeps the distance the section chose.
        head = (math.floor(target[0]), int(target[1]) + 1, math.floor(target[2]))
        send_chat_command(bot, "summon cow 1")
        send_chat_command(
            bot, f"setblock {head[0]} {head[1]} {head[2]} minecraft:stone")
        packets = drain(bot, 1.0)
        assert "Summoned 1 minecraft:cow" in feedback(packets), feedback(packets)
        assert feedback(packets).count("Changed the block") == 1, feedback(packets)
        known = (cow_a["entity"], cow_b["entity"], child["entity"])
        strangers = []
        for body in all_of(packets, CB_SPAWN_ENTITY):
            spawned = read_spawn(body)
            if spawned["type"] == ET_COW and spawned["entity"] not in known:
                strangers.append(spawned)
        assert len(strangers) == 1, f"one summoned adult: {strangers}"
        stranger = strangers[0]
        assert (abs(stranger["x"] - target[0]) < 0.6 and
                abs(stranger["z"] - target[2]) < 0.6), (
            f"the ring puts it two blocks east of the player: {stranger} for {target}")
        positions[stranger["entity"]] = (stranger["x"], stranger["y"], stranger["z"])
        far_id = stranger["entity"]
        note_positions(drain(bot, 1.5), positions)
        drift = gap(positions[far_id], target)
        assert drift < 0.35, (
            f"the stone in its head cell must catch it at the landing spot "
            f"{target}: it is {drift:.2f} blocks away at {positions[far_id]}")
        step(f"  OK summoned eid {far_id} at ({stranger['x']:.2f}, {stranger['z']:.2f}), "
             f"held there by {head} after {drift:.2f} blocks of drift")

        step("-> waiting for the child to swing past the summoned side")
        wait_for_candidate(bot, child["entity"], far_id, positions)
        step(f"  OK both adults in scan: {gap(positions[child['entity']], positions[far_id]):.2f} "
             f"to the summoned one, "
             f"{gap(positions[child['entity']], positions[held_id]):.2f} to the parent")

        step("-> watching the newborn alone with the two of them (world clock)")
        samples = sample_follow(bot, child["entity"], [held_id, far_id], positions)
        assert len(samples) >= 20, f"too few position samples for the child: {len(samples)}"
        # Which parent the child was with when the pair was frozen: that one is
        # the goal's own nearest, and the one the two columns below hold it to.
        first_child, first_parents = samples[0]
        near_id, far_id = sorted(first_parents,
                                 key=lambda pid: gap(first_child, first_parents[pid]))
        assert in_follow_scan(first_child, first_parents[far_id]), (
            f"the farther parent must be a live candidate: {gap(first_child, first_parents[far_id]):.2f} "
            f"blocks away at the first sample, against a scan box inflated by (8, 4, 8)")
        near_gap = [gap(child_pos, parents[near_id]) for child_pos, parents in samples]
        far_gap = [gap(child_pos, parents[far_id]) for child_pos, parents in samples]
        gaps = [min(a, b) for a, b in zip(near_gap, far_gap)]
        walked = sum(gap(a, b) for (a, _), (b, _) in zip(samples, samples[1:]))
        mean = sum(gaps) / len(gaps)
        tail = sum(gaps[len(gaps) // 2:]) / len(gaps[len(gaps) // 2:])
        step(f"  seen {len(samples)} samples: gap mean {mean:.2f}, tail mean {tail:.2f}, "
             f"max {max(gaps):.2f}, walked {walked:.2f}")
        assert walked > 1.0, f"the child never moved: {walked:.2f} blocks"
        # The goal's own band, read off `FollowParentGoal`'s own constant rather
        # than a calibrated average. `DONT_FOLLOW_IF_CLOSER_THAN` is 3.0
        # (`world/mob.h`), so a following child lives inside a three-block ball
        # around its nearest parent plus the step its own momentum carries over
        # a sample boundary — while a child that only strolled would walk *away*
        # on a random leg, out of any three-block ball on a platform this size.
        #
        # An earlier cut asserted `mean(gaps) <= 2.0`, which is not vanilla's
        # number but an idle-box measurement: a loaded box (four cores busy) put
        # the same following child at 2.29 with every sample still inside the
        # ball and the window still flat, so that threshold reddened correct
        # behaviour. What the goal actually promises is the ball and the absence
        # of outward drift, and those are what this asserts.
        assert max(gaps) <= 8.0, (
            f"the goal's own scan range is eight blocks: {max(gaps):.2f}")
        inside = sum(1 for g in gaps if g <= 3.5)
        assert inside >= 0.9 * len(gaps), (
            f"the child must live inside its nearest parent's "
            f"`DONT_FOLLOW_IF_CLOSER_THAN` ball: only {inside}/{len(gaps)} "
            f"samples within 3.5 blocks (mean {mean:.2f}, max {max(gaps):.2f})")
        # A wander's mean grows across the window (each random leg is as likely
        # away as toward); a follower's is flat. Compare the two halves rather
        # than a fixed number, so the check does not move with the box's speed.
        head = sum(gaps[:len(gaps) // 2]) / len(gaps[:len(gaps) // 2])
        assert tail <= head + 0.6, (
            f"the child must not drift away from its parent over the window: "
            f"first-half mean {head:.2f} against tail {tail:.2f}")
        step("  OK the child stayed in the follow's band for the whole window")

        # Which ball it stayed in, parent by parent. The nearer parent's column
        # must stay inside its own ball (the goal's three blocks plus the little
        # the child's own momentum carries it past them) and the farther
        # parent's must never come inside that parent's ball: a follow that
        # picked the farther of the two would have the two columns swapped.
        near_mean = sum(near_gap) / len(near_gap)
        far_mean = sum(far_gap) / len(far_gap)
        step(f"  the nearer parent (eid {near_id}): mean {near_mean:.2f}, max "
             f"{max(near_gap):.2f} | the farther (eid {far_id}): mean {far_mean:.2f}, "
             f"min {min(far_gap):.2f}")
        assert max(near_gap) <= 4.2, (
            f"the child must live in the nearer parent's three-block ball: it got "
            f"{max(near_gap):.2f} blocks from eid {near_id} (mean {near_mean:.2f})")
        assert min(far_gap) >= 3.5, (
            f"the child must never cross into the farther parent's ball: it came "
            f"{min(far_gap):.2f} blocks from eid {far_id} (mean {far_mean:.2f})")
        assert far_mean - near_mean >= 1.5, (
            f"the child's hover must sit with the nearer parent: mean "
            f"{near_mean:.2f} from eid {near_id} against {far_mean:.2f} from "
            f"eid {far_id}")
        step(f"  OK the child lived in the nearer parent's ball: {near_mean:.2f} against "
             f"{far_mean:.2f} blocks mean")

        # --- 8. the baby is fed up, then grows up ----------------------------
        # Each feeding is `getSpeedUpSecondsWhenFeeding(-age)` seconds, and the
        # item is spent before `ageUp` runs — including when the feeding is worth
        # nothing. That stall is the point: feeding alone can never reach
        # adulthood (the worth is `floor(remaining / 200)`), so the natural
        # `++age` is what finishes it, and the server clears the bit there.
        remaining = WHEAT_STACK - 2  # two feedings are already in the cows
        child_pos = positions.get(child["entity"], (child["x"], child["y"], child["z"]))
        step(f"-> /tp to the child (it has been following), then feed it the whole "
             f"stack ({remaining} wheat)")
        send_chat_command(bot, f"tp {child_pos[0]:.3f} {child_pos[1]:.3f} {child_pos[2]:.3f}")
        drain(bot, 0.6)
        for _ in range(remaining):
            interact(bot, child["entity"])
        packets = drain(bot, 2.0)
        note_positions(packets, positions)
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        empty = [s for s in slots if s["slot"] == 36 and s["count"] == 0]
        assert empty, f"the last feeding must empty the stack: {slots[-4:]}"
        step("  OK the stack is empty and the age has stalled below 200 ticks")

        step("-> waiting for the natural ++age to cross 0 (world clock)")
        seen, grown = wait_for_baby_bit(bot, child["entity"], False, positions)
        assert grown, (
            "the baby must grow up: its DATA_BABY_ID has to clear when the age "
            f"crosses 0 (seen {len(seen)} packets)")
        step("  OK DATA_BABY_ID cleared (index 16, false) — the client swaps the box")

        # --- 9. the grown child can now fall in love -------------------------
        # It is an adult at age 0 that has never been fed an adult's food, so the
        # same wheat takes the *other* branch: `setInLove` instead of `ageUp`.
        # Hotbar 2 still holds a full stack, so the step stays in survival.
        child_x, child_y, child_z = positions.get(child["entity"],
                                                  (child["x"], child["y"], child["z"]))
        step(f"-> /tp next to the grown child, hold hotbar 2's wheat, right click it")
        send_chat_command(bot, f"tp {child_x:.3f} {child_y:.3f} {child_z:.3f}")
        drain(bot, 0.6)
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">H", 2))
        drain(bot, 0.3)
        interact(bot, child["entity"])
        packets = drain(bot, 1.0)
        events = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        assert (child["entity"], ENTITY_EVENT_LOVE) in events, (
            f"an adult born in this run must be able to fall in love: {events}")
        slots = [read_set_slot(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        held = [s for s in slots if s["slot"] == 38]
        assert held and held[-1]["count"] == WHEAT_STACK - 1, f"one wheat spent: {held}"
        step("  OK heart event 18 for the grown child, one wheat spent")

        # --- 10. the population and the cooldown -----------------------------
        step("-> /mobs")
        send_chat_command(bot, "mobs")
        packets = drain(bot, 0.8)
        text = feedback(packets)
        assert "minecraft:cow x3" in text, f"three cows (no fourth birth): {text}"
        step(f"  OK {text.strip()}")

        bot.close()
    finally:
        if proc is not None:
            proc.terminate()
            proc.wait(timeout=5)
    print("\nPASS: breeding test")
    return 0


if __name__ == "__main__":
    sys.exit(main())
