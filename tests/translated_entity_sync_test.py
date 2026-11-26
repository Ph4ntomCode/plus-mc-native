#!/usr/bin/env python3
"""Integration test: entity metadata and animations cross the translated bridge.

Two things are pinned, over both translated wires (1.21.11 / 774 on T1, and
26.1/26.2 / 775-776 on T0):

1. **Animations, both directions.** A canonical player's swing reaches the
   translated peer's `animate` (its own packet id, the swinger's canonical
   entity id, animation 0), and a translated player's `swing` reaches the
   canonical viewer's `animate` (26.3 packet id, the proxy entity id that viewer
   was given, animation 0). Neither direction existed before: a translated
   connection is not in `Player::viewers`, and the translated dispatch had no
   `swing` branch at all.

2. **Mob metadata, per tier.** A cow's pairing carries its `set_entity_data`
   health word in the release's own synched-data index: `LivingEntity.DATA_HEALTH`
   is index 9 on 26.1/26.2 (they share 26.3's order) and index 13 on 1.21.11,
   where 1.20.5 reordered the accessors — health comes after the arrow and
   stinger counts, and index 9 is the effect-particle list. Both are float 10.0
   for a cow. The 774 arm also asserts that *no* word claims the canonical
   index, so a table that falls back to 26.3's numbering fails instead of
   rendering a float as a list.

3. **Effect particles, per tier.** A spider hit with a Bane of Arthropods
   sword holds a Slowness instance, and its pairing carries
   `LivingEntity.DATA_EFFECT_PARTICLES` — the list of particle options
   `updateSynchronizedMobEffectParticles` builds from the visible effects. The
   index is the release's own (10 on 26.1/26.2, 9 on 1.21.11, where health
   moved down the list) and so are the particle registry ids inside it:
   `minecraft:entity_effect` is 28 on 26.x and 21 on 1.21.11, so the canonical
   id cannot be reused. The scene decodes the list and reads back the effect's
   own tint (Slowness's colour with the 255 alpha `MobEffect`'s factory puts on
   it), and the ambience byte beside it.

4. **Villager data, per tier.** A villager summoned as `type=swamp
   profession=librarian level=2` carries `VillagerData` in the same burst. The
   index is the release's own: 26.3 (and its 26.1/26.2 siblings) puts it at 19
   behind `AbstractVillager.DATA_UNHAPPY_COUNTER` at 18 and follows it with the
   `DATA_VILLAGER_DATA_FINALIZED` boolean at 20, while 1.21.11's `Villager`
   defines exactly one value, so the data lands at 18 and there is no finalized
   word at all. The payload is the same `type, profession, level` triple of
   varints on both, and its two registry ids are checked as the requested
   values — 5, 9 and 2 — so a writer that kept the canonical id map on a
   release whose registries drifted fails here.

5. **The use key and the status bar, on 1.21.11.** The join carries the
   player's own `set_health` (20.0 health, 20 food, 5.0 saturation), and the
   starter tonic, moved to the hotbar, is drunk through 1.21.11's `use_item`
   layout: after the 32-tick use the hand holds its `use_remainder` (the glass
   bottle) and the granted night vision arrives as that release's
   `update_mob_effect`. Neither packet existed for a translated connection
   before this slice — it is not a canonical `Player`, so nothing else on the
   server writes its health word.

Mobs are paired by distance, and a summoned cow falls to the ground away from
the point a translated client enters play at, so the peer walks to the position
`/mobs list` reports for the cow and the pairing sweep runs from there. That
keeps the test independent of the generated column's surface height.

Run: translated_entity_sync_test.py /path/to/plusmc [774|775|776]
"""
import os
import re
import struct
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import plugin_test as greeter  # noqa: E402
import t0_config_test as t0  # noqa: E402
import t1_config_test as t1kit  # noqa: E402
import translated_plugin_block_test as block  # noqa: E402

HOST = "127.0.0.1"
SUPPORTED = (774, 775, 776)
MOB_POSITION_RE = re.compile(r" at (-?[\d.]+),\s*(-?[\d.]+),\s*(-?[\d.]+)")

# The ids below are the ones in the generated tables, named here so a table
# change is a one-line fix: `animate` is 0x02 in 26.3's clientbound play table
# and in every translated table, the serverbound swing is 0x3f on 775/776 and
# 0x3c on 774 (26.3 calls the same packet `punch`, 0x2e), and `set_entity_data`
# is 0x63 on 775/776 and 0x61 on 774.
TRANSLATED_ANIMATE = 0x02
CANONICAL_ANIMATE = 0x02
CANONICAL_SB_PUNCH = 0x2e
# `ServerboundAttackPacket` (0x01 in 26.3): [varint target]. The right-click a
# use-entity packet carries is a different packet (0x1a).
CANONICAL_SB_ATTACK = 0x01
T0_SB_SWING = 0x3f
T1_SB_SWING = 0x3c
CANONICAL_ADD_ENTITY = 0x01
T0_SET_ENTITY_DATA = 0x63
T1_SET_ENTITY_DATA = 0x61
# 1.21.11's own ids for the trading scene: `open_screen` 0x39, the offers and
# the trade selection both 0x32 (one per direction), `container_set_content`
# 0x12, `container_set_slot` 0x14, and the serverbound `interact` 0x19,
# `container_click` 0x11 and `container_close` 0x12.
T1_OPEN_SCREEN = 0x39
T1_MERCHANT_OFFERS = 0x32
T1_CONTAINER_SET_CONTENT = 0x12
T1_CONTAINER_SET_SLOT = 0x14
T1_SB_INTERACT = 0x19
T1_SB_SELECT_TRADE = 0x32
T1_SB_CONTAINER_CLICK = 0x11
T1_SB_CONTAINER_CLOSE = 0x12
# `MenuType.MERCHANT` is 19 in both the canonical and the 1.21.11 menu registry
# (mapped by name from each release's report), and the merchant menu is its two
# payments, the derived result and the player's 36 slots.
MERCHANT_MENU_ID = 19
MERCHANT_MENU_SLOTS = 39
# The use-key scene is 1.21.11-only, like the trading one: `use_item` is 0x40
# serverbound, `set_carried_item` 0x34, and the clientbound status bar is
# `set_health` 0x66 (`t1_packet_ids.generated.h`). The T0 arms carry no health
# word at all, so their own capture has to pin it before they get one.
T1_SB_USE_ITEM = 0x40
T1_SB_SET_CARRIED_ITEM = 0x34
T1_SET_HEALTH = 0x66
T1_UPDATE_MOB_EFFECT = 0x82
# The player menu's slot numbering is the same on both wires: the main
# inventory's menu slots are its inventory slots (9..35), and the hotbar is
# 36..44. The starter potion is inventory slot 12.
PLAYER_MENU_POTION_SLOT = 12
PLAYER_MENU_HOTBAR_SLOT = 36
# `minecraft:potion` and `minecraft:glass_bottle` in 1.21.11's own item
# registry (`t1_registries.generated.h`: canonical 1271 -> 1121, 1270 -> 1120).
# The potion's `use_remainder` is the bottle, so a drunk one leaves it behind.
POTION_ITEM_774 = 1121
GLASS_BOTTLE_ITEM_774 = 1120
# `SurvivalState`'s fresh-player numbers, which the entry's set_health carries.
HEALTH_DEFAULT = 20.0
FOOD_DEFAULT = 20
SATURATION_DEFAULT = 5.0
# The starter tonic's own potion contents: `minecraft:night_vision` is effect 15
# in the released mob-effect registry (the table index is the protocol id, and
# the id is the same on 26.3 and 1.21.11), applied for 200 ticks at amplifier 0.
NIGHT_VISION_EFFECT = 15
STARTER_EFFECT_DURATION = 200

COW_HEALTH = 10.0
# `LivingEntity.DATA_EFFECT_PARTICLES` / `DATA_EFFECT_AMBIENCE_ID` per tier:
# 26.1/26.2 share 26.3's order (10, 11); 1.21.11 puts them at 9 and 10.
T0_EFFECT_PARTICLES_INDEX = 10
T1_EFFECT_PARTICLES_INDEX = 9
T0_EFFECT_AMBIENCE_INDEX = 11
T1_EFFECT_AMBIENCE_INDEX = 10
PARTICLES_SERIALIZER = 17
# `minecraft:entity_effect` is the one particle option whose own codec carries
# a u32 colour: 28 on 26.x, 21 on 1.21.11.
# The tier's own `minecraft:entity_effect` id.
ENTITY_EFFECT_PARTICLE_774 = 21
ENTITY_EFFECT_PARTICLE_776 = 28
COLOURED_PARTICLE_TYPES = (ENTITY_EFFECT_PARTICLE_774, ENTITY_EFFECT_PARTICLE_776)
# `MobEffect`'s factory: ARGB.color(255, effect colour) for a non-ambient
# `minecraft:slowness` (effect_table.h's 0x8bafe0).
SLOWNESS_PARTICLE_COLOUR = 0xFF8BAFE0
# `Villager.DATA_VILLAGER_DATA`: 26.3's index 19; 1.21.11 appends
# `AbstractVillager.DATA_UNHAPPY_COUNTER` at 17 first, so its villager value is
# 18 (`t1_mob_metadata.generated.h`). 1.21.11 has no finalized word.
T0_VILLAGER_DATA_INDEX = 19
T1_VILLAGER_DATA_INDEX = 18
VILLAGER_DATA_SERIALIZER = 18
# VillagerType swamp and VillagerProfession librarian, `world/trade.h`'s order
# (both releases' own registries list them at the same ids).
SWAMP_TYPE = 5
LIBRARIAN_PROFESSION = 9
SUMMONED_LEVEL = 2
# `LivingEntity.DATA_HEALTH_ID` per tier: 26.3 and its 26.1/26.2 siblings put it
# at 9; 1.21.11 puts it at 13 (`t1_mob_metadata.generated.h`, read out of that
# release's bytecode).
HEALTH_INDEX = 9
T1_HEALTH_INDEX = 13
FLOAT_SERIALIZER = 3
BYTE_SERIALIZER = 0
BOOLEAN_SERIALIZER = 8


def read_varint(buf, pos=0):
    value = 0
    shift = 0
    while pos < len(buf):
        byte = buf[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            return value, pos
    raise AssertionError("truncated varint")


def add_entity(body):
    """[varint eid][uuid 16][varint type] ... -> (eid, type)."""
    eid, pos = read_varint(body)
    entity_type, _ = read_varint(body, pos + 16)
    return eid, entity_type


def animate(body):
    """[varint eid][u8 animation] -> (eid, animation)."""
    eid, pos = read_varint(body)
    assert pos < len(body), "animate has no animation byte"
    return eid, body[pos]


def metadata_words(body):
    """set_entity_data -> [(index, serializer, raw value bytes)]."""
    _eid, pos = read_varint(body)
    words = []
    while pos < len(body) and body[pos] != 0xFF:
        index = body[pos]
        pos += 1
        serializer, pos = read_varint(body, pos)
        if serializer == FLOAT_SERIALIZER:
            raw = body[pos:pos + 4]
            pos += 4
        elif serializer in (BYTE_SERIALIZER, BOOLEAN_SERIALIZER):
            raw = body[pos:pos + 1]
            pos += 1
        elif serializer == VILLAGER_DATA_SERIALIZER:
            start = pos
            for _ in range(3):  # type, profession, level
                _value, pos = read_varint(body, pos)
            raw = body[start:pos]
        elif serializer == PARTICLES_SERIALIZER:
            start = pos
            count, pos = read_varint(body, pos)
            for _ in range(count):
                particle_type, pos = read_varint(body, pos)
                if particle_type in COLOURED_PARTICLE_TYPES:
                    pos += 4  # the type's own u32 colour
            raw = body[start:pos]
        else:
            raise AssertionError(f"unexpected serializer {serializer} in {body.hex()}")
        words.append((index, serializer, raw))
    return words


def particle_list(raw):
    """A PARTICLES payload -> [(particle_type, colour-or-None)]."""
    count, pos = read_varint(raw)
    out = []
    for _ in range(count):
        particle_type, pos = read_varint(raw, pos)
        colour = None
        if particle_type in COLOURED_PARTICLE_TYPES:
            colour = struct.unpack(">I", raw[pos:pos + 4])[0]
            pos += 4
        out.append((particle_type, colour))
    return out


def villager_triple(raw):
    """A VILLAGER_DATA payload -> (type, profession, level)."""
    type_id, pos = read_varint(raw)
    profession, pos = read_varint(raw, pos)
    level, _ = read_varint(raw, pos)
    return type_id, profession, level


def decode_cost_774(body, pos):
    """One `ItemCost`: `[varint item][varint count][predicate]`."""
    item, pos = read_varint(body, pos)
    count, pos = read_varint(body, pos)
    predicate, pos = read_varint(body, pos)
    assert predicate == 0, predicate
    return {"item": item, "count": count}, pos


def decode_merchant_offers_774(body):
    """`merchant_offers` in 1.21.11's own ids.

    26.x's `decode_merchant_offers` decodes the same composition, but its
    `decode_item_stack` rejects 1.21.11's component type ids (a trim is 54
    there, not 58), and an offer's result is a full item stack.
    """
    window, pos = read_varint(body)
    count, pos = read_varint(body, pos)
    offers = []
    for _ in range(count):
        cost_a, pos = decode_cost_774(body, pos)
        result, pos = t1kit.decode_item_stack(body, pos)
        has_b = body[pos]
        pos += 1
        cost_b = None
        if has_b:
            cost_b, pos = decode_cost_774(body, pos)
        out_of_stock = body[pos]
        pos += 1
        uses, max_uses, xp, special_price = struct.unpack(">iiii", body[pos:pos + 16])
        pos += 16
        multiplier = struct.unpack(">f", body[pos:pos + 4])[0]
        pos += 4
        demand = struct.unpack(">i", body[pos:pos + 4])[0]
        pos += 4
        offers.append({"cost_a": cost_a, "cost_b": cost_b, "result": result,
                       "out_of_stock": bool(out_of_stock), "uses": uses,
                       "max_uses": max_uses, "xp": xp, "special_price": special_price,
                       "multiplier": multiplier, "demand": demand})
    level, pos = read_varint(body, pos)
    xp, pos = read_varint(body, pos)
    show_progress = body[pos]
    pos += 1
    can_restock = body[pos]
    pos += 1
    assert pos == len(body), (pos, len(body))
    return {"window": window, "offers": offers, "level": level, "xp": xp,
            "show_progress": bool(show_progress), "can_restock": bool(can_restock)}


def decode_update_mob_effect(body):
    """update_mob_effect -> the five fields, in the release's own order."""
    eid, pos = read_varint(body)
    effect, pos = read_varint(body, pos)
    amplifier, pos = read_varint(body, pos)
    duration, pos = read_varint(body, pos)
    assert pos == len(body) - 1, (pos, len(body))
    return {"eid": eid, "effect": effect, "amplifier": amplifier,
            "duration": duration, "flags": body[pos]}


def decode_set_health(body):
    """set_health -> (health, food, saturation)."""
    health = struct.unpack(">f", body[:4])[0]
    food, pos = read_varint(body, 4)
    saturation = struct.unpack(">f", body[pos:pos + 4])[0]
    return health, food, saturation


def main():
    if len(sys.argv) not in (2, 3):
        print(f"Usage: {sys.argv[0]} /path/to/plusmc [774|775|776]", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1])
    protocol = int(sys.argv[2]) if len(sys.argv) > 2 else 776
    if protocol not in SUPPORTED:
        print(f"unsupported protocol {protocol}: use one of {SUPPORTED}", file=sys.stderr)
        return 1
    t0_case = protocol != 774
    data_root = os.path.realpath(
        os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data", "vanilla"))

    root = tempfile.mkdtemp(prefix=f"plusmc-translated-entity-sync-{protocol}-")
    world = os.path.join(root, "world")
    log_path = os.path.join(root, "server.log")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "2000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "60000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    env["PLUSMC_AUTOSAVE_SECS"] = "0"

    proc = None
    canonical = None
    peer = None
    try:
        proc, port = greeter.start(
            binary, data_root, ["--world", world, "--view-distance", "2"], log_path, env)

        canonical = greeter.Bot(f"Sync{protocol}", port)
        canonical.join()
        time.sleep(1.5)  # let the spawn fall settle

        # The spawn column is air, and a summoned mob falls straight through it
        # (`/mobs list` shows it below the world within a second), so give the
        # summoner a floor first. The ring `/summon` uses is two blocks out, so
        # a 7x7 platform is enough for the mob to land on.
        for dx in range(-3, 4):
            for dz in range(-3, 4):
                canonical.send_chat(f"/setblock ~{dx} ~-1 ~{dz} minecraft:stone")
        greeter.wait_for_chat(canonical, lambda line: line.startswith("No mobs are loaded"),
                              "/mobs", what="platform barrier")
        time.sleep(0.5)  # the summoner lands on its own floor

        greeter.wait_for_chat(canonical, lambda line: line.startswith("Summoned 1 "),
                              "/summon minecraft:cow 1", what="/summon reply")
        time.sleep(1.0)  # the cow lands on the platform
        lines = greeter.wait_for_chat(canonical, lambda line: line.startswith("minecraft:cow#"),
                                      "/mobs list", what="/mobs list reply")
        cow_line = next(line for line in lines if line.startswith("minecraft:cow#"))
        match = MOB_POSITION_RE.search(cow_line)
        assert match, f"/mobs list did not report the cow's position: {cow_line}"
        cow_position = tuple(float(value) for value in match.groups())

        peer = block.Peer(port, protocol, f"ESync{protocol}")
        joined = peer.packets(1.5)
        proxy_eids = [add_entity(body)[0] for pid, body in joined
                      if pid == CANONICAL_ADD_ENTITY]
        assert canonical.entity_id in proxy_eids, (
            f"the join snapshot carried no proxy for the canonical player "
            f"(entity {canonical.entity_id}): {proxy_eids}")

        # A. Mob pairing: stand on the cow's own reported position and let the
        # translated tracker sweep.
        peer.move(cow_position)
        pairing = peer.packets(2.5)
        # The cow may already be inside pairing range when the peer enters play,
        # in which case the join snapshot carries it; either window counts.
        mob_eids = [add_entity(body)[0] for pid, body in pairwise_join(joined, pairing)
                    if pid == CANONICAL_ADD_ENTITY
                    and add_entity(body)[0] != canonical.entity_id]
        assert mob_eids, (
            f"the translated {protocol} peer was paired with no mob: "
            f"{[(pid, body[:16].hex()) for pid, body in pairwise_join(joined, pairing)]}")
        metadata = [(pid, body) for pid, body in pairwise_join(joined, pairing)
                    if pid == (T0_SET_ENTITY_DATA if t0_case else T1_SET_ENTITY_DATA)
                    and read_varint(body)[0] in mob_eids]
        health_index = HEALTH_INDEX if t0_case else T1_HEALTH_INDEX
        assert metadata, f"a {protocol} peer got no mob metadata at all"
        cow = None
        seen_words = []
        for _pid, body in metadata:
            for index, serializer, raw in metadata_words(body):
                seen_words.append((index, serializer))
                if (index == health_index and serializer == FLOAT_SERIALIZER
                        and struct.unpack(">f", raw)[0] == COW_HEALTH):
                    cow = body
        assert cow is not None, (
            f"the cow's health word (index {health_index}, float {COW_HEALTH}) never "
            f"arrived for {protocol}: {[(pid, body.hex()) for pid, body in metadata]}")
        if not t0_case:
            # The canonical slot is the *effect particle list* on this release.
            # A writer that kept 26.3's numbering would put a float there and the
            # client would read 4 payload bytes as a list.
            leaked = [word for word in seen_words if word[0] == HEALTH_INDEX]
            assert not leaked, (
                f"a 1.21.11 peer got the canonical health index {HEALTH_INDEX}: "
                f"{seen_words}")
        print(f"[A] {protocol}: the mob pairing carried the cow's health word at index "
              f"{health_index}", flush=True)

        # A2. Villager `VillagerData`: the same pairing burst, in the release's
        # own index, with both registry ids decoded back out of the payload.
        greeter.wait_for_chat(
            canonical, lambda line: line.startswith("Summoned 1 "),
            "/summon minecraft:villager 1 type=swamp profession=librarian level=2",
            what="/summon villager reply")
        time.sleep(1.0)  # the villager lands on the platform
        lines = greeter.wait_for_chat(
            canonical, lambda line: line.startswith("minecraft:villager#"), "/mobs list",
            what="/mobs list villager reply")
        villager_line = next(line for line in lines if line.startswith("minecraft:villager#"))
        match = MOB_POSITION_RE.search(villager_line)
        assert match, f"/mobs list did not report the villager's position: {villager_line}"
        assert "profession=librarian" in villager_line and "level=2" in villager_line, (
            f"the summoned villager is not the requested swamp librarian level 2: "
            f"{villager_line}")
        villager_eid = int(villager_line.split("#", 1)[1].split(" ", 1)[0])
        villager_position = tuple(float(value) for value in match.groups())
        peer.move(villager_position)
        villager_window = peer.packets(2.5)
        villager_metadata = [(pid, body) for pid, body in villager_window
                             if pid == (T0_SET_ENTITY_DATA if t0_case else T1_SET_ENTITY_DATA)
                             and read_varint(body)[0] == villager_eid]
        villager_index = T0_VILLAGER_DATA_INDEX if t0_case else T1_VILLAGER_DATA_INDEX
        villager_word = None
        seen_villager_words = []
        for _pid, body in villager_metadata:
            for index, serializer, raw in metadata_words(body):
                seen_villager_words.append((index, serializer))
                if index == villager_index and serializer == VILLAGER_DATA_SERIALIZER:
                    villager_word = villager_triple(raw)
        assert villager_word == (SWAMP_TYPE, LIBRARIAN_PROFESSION, SUMMONED_LEVEL), (
            f"the {protocol} peer's villager word at index {villager_index} was "
            f"{villager_word}, not the requested swamp {SWAMP_TYPE}/librarian "
            f"{LIBRARIAN_PROFESSION}/level {SUMMONED_LEVEL}: "
            f"{[(pid, body.hex()) for pid, body in villager_metadata]}")
        if not t0_case:
            # 1.21.11's Villager defines one value and has no finalized word; the
            # canonical index would name a value that release does not have.
            leaked = [word for word in seen_villager_words
                      if word[0] == T0_VILLAGER_DATA_INDEX]
            assert not leaked, (
                f"a 1.21.11 peer got the canonical villager index "
                f"{T0_VILLAGER_DATA_INDEX}: {seen_villager_words}")
        print(f"[A2] {protocol}: the villager's VillagerData is at index {villager_index} "
              f"and decodes to swamp/librarian/2", flush=True)

        # A3. Effect particles: a spider with a Slowness instance carries the
        # particle list `LivingEntity.updateSynchronizedMobEffectParticles`
        # builds, in the release's own index and with its own particle ids.
        # The peer steps out of tracking range first so the spider's pairing —
        # and with it the effect word — happens *after* the hit, which is the
        # boundary this tree has: the burst is the only mob-metadata moment.
        peer.move((cow_position[0] + 60.0, cow_position[1], cow_position[2]))
        time.sleep(1.5)
        greeter.wait_for_chat(canonical, lambda line: line.startswith("Summoned 1 "),
                              "/summon minecraft:spider 1", what="/summon spider reply")
        time.sleep(1.0)  # the spider lands on the platform
        lines = greeter.wait_for_chat(canonical, lambda line: line.startswith("minecraft:spider#"),
                                      "/mobs list", what="/mobs list spider reply")
        spider_line = next(line for line in lines if line.startswith("minecraft:spider#"))
        match = MOB_POSITION_RE.search(spider_line)
        assert match, f"/mobs list did not report the spider's position: {spider_line}"
        spider_eid = int(spider_line.split("#", 1)[1].split(" ", 1)[0])
        spider_position = tuple(float(value) for value in match.groups())
        # Bane of Arthropods is the one path that lands an effect on a mob: its
        # `apply_mob_effect` row gives the struck victim Slowness. The sword has
        # to be in hand for `handle_attack` to read the weapon's enchantments.
        greeter.wait_for_chat(canonical, lambda line: line.startswith("Gave "),
                              f"/give {canonical.name} minecraft:diamond_sword",
                              what="/give reply")
        greeter.wait_for_chat(canonical, lambda line: line.startswith("Applied enchantment "),
                              f"/enchant {canonical.name} minecraft:bane_of_arthropods 5",
                              what="/enchant reply")
        greeter.drain(canonical, 0.3)
        canonical.send(CANONICAL_SB_ATTACK, t0.varint(spider_eid))
        time.sleep(0.5)
        peer.move(spider_position)
        effect_window = peer.packets(2.5)
        spider_metadata = [(pid, body) for pid, body in effect_window
                           if pid == (T0_SET_ENTITY_DATA if t0_case else T1_SET_ENTITY_DATA)
                           and read_varint(body)[0] == spider_eid]
        particles_index = (T0_EFFECT_PARTICLES_INDEX if t0_case
                           else T1_EFFECT_PARTICLES_INDEX)
        ambience_index = T0_EFFECT_AMBIENCE_INDEX if t0_case else T1_EFFECT_AMBIENCE_INDEX
        expected_particle = ENTITY_EFFECT_PARTICLE_776 if t0_case else ENTITY_EFFECT_PARTICLE_774
        effect_word = None
        ambience_word = None
        for _pid, body in spider_metadata:
            for index, serializer, raw in metadata_words(body):
                if index == particles_index and serializer == PARTICLES_SERIALIZER:
                    effect_word = particle_list(raw)
                elif index == ambience_index and serializer == BOOLEAN_SERIALIZER:
                    ambience_word = raw
        assert effect_word == [(expected_particle, SLOWNESS_PARTICLE_COLOUR)], (
            f"the {protocol} peer's effect word at index {particles_index} was "
            f"{effect_word!r}, expected one entity_effect particle "
            f"{expected_particle} tinted {SLOWNESS_PARTICLE_COLOUR:#010x}: "
            f"{[(pid, body.hex()) for pid, body in spider_metadata]}")
        assert ambience_word == b"\x00", (
            f"the {protocol} peer's ambience byte at index {ambience_index} was "
            f"{ambience_word!r}; a visible non-ambient effect is not all-ambient")
        print(f"[A3] {protocol}: the spider's effect particles are at index "
              f"{particles_index} (serializer {PARTICLES_SERIALIZER}) and read back as "
              f"entity_effect {expected_particle} tinted {SLOWNESS_PARTICLE_COLOUR:#010x}",
              flush=True)

        # A5. The use key on 1.21.11's wire: the right-click in air, the consume
        # it starts, and the status bar the result is reported on. 1.21.11's
        # `ServerboundUseItemPacket` is `[varint hand][varint sequence][f32
        # yRot][f32 xRot]` (its own `akf`), and its
        # `ClientboundSetHealthPacket` is `[f32 health][varint food][f32
        # saturation]` (its own `agu`), both read out of that release's server
        # jar. The drink is the starter healing potion: a food-free consumable,
        # so `Player.canEat` does not gate it, and its use remainder (a glass
        # bottle) is what proves the consume ran rather than the stack merely
        # being resynced.
        if not t0_case:
            health_entry = [body for pid, body in joined if pid == T1_SET_HEALTH]
            assert health_entry, (
                "the translated join carried no set_health: "
                f"{[(pid, body[:12].hex()) for pid, body in joined][:24]}")
            health, food, saturation = decode_set_health(health_entry[0])
            assert (health, food, saturation) == (
                HEALTH_DEFAULT, FOOD_DEFAULT, SATURATION_DEFAULT), (
                    health, food, saturation)

            inventory = None
            for pid, body in joined:
                if pid != T1_CONTAINER_SET_CONTENT:
                    continue
                got = t1kit.decode_container(body)
                if got["window"] == 0:
                    inventory = got
            assert inventory is not None, "the player menu never arrived at entry"
            potion = inventory["slots"][PLAYER_MENU_POTION_SLOT]
            assert potion is not None and potion["item"] == POTION_ITEM_774, potion

            def click(state, slot, click_type):
                # `container_click`: [varint window][varint state][u16 slot][u8
                # button][varint click type][varint changed count][changed
                # HashedStacks][carried HashedStack]. `0x00` is the empty
                # carried stack, which every click here has.
                peer.send(T1_SB_CONTAINER_CLICK,
                          t0.varint(0) + t0.varint(state) + struct.pack(">h", slot) +
                          b"\x00" + t0.varint(click_type) + t0.varint(0) + b"\x00")

            def quick_move(slot, state):
                """Shift-click one menu slot; returns the state the menu is in after."""
                for _ in range(3):
                    click(state, slot, 1)
                    reply = peer.packets(1.5)
                    fresh = None
                    for pid, body in reply:
                        if pid != T1_CONTAINER_SET_CONTENT:
                            continue
                        got = t1kit.decode_container(body)
                        if got["window"] == 0:
                            fresh = got
                    if fresh is None:
                        return state + 1  # applied: the revision moved once
                    state = fresh["state"]  # corrected, not applied: try again
                raise AssertionError(f"the quick-move on menu slot {slot} never applied")

            # The hotbar is full, so make room first: the stone in slot 0 goes to
            # the main inventory, then the potion takes the empty hotbar cell.
            state = quick_move(PLAYER_MENU_HOTBAR_SLOT, inventory["state"])
            state = quick_move(PLAYER_MENU_POTION_SLOT, state)
            peer.send(T1_SB_SET_CARRIED_ITEM, struct.pack(">h", 0))
            peer.packets(0.5)
            # `use_item`: main hand, sequence 0, and the look the client reports.
            peer.send(T1_SB_USE_ITEM,
                      t0.varint(0) + t0.varint(0) + struct.pack(">f", 0.0) +
                      struct.pack(">f", 0.0))
            # A potion's `consume_ticks` is 32, i.e. 1.6 s on the 20 Hz use tick,
            # so the bottle is due well inside this window; it is polled rather
            # than timed because a loaded machine stretches the server's own
            # iterations, not the tick the use is counted in.
            deadline = time.time() + 15.0
            used = []
            after = None
            while time.time() < deadline:
                used.extend(peer.packets(1.0))
                for pid, body in used:
                    if pid != T1_CONTAINER_SET_CONTENT:
                        continue
                    got = t1kit.decode_container(body)
                    if got["window"] == 0:
                        after = got
                hand = None if after is None else after["slots"][PLAYER_MENU_HOTBAR_SLOT]
                if hand is not None and hand["item"] == GLASS_BOTTLE_ITEM_774:
                    break
            assert after is not None, (
                "drinking the potion never resynced the player menu: "
                f"{[(pid, body[:12].hex()) for pid, body in used][:24]}")
            hotbar = after["slots"][PLAYER_MENU_HOTBAR_SLOT]
            assert hotbar is not None and hotbar["item"] == GLASS_BOTTLE_ITEM_774 \
                and hotbar["count"] == 1, (hotbar, after["slots"][36:45])
            assert all(slot is None or slot["item"] != POTION_ITEM_774
                       for slot in after["slots"]), after["slots"]
            # The tonic's contents granted night vision, and a granted effect is
            # one update_mob_effect naming this player.
            words = [decode_update_mob_effect(body) for pid, body in used
                     if pid == T1_UPDATE_MOB_EFFECT]
            assert words, (
                "drinking the tonic granted no effect word: "
                f"{[(pid, body[:12].hex()) for pid, body in used][:24]}")
            effect = next((word for word in words
                           if word["effect"] == NIGHT_VISION_EFFECT), None)
            assert effect is not None, words
            assert effect["amplifier"] == 0 and effect["duration"] == STARTER_EFFECT_DURATION, \
                effect
            assert effect["eid"] > 0 and effect["flags"] & 0x01 == 0, effect
            print(f"[A5] {protocol}: the join carried set_health "
                  f"({health}, {food}, {saturation}); the use key drank the "
                  f"potion into {hotbar['count']}x item {hotbar['item']} (the "
                  f"glass bottle) and granted effect {effect['effect']} for "
                  f"{effect['duration']} ticks at amplifier {effect['amplifier']}",
                  flush=True)

        # A4. Trading, on the T1 wire only (T0's merchant path is pinned by
        # `t0-config`): the right-click that opens the merchant, the window's own
        # menu id, the offer codec, a selected trade's derived result, the take
        # and the offer's own use count. 1.21.11's `ServerboundInteractPacket` is
        # `[varint entity][varint ActionType][payload][bool]` with INTERACT (0)
        # carrying only the hand, so the 26.x layout T0 decodes would read the
        # action as a hand and hang up on the rest.
        if not t0_case:
            peer.move(villager_position)
            peer.packets(0.5)
            interact = t0.varint(villager_eid) + t0.varint(0) + t0.varint(0) + b"\x00"
            peer.send(T1_SB_INTERACT, interact)
            window_packets = peer.packets(3.0)
            opens = [body for pid, body in window_packets if pid == T1_OPEN_SCREEN]
            assert opens, (
                f"the villager right-click never opened a screen: "
                f"{[(pid, body[:12].hex()) for pid, body in window_packets][:16]}")
            merchant_window, menu_id, menu_title = t0.decode_open_screen(opens[0])
            assert menu_id == MERCHANT_MENU_ID, (menu_id, menu_title)
            content = None
            for pid, body in window_packets:
                if pid != T1_CONTAINER_SET_CONTENT:
                    continue
                got = t1kit.decode_container(body)
                if got["window"] == merchant_window:
                    content = got
            assert content is not None, "the merchant window never got its contents"
            assert len(content["slots"]) == MERCHANT_MENU_SLOTS, len(content["slots"])
            offers = None
            for pid, body in window_packets:
                if pid != T1_MERCHANT_OFFERS:
                    continue
                got = decode_merchant_offers_774(body)
                if got["window"] == merchant_window:
                    offers = got
            assert offers is not None and offers["offers"], offers
            assert offers["level"] == SUMMONED_LEVEL, offers
            # Pay with what this connection actually holds: the merchant menu's
            # slots 3..38 are the player's own inventory, in the tier's ids.
            available = {}
            for stack in content["slots"][3:]:
                if stack is not None:
                    available[stack["item"]] = available.get(stack["item"], 0) + stack["count"]
            pick = None
            for index, offer in enumerate(offers["offers"]):
                if offer["out_of_stock"] or offer["max_uses"] <= 0:
                    continue
                need = {}
                for cost in (offer["cost_a"], offer["cost_b"]):
                    if cost is not None and cost["item"] != 0:
                        need[cost["item"]] = need.get(cost["item"], 0) + cost["count"]
                if need and all(available.get(item, 0) >= count * offer["max_uses"]
                                for item, count in need.items()):
                    pick = index
                    break
            assert pick is not None, (offers["offers"], available)

            peer.send(T1_SB_SELECT_TRADE, t0.varint(pick))
            peer.packets(1.5)

            def click(window_id, state, slot, button, click_type):
                peer.send(T1_SB_CONTAINER_CLICK,
                          t0.varint(window_id) + t0.varint(state) +
                          struct.pack(">h", slot) + bytes([button & 0xFF]) +
                          t0.varint(click_type) + t0.varint(0) + b"\x00")

            # The selection moved the menu's state id without a new content
            # packet, so this first click is corrected rather than applied — and
            # the correction carries the fresh state the take below names.
            click(merchant_window, content["state"], 0, 0, 0)
            after_select = peer.packets(2.0)
            content = None
            for pid, body in after_select:
                if pid != T1_CONTAINER_SET_CONTENT:
                    continue
                got = t1kit.decode_container(body)
                if got["window"] == merchant_window:
                    content = got
            assert content is not None, (
                f"the selection was never resynced: "
                f"{[(pid, body[:12].hex()) for pid, body in after_select][:16]}")
            assert (content["slots"][0] is not None or content["slots"][1] is not None), \
                content["slots"][:3]
            paid = content["slots"][2]
            expected = offers["offers"][pick]["result"]
            assert paid is not None and paid["item"] == expected["item"] and \
                paid["count"] == expected["count"], (paid, expected)

            # A quick-move off the result slot is the take; the server answers
            # with a full resync of the window (the menu's state moved with it).
            click(merchant_window, content["state"], 2, 0, 1)
            after_take = peer.packets(2.0)
            taken = None
            for pid, body in after_take:
                if pid != T1_CONTAINER_SET_CONTENT:
                    continue
                got = t1kit.decode_container(body)
                if got["window"] == merchant_window:
                    taken = got
            assert taken is not None and taken["slots"][2] is None, (
                None if taken is None else taken["slots"][:3],
                [(pid, body[:16].hex()) for pid, body in after_take][:20])

            peer.send(T1_SB_CONTAINER_CLOSE, t0.varint(merchant_window))
            closed = peer.packets(2.0)
            inventory = None
            for pid, body in closed:
                if pid != T1_CONTAINER_SET_CONTENT:
                    continue
                got = t1kit.decode_container(body)
                if got["window"] == 0:
                    inventory = got
            assert inventory is not None, (
                f"closing the merchant never returned the player menu: "
                f"{[(pid, body[:12].hex()) for pid, body in closed][:16]}")
            assert inventory["cursor"] is None, inventory["cursor"]

            # The offer's own use count is the server's record of the trade, so
            # reopening is what proves the take landed and was not a resync.
            peer.send(T1_SB_INTERACT, interact)
            reopened = peer.packets(3.0)
            second_opens = [body for pid, body in reopened if pid == T1_OPEN_SCREEN]
            assert second_opens, (
                f"the merchant could not be reopened: "
                f"{[(pid, body[:12].hex()) for pid, body in reopened][:16]}")
            second_window, second_menu, _title = t0.decode_open_screen(second_opens[0])
            assert second_menu == MERCHANT_MENU_ID, second_menu
            reused = None
            for pid, body in reopened:
                if pid != T1_MERCHANT_OFFERS:
                    continue
                got = decode_merchant_offers_774(body)
                if got["window"] == second_window:
                    reused = got
            assert reused is not None, "reopening the merchant sent no offers"
            chosen = reused["offers"][pick]
            # The quick-move trade loops until the offer is spent, which is what
            # makes its use count the server's record of how many trades ran.
            assert chosen["uses"] == chosen["max_uses"], chosen
            assert chosen["out_of_stock"], chosen
            peer.send(T1_SB_CONTAINER_CLOSE, t0.varint(second_window))
            peer.packets(1.0)
            print(f"[A4] {protocol}: the villager trade opened menu {menu_id} with "
                  f"{len(offers['offers'])} offers, derived {paid['count']}x item "
                  f"{paid['item']} for the selected trade, and the offer's uses "
                  f"read back as {chosen['uses']}/{chosen['max_uses']} (out of "
                  f"stock)", flush=True)

        # B. Canonical player swings -> the translated peer sees `animate` with
        # the swinger's canonical entity id.
        peer.packets(0.5)
        canonical.send(CANONICAL_SB_PUNCH, t0.varint(0))
        after_swing = peer.packets(2.0)
        animations = [animate(body) for pid, body in after_swing
                      if pid == TRANSLATED_ANIMATE]
        assert animations, (
            f"the translated {protocol} client never saw the canonical swing: "
            f"{[(pid, body[:12].hex()) for pid, body in after_swing][:12]}")
        eid, animation = animations[0]
        assert eid == canonical.entity_id and animation == 0, (
            f"the translated animate named the wrong entity or hand: {animations}")
        print(f"[B] {protocol}: the canonical swing reached the translated peer", flush=True)

        # C. Translated player swings -> the canonical viewer sees `animate`
        # with the proxy entity id it was given for that player.
        greeter.drain(canonical, 0.5)
        peer.send(T0_SB_SWING if t0_case else T1_SB_SWING, t0.varint(0))
        after_translated_swing = greeter.drain(canonical, 2.0)
        seen = [animate(body) for pid, body in after_translated_swing
                if pid == CANONICAL_ANIMATE]
        assert seen, (
            f"the canonical viewer never saw the translated swing: "
            f"{[(pid, body[:12].hex()) for pid, body in after_translated_swing][:12]}")
        eid, animation = seen[0]
        assert eid != canonical.entity_id, (
            f"the translated swing was broadcast as the viewer's own entity: {seen}")
        assert animation == 0, f"the translated swing carried the wrong hand: {seen}"
        print(f"[C] {protocol}: the translated swing reached the canonical viewer", flush=True)
        print(f"[D] {protocol}: entity metadata and animations cross the translated "
              "bridge", flush=True)
    finally:
        if peer is not None:
            peer.close()
        if canonical is not None:
            canonical.close()
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=20)
            except Exception:  # noqa: BLE001 - the assertions above are the report
                proc.kill()
    return 0


def pairwise_join(joined, pairing):
    """The join window and the pairing window as one stream, in order."""
    return list(joined) + list(pairing)


if __name__ == "__main__":
    sys.exit(main())
