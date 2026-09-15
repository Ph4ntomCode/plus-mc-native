#!/usr/bin/env python3
"""Integration test: Phase 3 milestone F over the real wire protocol.

One survival bot joins and the server has to *actually* run the survival layer:

  * the join pushes change_difficulty (0x0a), the player attribute set (0x83,
    max_health = 20 with no armour modifiers) and the first set_health (0x68),
  * `/damage` raises damage_event (0x19) with the registry id of the type, the
    hurt animation (0x2a) and a set_health carrying the new health,
  * equipping a diamond chestplate — a real container click into the player
    menu's chest slot — pushes the armour attribute modifier (0x83) and tells
    the *other* player with set_equipment (0x66),
  * armour really reduces the next hit (the CombatRules formula, on the wire),
  * a lethal hit runs the death sequence: player_combat_kill (0x44) with the
    translated death message, the death entity_event (0x22), set_health 0,
  * the respawn click (client_command 0x0c action 0) sends respawn (0x52), the
    death location, the restored health and the dropped inventory,
  * creative's `abilities.invulnerable` refuses /damage but not /kill,
  * the food bar drains from sprinting (exhaustion -> saturation -> food) and an
    eaten cooked beef refills it — including the refusal to eat while full.

The survival tick is the *packet* clock: every recognized serverbound packet
advances it by however many 50 ms game ticks have elapsed, which is how a real
client's one-packet-a-tick drive becomes a 20 Hz tick here. The test drives it
with one-byte `flying` packets spaced 55 ms apart, so one game tick lands per
packet.

Run: health_test.py /path/to/plusmc
"""
import os, re, socket, struct, subprocess, sys, tempfile, threading, time, zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nbt_component import chat_text, chat_translate, rd_nbt_translate  # noqa: E402

PROTO = 776
HOST = "127.0.0.1"

# Registry ids (generated item table, src/world/item_registry.h).
ITEM_DIAMOND_CHESTPLATE = 999   # armour 8, toughness 2
ITEM_COOKED_BEEF = 1140         # nutrition 8, saturation 12.8, 32 consume ticks

# Registry ids (generated damage table, src/world/damage_table.h: wire order).
DMG_PLAYER_ATTACK = 34
DMG_GENERIC_KILL = 19

# Clientbound packet ids.
CB_CHANGE_DIFFICULTY = 0x0A
CB_CONTAINER_SET_CONTENT = 0x12
CB_CONTAINER_SET_SLOT = 0x14
CB_DAMAGE_EVENT = 0x19
CB_ENTITY_EVENT = 0x22
CB_HURT_ANIMATION = 0x2A
CB_PLAYER_COMBAT_KILL = 0x44
CB_PLAYER_POSITION = 0x48
CB_RESPAWN = 0x52
CB_SET_EQUIPMENT = 0x66
CB_SET_HEALTH = 0x68
CB_SPAWN_ENTITY = 0x01
CB_SYSTEM_CHAT = 0x79
CB_UPDATE_ATTRIBUTES = 0x83
CB_KEEP_ALIVE = 0x2C

# Serverbound packet ids.
SB_FLYING = 0x21
SB_PLAYER_COMMAND = 0x2A
SB_CLIENT_COMMAND = 0x0C
SB_USE_ITEM = 0x43
SB_CONTAINER_CLICK = 0x12
SB_CHAT = 0x09
SB_CHAT_COMMAND = 0x07
SB_KEEP_ALIVE = 0x1C

# Attribute ids (minecraft:attribute registration order, attribute_table.h).
ATTR_ARMOR = 1
ATTR_ARMOR_TOUGHNESS = 2
ATTR_MAX_HEALTH = 23

# Player menu slots: 0 result, 1..4 the 2x2 grid, 5..8 armour (head..feet),
# 9..35 main, 36..44 hotbar, 45 offhand.
SLOT_MENU_CHEST = 6
SLOT_MENU_HOTBAR_FIRST = 36

EQUIPMENT_CHEST = 4
ENTITY_EVENT_DEATH = 3

# The survival clock: one tick per packet spaced at least this far apart.
TICK_MS = 0.055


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


def recv_exact(sock, n):
    chunks, got = [], 0
    while got < n:
        c = sock.recv(n - got)
        if not c:
            raise EOFError(f"EOF {got}/{n}")
        chunks.append(c)
        got += len(c)
    return b"".join(chunks)


def recv_varint_bytes(sock):
    out = b""
    while True:
        c = recv_exact(sock, 1)
        out += c
        if not (c[0] & 0x80):
            return out


def make_frame(payload, threshold):
    if threshold < 0:
        return varint(len(payload)) + payload
    if len(payload) < threshold:
        body = varint(0) + payload
    else:
        body = varint(len(payload)) + zlib.compress(payload)
    return varint(len(body)) + body


def read_frame(sock, threshold):
    ln_raw = recv_varint_bytes(sock)
    ln, _ = rd_varint(ln_raw)
    if threshold < 0:
        return recv_exact(sock, ln)
    dl_raw = recv_varint_bytes(sock)
    data_len, nbytes = rd_varint(dl_raw)
    data = recv_exact(sock, ln - nbytes)
    if data_len != 0:
        data = zlib.decompress(data)
    return data


def read_packet(sock, threshold):
    frame = read_frame(sock, threshold)
    pid, off = rd_varint(frame)
    return pid, frame[off:]


# --- decoders ---------------------------------------------------------------

def read_stack(body, pos):
    """ItemStack.OPTIONAL_STREAM_CODEC -> ((item, count), new_pos)."""
    count, pos = rd_varint(body, pos)
    if count <= 0:
        return (0, 0), pos
    item, pos = rd_varint(body, pos)
    added, pos = rd_varint(body, pos)
    for _ in range(added):
        _, pos = rd_varint(body, pos)
        pos += 4
    removed, pos = rd_varint(body, pos)
    for _ in range(removed):
        _, pos = rd_varint(body, pos)
    return (item, count), pos


def read_set_health(body):
    """: [f32 health][varint food][f32 saturation], and nothing else."""
    health = struct.unpack(">f", body[0:4])[0]
    food, pos = rd_varint(body, 4)
    saturation = struct.unpack(">f", body[pos:pos + 4])[0]
    assert pos + 4 == len(body), f"set_health: {len(body) - pos - 4} trailing byte(s)"
    return round(health, 4), food, round(saturation, 4)


def read_attributes(body):
    """update_attributes -> (entity id, {attribute id: (base, [modifiers])})."""
    eid, pos = rd_varint(body, 0)
    count, pos = rd_varint(body, pos)
    values = {}
    for _ in range(count):
        attribute, pos = rd_varint(body, pos)
        base = struct.unpack(">d", body[pos:pos + 8])[0]
        pos += 8
        modifiers, pos = rd_varint(body, pos)
        mods = []
        for _ in range(modifiers):
            name, pos = rd_string(body, pos)
            amount = struct.unpack(">d", body[pos:pos + 8])[0]
            pos += 8
            operation, pos = rd_varint(body, pos)
            mods.append((name, round(amount, 4), operation))
        values[attribute] = (base, mods)
    assert pos == len(body), f"update_attributes: {len(body) - pos} trailing byte(s)"
    return eid, values


def read_damage_event(body):
    """: [varint entity][varint type][varint cause+1][varint direct+1][bool
    has position][3 doubles]."""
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
    return {
        "entity": eid,
        "type": type_id,
        "cause": cause - 1,
        "direct": direct - 1,
        "has_position": bool(has_position),
    }


def read_entity_event(body):
    """: [i32 entity id][u8 event] — the one non-varint entity id here."""
    assert len(body) == 5, f"entity_event body is {len(body)} bytes"
    return struct.unpack(">i", body[0:4])[0], body[4]


def read_equipment(body):
    """: [varint entity][u8 slot | 0x80][stack]... — the continuation bit ends it."""
    eid, pos = rd_varint(body, 0)
    entries = []
    while True:
        raw = body[pos]
        pos += 1
        slot = raw & 0x7F
        more = (raw & 0x80) != 0
        stack, pos = read_stack(body, pos)
        entries.append((slot, stack))
        if not more:
            break
    assert pos == len(body), f"set_equipment: {len(body) - pos} trailing byte(s)"
    return eid, entries


def unpack_block_pos(packed):
    """BlockPos.asLong: 26 bits of x, 12 of y, 26 of z, in that order."""
    x = packed >> 38
    z = (packed >> 12) & 0x3FFFFFF
    y = packed & 0xFFF
    if x & (1 << 25):
        x -= 1 << 26
    if z & (1 << 25):
        z -= 1 << 26
    if y & (1 << 11):
        y -= 1 << 12
    return x, y, z


def read_respawn(body):
    """CommonPlayerSpawnInfo + dataToKeep -> a dict."""
    dim_type, pos = rd_varint(body, 0)
    dimension, pos = rd_string(body, pos)
    seed = struct.unpack(">q", body[pos:pos + 8])[0]
    pos += 8
    game_mode, previous = body[pos], body[pos + 1]
    pos += 2
    is_debug, is_flat = body[pos], body[pos + 1]
    pos += 2
    death = None
    if body[pos] == 1:
        pos += 1
        dim, pos = rd_string(body, pos)
        death = (dim, struct.unpack(">q", body[pos:pos + 8])[0])
        pos += 8
    else:
        pos += 1
    portal, pos = rd_varint(body, pos)
    sea, pos = rd_varint(body, pos)
    keep = body[pos]
    pos += 1
    assert pos == len(body), f"respawn: {len(body) - pos} trailing byte(s)"
    return {
        "dimension_type": dim_type, "dimension": dimension, "seed": seed,
        "game_mode": game_mode, "previous": previous, "debug": is_debug,
        "flat": is_flat, "death": death, "portal": portal, "sea": sea, "keep": keep,
    }


def read_player_combat_kill(body):
    """: [varint player id][component] -> (id, key, args). Unlike system_chat
    there is no overlay byte here, so the component runs to the end."""
    eid, pos = rd_varint(body, 0)
    key, args, end = rd_nbt_translate(body, pos)
    assert end == len(body), f"player_combat_kill: {len(body) - end} trailing byte(s)"
    return eid, key, args


def decode_content(body):
    """: (window, state, [stacks], cursor)."""
    window, pos = rd_varint(body, 0)
    state, pos = rd_varint(body, pos)
    count, pos = rd_varint(body, pos)
    slots = []
    for _ in range(count):
        stack, pos = read_stack(body, pos)
        slots.append(stack)
    cursor, pos = read_stack(body, pos)
    assert pos == len(body), f"container_set_content: {len(body) - pos} trailing byte(s)"
    return window, state, slots, cursor


def decode_set_slot(body):
    """: (window, state, slot, stack)."""
    window, pos = rd_varint(body, 0)
    state, pos = rd_varint(body, pos)
    slot = struct.unpack(">h", body[pos:pos + 2])[0]
    stack, pos = read_stack(body, pos + 2)
    assert pos == len(body), f"container_set_slot: {len(body) - pos} trailing byte(s)"
    return window, state, slot, stack


def hashed_stack(item, count):
    """A HashedStack: [u8 present][varint item][varint count][varint added]
    [varint removed] — a different layout from ItemStack, byte presence flag."""
    if count <= 0:
        return b"\x00"
    return bytes([1]) + varint(item) + varint(count) + varint(0) + varint(0)


def click_body(window, state, slot, button, mode, carried=(0, 0)):
    """A serverbound container_click; `carried` is what the client believes it
    holds, which the server checks before applying the click."""
    return (varint(window) + varint(state) + struct.pack(">h", slot) + bytes([button])
            + varint(mode) + varint(0) + hashed_stack(*carried))


class Bot:
    def __init__(self, name, port):
        self.name = name
        self.sock = socket.create_connection((HOST, port), timeout=10)
        self.sock.settimeout(10)
        self.threshold = -1
        self.entity_id = None

    def send(self, pid, body=b""):
        self.sock.sendall(make_frame(varint(pid) + body, self.threshold))

    def recv(self):
        return read_packet(self.sock, self.threshold)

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
            if pid == 0x31:  # store cookie? (config finished marker)
                break
        for _ in range(400):
            pid, body = self.recv()
            if pid == 0x2C:  # keep-alive during configuration
                self.send(0x1C, body[:8])
            elif pid == 0x0B:  # finish configuration
                batch, _ = rd_varint(body)
                self.send(0x0B, varint(batch))
                break
        return True


def drain(bot, timeout=1.5):
    packets = []
    end = time.time() + timeout
    while time.time() < end:
        try:
            bot.sock.settimeout(max(0.05, end - time.time()))
            pid, body = bot.recv()
            packets.append((pid, body))
            if pid == CB_KEEP_ALIVE:
                bot.send(SB_KEEP_ALIVE, body[:8])
        except (socket.timeout, EOFError):
            break
        finally:
            bot.sock.settimeout(10)
    return packets


def find(packets, pid):
    for p, body in packets:
        if p == pid:
            return body
    return None


def all_of(packets, pid):
    return [b for p, b in packets if p == pid]


def chat_literals(packets):
    """The SystemChats that carry a literal component (command feedback).

    A translate component (a death message) is not a literal, so it is skipped
    rather than mis-decoded: the two shapes are checked by their own helpers.
    """
    out = []
    for body in all_of(packets, CB_SYSTEM_CHAT):
        try:
            out.append(chat_text(body))
        except AssertionError:
            pass
    return out


def chat_translated(packets):
    """The SystemChats that carry a `{translate, with}` component."""
    out = []
    for body in all_of(packets, CB_SYSTEM_CHAT):
        try:
            out.append(chat_translate(body))
        except AssertionError:
            pass
    return out


def health_around_damage(packets):
    """(health before the hit, health after) from a drain around one hit.

    The order inside the drain is the server's: the tick batch (and any
    regeneration it pays for) first, then the damage_event, then the health
    packet the hit raised. Anything after that is more regeneration, so the
    hit has to be picked out by its position rather than by being the last
    set_health in the list.
    """
    before = None
    after = None
    seen_event = False
    for pid, body in packets:
        if pid == CB_DAMAGE_EVENT:
            seen_event = True
        elif pid == CB_SET_HEALTH:
            if seen_event:
                if after is None:
                    after = read_set_health(body)
            else:
                before = read_set_health(body)
    return before, after


def tick(bot, count):
    """Advance the server's packet-driven survival clock by `count` game ticks:
    one `flying` packet per 50 ms tick."""
    for _ in range(count):
        bot.send(SB_FLYING, bytes([1]))
        time.sleep(TICK_MS)


def send_chat_command(bot, command):
    payload = command.encode()
    bot.send(SB_CHAT_COMMAND, varint(len(payload)) + payload)


START = time.time()


def log_line(text):
    sys.stderr.write(f"[{time.time() - START:6.2f}s] {text}")
    sys.stderr.flush()


def step(text):
    print(f"[{time.time() - START:6.2f}s] {text}")


def wait_listening(proc, timeout=20):
    """Wait for the server's listening line, and keep printing its log after
    that: a disconnect raised in the middle of the test is only diagnosable
    with the server's own output ("timed out", "unknown packet", ...)."""
    deadline = time.time() + timeout
    port = None
    while time.time() < deadline:
        line = proc.stdout.readline().decode(errors="replace")
        if line:
            log_line(line)
            m = re.search(r"listening on.*:(\d+)", line)
            if m:
                port = int(m.group(1))
                break

    def pump():
        for raw in iter(proc.stdout.readline, b""):
            log_line(raw.decode(errors="replace"))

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


def check_join(bot, packets):
    """The join must push the difficulty, the attribute set and the health."""
    diff = find(packets, CB_CHANGE_DIFFICULTY)
    assert diff is not None, f"no change_difficulty at join: {[hex(p) for p, _ in packets]}"
    # The body is [u8 difficulty][bool locked] — the packet id is already
    # stripped by read_packet.
    assert diff[0] == 2 and diff[1] == 0, f"the default difficulty is normal (2): {diff.hex()}"

    attrs = all_of(packets, CB_UPDATE_ATTRIBUTES)
    assert attrs, f"no update_attributes at join: {[hex(p) for p, _ in packets]}"
    eid, values = read_attributes(attrs[-1])
    bot.entity_id = eid
    assert values[ATTR_MAX_HEALTH][0] == 20.0, f"max_health {values.get(ATTR_MAX_HEALTH)}"
    assert values[ATTR_ARMOR][0] == 0.0 and values[ATTR_ARMOR][1] == [], (
        f"a fresh player has no armour: {values.get(ATTR_ARMOR)}")
    assert values[ATTR_ARMOR_TOUGHNESS][0] == 0.0, values.get(ATTR_ARMOR_TOUGHNESS)

    healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
    assert healths, f"no set_health at join: {[hex(p) for p, _ in packets]}"
    assert healths[-1] == (20.0, 20, 5.0), f"a fresh player: {healths[-1]}"
    step(f"  OK join: attributes on entity {eid}, health {healths[-1]}")


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1])
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix="plusmc-health-")
    env = dict(os.environ)
    # The survival clock is the *packet* clock: a game tick only happens when a
    # recognized serverbound packet turns banked wall time into one (capped at
    # 20 per packet). Keep-alives are slowed to their clamped maximum so the
    # only clock this test drives is its own explicit tick() calls; where the
    # remaining drift (a full food bar regenerates 5/6 of a heart every ten
    # ticks) can reach an assertion, the assertion is on a *delta*.
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"

    proc = None
    try:
        step(f"world dir: {world}")
        proc = subprocess.Popen(
            [binary, "--host", "127.0.0.1", "--port", "0", "--motd", "health test",
             "--offline-mode", "--gamemode", "0", "--data", data_root, "--world", world,
             "--no-flat-world"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        port = wait_listening(proc)

        bot = Bot("HealthBot", port)
        bot.join()
        check_join(bot, drain(bot, 1.2))

        viewer = Bot("HealthViewer", port)
        viewer.join()
        drain(viewer, 1.0)
        step("  viewer joined")

        # --- 1. a plain hit, no armour ---------------------------------------
        step("-> /damage HealthBot 6 player_attack")
        send_chat_command(bot, "damage HealthBot 6 player_attack")
        packets = drain(bot, 1.5)
        feedback = " ".join(chat_literals(packets))
        assert "Applied 6 damage" in feedback, f"missing feedback: {feedback!r}"
        events = all_of(packets, CB_DAMAGE_EVENT)
        assert events, f"no damage_event: {[hex(p) for p, _ in packets]}"
        event = read_damage_event(events[-1])
        assert event == {"entity": bot.entity_id, "type": DMG_PLAYER_ATTACK, "cause": -1,
                         "direct": -1, "has_position": False}, event
        assert find(packets, CB_HURT_ANIMATION) is not None, "no hurt animation"
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        assert healths and healths[-1] == (14.0, 20, 5.0), f"health after 6 damage: {healths}"
        step(f"  OK damage_event type {event['type']}, health {healths[-1][0]}")

        # The guard: exactly one set_health per hit, not one per tick.
        assert len(healths) == 1, f"the health packet must fire once, got {len(healths)}"
        # From here on the food bar pays for natural regeneration (5/6 of a
        # heart every ten ticks, which every banked packet-tick spends), so the
        # later assertions compare *deltas* against the last health the server
        # reported rather than absolute values.
        last_health = healths[-1][0]

        # --- 2. equip a chestplate (a real click, not a cheat) ---------------
        step("-> /give a diamond chestplate and click it into the chest slot")
        send_chat_command(bot, "give HealthBot minecraft:diamond_chestplate 1")
        packets = drain(bot, 1.0)
        contents = all_of(packets, CB_CONTAINER_SET_CONTENT)
        assert contents, f"/give must resync the inventory: {[hex(p) for p, _ in packets]}"
        window, state, slots, cursor = decode_content(contents[-1])
        assert window == 0 and slots[SLOT_MENU_HOTBAR_FIRST] == (ITEM_DIAMOND_CHESTPLATE, 1), \
            f"the chestplate should be in hotbar 0: {slots[SLOT_MENU_HOTBAR_FIRST]}"

        def latest_state(packets, fallback):
            states = []
            for body in all_of(packets, CB_CONTAINER_SET_SLOT):
                states.append(decode_set_slot(body)[1])
            return max(states) if states else fallback

        bot.send(SB_CONTAINER_CLICK, click_body(window, state, SLOT_MENU_HOTBAR_FIRST, 0, 0))
        packets = drain(bot, 0.8)
        state = latest_state(packets, state)
        bot.send(SB_CONTAINER_CLICK,
                 click_body(window, state, SLOT_MENU_CHEST, 0, 0, (ITEM_DIAMOND_CHESTPLATE, 1)))
        packets = drain(bot, 1.0)
        state = latest_state(packets, state)
        attrs = all_of(packets, CB_UPDATE_ATTRIBUTES)
        assert attrs, f"equipping must push the attributes: {[hex(p) for p, _ in packets]}"
        # The health may have moved by itself here: a hurt player with a full
        # food bar regenerates 5/6 of a heart every ten ticks (FoodData.tick),
        # and every banked packet-tick spends one. Track it so the next step can
        # assert the *damage*, which is the part this test is about.
        seen = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        if seen:
            last_health = seen[-1][0]
        _, values = read_attributes(attrs[-1])
        assert values[ATTR_ARMOR][1] == [("minecraft:armor.chest", 8.0, 0)], values[ATTR_ARMOR]
        assert values[ATTR_ARMOR_TOUGHNESS][1] == [("minecraft:armor_toughness.chest", 2.0, 0)], \
            values[ATTR_ARMOR_TOUGHNESS]
        step(f"  OK armour attributes: {values[ATTR_ARMOR][1]}")

        viewer_packets = drain(viewer, 1.0)
        equipment = all_of(viewer_packets, CB_SET_EQUIPMENT)
        assert equipment, f"the other player must see the equipment: " \
                          f"{[hex(p) for p, _ in viewer_packets]}"
        eid, entries = read_equipment(equipment[-1])
        assert eid == bot.entity_id, f"equipment for entity {eid}, wanted {bot.entity_id}"
        assert (EQUIPMENT_CHEST, (ITEM_DIAMOND_CHESTPLATE, 1)) in entries, entries
        step(f"  OK set_equipment to the viewer: {entries}")

        # --- 3. armour turns the same hit down -------------------------------
        step("-> /damage HealthBot 10 player_attack (with the chestplate on)")
        send_chat_command(bot, "damage HealthBot 10 player_attack")
        packets = drain(bot, 1.5)
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        # CombatRules.getDamageAfterAbsorb: toughness 2 -> 2 + 2/4 = 2.5, real
        # armour = clamp(8 - 10/2.5, 8 * 0.2, 20) = 4, so 10 * (1 - 4/25) = 8.4
        # lands instead of 10.
        assert "Applied 10 damage" in " ".join(chat_literals(packets)), "the hit was refused"
        before_hit, after_hit = health_around_damage(packets)
        assert after_hit is not None, \
            f"the armoured hit must report health: {[hex(p) for p, _ in packets]}"
        # The value just before the hit is whatever the regeneration had reached
        # (a full food bar heals 5/6 of a heart every ten ticks, and every
        # banked packet-tick spends one), so the assertion is on the *delta*.
        from_health = before_hit[0] if before_hit is not None else last_health
        landed = from_health - after_hit[0]
        assert abs(landed - 8.4) < 0.01, \
            f"the chestplate must turn 10 into 8.4; landed {landed} ({from_health} -> {after_hit[0]})"
        assert after_hit[0] > 0.0, f"8.4 damage must not be lethal here: {after_hit}"
        last_health = after_hit[0]
        step(f"  OK the chestplate turned 10 damage into {round(landed, 4)}"
             f" (health {after_hit[0]})")

        # --- 4. death --------------------------------------------------------
        step("-> /damage HealthBot 100 player_attack (lethal)")
        send_chat_command(bot, "damage HealthBot 100 player_attack")
        packets = drain(bot, 1.5)
        kills = all_of(packets, CB_PLAYER_COMBAT_KILL)
        assert kills, f"no player_combat_kill: {[hex(p) for p, _ in packets]}"
        eid, key, args = read_player_combat_kill(kills[-1])
        assert eid == bot.entity_id and key == "death.attack.player" and args == ["HealthBot"], \
            (eid, key, args)
        played = [read_entity_event(b) for b in all_of(packets, CB_ENTITY_EVENT)]
        assert (bot.entity_id, ENTITY_EVENT_DEATH) in played, f"death event missing: {played}"
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        assert healths and healths[-1][0] == 0.0, f"death must report 0 health: {healths}"
        translated = chat_translated(packets)
        assert ("death.attack.player", ["HealthBot"]) in translated, translated
        step(f"  OK death: {key}{tuple(args)}, health 0, entity_event 3")

        # --- 5. respawn ------------------------------------------------------
        step("-> client_command PERFORM_RESPAWN")
        bot.send(SB_CLIENT_COMMAND, varint(0))
        packets = drain(bot, 1.5)
        respawn = find(packets, CB_RESPAWN)
        assert respawn is not None, f"no respawn packet: {[hex(p) for p, _ in packets]}"
        info = read_respawn(respawn)
        assert info["dimension"] == "minecraft:overworld" and info["death"] is not None, info
        assert info["death"][0] == "minecraft:overworld", info["death"]
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        assert healths and healths[-1] == (20.0, 20, 5.0), f"respawn health: {healths}"
        assert find(packets, CB_CONTAINER_SET_CONTENT) is not None, "respawn must resync"
        assert find(packets, CB_PLAYER_POSITION) is not None, "respawn must teleport"
        drops = all_of(packets, CB_SPAWN_ENTITY)
        assert drops, "the death must drop what the player carried"
        step(f"  OK respawn: died at {unpack_block_pos(info['death'][1])}, "
             f"health {healths[-1][0]}, {len(drops)} dropped stack(s)")

        # --- 6. creative: invulnerable to /damage, not to /kill --------------
        step("-> creative: /damage is refused, /kill is not")
        send_chat_command(bot, "gamemode creative")
        drain(bot, 1.0)
        send_chat_command(bot, "damage HealthBot 100 player_attack")
        packets = drain(bot, 1.0)
        assert not all_of(packets, CB_DAMAGE_EVENT), "a creative player took damage"
        assert not all_of(packets, CB_SET_HEALTH), "a refused hit must not move health"
        feedback = " ".join(chat_literals(packets))
        assert "Could not damage" in feedback, f"creative refusal feedback: {feedback!r}"

        send_chat_command(bot, "kill HealthBot")
        packets = drain(bot, 1.5)
        kills = all_of(packets, CB_PLAYER_COMBAT_KILL)
        assert kills, f"/kill must kill a creative player: {[hex(p) for p, _ in packets]}"
        _, key, args = read_player_combat_kill(kills[-1])
        assert key == "death.attack.genericKill", (key, args)
        step(f"  OK creative gate: refused /damage, died to {key}")

        bot.send(SB_CLIENT_COMMAND, varint(0))
        drain(bot, 1.0)
        send_chat_command(bot, "gamemode survival")
        drain(bot, 1.0)

        # --- 7. eating while full is refused ---------------------------------
        step("-> eating at a full food bar must do nothing")
        send_chat_command(bot, "give HealthBot minecraft:cooked_beef 1")
        packets = drain(bot, 1.0)
        contents = all_of(packets, CB_CONTAINER_SET_CONTENT)
        assert contents, "the beef must reach the client"
        window, state, slots, _ = decode_content(contents[-1])
        assert slots[SLOT_MENU_HOTBAR_FIRST] == (ITEM_COOKED_BEEF, 1), \
            f"the beef should be in hotbar 0: {slots[SLOT_MENU_HOTBAR_FIRST]}"

        bot.send(SB_USE_ITEM, varint(0) + varint(0) + struct.pack(">ff", 0.0, 0.0))
        tick(bot, 40)
        packets = drain(bot, 0.8)
        assert not all_of(packets, CB_SET_HEALTH), \
            f"eating at full food must not move health: {all_of(packets, CB_SET_HEALTH)}"
        assert not [s for s in all_of(packets, CB_CONTAINER_SET_SLOT)
                    if decode_set_slot(s)[2] == SLOT_MENU_HOTBAR_FIRST], \
            "the beef must not be consumed while the food bar is full"
        step("  OK the beef was left uneaten")

        # --- 8. hunger: sprinting drains exhaustion, then food ---------------
        # 0.1 exhaustion a metre while sprinting. The *first* position packet
        # only seeds the server's last-known position, so seven steps 50 blocks
        # apart add 6 * 5.0 = 30 exhaustion; the tick spends 4 at a time, five
        # on the saturation bar and two on the food level: food 20 -> 18, with
        # 2 exhaustion left over.
        step("-> sprinting 300 blocks must drain the food bar")
        bot.send(SB_PLAYER_COMMAND, varint(bot.entity_id) + varint(1) + varint(0))
        x = 0.0
        for _ in range(7):
            x += 50.0
            bot.send(0x1E, struct.pack(">ddd", x, 64.0, 0.0) + bytes([1]))
        tick(bot, 25)
        packets = drain(bot, 0.8)
        bot.send(SB_PLAYER_COMMAND, varint(bot.entity_id) + varint(2) + varint(0))
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        assert healths, f"the food bar must move: {[hex(p) for p, _ in packets]}"
        assert healths[-1][1] == 18, f"expected food 18 after 30 exhaustion, got {healths}"
        assert healths[-1][2] == 0.0, f"saturation should be spent first: {healths}"
        step(f"  OK hunger: food {healths[-1][1]}, saturation {healths[-1][2]}")

        # --- 9. and eating brings it back ------------------------------------
        step("-> eating the beef restores the food bar")
        bot.send(SB_USE_ITEM, varint(0) + varint(0) + struct.pack(">ff", 0.0, 0.0))
        tick(bot, 36)  # cooked beef takes 32 ticks to consume
        packets = drain(bot, 0.8)
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        assert healths and healths[-1] == (20.0, 20, 12.8), f"after eating: {healths}"
        eaten = [decode_set_slot(s) for s in all_of(packets, CB_CONTAINER_SET_SLOT)]
        assert any(slot == SLOT_MENU_HOTBAR_FIRST and stack == (0, 0)
                   for _, _, slot, stack in eaten), f"the beef should be gone: {eaten}"
        step(f"  OK ate the beef: {healths[-1]}")

        bot.close()
        viewer.close()
    finally:
        proc.terminate()
        proc.wait(timeout=5)
    print("\nPASS: health test")
    return 0


if __name__ == "__main__":
    sys.exit(main())
