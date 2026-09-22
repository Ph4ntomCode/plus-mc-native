#!/usr/bin/env python3
"""Integration test: Phase 3 milestone I over the real wire protocol.

Mobs are the first entities this server *simulates*: they are spawned, they
walk, they attack, and they die. This test drives all of it with a real client
conversation against a void world (the server's default in-memory world), so the
floor the mobs stand on is built by the test itself out of real `use_item_on`
placements:

  * `/summon zombie` answers with Add Entity (0x01) carrying type 151 at the
    summoning player's ring position, plus Set Entity Data (0x63) carrying
    LivingEntity's health (index 9, a FLOAT) — the mob's first appearance,
  * the mob *chases*: the player crosses to the far corner of the floor and the
    zombie walks most of a seven-block diagonal to follow, reporting
    entity_position_sync (0x23) the whole way,
  * the mob *attacks*: damage_event (0x19) with `minecraft:mob_attack` (damage
    type 28), the player's hurt animation (0x2a) and a set_health (0x68) that
    really drops — by exactly the zombie's ATTACK_DAMAGE of 3.0,
  * line of sight is what a *blow* needs and not what the *chase* needs: walled
    off mid-chase the zombie keeps walking to where it last saw the player (it
    ends up pressed against the wall, inside its own reach) and lands nothing at
    all,
  * the player fights back: a serverbound attack (0x01) with the diamond sword in
    hotbar 0 produces the mob's own damage_event (type `minecraft:player_attack`,
    34), hurt animation, and a health update; a full-charge hit takes exactly the
    6.888 the sword's 7.0 comes to against the zombie's ARMOR 2.0, and the third
    one kills it,
  * the kill runs the death sequence on the server tick: the death entity_event
    (0x22), remove_entities (0x4d), the loot (0x01, type 71) and experience orbs
    (0x01, type 49) that fly to the player and are collected (0x7c
    take_item_entity) — the XP bar moves on collection, not on the kill, and a
    zombie is worth exactly 5,
  * `/mobs` reports the population and `/mobs kill` empties it *and* broadcasts
    the remove_entities,
  * a passive mob never raises mob_attack, and a pig always drops porkchop,
  * a second zombie is left to finish the player off: the death sequence reports
    0 health, plays the death entity event, and the player_combat_kill (0x44)
    component reads `death.attack.mob` with `[MobBot, Zombie]`.

The server runs with `PLUSMC_SURVIVAL_CLOCK=packet` (see the note in
`main()`), so the player's survival clock is this test's own packets: one tick
each, and not one tick while the test is idle. That is what keeps the blows,
the swing charges and the death from being a function of how loaded the machine
is; the *world* clock (the mobs' AI, the orbs' flight) is still real time and is
paced by the drains and the explicit sleeps, exactly as a live server is.

Run: mobs_test.py /path/to/plusmc
"""
import math, os, re, socket, struct, subprocess, sys, tempfile, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nbt_component import chat_text, rd_nbt_translate  # noqa: E402
import wire_client
from wire_client import make_frame, read_packet

PROTO = 776
HOST = "127.0.0.1"

# minecraft:entity_type protocol ids (reports/registries.json; the same ids the
# server's mob_table.h carries).
ET_ZOMBIE = 151
ET_PIG = 100
ET_ITEM = 71
ET_EXPERIENCE_ORB = 49

# minecraft:damage_type wire ids (damage_table.h).
DMG_PLAYER_ATTACK = 34  # minecraft:player_attack, index 34 in kDamageTypes
DMG_MOB_ATTACK = 28     # minecraft:mob_attack, index 28 in kDamageTypes

ITEM_STONE = 1
ITEM_DIAMOND = 926
ITEM_DIAMOND_SWORD = 964  # +6.0 attack damage, -2.4 attack speed

# Clientbound packet ids.
CB_SPAWN_ENTITY = 0x01
CB_BLOCK_UPDATE = 0x08
CB_BLOCK_ACK = 0x04
CB_DAMAGE_EVENT = 0x19
CB_ENTITY_EVENT = 0x22
CB_ENTITY_POSITION_SYNC = 0x23
CB_HURT_ANIMATION = 0x2A
CB_REMOVE_ENTITIES = 0x4D
CB_CONTAINER_SET_SLOT = 0x14
CB_SET_ENTITY_DATA = 0x63
CB_SET_EXPERIENCE = 0x67
CB_SET_HEALTH = 0x68
CB_TAKE_ITEM_ENTITY = 0x7C
CB_SYSTEM_CHAT = 0x79
CB_PLAYER_COMBAT_KILL = 0x44
CB_KEEP_ALIVE = 0x2C

# Serverbound packet ids.
CB_SB_ATTACK = 0x01
SB_CHAT = 0x09
SB_CHAT_COMMAND = 0x07
SB_POSITION = 0x1E
SB_FLYING = 0x21
SB_PLAYER_COMMAND = 0x2A
SB_SET_CARRIED_ITEM = 0x35
SB_SET_CREATIVE_SLOT = 0x38
SB_USE_ITEM_ON = 0x42
SB_KEEP_ALIVE = 0x1C

ENTITY_EVENT_DEATH = 3
MOB_HEALTH_INDEX = 9
FLOAT_SERIALIZER = 3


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
    # x<<38 | z<<12 | y, packed as an *unsigned* 64-bit word: a negative x sets
    # the top bits, which no signed pack would take (the floor the test lays is
    # 5x5, so x and z go negative).
    packed = (((x & 0x3FFFFFF) << 38) | ((z & 0x3FFFFFF) << 12) | (y & 0xFFF)) & 0xFFFFFFFFFFFFFFFF
    return struct.pack(">Q", packed)


# --- decoders ---------------------------------------------------------------

def read_set_slot_header(body):
    """container_set_slot (0x14): [varint container id][varint state id][i16 slot]
    then the stack. Only the header is decoded: the refusals below are about which
    slot was answered, not what landed in it."""
    cid, pos = rd_varint(body, 0)
    state, pos = rd_varint(body, pos)
    if pos + 2 > len(body):
        return None
    slot = struct.unpack(">h", body[pos:pos + 2])[0]
    return cid, state, slot


def read_spawn(body):
    """Add Entity: [varint eid][uuid 16][varint type][f64 x y z][LpVec3]
    [u8 pitch][u8 yaw][u8 head yaw][varint data]."""
    eid, pos = rd_varint(body, 0)
    uuid = body[pos:pos + 16]
    pos += 16
    etype, pos = rd_varint(body, pos)
    x, y, z = struct.unpack(">ddd", body[pos:pos + 24])
    pos += 24
    # LpVec3: a single 0 byte means a zero vector; anything else is a 3-short
    # packed vector whose low bit tells the scale.
    first = body[pos]
    if first == 0:
        pos += 1
    else:
        pos += 6
    pitch, yaw, head = body[pos], body[pos + 1], body[pos + 2]
    pos += 3
    data, pos = rd_varint(body, pos)
    assert pos == len(body), f"spawn_entity: {len(body) - pos} trailing byte(s)"
    return {"entity": eid, "uuid": uuid, "type": etype, "x": x, "y": y, "z": z,
            "pitch": pitch, "yaw": yaw, "head": head, "data": data}


def read_position_sync(body):
    """: [varint eid][f64 x y z][f64 vx vy vz][f32 yRot][f32 xRot][bool onGround]."""
    eid, pos = rd_varint(body, 0)
    x, y, z, vx, vy, vz = struct.unpack(">dddddd", body[pos:pos + 48])
    pos += 48
    yaw, pitch = struct.unpack(">ff", body[pos:pos + 8])
    pos += 8
    ground = body[pos]
    pos += 1
    assert pos == len(body), f"position_sync: {len(body) - pos} trailing byte(s)"
    return {"entity": eid, "x": x, "y": y, "z": z, "vx": vx, "vy": vy, "vz": vz,
            "yaw": yaw, "pitch": pitch, "ground": bool(ground)}


def read_entity_data(body, wanted=None):
    """[varint eid] then [u8 index][varint serializer][value]... to 0xFF.

    `wanted` filters by entity id and returns None for anyone else's data: this
    decoder knows the FLOAT and INT serializers the mob health uses, and the
    server also sends other entities' data (a player's own, an item drop's), which
    it has no business guessing at.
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
        if serializer == FLOAT_SERIALIZER:
            values[index] = struct.unpack(">f", body[pos:pos + 4])[0]
            pos += 4
        elif serializer == 1:  # INT
            v, pos = rd_varint(body, pos)
            values[index] = v
        else:
            raise AssertionError(f"entity data index {index}: serializer {serializer}")
    assert pos == len(body), f"set_entity_data: {len(body) - pos} trailing byte(s)"
    return eid, values


def read_damage_event(body):
    pos = 0
    eid, pos = rd_varint(body, pos)
    type_id, pos = rd_varint(body, pos)
    cause, pos = rd_varint(body, pos)
    direct, pos = rd_varint(body, pos)
    has_position = body[pos]
    pos += 1
    if has_position:
        pos += 24
    assert pos == len(body), f"damage_event: {len(body) - pos} trailing byte(s)"
    return {"entity": eid, "type": type_id, "cause": cause - 1, "direct": direct - 1}


def read_entity_event(body):
    assert len(body) == 5, f"entity_event body is {len(body)} bytes"
    return struct.unpack(">i", body[0:4])[0], body[4]


def read_hurt_animation(body):
    eid, pos = rd_varint(body, 0)
    yaw = struct.unpack(">f", body[pos:pos + 4])[0]
    return eid, yaw


def read_remove_entities(body):
    count, pos = rd_varint(body, 0)
    ids = []
    for _ in range(count):
        v, pos = rd_varint(body, pos)
        ids.append(v)
    assert pos == len(body), f"remove_entities: {len(body) - pos} trailing byte(s)"
    return ids


def read_player_combat_kill(body):
    """: [varint player id][component] -> (id, key, args). Unlike system_chat
    there is no overlay byte here, so the component runs to the end of the packet."""
    eid, pos = rd_varint(body, 0)
    key, args, end = rd_nbt_translate(body, pos)
    assert end == len(body), f"player_combat_kill: {len(body) - end} trailing byte(s)"
    return eid, key, args


def read_take_item(body):
    item, pos = rd_varint(body, 0)
    player, pos = rd_varint(body, pos)
    amount, pos = rd_varint(body, pos)
    assert pos == len(body), f"take_item_entity: {len(body) - pos} trailing byte(s)"
    return item, player, amount


def read_set_experience(body):
    """[f32 progress][varint level][varint total]."""
    progress = struct.unpack(">f", body[0:4])[0]
    level, pos = rd_varint(body, 4)
    total, pos = rd_varint(body, pos)
    assert pos == len(body), f"set_experience: {len(body) - pos} trailing byte(s)"
    return round(progress, 4), level, total


def read_set_health(body):
    health = struct.unpack(">f", body[0:4])[0]
    food, pos = rd_varint(body, 4)
    return round(health, 3), food


class Bot:
    def __init__(self, name, port):
        self.name = name
        self.sock = wire_client.transport(HOST, port, timeout=10)
        self.sock.settimeout(10)
        self.threshold = -1
        # The read side belongs to a thread from the first drain after the join
        # (`wire_client.Reader`): a windowed drain that reads the socket itself
        # can abandon a half-taken packet when its window closes, which leaves
        # every packet after it garbage, and it can also miss a keep-alive.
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
            if pid == 0x2C:
                self.send(0x1C, body[:8])
            elif pid == 0x0B:
                batch, _ = rd_varint(body)
                self.send(0x0B, varint(batch))
                break
        return True

    def move_to(self, x, y, z, ground=1):
        self.send(SB_POSITION, struct.pack(">ddd", x, y, z) + bytes([ground]))


def drain(bot, timeout=1.5):
    """Every packet the reader thread queued in the next `timeout`
    seconds."""
    return wire_client.drain(bot, timeout)
def all_of(packets, pid):
    return [b for p, b in packets if p == pid]


def find(packets, pid):
    for p, body in packets:
        if p == pid:
            return body
    return None


def feedback(packets):
    """The literal SystemChats (command replies)."""
    out = []
    for body in all_of(packets, CB_SYSTEM_CHAT):
        try:
            out.append(chat_text(body))
        except AssertionError:
            pass
    return " ".join(out)


def wait_for_xp(bot, min_total, timeout=10.0, settle=1.0):
    """Drain until the experience total has reached `min_total` and held still for
    `settle` seconds.

    The orbs fly to the player on the *world* clock (the real one, not the packet
    clock this test drives), so a kill's reward arrives over the next second or
    two rather than with the death packet. A merged stack is also handed over one
    unit at a time (Player.takeXpDelay paces it 2 ticks apart), so the total can
    climb in steps and the wait has to watch it settle rather than just change.
    Returns everything seen while waiting.
    """
    orbs, collected, xp = [], [], []
    last_total = xp[-1][2] if xp else -1
    last_change = time.time()
    end = time.time() + timeout
    while time.time() < end:
        batch = drain(bot, 0.2)
        for body in all_of(batch, CB_SPAWN_ENTITY):
            spawn = read_spawn(body)
            if spawn["type"] == ET_EXPERIENCE_ORB:
                orbs.append(spawn)
        collected += [read_take_item(b) for b in all_of(batch, CB_TAKE_ITEM_ENTITY)]
        xp += [read_set_experience(b) for b in all_of(batch, CB_SET_EXPERIENCE)]
        total = xp[-1][2] if xp else -1
        if total != last_total:
            last_total = total
            last_change = time.time()
        if total >= min_total and time.time() - last_change >= settle:
            break
    return orbs, collected, xp


def tick(bot, count):
    """Advance the player's survival clock by exactly `count` game ticks.

    The server runs with `PLUSMC_SURVIVAL_CLOCK=packet`, so the clock *is* these
    packets — one tick each, and nothing at all while the test is not sending.
    There is deliberately no sleep between them: with the wall clock each idle
    second was another twenty ticks, which made a swing's charge (12.5 ticks for
    the diamond sword) and the invulnerability windows a function of how busy
    the machine was.

    The *world* clock is not this one. The mobs' AI, the orbs' flight and the
    furnaces run on the server's own 50 ms tick in real time, so a step that
    needs the world to advance paces itself with a drain window or an explicit
    `time.sleep` — see the fight loops below.
    """
    for _ in range(count):
        bot.send(SB_FLYING, bytes([1]))


def send_chat_command(bot, command):
    payload = command.encode()
    bot.send(SB_CHAT_COMMAND, varint(len(payload)) + payload)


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


FLOOR_Y = 63  # the mobs stand *on* this layer, so the player's feet are at 64
# The corner the player stands in for the chase: inside the 9x9 floor (whose
# cells cover x,z in [-4, 5]), and far enough from the summon ring that the
# zombie has most of a seven-block diagonal to walk.
PLAYER_X = -3.5
PLAYER_Z = -3.5


def build_floor(bot, radius=5, y=FLOOR_Y):
    """Places a stone platform with real `use_item_on` packets, so the world the
    mobs walk on is the server's own, not a test shortcut. Clicking the cell
    below the target with face=up places one block above it.

    The server measures its block interaction range from where the client says
    it is (Player.isWithinBlockInteractionRange: 4.5 + a 1.0 lag buffer, from the
    eye to the block's *box*), so the bot walks onto each row and lays it — which
    is what a player building a platform does. One standing spot could not reach
    the corners of a 9x9.
    """
    bot.send(SB_SET_CREATIVE_SLOT, struct.pack(">h", 36) + varint(64) + varint(ITEM_STONE)
             + b"\x00\x00")
    time.sleep(0.2)
    placed = 0
    seq = 1
    for x in range(-radius + 1, radius):
        # Stand on the row being built: one block above the layer we click, at
        # the row's own x (so every cell of it is within reach along z).
        bot.move_to(x + 0.5, float(y + 1), 0.5)
        for z in range(-radius + 1, radius):
            body = (varint(0) + position(x, y - 1, z) + varint(1)
                    + struct.pack(">fff", 0.5, 0.0, 0.5) + bytes([0, 0]) + varint(seq))
            bot.send(SB_USE_ITEM_ON, body)
            seq += 1
            placed += 1
    packets = drain(bot, 3.5)
    updates = all_of(packets, CB_BLOCK_UPDATE)
    assert len(updates) == placed, (
        f"expected {placed} block updates for the floor, got {len(updates)}")
    return placed


def main():
    if len(sys.argv) < 2 and not wire_client.replaying():
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        print(f"   or: PLUSMC_REPLAY=transcript.jsonl {sys.argv[0]}"
              "  (no binary needed)", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1]) if len(sys.argv) > 1 else ""
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix="plusmc-mobs-")
    env = dict(os.environ)
    # The mob tick rides the *server* clock (one batch per main-loop tick)
    # rather than the survival clock, so the packet clock set below changes the
    # player's tick without touching the mobs' AI; keep the keep-alive noise out
    # of the way.
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    # The player's survival clock counts *this test's own packets*: one game tick
    # each, with no wall-time catch-up (`tick_survival_on_packet`, session.h).
    # Every survival-tick quantity in here is otherwise a function of idle wall
    # time — the zombie's blows land on `drain_mob_damage`, the swing charge is
    # the packets sent since the last one, and the invulnerability windows count
    # themselves down a tick per packet — so on a loaded machine the assertions
    # below would measure the load. Under this clock the test decides the ticks:
    # `tick(bot, 14)` is fourteen of them whether the machine is idle or busy.
    # The world clock (mobs, orbs, furnaces) stays real, and is what the fight
    # loops' `time.sleep(0.4)` and drain windows pace.
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"

    proc = None
    try:
        step(f"world dir: {world}")
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--motd", "mobs test",
             "--offline-mode", "--gamemode", "1", "--data", data_root, "--world", world,
             "--no-flat-world"], wait_listening, env=env)
        step(f"server listening on {port}")

        bot = Bot("MobBot", port)
        wire_client.record(bot, note="mobs: a zombie chasing, hitting, and dying to the player")
        bot.join()
        packets = drain(bot, 1.2)
        for body in all_of(packets, 0x83):  # update_attributes carries the entity id
            bot.entity_id, _ = rd_varint(body, 0)
        assert bot.entity_id is not None, "the join must send update_attributes"
        step(f"  joined as entity {bot.entity_id}")

        # Stand still at a known spot, then build the floor under it. The floor is
        # 9x9 so the mob has room to walk a real distance to the player, and so a
        # knockback cannot push it off the edge into the void.
        for _ in range(3):
            bot.move_to(0.5, 64.0, 0.5)
            time.sleep(0.05)
        step("-> placing a stone floor (81 real use_item_on packets)")
        placed = build_floor(bot)
        assert placed == 81, placed
        step(f"  OK floor: {placed} blocks placed")
        # The floor build walked the bot along the last row; the rest of the test
        # (the /summon ring, which is offset from the player) works from the floor's
        # centre, so step back to it.
        for _ in range(2):
            bot.move_to(0.5, 64.0, 0.5)
            time.sleep(0.05)

        # The weapon goes into hotbar 0 by hand rather than through /give, because
        # the floor just filled slot 36 with stone and /give would have to pick
        # another slot; the point of this test is the fight, and /give has its own
        # coverage in commands_test.py.
        step("-> hotbar 0 = diamond sword, hotbar 1 = stone (creative slots)")
        bot.send(SB_SET_CREATIVE_SLOT, struct.pack(">h", 36) + varint(1)
                 + varint(ITEM_DIAMOND_SWORD) + b"\x00\x00")
        # The stone for the wall goes into hotbar 1 *now*, while the player is
        # still creative. It has to: the whole body of
        # ServerGamePacketListenerImpl.handleSetCreativeModeSlot sits inside
        # `if (this.player.hasInfiniteMaterials())`, so a survival client cannot
        # write a slot at all. That is what the wall phase below honours by
        # switching the *held* hotbar slot instead of conjuring the block into
        # one, and it is why the sword can stay in hotbar 0 for the fight.
        bot.send(SB_SET_CREATIVE_SLOT, struct.pack(">h", 37) + varint(64)
                 + varint(ITEM_STONE) + b"\x00\x00")
        time.sleep(0.2)
        drain(bot, 0.3)

        # The positive control for the survival refusal below: this exact write,
        # while the player is still creative, reaches the wire. The gate below is
        # therefore proved by the *silence* of the same packet, not by a packet
        # that never had a chance of being parsed. Hotbar 2 is free (the sword is
        # in 0, the stone in 1); the diamonds it leaves there are inert.
        hotbar2_write = (struct.pack(">h", 38) + varint(64) + varint(ITEM_DIAMOND)
                         + b"\x00\x00")
        bot.send(SB_SET_CREATIVE_SLOT, hotbar2_write)
        written = [read_set_slot_header(b)
                   for b in all_of(drain(bot, 0.6), CB_CONTAINER_SET_SLOT)]
        assert any(s is not None and s[2] == 38 for s in written), (
            f"in creative the write must be echoed for menu slot 38: {written}")
        step("  OK creative slot 38 echoed (the control)")

        # Survival, so the zombie has a reason to come over: a creative or
        # spectator player is not an attackable target
        # (EntitySelector.NO_CREATIVE_OR_SPECTATOR) and the mob would only ever
        # stroll.
        step("-> /gamemode survival")
        send_chat_command(bot, "gamemode survival")
        packets = drain(bot, 0.8)
        assert "survival" in feedback(packets).lower(), feedback(packets)
        step("  OK the player is in survival")

        # ...and in survival a set_creative_slot is refused outright. The whole
        # body of ServerGamePacketListenerImpl.handleSetCreativeModeSlot sits
        # inside `if (this.player.hasInfiniteMaterials())` (Player.java:1197), so
        # the packet that put the sword in hotbar 0 a moment ago must now do
        # nothing at all: no slot echo, no inventory change. Without the gate a
        # survival client could conjure any item into any of its own slots with
        # one packet, which is the hole the audit closed.
        step("-> the same set_creative_slot must now be refused")
        bot.send(SB_SET_CREATIVE_SLOT, hotbar2_write)
        packets = drain(bot, 0.8)
        written = [read_set_slot_header(b) for b in all_of(packets, CB_CONTAINER_SET_SLOT)]
        written = [s for s in written if s is not None and s[2] == 38]
        assert not written, (
            "a survival client's creative slot write must be refused, but the "
            f"server echoed it: {written}")
        # The write was byte-identical to the one echoed a moment ago in creative,
        # so the silence here is the gate and not a truncated packet.
        step("  OK no slot echo (hotbar 2 left alone)")

        # --- 1. /summon -------------------------------------------------------
        step("-> /summon zombie 1")
        send_chat_command(bot, "summon zombie 1")
        packets = drain(bot, 1.5)
        assert "Summoned 1 minecraft:zombie" in feedback(packets), feedback(packets)
        spawns = [read_spawn(b) for b in all_of(packets, CB_SPAWN_ENTITY)]
        mob = next((s for s in spawns if s["type"] == ET_ZOMBIE), None)
        assert mob is not None, f"no zombie spawn: {[s['type'] for s in spawns]}"
        assert mob["data"] == 0, mob
        step(f"  OK spawn: entity {mob['entity']} type {mob['type']} at "
             f"({mob['x']:.2f}, {mob['y']:.2f}, {mob['z']:.2f})")
        # The summoning ring puts it two blocks out, at the summoner's own y.
        assert abs(mob["x"] - 2.5) < 0.01 and abs(mob["z"] - 0.5) < 0.01, mob
        assert abs(mob["y"] - 64.0) < 0.01, mob

        healths = []
        for body in all_of(packets, CB_SET_ENTITY_DATA):
            parsed = read_entity_data(body, mob["entity"])
            if parsed and MOB_HEALTH_INDEX in parsed[1]:
                healths.append(parsed[1][MOB_HEALTH_INDEX])
        assert healths and abs(healths[0] - 20.0) < 0.01, f"zombie health: {healths}"
        step(f"  OK mob health data: {healths[0]} (LivingEntity index {MOB_HEALTH_INDEX})")

        # --- 2. it walks to the player ---------------------------------------
        # The player crosses the floor, so the chase is a real *path* rather than
        # the two blocks the summon ring leaves: the zombie has to close most of a
        # seven-block diagonal. Its movement rides the server's own tick clock
        # (20 TPS in real time), so this loop only has to drain.
        step("-> /tp to the far corner; the zombie must follow (position syncs)")
        send_chat_command(bot, f"tp {PLAYER_X} 64.0 {PLAYER_Z}")
        packets = drain(bot, 0.8)
        assert "Teleported to" in feedback(packets), feedback(packets)
        moved = []
        for _ in range(60):
            packets = drain(bot, 0.15)
            for body in all_of(packets, CB_ENTITY_POSITION_SYNC):
                sync = read_position_sync(body)
                if sync["entity"] == mob["entity"]:
                    moved.append(sync)
            time.sleep(0.05)
        assert moved, "the zombie never moved: no entity_position_sync for it"
        travelled = max(math.hypot(s["x"] - mob["x"], s["z"] - mob["z"]) for s in moved)
        last = moved[-1]
        gap = math.hypot(last["x"] - PLAYER_X, last["z"] - PLAYER_Z)
        assert travelled > 3.5, f"the zombie barely moved ({travelled:.2f} blocks): {last}"
        assert gap < 2.5, f"the zombie never reached the player ({gap:.2f} away): {last}"
        step(f"  OK chased {travelled:.2f} blocks, now {gap:.2f} from the player "
             f"at ({last['x']:.2f}, {last['z']:.2f})")

        # --- 3. it attacks the player ----------------------------------------
        # The hit is *queued* by the world tick and applied on this player's own
        # packet clock (a PlayState belongs to one thread), so this loop has to
        # send flying packets: that is what makes the survival tick run.
        step("-> the zombie must hit the player (mob_attack + set_health)")
        events = []
        player_health = []
        hurt = []
        # damage_player writes the event, then the hurt animation, then the new
        # health, in that order on this session's own stream, so one blow's size
        # is the gap between the bar the client last *read* and the bar that
        # arrives right behind the event. Two traps make a looser reading lie:
        # this step fell into the first, and the second is why it must not:
        #
        #   * a remembered "full bar" is not the pre-hit bar. The food bar heals
        #     between blows, and vanilla's fast bar heals
        #     `min(saturation, 6) / 6` a step (`FoodData.tick`), so the bar sits on
        #     fractions like 18.5 — and reading a 3.0 blow off 20.0 reports
        #     20.0 - 15.5 = 4.5. That is exactly what the harness's old `HEALTHS`
        #     seed did once the windowed drain that wrote it was replaced by
        #     `wire_client`'s reader: the seed became the constant 20.0, and the
        #     "zombie hits for 4.5" it produced was the drop from full health,
        #     not the blow. (The unit test pins the number on the server side too:
        #     mob_test's `report.attacks[0].damage == 3.0`.)
        #   * two blows inside one drain would fold into one gap. The pairing
        #     therefore counts the `mob_attack` events that fall between the
        #     baseline packet and the packet it measures against, and accepts
        #     exactly one.
        #
        # The first gap with a baseline in front of it is the one measured, so a
        # blow the zombie landed while it was still walking the chase above (whose
        # health packet is the first thing this loop reads) only establishes the
        # baseline.
        landed = None
        blows_in_gap = 0
        seen_health = None
        for _ in range(40):
            tick(bot, 5)
            packets = drain(bot, 0.2)
            for pid, body in packets:
                if pid == CB_DAMAGE_EVENT:
                    event = read_damage_event(body)
                    if event["entity"] == bot.entity_id:
                        events.append(event)
                        blows_in_gap += 1
                elif pid == CB_SET_HEALTH:
                    health = read_set_health(body)
                    player_health.append(health)
                    if seen_health is not None and blows_in_gap:
                        landed = (seen_health, health[0], blows_in_gap)
                    blows_in_gap = 0
                    seen_health = health[0]
                elif pid == CB_HURT_ANIMATION:
                    hurt.append(read_hurt_animation(body))
            if landed is not None:
                break
        assert events, "the zombie never attacked"
        assert events[0]["type"] == DMG_MOB_ATTACK, events[0]
        assert events[0]["cause"] == mob["entity"], (
            f"the attacking mob should be the causing entity: {events[0]}")
        assert landed is not None, f"the player's health never dropped: {player_health}"
        before, after, blows = landed
        assert blows == 1, (
            f"the measured gap holds {blows} blows, not one: {player_health}")
        assert after < before, (
            f"the packet behind the hit is not a drop ({before} -> {after}): {player_health}")
        took = before - after
        assert abs(took - 3.0) < 0.01, (
            f"a zombie hits for exactly 3.0, took {took} off a bar at {before} "
            f"(a full-bar baseline would have read {20.0 - after}): {player_health}")
        assert after > 6.0, f"the player must survive one hit to fight: {after}"
        assert any(eid == bot.entity_id for eid, _ in hurt), f"no player hurt animation: {hurt}"
        step(f"  OK zombie hit for {took:.1f} off a bar at {before:.2f} through "
             f"minecraft:mob_attack (cause entity {events[0]['cause']}, health {after:.1f})")

        # --- 3b. line of sight: the chase persists, the blow does not --------
        # TargetGoal.unseenMemoryTicks versus MeleeAttackGoal.canPerformAttack,
        # over the wire. The player runs to the far side of the floor and the test
        # walls the two apart mid-chase: a mob that had *seen* the player keeps
        # walking to where it last saw them — ending up pressed against the wall,
        # inside its own reach — but a blow also wants `hasLineOfSight`, so not one
        # lands. (A zombie's reach is 2.04 squared: its 0.6-wide box doubled, plus
        # the target's width.)
        step("-> wall the player off mid-chase: it keeps coming, and cannot hit")
        # The player crosses to the far edge — the *middle* of it, not the corner:
        # the wall is nine blocks wide and the block interaction range reaches 5.5
        # blocks from the eye, so one standing spot can only build the whole wall
        # from the middle of it. The zombie walks to the far side either way, and
        # what this phase tests is the sight break, not the bearing.
        send_chat_command(bot, "tp 0.5 64.0 4.5")
        drain(bot, 0.3)
        # Select the stone out of hotbar 1 rather than writing it into a slot:
        # the player is in survival now, and a survival client's
        # set_creative_slot is refused (handleSetCreativeModeSlot gates the whole
        # body on hasInfiniteMaterials). The sword stays in hotbar 0.
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">h", 1))
        time.sleep(0.2)
        drain(bot, 0.2)
        # A two-high wall across the whole floor at z = 1: a zombie steps 0.6, so
        # one block already stops it walking over, and the floor ends in the void,
        # so there is nowhere to path around either. The zombie is still on the
        # player's side when it goes up and has seen them cross, so the only thing
        # that can keep it coming is the unseen memory.
        seq = 1000
        for x in range(-4, 5):
            for y in (64, 65):
                bot.send(SB_USE_ITEM_ON, varint(0) + position(x, y - 1, 1) + varint(1)
                         + struct.pack(">fff", 0.5, 0.0, 0.5) + bytes([0, 0]) + varint(seq))
                seq += 1
        packets = drain(bot, 1.4)
        wall = len(all_of(packets, CB_BLOCK_UPDATE))
        assert wall == 18, f"the wall needs 18 placements, got {wall}"
        blind = [read_position_sync(b) for b in all_of(packets, CB_ENTITY_POSITION_SYNC)]
        blind = [s for s in blind if s["entity"] == mob["entity"]]
        assert len(blind) >= 2, f"the mob stopped reporting once blind: {len(blind)}"
        walked = blind[-1]["z"] - blind[0]["z"]
        assert walked > 1.0, (
            f"a mob that has seen a player keeps walking to where it saw them: "
            f"only {walked:.2f} blocks after the wall went up")
        stalled = blind[-1]
        assert stalled["z"] < 1.0, f"it walked through the wall: {stalled}"
        step(f"  OK it walked {walked:.2f} blocks with no line of sight and stopped "
             f"against the wall at z {stalled['z']:.2f}")

        # Stand right behind the wall, in front of the zombie: out of its sight, but
        # inside `isWithinMeleeAttackRange` — which is what makes "it lands nothing"
        # a test of the line-of-sight gate rather than of the distance.
        stand_x = round(stalled["x"], 1)
        stand_z = 2.0
        send_chat_command(bot, f"tp {stand_x} 64.0 {stand_z}")
        drain(bot, 0.4)
        hits = []
        last = stalled
        # The loop is paced in *both* clocks, on purpose. The survival ticks are
        # the packets — five each, which is what charges the player's swing and
        # decays the invulnerability windows — and the world clock is the drain
        # window, because the mob's swing is MeleeAttackGoal's 20-tick interval
        # on the server's own tick. Three 0.5 s windows put at least one of those
        # attempts inside the loop; a shorter one would pass without ever giving
        # the zombie the chance to be refused, which is the only thing this
        # assertion is about. (Under the wall clock the sleep inside `tick` was
        # silently paying for this.)
        for _ in range(3):
            tick(bot, 5)
            packets = drain(bot, 0.5)
            for body in all_of(packets, CB_DAMAGE_EVENT):
                event = read_damage_event(body)
                if event["entity"] == bot.entity_id:
                    hits.append(event)
            for body in all_of(packets, CB_ENTITY_POSITION_SYNC):
                sync = read_position_sync(body)
                if sync["entity"] == mob["entity"]:
                    last = sync
        # MeleeAttackGoal.getAttackReachSqr, in the server's own terms: the gap from
        # the mob's centre to the player's box, against (2 * bbWidth)^2 + width.
        dx = max(0.0, abs(stand_x - last["x"]) - 0.3)
        dz = max(0.0, abs(stand_z - last["z"]) - 0.3)
        dy = max(0.0, max(64.0 - (last["y"] + 1.95), last["y"] - (64.0 + 1.8)))
        reach_sqr = (0.6 * 2) ** 2 + 0.6
        assert dx * dx + dy * dy + dz * dz <= reach_sqr, (
            f"the zombie should be standing in reach ({dx:.2f}, {dy:.2f}, {dz:.2f} "
            f"vs {reach_sqr}): {last}")
        assert not hits, f"a blind mob must not hit through a wall: {hits}"
        step(f"  OK in reach ({dx * dx + dy * dy + dz * dz:.2f} <= {reach_sqr}) and "
             f"not one blow: the swing wants line of sight")

        # And the same rule from the player's end: a sword cannot reach through the
        # wall either. The stone goes back to the diamond sword, the swing is a full
        # charge, and the zombie is 1.5 blocks away — well inside
        # Player.isWithinAttackRange's 6.0 (the 3.0 ENTITY_INTERACTION_RANGE plus
        # the 3.0 lag buffer handleAttack passes) — so the segment between the two
        # pairs of eyes is the only thing that can refuse it. The next step lands a
        # 6.888 hit on this very mob with this very sword, which is what makes this
        # a statement about the wall rather than about the attack.
        # Back to the sword: it is still in hotbar 0, so this only selects it.
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">h", 0))
        time.sleep(0.2)
        drain(bot, 0.3)
        tick(bot, 14)  # charge the swing: an uncharged one would only graze
        bot.send(CB_SB_ATTACK, varint(mob["entity"]))
        packets = drain(bot, 0.5)
        tick(bot, 14)
        packets += drain(bot, 0.4)
        swung = [read_damage_event(b) for b in all_of(packets, CB_DAMAGE_EVENT)]
        assert not swung, f"a sword must not reach through a wall: {swung}"
        for body in all_of(packets, CB_SET_ENTITY_DATA):
            data = read_entity_data(body, mob["entity"])
            if data and MOB_HEALTH_INDEX in data[1]:
                assert abs(data[1][MOB_HEALTH_INDEX] - 20.0) < 0.01, (
                    f"the mob's health moved behind the wall: {data[1]}")
        step("  OK the player's swing is refused the same way (no damage_event, "
             "mob health still 20.0)")

        # --- 4. the player fights back ---------------------------------------
        # The fight happens at the middle of the floor. The zombie chases the
        # player back over, and the kill then leaves its orbs about a block and a
        # half from the player — inside the platform, which matters because an
        # orb's pull can overshoot (vanilla's is a 0.1/tick acceleration against
        # only a 0.98 drag, so a launched orb really can clear a couple of blocks),
        # and an orb that leaves the platform falls into the void for good.
        step("-> back to the middle of the floor, select hotbar 0, then attack")
        send_chat_command(bot, f"tp 0.5 64.0 0.5")
        drain(bot, 0.5)
        bot.send(SB_SET_CARRIED_ITEM, struct.pack(">h", 0))
        time.sleep(0.2)
        drain(bot, 0.3)

        mob_hits = 0
        mob_damage_events = []
        death_seen = False
        # Two clocks pace this loop. The *mob's* invulnerability window is
        # decremented by the world tick, in real time (20 ticks = one second), so
        # the loop waits about that long between swings. The *player's* attack
        # charge is counted by its own packet tick, so each attempt also sends
        # enough flying packets (14 >= the diamond sword's 12.5-tick delay) to
        # make the swing a full-charge hit rather than the 0.2-scale minimum.
        for attempt in range(10):
            bot.send(CB_SB_ATTACK, varint(mob["entity"]))
            packets = drain(bot, 0.3)
            tick(bot, 14)
            packets += drain(bot, 0.3)
            for body in all_of(packets, CB_DAMAGE_EVENT):
                event = read_damage_event(body)
                if event["entity"] == mob["entity"]:
                    mob_damage_events.append(event)
            for body in all_of(packets, CB_SET_ENTITY_DATA):
                parsed = read_entity_data(body, mob["entity"])
                if parsed and MOB_HEALTH_INDEX in parsed[1]:
                    healths.append(parsed[1][MOB_HEALTH_INDEX])
            for eid, event in [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]:
                if eid == mob["entity"] and event == ENTITY_EVENT_DEATH:
                    death_seen = True
            mob_hits += 1
            if death_seen:
                break
            time.sleep(0.4)
        assert mob_damage_events, "the player's attack produced no damage_event for the mob"
        assert mob_damage_events[0]["type"] == DMG_PLAYER_ATTACK, mob_damage_events[0]
        assert mob_damage_events[0]["cause"] == bot.entity_id, mob_damage_events[0]
        assert healths[-1] < 20.0, f"the mob's health never moved: {healths}"
        # A full-charge diamond sword is 7.0 (1.0 base + 6.0 modifier), and the
        # zombie's ARMOR 2.0 turns that into 6.888 (CombatRules.getDamageAfterAbsorb:
        # clamp(2 - 7/2, 0.4, 20) = 0.4, so 7 * (1 - 0.4/25)). Asserting the number
        # is what proves the *held* weapon drives the hit: an empty hand would only
        # ever take 0.94 off.
        first_drop = healths[0] - healths[1]
        assert abs(first_drop - 6.888) < 0.01, (
            f"a full-charge diamond sword takes 6.888 off a zombie, got {first_drop}: {healths}")
        step(f"  OK the mob took damage: health {healths[0]} -> {healths[-1]} "
             f"({len(mob_damage_events)} hits recorded, {first_drop:.3f} the first)")

        # --- 5. it dies and leaves loot and experience ------------------------
        assert death_seen, f"the zombie never died after {mob_hits} attacks: {healths}"
        # The death event and the remove_entities that follows it can land in the
        # very batch that carried the killing blow, so keep that batch as well as
        # whatever the tick pumps out next.
        packets += drain(bot, 2.0)
        removed = []
        for body in all_of(packets, CB_REMOVE_ENTITIES):
            removed.extend(read_remove_entities(body))
        assert mob["entity"] in removed, f"the dead mob was not removed: {removed}"
        step("  OK death: entity_event 3 + remove_entities")

        drops = [read_spawn(b) for b in all_of(packets, CB_SPAWN_ENTITY)]
        flesh = [d for d in drops if d["type"] == ET_ITEM]
        # A zombie's loot is a uniform 0..2 rotten flesh, so an empty roll is a
        # genuine vanilla outcome rather than a missing drop. All this asserts is
        # that nothing unexpected fell out; the deterministic loot proof is the
        # pig killed in step 7, whose porkchop roll is 1..3.
        assert all(d["type"] in (ET_ITEM, ET_EXPERIENCE_ORB) for d in drops), \
            f"unexpected entity types at the kill: {[d['type'] for d in drops]}"
        step(f"  OK death drops: {len(flesh)} item entity(ies) "
             f"({'an empty 0..2 rotten-flesh roll' if not flesh else 'rotten flesh'})")

        # The orbs arrive as entities too, and the bar moves only once they are
        # collected: the orbs fly to the player on the world clock, so poll until
        # the bar has taken the whole reward.
        orbs = [d for d in drops if d["type"] == ET_EXPERIENCE_ORB]
        collected = [read_take_item(b) for b in all_of(packets, CB_TAKE_ITEM_ENTITY)]
        xp = [read_set_experience(b) for b in all_of(packets, CB_SET_EXPERIENCE)]
        more_orbs, more_collected, more_xp = wait_for_xp(bot, 5)
        orbs += more_orbs
        collected += more_collected
        xp += more_xp
        assert orbs or collected, "no experience orbs at the kill"
        assert collected, f"the orbs were never collected: orbs={len(orbs)} xp={xp}"
        assert xp and xp[-1][2] == 5, (
            f"a zombie is worth exactly 5 experience, and only on collection: {xp}")
        step(f"  OK {len(orbs)} orb(s) spawned, {len(collected)} collected, "
             f"xp total {xp[-1][2]}")

        # --- 6. /mobs and /mobs kill -----------------------------------------
        step("-> /mobs, then /summon + /mobs kill")
        send_chat_command(bot, "mobs")
        packets = drain(bot, 1.0)
        assert "No mobs are loaded" in feedback(packets), feedback(packets)
        step("  OK /mobs is empty after the kill")

        send_chat_command(bot, "summon pig 3")
        packets = drain(bot, 1.5)
        assert "Summoned 3 minecraft:pig" in feedback(packets), feedback(packets)
        send_chat_command(bot, "mobs")
        packets = drain(bot, 1.0)
        assert "minecraft:pig x3" in feedback(packets), feedback(packets)
        step("  OK /mobs reports the population")

        send_chat_command(bot, "mobs kill")
        packets = drain(bot, 1.0)
        assert "Removed 3 entities" in feedback(packets), feedback(packets)
        removed = []
        for body in all_of(packets, CB_REMOVE_ENTITIES):
            removed.extend(read_remove_entities(body))
        assert len(removed) == 3, f"/mobs kill must despawn all three: {removed}"
        step("  OK /mobs kill despawned 3")

        # --- 7. a pig does not fight back, and always drops its loot ---------
        step("-> a pig never attacks, and a pig always drops porkchop")
        send_chat_command(bot, "summon pig 1")
        packets = drain(bot, 1.0)
        assert "Summoned 1 minecraft:pig" in feedback(packets), feedback(packets)
        pig = next((read_spawn(b) for b in all_of(packets, CB_SPAWN_ENTITY)), None)
        assert pig is not None and pig["type"] == ET_PIG, pig
        pig_health = []
        pig_dead = False
        pig_at = (pig["x"], pig["z"])
        for _ in range(6):
            # A sword wants line of sight now, and a pig wanders: the player walks
            # to wherever the pig's own position syncs put it, in the same batch as
            # the swing so nothing moves in between. (A pig that has strolled
            # behind the wall the previous phase built cannot be hit from the
            # middle of the floor, which is rather the point.)
            send_chat_command(bot, f"tp {pig_at[0]:.2f} 64.0 {pig_at[1]:.2f}")
            bot.send(CB_SB_ATTACK, varint(pig["entity"]))
            packets = drain(bot, 0.25)
            tick(bot, 14)
            packets += drain(bot, 0.3)
            for body in all_of(packets, CB_ENTITY_POSITION_SYNC):
                sync = read_position_sync(body)
                if sync["entity"] == pig["entity"]:
                    pig_at = (sync["x"], sync["z"])
            # A passive mob has no MeleeAttackGoal at all, so mob_attack can never
            # name the player while one is in play.
            for body in all_of(packets, CB_DAMAGE_EVENT):
                event = read_damage_event(body)
                assert not (event["entity"] == bot.entity_id and
                            event["type"] == DMG_MOB_ATTACK), f"a pig attacked: {event}"
            for body in all_of(packets, CB_SET_ENTITY_DATA):
                parsed = read_entity_data(body, pig["entity"])
                if parsed and MOB_HEALTH_INDEX in parsed[1]:
                    pig_health.append(parsed[1][MOB_HEALTH_INDEX])
            for eid, event in [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]:
                if eid == pig["entity"] and event == ENTITY_EVENT_DEATH:
                    pig_dead = True
            if pig_dead:
                break
            time.sleep(0.4)
        assert pig_dead, f"the pig never died: {pig_health}"
        packets += drain(bot, 1.5)
        drops = [read_spawn(b) for b in all_of(packets, CB_SPAWN_ENTITY)]
        pork = [d for d in drops if d["type"] == ET_ITEM]
        # A pig's porkchop count is a uniform 1..3, so a kill always leaves
        # something behind — unlike the zombie's 0..2 flesh roll above.
        assert pork, f"a pig must always drop porkchop: {[d['type'] for d in drops]}"
        # Animal.getExperienceReward is 1 + nextInt(3), so a kill always leaves
        # experience behind as well. Whether those orbs *reach* the player is not
        # asserted here — a passive mob wanders before it dies, so the orbs can
        # start several blocks out and the platform is finite — but the zombie's
        # step already proved the collection path end to end.
        orb_spawns = [d for d in drops if d["type"] == ET_EXPERIENCE_ORB]
        assert orb_spawns, f"a pig must always leave experience: {[d['type'] for d in drops]}"
        step(f"  OK no mob_attack from the pig; killed for {len(pork)} porkchop and "
             f"{len(orb_spawns)} experience orb(s)")

        # --- 8. the mob can kill the player ----------------------------------
        # The other half of "players can fight": a hostile mob that keeps landing
        # hits ends the player, and the death message names it. The hits arrive on
        # the victim's packet clock, so this loop is the same shape as step 3's.
        step("-> a zombie must be able to finish the player off (death.attack.mob)")
        # Back to the middle of the floor first: the pig phase ends wherever the
        # pig happened to die (it wanders), and /summon puts the zombie two blocks
        # east of the player — off the platform, into the void, if that is near the
        # edge. From the middle the summon lands on the platform every run.
        send_chat_command(bot, "tp 0.5 64.0 0.5")
        drain(bot, 0.4)
        send_chat_command(bot, "summon zombie 1")
        packets = drain(bot, 1.2)
        killer = next((read_spawn(b) for b in all_of(packets, CB_SPAWN_ENTITY)), None)
        assert killer is not None and killer["type"] == ET_ZOMBIE, killer
        # The kill can already have landed in the *summon's* own drain: the mob
        # tick runs on the server's real 50 ms clock while the player's damage
        # only lands on the packet clock (`drain_mob_damage`), so a zombie that
        # closes in during that 1.2 s has its hits queued and the first of them
        # is applied by the first packet the test sends afterwards. A player left
        # low by the fight with the first zombie can be finished off by it, and
        # both death packets are one-shot: a batch read and thrown away takes
        # them with it, and no later drain will ever see them again.
        kill = None
        dead = False
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]

        def scan(batch):
            """Fold one batch into the kill/death/health state above."""
            nonlocal kill, dead
            healths.extend(read_set_health(b) for b in all_of(batch, CB_SET_HEALTH))
            for body in all_of(batch, CB_PLAYER_COMBAT_KILL):
                kill = read_player_combat_kill(body)
            for eid, event in [read_entity_event(b) for b in all_of(batch, CB_ENTITY_EVENT)]:
                if eid == bot.entity_id and event == ENTITY_EVENT_DEATH:
                    dead = True

        scan(packets)
        for _iter in range(90):
            if kill is not None and dead:
                break
            tick(bot, 12)
            scan(drain(bot, 0.15))
        assert kill is not None, "the zombie never finished the player off"
        pid, key, args = kill
        # DamageSource.getLocalizedDeathMessage: with a cause entity the key is the
        # bare "death.attack." + msgId, and the attacker's display name is the
        # second argument. minecraft:mob_attack's msgId is "mob", so this is
        # "death.attack.mob" — not "death.attack.mob.player", which no lang file
        # has and the client would print as the raw key.
        assert pid == bot.entity_id and key == "death.attack.mob", kill
        assert args == [bot.name, "Zombie"], kill
        assert dead, "the death must also play the entity event"
        assert healths and healths[-1][0] == 0.0, f"death must report 0 health: {healths}"
        step(f"  OK the zombie killed the player: {key}{tuple(args)}")

        bot.close()
    finally:
        if proc is not None:
            proc.terminate()
            proc.wait(timeout=5)
    print("\nPASS: mobs test")
    return 0


if __name__ == "__main__":
    sys.exit(main())
