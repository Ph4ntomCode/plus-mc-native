#!/usr/bin/env python3
"""Integration test: dropped items and held stacks across the translated bridge.

`docs/PHASE9.md` §5 item 2 named the last entity gap: an item that exists in the
world has to be the *same* item for a canonical player and for a translated
(774 / 775-776) one. Before this slice the two populations were separate on
purpose — a translated break wrote a `LegacyGroundItem` list that only translated
peers read, and a canonical drop went only to canonical players — so a translated
client could not see a canonical player's drop and a canonical player could
neither see nor take a translated client's. There is one item population now
(`g_items`, the canonical one), and every change to it is projected to the
translated peers in that release's own packet ids and item ids.

The scene is fully absolute (`/tp` puts the canonical bot on a floor the test
builds at y=199 around 0,0), so it does not depend on the generated spawn column,
and the drops are dirt: `/setblock ... destroy` and a bare-handed break both drop
it, which keeps the test about visibility rather than about tools.

Four behaviours, each asserted on both sides of the wire:

  A. a canonical drop reaches the translated peer — Add Entity with the tier's
     own item entity type id and the cell's exact position, then Set Entity Data
     carrying count 1 and the tier's own dirt id (55 on 26.x, 28 on 1.21.11);
  B. a translated break's drop reaches the canonical observer — Add Entity type
     72 and Set Entity Data with the canonical dirt id 55, at the block's centre;
  C. the take is visible to both — the translated client walks onto A's drop and
     gets `take_item_entity` plus Remove Entities, while the canonical observer
     gets Remove Entities for the same entity id; the canonical player then
     teleports onto B's drop, gets the canonical `take_item_entity`, and the
     translated peer gets Remove Entities for it;
  D. the held stack is reflected — after B's pickup the canonical observer sees
     Set Equipment for B's proxy with dirt in the main hand, and when the
     canonical player selects a slot holding dirt the translated peer sees Set
     Equipment for the canonical player with the tier's dirt id.

Anything the tree cannot express stays fail-closed: `make_legacy_item_pair` sends
neither the spawn nor the stack data when a release has no item entity or no id for
the stack, rather than inventing one.

Run: translated_item_visibility_test.py /path/to/plusmc [774|776]
"""
import os
import re
import struct
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import plugin_test as greeter  # noqa: E402
import translated_plugin_block_test as block  # noqa: E402
import wire_client  # noqa: E402

HOST = "127.0.0.1"
SUPPORTED = (774, 776)

# Clientbound packet ids. The canonical ones are 26.3's; the translated ones come
# from the generated per-tier tables (`add_entity` is 0x01 everywhere; the rest
# move per release).
CANONICAL_ADD_ENTITY = 0x01
CANONICAL_SET_ENTITY_DATA = 0x65
CANONICAL_REMOVE_ENTITIES = 0x4E
CANONICAL_SET_EQUIPMENT = 0x68
CANONICAL_TAKE_ITEM = 0x7F
CANONICAL_ITEM_TYPE = 72
CANONICAL_SB_SET_CARRIED = 0x36
# `ServerboundMovePlayerPacket` (flying): the packet a vanilla client sends every
# game tick, and the one this server's canonical `Player` ticks on. A bot that
# only teleports itself stops ticking, so a pickup whose delay counts down on
# those ticks never resolves (`tests/plugin_test.py` D18 uses the same packet).
CANONICAL_SB_FLYING = 0x21
CANONICAL_DIRT = 55

# Per tier: translated packet ids, the item entity's translated type id, and the
# release's own id for dirt (kCanonicalItemTo... in the generated registries).
TIER = {
    774: {"set_entity_data": 0x61, "remove_entities": 0x4B, "take_item": 0x7A,
          "set_equipment": 0x64, "item_type": 71, "dirt": 28},
    776: {"set_entity_data": 0x63, "remove_entities": 0x4D, "take_item": 0x7C,
          "set_equipment": 0x66, "item_type": 71, "dirt": 55},
}

# The test's own platform: a 5x5 stone floor at y=199, the canonical bot teleported
# onto it at (0.5, 200, 0.5). Everything below is absolute.
FLOOR_Y = 199
STAND = (0.5, 200.0, 0.5)
SUPPORT = (2, 200, 0)   # the cell A fills with dirt and then destroys
TRANSLATED_TARGET = (1, 201, 2)  # the cell A fills with dirt for B to break; kept
# clear of SUPPORT so the two drops cannot share a pickup box.
# The canonical take is the one step that cannot be bounded by this test's own
# clocks. Its pickup delay is ten *world* ticks (`ItemEntity.pickupDelay`),
# decremented by `tick_world` on the server's loop, while the test counts
# packets; a loaded `ctest -j 4` suite can leave that loop starved for tens of
# seconds and once spent a 90 s deadline on 248 pokes with the drop still there.
# The wait therefore runs on the server's own clock: `--metrics-file` exports the
# tick count once a second, and the take ends it. TAKE_STALL fails a server whose
# count stops moving (a real stall); TAKE_TICKS is the ceiling in that same
# count — 60 s of healthy world time, 120x the ten-tick delay — so a regression
# still fails with a reading rather than waiting for ctest's own timeout.
SLOWDOWN = float(os.environ.get("PLUSMC_TEST_SLOWDOWN", "1") or 1.0)
TAKE_TICKS = 1200
TAKE_STALL = 60.0 * SLOWDOWN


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
    """[varint eid][uuid 16][varint type][f64 x][f64 y][f64 z] -> (eid, type, pos)."""
    eid, pos = read_varint(body)
    pos += 16
    entity_type, pos = read_varint(body, pos)
    x, y, z = struct.unpack(">ddd", body[pos:pos + 24])
    return eid, entity_type, (x, y, z)


def entity_data(body):
    """set_entity_data -> (eid, [(index, serializer, count, item)])."""
    eid, pos = read_varint(body)
    words = []
    while pos < len(body) and body[pos] != 0xFF:
        index = body[pos]
        pos += 1
        serializer, pos = read_varint(body, pos)
        if serializer == 7:  # ITEM_STACK: varint count (0 = empty), item, patch
            count, pos = read_varint(body, pos)
            item, pos = read_varint(body, pos)
            added, pos = read_varint(body, pos)
            removed, pos = read_varint(body, pos)
            assert added == 0 and removed == 0, f"unexpected component patch in {body.hex()}"
            words.append((index, serializer, count, item))
        else:
            raise AssertionError(f"unexpected serializer {serializer} in {body.hex()}")
    return eid, words


def item_word(body):
    """The single ITEM_STACK word of a drop's set_entity_data."""
    _eid, words = entity_data(body)
    stacks = [word for word in words if word[1] == 7]
    assert len(stacks) == 1, f"expected one item stack word, got {words} in {body.hex()}"
    return stacks[0][2], stacks[0][3]


def main_hand_item(body):
    """set_equipment -> (eid, main-hand item id or 0)."""
    eid, pos = read_varint(body)
    item = 0
    while pos < len(body):
        slot = body[pos]
        pos += 1
        # `write_item_stack` writes count 0 for an empty slot and nothing else.
        count, pos = read_varint(body, pos)
        entry = 0
        if count > 0:
            entry, pos = read_varint(body, pos)
            added, pos = read_varint(body, pos)
            removed, pos = read_varint(body, pos)
            assert added == 0 and removed == 0, f"unexpected equipment patch in {body.hex()}"
        if (slot & 0x7F) == 0:
            item = entry if count > 0 else 0
        if not slot & 0x80:
            break
    return eid, item


def setblock(bot, cell, block_name, mode=""):
    command = f"/setblock {cell[0]} {cell[1]} {cell[2]} {block_name}"
    if mode:
        command += f" {mode}"
    greeter.wait_for_chat(bot, lambda line: line.startswith("Changed the block"), command,
                          what=command)


def main():
    if len(sys.argv) not in (2, 3):
        print(f"Usage: {sys.argv[0]} /path/to/plusmc [774|776]", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1])
    protocol = int(sys.argv[2]) if len(sys.argv) > 2 else 776
    if protocol not in SUPPORTED:
        print(f"unsupported protocol {protocol}: use one of {SUPPORTED}", file=sys.stderr)
        return 1
    tier = TIER[protocol]
    data_root = os.path.realpath(
        os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data", "vanilla"))

    root = tempfile.mkdtemp(prefix=f"plusmc-translated-item-{protocol}-")
    world = os.path.join(root, "world")
    log_path = os.path.join(root, "server.log")
    metrics_path = os.path.join(root, "metrics.jsonl")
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
            binary, data_root,
            ["--world", world, "--view-distance", "2", "--metrics-file", metrics_path],
            log_path, env)

        canonical = greeter.Bot(f"Item{protocol}", port)
        canonical.join()
        greeter.wait_for_chat(canonical, lambda line: line.startswith("Teleported"),
                              f"/tp {STAND[0]} {STAND[1]} {STAND[2]}", what="/tp reply")
        for dx in range(-2, 3):
            for dz in range(-2, 3):
                setblock(canonical, (dx, FLOOR_Y, dz), "minecraft:stone")

        peer = block.Peer(port, protocol, f"ItemPeer{protocol}")
        # A translated session has no position of its own until it moves, and every
        # reach check reads it.
        peer.move(STAND)
        peer.carried(0)
        time.sleep(0.3)
        peer.packets(0.5)
        greeter.drain(canonical, 0.3)

        # A. A canonical drop reaches the translated peer.
        setblock(canonical, SUPPORT, "minecraft:dirt")
        setblock(canonical, SUPPORT, "minecraft:dirt", "destroy")
        drop_x, drop_y, drop_z = SUPPORT[0] + 0.5, SUPPORT[1] + 0.5, SUPPORT[2] + 0.5
        translated_drop = None
        for pid, body in peer.packets(2.5):
            if pid == CANONICAL_ADD_ENTITY:
                eid, entity_type, position = add_entity(body)
                if entity_type == tier["item_type"] and position == (drop_x, drop_y, drop_z):
                    translated_drop = eid
                    continue
            if pid == tier["set_entity_data"] and translated_drop is not None:
                eid, words = entity_data(body)
                if eid != translated_drop:
                    continue
                count, item = item_word(body)
                assert (count, item) == (1, tier["dirt"]), (
                    f"the canonical drop reached the translated peer as count {count} item "
                    f"{item}, expected count 1 item {tier['dirt']} ({body.hex()})")
                print(f"[A] {protocol}: the canonical drop reached the translated peer "
                      f"(type {tier['item_type']}, item {item}, entity {translated_drop})",
                      flush=True)
                break
        else:  # no break
            translated_drop = None
        assert translated_drop is not None, (
            f"the canonical drop never reached the translated {protocol} peer: "
            f"{[(pid, body[:24].hex()) for pid, body in peer.packets(0.1)]}")

        # B. A translated break's drop reaches the canonical observer.
        setblock(canonical, TRANSLATED_TARGET, "minecraft:dirt")
        greeter.drain(canonical, 0.3)
        peer.dig(TRANSLATED_TARGET, 7)
        target_x = TRANSLATED_TARGET[0] + 0.5
        target_y = TRANSLATED_TARGET[1] + 0.5
        target_z = TRANSLATED_TARGET[2] + 0.5
        canonical_drop = None
        pair = []
        for pid, body in greeter.drain(canonical, 2.5):
            pair.append((pid, body))
            if pid == CANONICAL_ADD_ENTITY:
                eid, entity_type, position = add_entity(body)
                if entity_type == CANONICAL_ITEM_TYPE and position == (target_x, target_y, target_z):
                    canonical_drop = eid
            if pid == CANONICAL_SET_ENTITY_DATA and canonical_drop is not None:
                eid, _words = entity_data(body)
                if eid != canonical_drop:
                    continue
                count, item = item_word(body)
                assert (count, item) == (1, CANONICAL_DIRT), (
                    f"the translated break's drop reached the canonical observer as count "
                    f"{count} item {item}, expected count 1 item {CANONICAL_DIRT} "
                    f"({body.hex()})")
                print(f"[B] {protocol}: the translated break's drop reached the canonical "
                      f"observer (type {CANONICAL_ITEM_TYPE}, item {item}, "
                      f"entity {canonical_drop})", flush=True)
                break
        assert canonical_drop is not None, (
            "the translated break's drop never reached the canonical observer: "
            f"{[(pid, body[:24].hex()) for pid, body in pair]}")

        # C1. The translated client takes A's drop; both sides see it gone.
        greeter.drain(canonical, 0.2)
        taken = None
        for _ in range(14):
            peer.move((drop_x, drop_y - 0.5, drop_z))
            time.sleep(0.25)
            packets = peer.packets(0.1)
            if any(pid == tier["take_item"] for pid, _body in packets):
                taken = packets
                break
        assert taken is not None, (
            f"the translated {protocol} client never took the canonical drop")
        amounts = []
        removed_ids = set()
        taken_ids = []
        for pid, body in taken:
            if pid == tier["take_item"]:
                eid, pos = read_varint(body)
                _player, pos = read_varint(body, pos)
                amount, _ = read_varint(body, pos)
                taken_ids.append(eid)
                # The whole window's ids are in the message: a second take here
                # is a different finding from the wrong entity being taken.
                assert eid == translated_drop, (eid, translated_drop, taken_ids)
                amounts.append(amount)
            if pid == tier["remove_entities"]:
                count, pos = read_varint(body)
                for _ in range(count):
                    eid, pos = read_varint(body, pos)
                    removed_ids.add(eid)
        assert amounts and amounts[0] == 1, f"the take carried {amounts} of one drop"
        assert translated_drop in removed_ids, (
            f"the taken drop was not removed for the translated peer: {removed_ids}")
        canonical_removals = set()
        for pid, body in greeter.drain(canonical, 1.5):
            if pid != CANONICAL_REMOVE_ENTITIES:
                continue
            count, pos = read_varint(body)
            for _ in range(count):
                eid, pos = read_varint(body, pos)
                canonical_removals.add(eid)
        assert translated_drop in canonical_removals, (
            "the canonical viewer was never told the translated client took that drop: "
            f"{canonical_removals}")
        print(f"[C1] {protocol}: the translated take removed the drop for both populations",
              flush=True)

        # C2. The canonical player takes B's drop; the translated peer sees it gone.
        # The take is resolved on the canonical client's own packet clock, and the
        # teleport that brings it into reach is one of those packets: the take can
        # arrive in the same window as the reply. So this wait is the only reader
        # from here on — a `wait_for_chat` for the reply drained that window first
        # and threw the take away with it, which made the outcome depend on whether
        # the reply or the pickup won the race. The reply is read here instead and
        # only used to say what the server thought the position was on failure.
        canonical_take = None
        teleported_to = None
        # Neither a wall-clock deadline nor a packet count: 32 pokes was eight
        # wall-clock seconds, which a loaded suite can spend without the world
        # tick running enough pickups. The pickup delay runs on the world clock,
        # so the wait is over that clock (the metrics export's tick count), and
        # the pokes below are only what drains the queue once the delay expires.
        # A stall — the count not moving — is the failure; more world ticks just
        # mean the machine is busier.
        started = time.monotonic()
        clock = wire_client.TickClock(metrics_path, TAKE_STALL)
        attempt = 0
        while canonical_take is None:
            attempt += 1
            # A vanilla client ticks by sending a packet every game tick, and the
            # canonical pickup's delay counts down on those ticks: a bot that
            # stood still after the teleport queues the take and never resolves
            # it. The flying packet is that tick (four per second here — enough
            # for the ten-tick delay in 2.5 s without flooding the server), and
            # the re-teleport every fourth attempt only re-asserts the position
            # in case an earlier placement was nudged by the collision push.
            canonical.send(CANONICAL_SB_FLYING, bytes([1]))
            if attempt % 4 == 1:
                canonical.send_chat(f"/tp {target_x} {target_y - 1.5} {target_z}")
            time.sleep(0.25)
            packets = greeter.drain(canonical, 0.1)
            for line in greeter.chats(packets):
                if line.startswith("Teleported"):
                    teleported_to = line
            for pid, body in packets:
                if pid != CANONICAL_TAKE_ITEM:
                    continue
                eid, pos = read_varint(body)
                if eid == canonical_drop:
                    canonical_take = body
            if canonical_take is not None:
                break
            clock.sample()
            if clock.elapsed >= TAKE_TICKS:
                raise AssertionError(
                    f"the canonical player never took the translated drop in "
                    f"{clock.elapsed} world ticks ({attempt} pokes over "
                    f"{time.monotonic() - started:.1f} s; the server said "
                    f"{teleported_to!r}): "
                    f"{[(pid, body[:20].hex()) for pid, body in packets]}, "
                    f"entity {canonical_drop}")
            if clock.stalled():
                raise AssertionError(
                    f"the server's world clock stopped for {TAKE_STALL:g} s while "
                    f"the canonical player waited to take the translated drop "
                    f"({attempt} pokes, last tick count {clock.latest}), "
                    f"entity {canonical_drop}")
        _eid, pos = read_varint(canonical_take)
        _player, pos = read_varint(canonical_take, pos)
        amount, _ = read_varint(canonical_take, pos)
        assert amount == 1, f"the canonical take carried {amount} of one drop"
        translated_removals = set()
        for pid, body in peer.packets(2.0):
            if pid != tier["remove_entities"]:
                continue
            count, pos = read_varint(body)
            for _ in range(count):
                eid, pos = read_varint(body, pos)
                translated_removals.add(eid)
        assert canonical_drop in translated_removals, (
            "the translated peer was never told the canonical player took that drop: "
            f"{translated_removals}")
        print(f"[C2] {protocol}: the canonical take removed the drop for both populations",
              flush=True)

        # D. Held stacks. B picked dirt up, so A's proxy view of B must show it; and
        # when A selects a dirty hotbar slot, B must see it in that tier's id.
        # The picked-up dirt lands in whichever inventory slot was free, so the peer
        # selects each hotbar slot in turn; the canonical observer must be told when
        # one of them holds the dirt.
        greeter.drain(canonical, 0.3)
        proxy_item = None
        for slot in range(9):
            peer.carried(slot)
            time.sleep(0.3)
            for pid, body in greeter.drain(canonical, 0.4):
                if pid != CANONICAL_SET_EQUIPMENT:
                    continue
                eid, item = main_hand_item(body)
                if item == CANONICAL_DIRT:
                    proxy_item = eid
            if proxy_item is not None:
                break
        assert proxy_item is not None, (
            "the canonical observer never saw the picked-up dirt in the translated "
            "peer's main hand")
        print(f"[D1] {protocol}: the translated peer's held stack reached the canonical "
              f"observer", flush=True)

        greeter.wait_for_chat(canonical, lambda line: line.startswith("Gave"),
                              f"/give {canonical.name} minecraft:dirt 1", what="/give reply")
        seen_hand = False
        for slot in range(9):
            canonical.send(CANONICAL_SB_SET_CARRIED, struct.pack(">H", slot))
            time.sleep(0.3)
            for pid, body in peer.packets(0.4):
                if pid != tier["set_equipment"]:
                    continue
                _eid, item = main_hand_item(body)
                if item == tier["dirt"]:
                    seen_hand = True
        assert seen_hand, (
            f"the translated {protocol} peer never saw the canonical player hold dirt "
            f"(item {tier['dirt']})")
        print(f"[D2] {protocol}: the canonical held stack reached the translated peer "
              f"(item {tier['dirt']})", flush=True)
        print(f"[E] {protocol}: items are the same objects for both populations", flush=True)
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


if __name__ == "__main__":
    sys.exit(main())
