#!/usr/bin/env python3
"""Integration test: Phase 3 milestone G over the real wire protocol.

Status effects and enchantment protection, driven as a client drives them:

  * `/effect give` raises update_mob_effect (0x84) with the *registry id* of the
    effect, its amplifier, its duration in ticks and the four flags — including
    the blend bit, which is set only when the effect is new
    (ServerPlayer.onEffectAdded) and clear when an instance is refreshed;
  * the same command pushes update_attributes (0x83) with the effect's own
    modifier (`minecraft:effect.speed`, ADD_MULTIPLIED_TOTAL), which is what the
    client's movement speed learns from;
  * a weaker/shorter repeat is refused outright (MobEffectInstance.update only
    ever strengthens), and `/effect clear` answers with remove_mob_effect (0x4e);
  * Resistance really turns a hit aside through the damage pipeline
    (`getDamageAfterMagicAbsorb`), 10 damage -> 6 with Resistance II;
  * `/enchant` writes the `minecraft:enchantments` component (13) and re-sends
    the slot, and Protection IV on a worn diamond chestplate lands a *reduced*
    hit on the wire: 10 -> armour 8.4 -> protection 7.056;
  * an effect that runs out sends remove_mob_effect on its own, and dying takes
    the effect set with it (the remove packet arrives before the respawn).

The survival clock *counts packets* (`PLUSMC_SURVIVAL_CLOCK=packet`): one
recognized serverbound packet is exactly one game tick, and idle wall time
contributes none. Two things follow, and both are the point. A hit's size is
only the number this test asserts when the 20-tick invulnerability window
`LivingEntity.hurtServer` opens is *spent* beforehand — `Harness.settle` does
that explicitly, where the wall clock used to expire it during the drains. And
a duration is a count: `wire_client.barrier` (a ping whose pong cannot be
written until the server has processed everything sent before it) lets the
20-tick Speed effect be asserted two-sidedly — one tick short it is still
there, on the 20th tick the removal arrives.

Run: effects_test.py /path/to/plusmc
"""
import os, re, socket, struct, subprocess, sys, tempfile, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nbt_component import chat_text  # noqa: E402
import wire_client
from wire_client import make_frame, read_packet

PROTO = 776
HOST = "127.0.0.1"

# Registry ids (generated tables: src/world/effect_table.h, item_registry.h,
# enchantment_table.h, attribute_table.h, damage_table.h).
EFFECT_SPEED = 0
EFFECT_STRENGTH = 4
EFFECT_RESISTANCE = 10
ITEM_DIAMOND_CHESTPLATE = 999
ENCHANTMENT_PROTECTION = 28
ENCHANTMENT_FIRE_PROTECTION = 11
COMPONENT_ENCHANTMENTS = 13
ATTR_ARMOR = 1
DMG_PLAYER_ATTACK = 34

CB_CONTAINER_SET_CONTENT = 0x12
CB_CONTAINER_SET_SLOT = 0x14
CB_DAMAGE_EVENT = 0x19
CB_PLAYER_COMBAT_KILL = 0x44
CB_RESPAWN = 0x52
CB_REMOVE_MOB_EFFECT = 0x4E
CB_SET_HEALTH = 0x68
CB_SYSTEM_CHAT = 0x79
CB_UPDATE_ATTRIBUTES = 0x83
CB_UPDATE_MOB_EFFECT = 0x84
CB_KEEP_ALIVE = 0x2C

SB_CLIENT_COMMAND = 0x0C
SB_CONTAINER_CLICK = 0x12
SB_CHAT = 0x09
SB_CHAT_COMMAND = 0x07
SB_KEEP_ALIVE = 0x1C

# ClientboundUpdateMobEffectPacket's flag bits (src/protocol/ids.h).
FLAG_AMBIENT = 1
FLAG_VISIBLE = 2
FLAG_SHOW_ICON = 4
FLAG_BLEND = 8

# Player menu slots: 0 result, 1..4 the 2x2 grid, 5..8 armour (head..feet),
# 9..35 main, 36..44 hotbar, 45 offhand.
SLOT_MENU_CHEST = 6
SLOT_MENU_HOTBAR_FIRST = 36

# Infinite duration is written as a varint of -1, i.e. the unsigned maximum.
UNSIGNED_MAX = 0xFFFFFFFF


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


# --- decoders ---------------------------------------------------------------

def read_mob_effect(body):
    """update_mob_effect: [varint entity][varint effect][varint amplifier]
    [varint duration][u8 flags], and nothing else."""
    pos = 0
    eid, pos = rd_varint(body, pos)
    effect, pos = rd_varint(body, pos)
    amplifier, pos = rd_varint(body, pos)
    duration, pos = rd_varint(body, pos)
    flags = body[pos]
    pos += 1
    assert pos == len(body), f"update_mob_effect: {len(body) - pos} trailing byte(s)"
    if duration == UNSIGNED_MAX:
        duration = -1
    return eid, effect, amplifier, duration, flags


def read_mob_effect_removed(body):
    """remove_mob_effect: [varint entity][varint effect]."""
    pos = 0
    eid, pos = rd_varint(body, pos)
    effect, pos = rd_varint(body, pos)
    assert pos == len(body), f"remove_mob_effect: {len(body) - pos} trailing byte(s)"
    return eid, effect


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


def read_set_health(body):
    """: [f32 health][varint food][f32 saturation]."""
    health = struct.unpack(">f", body[0:4])[0]
    food, pos = rd_varint(body, 4)
    saturation = struct.unpack(">f", body[pos:pos + 4])[0]
    assert pos + 4 == len(body), f"set_health: {len(body) - pos - 4} trailing byte(s)"
    return round(health, 4), food, round(saturation, 4)


def read_stack(body, pos):
    """ItemStack.OPTIONAL_STREAM_CODEC, keeping the one component this test
    cares about: the server writes the *concrete* (undelimited) codec, so a
    component is [varint type id][value], with no length prefix. Returns
    ((item, count, [(component id, value)]) | None, new_pos)."""
    count, pos = rd_varint(body, pos)
    if count == 0:
        return None, pos
    item, pos = rd_varint(body, pos)
    # DataComponentPatch: both counts come first, then the added values, then
    # the removed ids.
    added, pos = rd_varint(body, pos)
    removed, pos = rd_varint(body, pos)
    assert removed == 0, f"the server removed {removed} component(s)"
    components = []
    for _ in range(added):
        type_id, pos = rd_varint(body, pos)
        if type_id == COMPONENT_ENCHANTMENTS:
            entries, pos = rd_varint(body, pos)
            enchanted = []
            for _ in range(entries):
                ench, pos = rd_varint(body, pos)
                level, pos = rd_varint(body, pos)
                enchanted.append((ench, level))
            components.append((type_id, tuple(enchanted)))
        else:
            # Only the damage component can appear in this test, and no stack
            # here is damaged; anything else would silently mis-read the patch.
            raise AssertionError(f"unexpected item component {type_id} on the wire")
    return (item, count, tuple(components)), pos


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


def effects_of(packets):
    return [read_mob_effect(b) for b in all_of(packets, CB_UPDATE_MOB_EFFECT)]


def removals(packets):
    return [read_mob_effect_removed(b) for b in all_of(packets, CB_REMOVE_MOB_EFFECT)]


def latest_attributes(packets):
    bodies = all_of(packets, CB_UPDATE_ATTRIBUTES)
    return read_attributes(bodies[-1]) if bodies else (None, {})


def speed_modifiers(packets):
    """The `minecraft:effect.speed` modifiers on movement_speed in the last
    attribute snapshot of the drain."""
    _, values = latest_attributes(packets)
    return [m for m in values.get(26, (0.0, []))[1] if m[0].startswith("minecraft:effect.")]


def chat_literals(packets):
    out = []
    for body in all_of(packets, CB_SYSTEM_CHAT):
        try:
            out.append(chat_text(body))
        except AssertionError:
            pass
    return out


def feedback(packets):
    return " | ".join(chat_literals(packets))


def health_around_damage(packets):
    """(health before the hit, health after) from a drain around one hit.

    The order inside the drain is the server's: the tick batch (and any
    regeneration it pays for) first, then the damage_event, then the health
    packet the hit raised. The hit is therefore picked out by its position
    rather than by being the last set_health in the list.
    """
    before = after = None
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


def send_chat_command(bot, command):
    bot.send(SB_CHAT_COMMAND, varint(len(command)) + command.encode())


START = time.time()


def step(text):
    print(f"[{time.time() - START:6.2f}s] {text}")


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


class Harness:
    """The chat-command/drain/health-tracking plumbing every phase shares."""

    def __init__(self, bot):
        self.bot = bot
        self.last_health = None
        self.state = None  # the player menu's state id

    def command(self, text, timeout=1.5):
        step(f"-> /{text}")
        send_chat_command(self.bot, text)
        packets = drain(self.bot, timeout)
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        if healths:
            self.last_health = healths[-1][0]
        contents = all_of(packets, CB_CONTAINER_SET_CONTENT)
        if contents:
            _, self.state, _, _ = decode_content(contents[-1])
        for body in all_of(packets, CB_CONTAINER_SET_SLOT):
            _, state, _, _ = decode_set_slot(body)
            self.state = state
        return packets

    def click(self, slot, carried=(0, 0)):
        self.bot.send(SB_CONTAINER_CLICK,
                      click_body(0, self.state, slot, 0, 0, carried))
        packets = drain(self.bot, 0.8)
        for body in all_of(packets, CB_CONTAINER_SET_SLOT):
            _, state, _, _ = decode_set_slot(body)
            self.state = state
        return packets

    def settle(self, ticks=20):
        """Spend `ticks` survival ticks and fold what they synced into this
        harness's view of the player, exactly as `command` does for a drain.

        Under the packet clock this is how the 20-tick invulnerability window
        `LivingEntity.hurtServer` opens on a *hit* gets spent before the next
        one: inside it a second hit only lands for the part that exceeds the
        first's raw damage, which would quietly turn "Resistance II takes 40%
        off" into a statement about the window. The wall clock used to expire it
        during the drains between two steps; the ticks are the test's now, so
        they are spent on purpose.
        """
        packets = wire_client.barrier(self.bot, ticks)
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        if healths:
            self.last_health = healths[-1][0]
        return packets

    def hit(self, damage=10, type_name="player_attack"):
        """One /damage and the *delta* it took off the health bar, measured
        across the damage_event so a regenerating player does not confuse it.

        The window is spent first, so the delta is this hit and not what is left
        of it after the previous one.
        """
        self.settle(20)
        # The health before the command ran: `command` below folds this drain's
        # own set_health back into the tracker, so the *prior* value has to be
        # taken first.
        prior = self.last_health
        packets = self.command(f"damage {self.bot.name} {damage} {type_name}")
        assert "Applied" in feedback(packets), f"the hit was refused: {feedback(packets)}"
        before, after = health_around_damage(packets)
        assert after is not None, \
            f"the hit must report health: {[hex(p) for p, _ in packets]}"
        from_health = before[0] if before is not None else prior
        self.last_health = after[0]
        return round(from_health - after[0], 4), packets


def main():
    if len(sys.argv) < 2 and not wire_client.replaying():
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        print(f"   or: PLUSMC_REPLAY=transcript.jsonl {sys.argv[0]}"
              "  (no binary needed)", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1]) if len(sys.argv) > 1 else ""
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix="plusmc-effects-")
    env = dict(os.environ)
    # Only this test's own packets may advance the survival clock: a keep-alive
    # every 60 s is the clamped maximum, and the day cycle is frozen so nothing
    # else ticks. The clock counts *packets* (one tick each, no wall-time
    # catch-up), so an effect's duration and the invulnerability window between
    # two hits are the packets the test sends — not how long it spent draining.
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"

    proc = None
    try:
        step(f"world dir: {world}")
        proc, port = wire_client.start_server(
            [binary, "--host", "127.0.0.1", "--port", "0", "--motd", "effects test",
             "--offline-mode", "--gamemode", "0", "--data", data_root, "--world", world,
             "--no-flat-world"], wait_listening, env=env)

        bot = Bot("EffBot", port)
        wire_client.record(bot, note="effects-wire: /effect, /enchant, the expiry countdown")
        bot.join()
        h = Harness(bot)
        join_packets = drain(bot, 1.2)
        assert not all_of(join_packets, CB_UPDATE_MOB_EFFECT), \
            "a fresh join has no effects to announce"
        healths = [read_set_health(b) for b in all_of(join_packets, CB_SET_HEALTH)]
        assert healths and healths[-1] == (20.0, 20, 5.0), f"join health: {healths}"
        h.last_health = healths[-1][0]
        joined_eid, values = latest_attributes(join_packets)
        assert joined_eid is not None, "the join must push the attribute set"
        bot.entity_id = joined_eid
        assert values[ATTR_ARMOR][1] == [], f"a fresh player has no armour: {values}"
        step("  OK join: 20/20/5, no effects, no armour")

        # --- 1. /effect give: the packet, the flags and the attribute --------
        step("-> /effect give EffBot speed 5 1")
        packets = h.command("effect give EffBot speed 5 1")
        given = effects_of(packets)
        assert given, f"no update_mob_effect: {[hex(p) for p, _ in packets]}"
        eid, effect, amplifier, duration, flags = given[-1]
        assert eid == bot.entity_id and effect == EFFECT_SPEED, given[-1]
        assert amplifier == 1, f"Speed II is amplifier 1, got {amplifier}"
        # 5 seconds of a non-instantaneous effect is 5 * 20 ticks.
        assert duration == 100, f"5 seconds is 100 ticks, got {duration}"
        assert flags == (FLAG_VISIBLE | FLAG_SHOW_ICON | FLAG_BLEND), \
            f"a *new* effect blends in and is visible: flags {flags:#04x}"
        # ...and the same command pushed the effect's own attribute modifier.
        modifiers = speed_modifiers(packets)
        assert modifiers == [("minecraft:effect.speed", 0.4, 2)], \
            f"Speed II is +40% ADD_MULTIPLIED_TOTAL: {modifiers}"
        assert "for 5 seconds" in feedback(packets), feedback(packets)
        step(f"  OK effect {effect} amp {amplifier} dur {duration} flags {flags:#04x}, "
             f"movement_speed {modifiers}")

        # --- 2. a repeat is an *update*, not a new effect --------------------
        step("-> /effect give EffBot speed 10 1 (the same effect again)")
        packets = h.command("effect give EffBot speed 10 1")
        updated = effects_of(packets)
        assert len(updated) == 1, f"one update packet, got {updated}"
        _, effect, amplifier, duration, flags = updated[0]
        assert (effect, amplifier, duration) == (EFFECT_SPEED, 1, 200), updated[0]
        assert flags & FLAG_BLEND == 0, \
            f"onEffectUpdated clears the blend bit: flags {flags:#04x}"
        step(f"  OK refreshed to dur {duration} with flags {flags:#04x} (no blend)")

        # --- 3. MobEffectInstance.update only ever strengthens ----------------
        step("-> /effect give EffBot speed 10 0 (weaker: refused)")
        packets = h.command("effect give EffBot speed 10 0")
        assert not effects_of(packets), f"a weaker repeat must not be applied: {packets}"
        assert "Unable to apply effect" in feedback(packets), feedback(packets)
        step("  OK the weaker repeat was refused")

        # --- 4. hideParticles -------------------------------------------------
        step("-> /effect give EffBot speed 5 1 true (hideParticles)")
        packets = h.command("effect give EffBot speed 5 1 true")
        updated = effects_of(packets)
        assert updated, f"the visibility change must be announced: {packets}"
        _, effect, _, _, flags = updated[0]
        assert effect == EFFECT_SPEED, updated[0]
        assert flags == 0, \
            f"hideParticles clears visible *and* show_icon: flags {flags:#04x}"
        step(f"  OK flags {flags:#04x} with the particles hidden")

        # --- 5. /effect clear <effect> ---------------------------------------
        step("-> /effect clear EffBot speed")
        packets = h.command("effect clear EffBot speed")
        assert removals(packets) == [(bot.entity_id, EFFECT_SPEED)], removals(packets)
        assert speed_modifiers(packets) == [], \
            "clearing the effect must take its attribute modifier with it"
        step("  OK remove_mob_effect(0) and the modifier is gone")

        step("-> /effect clear EffBot speed (nothing to clear)")
        packets = h.command("effect clear EffBot speed")
        assert not removals(packets), f"nothing to remove: {packets}"
        assert "does not have" in feedback(packets), feedback(packets)

        step("-> /effect clear EffBot (nothing at all)")
        packets = h.command("effect clear EffBot")
        assert "There are no effects to remove" in feedback(packets), feedback(packets)
        step("  OK both refusals")

        # --- 6. Resistance through the damage pipeline ------------------------
        step("-> /effect give EffBot resistance 10 1")
        packets = h.command("effect give EffBot resistance 10 1")
        given = effects_of(packets)
        assert given and given[-1][1] == EFFECT_RESISTANCE and given[-1][2] == 1, given
        step("-> /damage EffBot 10 player_attack under Resistance II")
        landed, packets = h.hit(10)
        # LivingEntity.getDamageAfterMagicAbsorb: (25 - (amplifier + 1) * 5) / 25
        # = 0.6 at Resistance II, so 10 damage lands as 6.
        assert abs(landed - 6.0) < 0.001, f"Resistance II must take 40% off: {landed}"
        step(f"  OK Resistance II turned 10 damage into {landed}")

        packets = h.command("effect clear EffBot")
        assert removals(packets) == [(bot.entity_id, EFFECT_RESISTANCE)], removals(packets)
        step("  OK cleared the Resistance effect")

        # --- 7. /enchant writes the component and re-sends the slot ----------
        step("-> /give a diamond chestplate, then /enchant protection 4")
        h.command("give EffBot minecraft:diamond_chestplate 1")
        packets = h.command("enchant EffBot protection 4")
        sets = all_of(packets, CB_CONTAINER_SET_SLOT)
        assert sets, f"/enchant must re-send the slot: {[hex(p) for p, _ in packets]}"
        window, _, slot, stack = decode_set_slot(sets[-1])
        assert window == 0 and slot == SLOT_MENU_HOTBAR_FIRST, (window, slot)
        assert stack == (ITEM_DIAMOND_CHESTPLATE, 1,
                         ((COMPONENT_ENCHANTMENTS,
                           ((ENCHANTMENT_PROTECTION, 4),)),)), stack
        step(f"  OK slot 36 carries the enchantments component: {stack[2]}")

        # The three refusals, in vanilla's order.
        step("-> re-enchanting with the same enchantment is incompatible")
        packets = h.command("enchant EffBot protection 4")
        assert "cannot support that enchantment" in feedback(packets), feedback(packets)
        assert not all_of(packets, CB_CONTAINER_SET_SLOT), \
            "a refused enchant must not touch the slot"

        step("-> /enchant fire_protection 4 (exclusive with Protection)")
        packets = h.command("enchant EffBot fire_protection 4")
        assert "cannot support that enchantment" in feedback(packets), feedback(packets)

        step("-> /enchant protection 5 (past its max level)")
        packets = h.command("enchant EffBot protection 5")
        assert "higher than the maximum level" in feedback(packets), feedback(packets)
        step("  OK all three refusals")

        # --- 8. Protection IV on a worn chestplate really turns a hit aside --
        step("-> click the chestplate into the chest slot")
        h.click(SLOT_MENU_HOTBAR_FIRST)
        packets = h.click(SLOT_MENU_CHEST, (ITEM_DIAMOND_CHESTPLATE, 1))
        _, values = latest_attributes(packets)
        assert values[ATTR_ARMOR][1] == [("minecraft:armor.chest", 8.0, 0)], values[ATTR_ARMOR]
        step(f"  OK armour attribute: {values[ATTR_ARMOR][1]}")

        step("-> /damage EffBot 10 player_attack (armour 8 + Protection IV)")
        landed, packets = h.hit(10)
        # CombatRules.getDamageAfterAbsorb: 10 * (1 - 4/25) = 8.4 through armour,
        # then CombatRules.getDamageAfterMagicAbsorb with Protection IV's 1 + 1 *
        # (4 - 1) = 4 points: 8.4 * (1 - 4/25) = 7.056.
        assert abs(landed - 7.056) < 0.01, \
            f"armour 8 then Protection IV must land 7.056, got {landed}"
        step(f"  OK armour and Protection IV turned 10 damage into {landed}")

        # --- 9. an effect that runs out reports itself -----------------------
        # `/effect give EffBot speed 1` is 20 ticks, and `MobEffectInstance
        # .tickServer` spends one of them a tick and reports the expiry on the
        # tick the countdown reaches zero — so the duration is a count this test
        # can bound on both sides rather than a window it hopes was long enough.
        step("-> /effect give EffBot speed 1 (20 ticks), then 19, then 1")
        packets = h.command("effect give EffBot speed 1")
        assert effects_of(packets)[-1][3] == 20, effects_of(packets)
        early = wire_client.barrier(bot, 19)
        assert (bot.entity_id, EFFECT_SPEED) not in removals(early), \
            f"the effect is still running at 19 of its 20 ticks: {removals(early)}"
        assert speed_modifiers(early) == [], \
            "and no modifier packet has left with it"
        step("  OK still applied one tick short of its 20")
        packets = wire_client.barrier(bot, 1)
        assert (bot.entity_id, EFFECT_SPEED) in removals(packets), \
            f"an expired effect must be removed on the wire: {removals(packets)}"
        assert speed_modifiers(packets) == [], "the modifier leaves with the effect"
        step("  OK the effect expired on the 20th tick and remove_mob_effect arrived")

        # --- 10. dying takes the effect set with it --------------------------
        step("-> /effect give EffBot strength 10 1, then /kill")
        packets = h.command("effect give EffBot strength 10 1")
        assert effects_of(packets)[-1][1] == EFFECT_STRENGTH, effects_of(packets)
        packets = h.command("kill EffBot")
        assert all_of(packets, CB_PLAYER_COMBAT_KILL), f"/kill must kill: {packets}"
        step("-> client_command PERFORM_RESPAWN")
        bot.send(SB_CLIENT_COMMAND, varint(0))
        packets = drain(bot, 1.5)
        assert find(packets, CB_RESPAWN) is not None, f"no respawn: {packets}"
        removed = removals(packets)
        assert (bot.entity_id, EFFECT_STRENGTH) in removed, \
            f"respawning must clear the effects: {removed}"
        # Player.restoreFrom(old, false) drops the effects *before* the respawn
        # packet, so a client never renders a bonus the server has stopped
        # applying.
        order = [i for i, (p, _) in enumerate(packets)
                 if p == CB_REMOVE_MOB_EFFECT or p == CB_RESPAWN]
        assert order and packets[order[0]][0] == CB_REMOVE_MOB_EFFECT, \
            f"the effect removal must precede the respawn: {[hex(p) for p, _ in packets]}"
        healths = [read_set_health(b) for b in all_of(packets, CB_SET_HEALTH)]
        assert healths and healths[-1] == (20.0, 20, 5.0), f"respawn health: {healths}"
        h.last_health = healths[-1][0]
        step("  OK the effect was cleared before the respawn")

        # --- 11. a clean slate -----------------------------------------------
        step("-> /effect clear EffBot after respawning")
        packets = h.command("effect clear EffBot")
        assert "There are no effects to remove" in feedback(packets), feedback(packets)
        step("-> /damage EffBot 10 player_attack (no armour, no effects)")
        landed, _ = h.hit(10)
        assert abs(landed - 10.0) < 0.001, \
            f"respawned: 10 damage must land as 10, got {landed}"
        step(f"  OK clean slate: 10 damage landed as {landed}")

        bot.close()
    finally:
        proc.terminate()
        proc.wait(timeout=5)
    print("\nPASS: effects test")
    return 0


if __name__ == "__main__":
    sys.exit(main())
