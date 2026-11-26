#!/usr/bin/env python3
"""T1 (1.21.11) item-component patches over the wire.

`t1::write_item_stack` used to send every stack with an empty DataComponentPatch
because 1.21.11's `minecraft:data_component_type` ids had never been captured:
a translated peer saw the right item and none of its components. The ids are
now generated from 1.21.11's own data-generator report
(`tools/gen_t1_item_components.py` -> `t1_item_components.generated.h`) and the
writer projects the four components the engine models the same way the
canonical and T0 writers do.

This scene pins the wire, not the table: a canonical (26.3) player puts stacks
with components into its hotbar and selects them, and the translated (1.21.11)
peer's `set_equipment` is decoded and asserted component by component. The ids
that prove the projection are the ones that actually moved between releases —
`potion_contents` 53 -> 49 and `trim` (armor trim) 58 -> 54 — plus a 26.3-only
component (`waxed`, id 120) that 1.21.11 does not have and that must therefore
be dropped instead of being sent under an id the client would read as a
different component.

The control for this scene is the generated table itself: reverting
`kCanonicalDataComponentTo12111[53]` to 53 and `[58]` to 58 (i.e. the pre-slice
"send canonical ids" behavior) must fail the trim and potion cases below.
"""

import os
import struct
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import plugin_test as greeter  # noqa: E402
import translated_plugin_block_test as block  # noqa: E402

PROTO = 774
SET_EQUIPMENT_774 = 0x64

# Canonical 26.3 packet ids.
SB_SET_CREATIVE_SLOT = 0x39
SB_SET_CARRIED = 0x36
CB_SET_EQUIPMENT = 0x68

# Canonical 26.3 registry ids of the stacks this scene builds, and the 1.21.11
# ids the same items have. Both come from each release's own
# `reports/registries.json` (see `tools/gen_t1_registry_translation.py`), so a
# wrong item id here is a wrong assumption about the release, not a tolerated
# range.
ITEM_DIAMOND_SWORD = 1050
ITEM_CHAINMAIL_CHESTPLATE = 1077
ITEM_POTION = 1271
T1_DIAMOND_SWORD = 936
T1_CHAINMAIL_CHESTPLATE = 963
T1_POTION = 1121

# Component type ids of the two releases (`minecraft:data_component_type`).
DAMAGE = (3, 3)
ENCHANTMENTS = (13, 13)
POTION_CONTENTS = (53, 49)
TRIM = (58, 54)
WAXED_CANONICAL_ONLY = 120

# Payload ids: identical in both releases (asserted by the generator's report
# merge), taken from the 26.3 report and client-config captures.
SHARPNESS = 33
TRIM_MATERIAL_GOLD = 4
TRIM_PATTERN_SENTRY = 8
POTION_SWIFTNESS = 13
EFFECT_SPEED = 0

# Hotbar slots the scene writes, and the components each stack carries.
SLOT_DAMAGE = 36
SLOT_TRIM = 37
SLOT_POTION = 38


def step(text):
    print(text, flush=True)


def varint(value):
    out = b""
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out += bytes([byte | 0x80])
        else:
            return out + bytes([byte])


def read_varint(body, pos=0):
    result = 0
    shift = 0
    while True:
        byte = body[pos]
        pos += 1
        result |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return result, pos
        shift += 7


def read_string(body, pos):
    length, pos = read_varint(body, pos)
    return body[pos:pos + length].decode("utf-8"), pos + length


def creative_slot(slot, item, components):
    """`ServerboundSetCreativeModeSlot`: slot, then a *delimited* stack.

    A client's stack carries each component value length-prefixed (the
    `ItemStack.OPTIONAL_STREAM_CODEC` shape of `ItemStack.STREAM_CODEC`
    wrappers), unlike the clientbound patch that is written plainly.
    """
    body = struct.pack(">h", slot) + varint(1) + varint(item)
    body += varint(len(components)) + varint(0)
    for component_id, value in components:
        body += varint(component_id) + varint(len(value)) + value
    return body


def damage(value):
    return varint(value)


def enchantments(pairs):
    return varint(len(pairs)) + b"".join(varint(i) + varint(l) for i, l in pairs)


def effect_details(amplifier, duration, flags=(False, True, True)):
    ambient, visible, show_icon = flags
    return (varint(amplifier) + varint(duration) + bytes([ambient, visible, show_icon])
            + b"\x00")


def potion_contents(potion, color=None, effects=(), name=None):
    body = b"\x01" + varint(potion)
    body += b"\x00" if color is None else b"\x01" + struct.pack(">i", color)
    body += varint(len(effects))
    for effect, details in effects:
        body += varint(effect) + details
    body += b"\x00" if name is None else b"\x01" + varint(len(name.encode())) + name.encode()
    return body


def trim(material, pattern):
    return varint(material + 1) + varint(pattern + 1)


def read_effect_details(body, pos):
    amplifier, pos = read_varint(body, pos)
    duration, pos = read_varint(body, pos)
    ambient, visible, show_icon, hidden = body[pos:pos + 4]
    pos += 4
    assert not hidden, f"a hidden effect layer is not part of this scene: {body.hex()}"
    return (amplifier, duration, bool(ambient), bool(visible), bool(show_icon)), pos


def read_stack(body, pos):
    """A clientbound ItemStack: count, item, then the patch *without* per-value
    lengths. Returns (item, count, components) where each component is
    (id, kind, value); an unknown component id fails rather than mis-frames.
    """
    count, pos = read_varint(body, pos)
    if count == 0:
        return 0, 0, [], pos
    item, pos = read_varint(body, pos)
    added, pos = read_varint(body, pos)
    removed, pos = read_varint(body, pos)
    assert removed == 0, f"the writer never removes components: {body.hex()}"
    components = []
    for _ in range(added):
        component_id, pos = read_varint(body, pos)
        if component_id == DAMAGE[0]:
            value, pos = read_varint(body, pos)
            components.append((component_id, "damage", value))
        elif component_id == ENCHANTMENTS[0]:
            size, pos = read_varint(body, pos)
            pairs = []
            for _ in range(size):
                enchantment, pos = read_varint(body, pos)
                level, pos = read_varint(body, pos)
                pairs.append((enchantment, level))
            components.append((component_id, "enchantments", pairs))
        elif component_id in POTION_CONTENTS:
            has_potion, pos = read_varint(body, pos)
            assert has_potion in (0, 1), body.hex()
            potion = None
            if has_potion:
                potion, pos = read_varint(body, pos)
            has_color, pos = read_varint(body, pos)
            color = None
            if has_color:
                color = struct.unpack(">i", body[pos:pos + 4])[0]
                pos += 4
            size, pos = read_varint(body, pos)
            effects = []
            for _ in range(size):
                effect, pos = read_varint(body, pos)
                details, pos = read_effect_details(body, pos)
                effects.append((effect, details))
            has_name, pos = read_varint(body, pos)
            name = None
            if has_name:
                name, pos = read_string(body, pos)
            components.append((component_id, "potion_contents",
                               {"potion": potion, "color": color, "effects": effects,
                                "name": name}))
        elif component_id in TRIM:
            material, pos = read_varint(body, pos)
            pattern, pos = read_varint(body, pos)
            components.append((component_id, "trim", (material, pattern)))
        elif component_id == WAXED_CANONICAL_ONLY:
            components.append((component_id, "waxed", None))
        else:
            raise AssertionError(
                f"component id {component_id} is not one this scene sends: {body.hex()}")
    return item, count, components, pos


def main_hand(body):
    """`set_equipment` -> (eid, item, components) for slot 0."""
    eid, pos = read_varint(body)
    item = 0
    components = []
    while pos < len(body):
        slot = body[pos]
        pos += 1
        entry, count, entry_components, pos = read_stack(body, pos)
        if not slot & 0x7F:
            item = entry if count else 0
            components = entry_components if count else []
        if not slot & 0x80:
            break
    return eid, item, components


def equipment_for(peer, item, seconds=4.0):
    """The equipment packet whose main hand is `item`, or an assertion."""
    deadline = time.time() + seconds
    seen = []
    while time.time() < deadline:
        for pkt_id, body in peer.packets(0.5):
            if pkt_id != SET_EQUIPMENT_774:
                continue
            eid, seen_item, components = main_hand(body)
            seen.append((eid, seen_item, components))
            if seen_item == item:
                return eid, components
    raise AssertionError(f"no equipment packet with item {item} in {seconds:.1f}s: {seen}")


def components_of(components, kind):
    matches = [c for c in components if c[1] == kind]
    assert len(matches) == 1, f"expected exactly one {kind} component, got {components}"
    return matches[0]


def main():
    binary = sys.argv[1]
    protocol = int(sys.argv[2]) if len(sys.argv) > 2 else PROTO
    assert protocol == PROTO, f"this scene covers 1.21.11 (774), not {protocol}"

    data_root = os.path.realpath(
        os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data", "vanilla"))
    root = tempfile.mkdtemp(prefix="plusmc-item-components-774-")
    world = os.path.join(root, "world")
    log_path = os.path.join(root, "server.log")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "2000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "60000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    env["PLUSMC_AUTOSAVE_SECS"] = "0"

    proc = None
    bot = None
    peer = None
    try:
        step("-> server starts")
        proc, port = greeter.start(
            binary, data_root, ["--world", world, "--view-distance", "2"], log_path, env)

        step("-> canonical bot joins")
        bot = greeter.Bot("CompBot", port)
        bot.join()
        step("-> translated peer joins (774)")
        peer = block.Peer(port, protocol, "CompPeer774")

        greeter.wait_for_chat(bot, lambda line: "creative" in line.lower(),
                              "/gamemode creative", what="/gamemode creative")
        for dx in range(-2, 3):
            for dz in range(-2, 3):
                greeter.wait_for_chat(
                    bot, lambda line: line.startswith("Changed the block"),
                    f"/setblock {dx} 199 {dz} minecraft:stone", what="floor")
        greeter.wait_for_chat(bot, lambda line: line.startswith("Teleported"),
                              "/tp 0.5 200 0.5", what="/tp")
        peer.move((0.5, 200.0, 0.5))
        peer.carried(0)
        time.sleep(0.5)
        peer.packets(0.5)

        cases = [
            ("damage + enchantments, and a 26.3-only component",
             SLOT_DAMAGE, ITEM_DIAMOND_SWORD, T1_DIAMOND_SWORD,
             [(DAMAGE[0], damage(1500)),
              (ENCHANTMENTS[0], enchantments([(SHARPNESS, 5)])),
              (WAXED_CANONICAL_ONLY, b"")],
             "damage_enchantments"),
            ("armor trim", SLOT_TRIM, ITEM_CHAINMAIL_CHESTPLATE, T1_CHAINMAIL_CHESTPLATE,
             [(TRIM[0], trim(TRIM_MATERIAL_GOLD, TRIM_PATTERN_SENTRY))],
             "trim"),
            ("potion contents", SLOT_POTION, ITEM_POTION, T1_POTION,
             [(POTION_CONTENTS[0],
               potion_contents(POTION_SWIFTNESS, color=0xFF00FF,
                               effects=[(EFFECT_SPEED, effect_details(1, 200))],
                               name="Target Potion"))],
             "potion_contents"),
        ]

        for title, slot, canonical_item, target_item, components, kind in cases:
            step(f"-> {title}")
            bot.send(SB_SET_CREATIVE_SLOT, creative_slot(slot, canonical_item, components))
            greeter.drain(bot, 0.4)
            # `set_carried_item` carries the hotbar *index* (0-8), not the
            # container slot (36-44); sending 36 here left the player on index 0
            # and the held stack never changed.
            bot.send(SB_SET_CARRIED, struct.pack(">h", slot - 36))
            eid, seen = equipment_for(peer, target_item)
            kinds = [c[1] for c in seen]
            step(f"  OK equipment for entity {eid}: item {target_item} {kinds}")
            if kind == "damage_enchantments":
                component_id, _, value = components_of(seen, "damage")
                assert component_id == DAMAGE[1], (
                    f"damage must go out as 1.21.11's id {DAMAGE[1]}, got {component_id}")
                assert value == 1500, f"damage value drifted: {value}"
                component_id, _, pairs = components_of(seen, "enchantments")
                assert component_id == ENCHANTMENTS[1], (
                    f"enchantments must go out as {ENCHANTMENTS[1]}, got {component_id}")
                assert pairs == [(SHARPNESS, 5)], f"enchantments drifted: {pairs}"
                assert not [c for c in seen if c[1] == "waxed"], (
                    f"26.3-only `waxed` must be dropped, not sent: {seen}")
                step("  OK damage 1500, sharpness 5, 26.3-only component dropped")
            elif kind == "trim":
                component_id, _, value = components_of(seen, "trim")
                assert component_id == TRIM[1], (
                    f"the trim component must go out as 1.21.11's id {TRIM[1]}, got "
                    f"{component_id} (the canonical id)")
                assert value == (TRIM_MATERIAL_GOLD + 1, TRIM_PATTERN_SENTRY + 1), (
                    f"trim payload drifted: {value}")
                step(f"  OK trim id {component_id}, gold/sentry {value}")
            else:
                component_id, _, value = components_of(seen, "potion_contents")
                assert component_id == POTION_CONTENTS[1], (
                    f"potion_contents must go out as 1.21.11's id {POTION_CONTENTS[1]}, got "
                    f"{component_id} (the canonical id)")
                assert value["potion"] == POTION_SWIFTNESS, f"potion drifted: {value}"
                assert value["color"] == 0xFF00FF, f"custom colour drifted: {value}"
                assert value["name"] == "Target Potion", f"custom name drifted: {value}"
                assert [e[0] for e in value["effects"]] == [EFFECT_SPEED], (
                    f"custom effects drifted: {value}")
                step(f"  OK potion_contents id {component_id}, swiftness, colour, "
                     f"name and effect list")

        step("translated item components: PASS")
        return 0
    finally:
        if peer is not None:
            peer.close()
        if bot is not None:
            bot.close()
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=20)
            except Exception:  # noqa: BLE001 - the assertions above are the report
                proc.kill()
            print(f"server log: {log_path}", flush=True)


if __name__ == "__main__":
    sys.exit(main())
