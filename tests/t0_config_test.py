#!/usr/bin/env python3
"""26.1/26.2 (protocol 775/776) login, configuration and translated play entry.

Both releases share the 775/776 packet-id table but differ in two wire shapes:
26.1.2 Login Success has no session id and Join Game ends at the secure-chat
byte, while 26.2 appends the session id and the authentication flag.  Each
client gets its own captured configuration registry set and Update Tags body.
Every chunk is decoded and checked for non-air terrain whose block and biome ids
belong to that release's registries. The play phase checks the translated
inventory, block placement/breaking, item-entity spawn/metadata and pickup.

Usage: t0_config_test.py /path/to/plusmc
"""
import os
import pathlib
import re
import socket
import struct
import subprocess
import sys
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "tools"))
import chunk_decode  # noqa: E402
import wire_client  # noqa: E402
from nbt_component import chat_text, rd_nbt_component  # noqa: E402

BIN = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None
HOST = "127.0.0.1"

LOGIN_SUCCESS = 0x02
SET_COMPRESSION = 0x03
CONFIG_BRAND = 0x01
CONFIG_FINISH = 0x03
CONFIG_REGISTRY = 0x07
CONFIG_FEATURE_FLAGS = 0x0C
CONFIG_TAGS = 0x0D
CONFIG_KNOWN_PACKS = 0x0E
PLAY_DISCONNECT = 0x20
PLAY_JOIN = 0x31
PLAY_GAME_EVENT = 0x26
PLAY_CHUNK = 0x2D
PLAY_BATCH_START = 0x0C
PLAY_BATCH_FINISHED = 0x0B
PLAY_POSITION = 0x48
PLAY_KEEPALIVE = 0x2C
PLAY_SYSTEM_CHAT = 0x79
PLAY_MOVE_POS = 0x1E
PLAY_CHAT = 0x09
PLAY_CONTAINER_SET_CONTENT = 0x12
PLAY_BLOCK_ACK = 0x04
PLAY_BLOCK_UPDATE = 0x08
PLAY_ADD_ENTITY = 0x01
PLAY_SET_ENTITY_DATA = 0x63
PLAY_REMOVE_ENTITIES = 0x4D
PLAY_TAKE_ITEM = 0x7C
PLAY_SET_CARRIED = 0x35
PLAY_USE_ITEM_ON = 0x42
PLAY_PLAYER_ACTION = 0x29

# Target-release data component ids. Damage, enchantments and the opaque
# enchantment_glint_override kept their 26.3 ids; potion_contents and trim moved
# down by two.
COMPONENT_DAMAGE = 3
COMPONENT_ENCHANTMENTS = 13
COMPONENT_ENCHANTMENT_GLINT_OVERRIDE = 21
COMPONENT_POTION_CONTENTS = 51
COMPONENT_TRIM = 56

DATA_ROOT = pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla"
CASES = [
    {
        "protocol": 775,
        "name": "T0Cap261",
        "pack": "26.1",
        "packs": ["26.1", "26.1.1", "26.1.2"],
        "registries": 28,
        "biomes": 65,
        "block_max": 29872,
        "item_max": 1505,
        "entity_max": 156,
        "item_entity": 71,
        "join_tail": b"\x00",
    },
    {
        "protocol": 775,
        "name": "T0Cap2611",
        "pack": "26.1.1",
        "packs": ["26.1", "26.1.1", "26.1.2"],
        "registries": 28,
        "biomes": 65,
        "block_max": 29872,
        "item_max": 1505,
        "entity_max": 156,
        "item_entity": 71,
        "join_tail": b"\x00",
    },
    {
        "protocol": 775,
        "name": "T0Cap2612",
        "pack": "26.1.2",
        "packs": ["26.1", "26.1.1", "26.1.2"],
        "registries": 28,
        "biomes": 65,
        "block_max": 29872,
        "item_max": 1505,
        "entity_max": 156,
        "item_entity": 71,
        "join_tail": b"\x00",
    },
    {
        "protocol": 776,
        "name": "T0Cap262",
        "pack": "26.2",
        "packs": ["26.2"],
        "registries": 29,
        "biomes": 66,
        "block_max": 32365,
        "item_max": 1536,
        "entity_max": 157,
        "item_entity": 71,
        "join_tail": b"\x00\x00",
    },
]


def varint(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            b |= 0x80
        out.append(b)
        if not n:
            return bytes(out)


def rd_varint(b: bytes, i: int = 0):
    value = 0
    for k in range(5):
        byte = b[i]
        i += 1
        value |= (byte & 0x7F) << (7 * k)
        if not (byte & 0x80):
            return value, i
    raise ValueError("bad varint")


def rd_u32(b: bytes, i: int = 0):
    return struct.unpack(">I", b[i:i + 4])[0], i + 4


def rd_string(b: bytes, i: int = 0):
    n, i = rd_varint(b, i)
    return b[i:i + n].decode(), i + n


def recvn(sock, n: int) -> bytes:
    out = b""
    while len(out) < n:
        chunk = sock.recv(n - len(out))
        if not chunk:
            raise EOFError(f"unexpected EOF (wanted {n}, got {len(out)})")
        out += chunk
    return out


def read_varint_sock(sock):
    out = bytearray()
    while True:
        c = recvn(sock, 1)
        out += c
        if not c[0] & 0x80:
            return bytes(out), len(out)


def frame(payload: bytes, threshold: int) -> bytes:
    if threshold < 0:
        return varint(len(payload)) + payload
    if len(payload) < threshold:
        body = varint(0) + payload
    else:
        body = varint(len(payload)) + zlib.compress(payload)
    return varint(len(body)) + body


def read_packet(sock, threshold: int):
    raw, n = read_varint_sock(sock)
    length, _ = rd_varint(raw)
    if threshold < 0:
        data = recvn(sock, length)
    else:
        dlen_raw, dn = read_varint_sock(sock)
        dlen, _ = rd_varint(dlen_raw)
        data = recvn(sock, length - dn)
        if dlen:
            data = zlib.decompress(data)
    pid, off = rd_varint(data)
    return pid, data[off:]


def send(sock, threshold: int, pid: int, body: bytes = b""):
    sock.sendall(frame(varint(pid) + body, threshold))


def wait_listening(proc: subprocess.Popen, timeout: float = 60) -> int:
    # Startup opens the world before it binds, so a loaded full-suite run can
    # take longer than 15 s to reach the listening line (the other join tests
    # allow 60 s for the same reason).
    assert proc.stdout is not None
    deadline = time.time() + timeout
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            if proc.poll() is not None:
                raise AssertionError("plusmc exited before listening")
            continue
        match = re.search(rb"listening on [\d.]+:(\d+)", line)
        if match:
            return int(match.group(1))
    raise AssertionError("plusmc did not report a listening port in time")


def parse_join(body: bytes):
    i = 0
    entity_id = struct.unpack(">i", body[i:i + 4])[0]
    i += 4
    hardcore = body[i]
    i += 1
    dim_count, i = rd_varint(body, i)
    dimensions = []
    for _ in range(dim_count):
        dimension, i = rd_string(body, i)
        dimensions.append(dimension)
    max_players, i = rd_varint(body, i)
    view_distance, i = rd_varint(body, i)
    simulation_distance, i = rd_varint(body, i)
    reduced_debug, respawn_screen, limited_crafting = body[i], body[i + 1], body[i + 2]
    i += 3
    dim_type, i = rd_varint(body, i)
    dimension, i = rd_string(body, i)
    hashed_seed = struct.unpack(">q", body[i:i + 8])[0]
    i += 8
    gamemode, previous_gamemode, is_debug, is_flat, has_death = body[i:i + 5]
    i += 5
    portal_cooldown, i = rd_varint(body, i)
    sea_level, i = rd_varint(body, i)
    tail = body[i:]
    return {
        "entity_id": entity_id,
        "hardcore": hardcore,
        "dimensions": dimensions,
        "max_players": max_players,
        "view_distance": view_distance,
        "simulation_distance": simulation_distance,
        "reduced_debug": reduced_debug,
        "respawn_screen": respawn_screen,
        "limited_crafting": limited_crafting,
        "dim_type": dim_type,
        "dimension": dimension,
        "hashed_seed": hashed_seed,
        "gamemode": gamemode,
        "previous_gamemode": previous_gamemode,
        "is_debug": is_debug,
        "is_flat": is_flat,
        "has_death": has_death,
        "portal_cooldown": portal_cooldown,
        "sea_level": sea_level,
        "tail": tail,
    }


def pack_block_pos(x: int, y: int, z: int) -> int:
    return (((x & 0x3FFFFFF) << 38) | ((z & 0x3FFFFFF) << 12) | (y & 0xFFF)) & 0xFFFFFFFFFFFFFFFF


def decode_effect_details(body: bytes, i: int):
    amplifier, i = rd_varint(body, i)
    duration, i = rd_varint(body, i)
    ambient, i = body[i], i + 1
    visible, i = body[i], i + 1
    show_icon, i = body[i], i + 1
    has_hidden, i = body[i], i + 1
    hidden = None
    if has_hidden:
        hidden, i = decode_effect_details(body, i)
    return {
        "amplifier": amplifier,
        "duration": duration,
        "ambient": bool(ambient),
        "visible": bool(visible),
        "show_icon": bool(show_icon),
        "hidden": hidden,
    }, i


def decode_effect_instance(body: bytes, i: int):
    effect, i = rd_varint(body, i)
    details, i = decode_effect_details(body, i)
    return {"effect": effect, **details}, i


def decode_potion_contents(body: bytes, i: int):
    has_potion, i = body[i], i + 1
    potion = None
    if has_potion:
        potion, i = rd_varint(body, i)
    has_color, i = body[i], i + 1
    color = None
    if has_color:
        color, i = rd_u32(body, i)
    count, i = rd_varint(body, i)
    effects = []
    for _ in range(count):
        effect, i = decode_effect_instance(body, i)
        effects.append(effect)
    has_name, i = body[i], i + 1
    name = None
    if has_name:
        name, i = rd_string(body, i)
    return {"potion": potion, "color": color, "effects": effects, "name": name}, i


def decode_item_stack(body: bytes, i: int):
    count, i = rd_varint(body, i)
    if count == 0:
        return None, i
    item, i = rd_varint(body, i)
    added, i = rd_varint(body, i)
    removed, i = rd_varint(body, i)
    assert removed == 0, removed
    components = []
    for _ in range(added):
        component_id, i = rd_varint(body, i)
        if component_id == COMPONENT_DAMAGE:
            value, i = rd_varint(body, i)
            components.append({"type": "damage", "value": value})
        elif component_id == COMPONENT_ENCHANTMENTS:
            entries, i = rd_varint(body, i)
            enchants = []
            for _ in range(entries):
                enchantment, i = rd_varint(body, i)
                level, i = rd_varint(body, i)
                enchants.append((enchantment, level))
            components.append({"type": "enchantments", "entries": enchants})
        elif component_id == COMPONENT_POTION_CONTENTS:
            contents, i = decode_potion_contents(body, i)
            components.append({"type": "potion_contents", **contents})
        elif component_id == COMPONENT_TRIM:
            material, i = rd_varint(body, i)
            pattern, i = rd_varint(body, i)
            components.append({"type": "trim", "material": material - 1,
                               "pattern": pattern - 1})
        elif component_id == COMPONENT_ENCHANTMENT_GLINT_OVERRIDE:
            value = body[i]
            i += 1
            components.append({"type": "enchantment_glint_override",
                               "value": bool(value)})
        else:
            raise AssertionError(f"unexpected translated component id {component_id}")
    return {"item": item, "count": count, "components": components}, i


def decode_container(body: bytes):
    window, i = rd_varint(body)
    state, i = rd_varint(body, i)
    count, i = rd_varint(body, i)
    slots = []
    for _ in range(count):
        stack, i = decode_item_stack(body, i)
        slots.append(stack)
    cursor, i = decode_item_stack(body, i)
    assert i == len(body), (i, len(body))
    return {"window": window, "state": state, "slots": slots, "cursor": cursor}


def decode_block_update(body: bytes):
    raw = struct.unpack(">q", body[:8])[0]
    state, i = rd_varint(body, 8)
    assert i == len(body), (i, len(body))
    x = raw >> 38
    if x >= 0x2000000:
        x -= 0x4000000
    z = (raw >> 12) & 0x3FFFFFF
    if z >= 0x2000000:
        z -= 0x4000000
    y = raw & 0xFFF
    if y >= 0x800:
        y -= 0x1000
    return x, y, z, state


def decode_add_entity(body: bytes):
    entity_id, i = rd_varint(body)
    assert i + 16 <= len(body), len(body)
    i += 16
    entity_type, i = rd_varint(body, i)
    return entity_id, entity_type


def run_client(port: int, protocol: int, case: dict):
    name = case["name"]
    sock = wire_client.transport(HOST, port, timeout=10)
    sock.settimeout(10)
    threshold = -1
    try:
        handshake = (varint(0) + varint(protocol) + varint(len(HOST)) + HOST.encode() +
                     struct.pack(">H", port) + varint(2))
        sock.sendall(frame(handshake, -1))
        send(sock, -1, 0x00, varint(len(name)) + name.encode() + b"\x00" * 16)

        while True:
            pid, body = read_packet(sock, threshold)
            if pid == SET_COMPRESSION:
                threshold, _ = rd_varint(body)
                assert threshold >= 0
            elif pid == LOGIN_SUCCESS:
                break
            else:
                raise AssertionError(f"{protocol}: unexpected login packet 0x{pid:02x}")

        expected = 16 + 1 + len(name) + 1 + (16 if protocol == 776 else 0)
        assert len(body) == expected, (
            f"{protocol}: Login Success has {len(body)} bytes, expected {expected}")
        got_name, i = rd_string(body, 16)
        props, i = rd_varint(body, i)
        assert got_name == name and props == 0
        if protocol == 776:
            assert i + 16 == len(body), f"26.2 session id missing: {i}/{len(body)}"
            i += 16
        assert i == len(body), f"{protocol}: login success trailing bytes"
        send(sock, threshold, 0x03)

        registries = 0
        tags = 0
        brand = feature_flags = known_packs = False
        while True:
            pid, body = read_packet(sock, threshold)
            if pid == CONFIG_BRAND:
                channel, i = rd_string(body)
                value, i = rd_string(body, i)
                assert channel == "minecraft:brand" and value and i == len(body)
                brand = True
            elif pid == CONFIG_FEATURE_FLAGS:
                count, i = rd_varint(body)
                flags = []
                for _ in range(count):
                    flag, i = rd_string(body, i)
                    flags.append(flag)
                assert "minecraft:vanilla" in flags and i == len(body), flags
                feature_flags = True
            elif pid == CONFIG_KNOWN_PACKS:
                count, i = rd_varint(body)
                packs = []
                for _ in range(count):
                    ns, i = rd_string(body, i)
                    pack, i = rd_string(body, i)
                    version, i = rd_string(body, i)
                    packs.append((ns, pack, version))
                expected = [("minecraft", "core", v) for v in case["packs"]]
                assert packs == expected, f"server advertised {packs}, expected {expected}"
                assert i == len(body)
                selected = ("minecraft", "core", case["pack"])
                out = varint(1)
                for text in selected:
                    out += varint(len(text)) + text.encode()
                send(sock, threshold, 0x07, out)
                known_packs = True
            elif pid == CONFIG_REGISTRY:
                rid, i = rd_string(body)
                count, i = rd_varint(body, i)
                for _ in range(count):
                    _, i = rd_string(body, i)
                    assert body[i] == 0, f"{rid}: unexpected NBT"
                    i += 1
                assert i == len(body), f"{rid}: trailing bytes"
                registries += 1
            elif pid == CONFIG_TAGS:
                expected = (DATA_ROOT / case["pack"] / "clientconfig" / "tags.bin").read_bytes()
                assert body == expected, (
                    f"{case['pack']}: got the wrong tags payload "
                    f"({len(body)} bytes, expected {len(expected)})")
                tags = len(body)
            elif pid == CONFIG_FINISH:
                send(sock, threshold, 0x03)
                break
            else:
                raise AssertionError(f"{protocol}: unexpected config packet 0x{pid:02x}")

        assert brand and feature_flags and known_packs, (brand, feature_flags, known_packs)
        assert registries == case["registries"], (
            f"{protocol}: {registries} registries, expected {case['registries']}")
        assert tags > 30000, f"{protocol}: tags payload is only {tags} bytes"

        pid, body = read_packet(sock, threshold)
        assert pid == PLAY_JOIN, f"{protocol}: expected Join Game 0x31, got 0x{pid:02x}"
        join_bytes = len(body)
        join = parse_join(body)
        assert join["tail"] == case["join_tail"], (
            f"{protocol}: Join Game tail {join['tail'].hex()}, expected {case['join_tail'].hex()}")
        assert join["entity_id"] > 0 and join["hardcore"] == 0
        assert join["dimensions"] == [
            "minecraft:overworld", "minecraft:the_nether", "minecraft:the_end"]
        assert join["dimension"] == "minecraft:overworld" and join["view_distance"] == 2
        assert join["sea_level"] == 63
        assert join["previous_gamemode"] == 0xFF and join["has_death"] == 0

        chunks = set()
        non_air_sections = 0
        saw_event = saw_position = saw_batch_start = False
        batch_count = -1
        while True:
            pid, body = read_packet(sock, threshold)
            if pid == PLAY_GAME_EVENT:
                assert len(body) == 5 and body[0] == 13, body.hex()
                saw_event = True
            elif pid == PLAY_POSITION:
                saw_position = True
            elif pid == PLAY_BATCH_START:
                saw_batch_start = True
            elif pid == PLAY_CHUNK:
                x, z = struct.unpack(">ii", body[:8])
                chunks.add((x, z))
                decoded = chunk_decode.decode(body)
                assert len(decoded["sections"]) == 24, len(decoded["sections"])
                for section in decoded["sections"]:
                    if section["non_air"]:
                        non_air_sections += 1
                    if section["states_bits"] == 0:
                        assert section["states"][0] <= case["block_max"], section
                    elif section["states_bits"] <= 8:
                        assert all(v <= case["block_max"] for v in section["states"]), section
                    if section["biomes_bits"] == 0:
                        assert section["biomes"][0] < case["biomes"], section
                    elif section["biomes_bits"] <= 3:
                        assert all(v < case["biomes"] for v in section["biomes"]), section
            elif pid == PLAY_BATCH_FINISHED:
                batch_count, _ = rd_varint(body)
                break
            elif pid == PLAY_KEEPALIVE:
                pass
            elif pid == PLAY_DISCONNECT:
                reason, _ = rd_nbt_component(body)
                raise AssertionError(f"{protocol}: play entry disconnected: {reason}")
        side = 2 * join["view_distance"] + 1
        assert saw_event and saw_position and saw_batch_start
        assert batch_count == side * side == len(chunks), (batch_count, side, len(chunks))
        assert non_air_sections > 0, "translated chunks are still all air"

        # The translated connection must receive a real player menu, not an
        # empty placeholder. Slot 36 is the first hotbar slot (menu order), and
        # the starter inventory deliberately puts a full stone stack there.
        inventory = None
        while inventory is None:
            pid, body = read_packet(sock, threshold)
            if pid == PLAY_CONTAINER_SET_CONTENT:
                inventory = decode_container(body)
            elif pid in (PLAY_KEEPALIVE, PLAY_ADD_ENTITY, PLAY_SET_ENTITY_DATA):
                pass
            elif pid == PLAY_DISCONNECT:
                reason, _ = rd_nbt_component(body)
                raise AssertionError(f"{protocol}: inventory disconnected: {reason}")
        assert inventory["window"] == 0 and inventory["state"] >= 1
        assert len(inventory["slots"]) == 46, len(inventory["slots"])
        assert inventory["cursor"] is None
        assert inventory["slots"][36] is not None, inventory["slots"]
        stone = inventory["slots"][36]
        stone_id, stone_count = stone["item"], stone["count"]
        assert stone_id <= case["item_max"], (stone_id, case["item_max"])
        assert stone_count == 64, (stone_id, stone_count)
        assert all(stack is None or stack["item"] <= case["item_max"]
                   for stack in inventory["slots"])

        # The five component-bearing starter stacks must arrive with target
        # component ids and re-mapped registry ids, not as plain items.
        damaged = inventory["slots"][9]
        assert damaged is not None and damaged["item"] <= case["item_max"]
        assert damaged["components"] == [{"type": "damage", "value": 100}], damaged
        enchanted_stack = inventory["slots"][10]
        assert enchanted_stack is not None and enchanted_stack["item"] <= case["item_max"]
        assert enchanted_stack["components"] == [
            {"type": "enchantments", "entries": [(33, 3)]}], enchanted_stack
        trimmed_stack = inventory["slots"][11]
        assert trimmed_stack is not None and trimmed_stack["item"] <= case["item_max"]
        assert trimmed_stack["components"] == [
            {"type": "trim", "material": 4, "pattern": 17}], trimmed_stack
        potion_stack = inventory["slots"][12]
        assert potion_stack is not None and potion_stack["item"] <= case["item_max"]
        assert potion_stack["components"] == [{
            "type": "potion_contents",
            "potion": 24,
            "color": 0x123456,
            "effects": [{
                "effect": 15,
                "amplifier": 0,
                "duration": 200,
                "ambient": False,
                "visible": True,
                "show_icon": True,
                "hidden": None,
            }],
            "name": "Starter Tonic",
        }], potion_stack
        glinting_stack = inventory["slots"][13]
        assert glinting_stack is not None and glinting_stack["item"] <= case["item_max"]
        assert glinting_stack["components"] == [{
            "type": "enchantment_glint_override", "value": True,
        }], glinting_stack

        # Move above the terrain and place the starter stone block. Clicking the
        # air cell at y=199 either places into it (replaceable) or on its top
        # face, so the test reads the returned position instead of assuming it.
        send(sock, threshold, PLAY_SET_CARRIED, struct.pack(">h", 0))
        send(sock, threshold, PLAY_MOVE_POS,
             struct.pack(">ddd", 8.5, 200.0, 8.5) + b"\x01")
        place_x, place_y, place_z = 8, 199, 8
        place_seq = 1
        send(sock, threshold, PLAY_USE_ITEM_ON,
             varint(0) + struct.pack(">q", pack_block_pos(place_x, place_y, place_z)) +
             varint(1) + struct.pack(">fff", 0.5, 0.5, 0.5) + b"\x00\x00" +
             varint(place_seq))
        placed = None
        placed_content = None
        placed_ack = False
        while placed is None or placed_content is None:
            pid, body = read_packet(sock, threshold)
            if pid == PLAY_BLOCK_UPDATE:
                placed = decode_block_update(body)
            elif pid == PLAY_BLOCK_ACK:
                placed_ack = True
            elif pid == PLAY_CONTAINER_SET_CONTENT:
                placed_content = decode_container(body)
            elif pid in (PLAY_KEEPALIVE, PLAY_ADD_ENTITY, PLAY_SET_ENTITY_DATA,
                         PLAY_REMOVE_ENTITIES, PLAY_TAKE_ITEM):
                pass
            elif pid == PLAY_DISCONNECT:
                reason, _ = rd_nbt_component(body)
                raise AssertionError(f"{protocol}: placement disconnected: {reason}")
        assert placed_ack, "placement was not acknowledged"
        px, py, pz, placed_state = placed
        assert placed_state != 0 and placed_state <= case["block_max"], placed
        assert (px, py, pz) in ((place_x, place_y, place_z),
                                (place_x, place_y + 1, place_z)), placed
        assert placed_content["slots"][36] is not None
        assert placed_content["slots"][36]["count"] == 63, placed_content["slots"][36]

        # Break it with the pickaxe. The target client must see the predicted
        # block corrected to air, then an add_entity of the item type and the
        # item stack metadata, all with target-release ids.
        send(sock, threshold, PLAY_SET_CARRIED, struct.pack(">h", 4))
        break_seq = 2
        send(sock, threshold, PLAY_PLAYER_ACTION,
             varint(2) + struct.pack(">q", pack_block_pos(px, py, pz)) + b"\x01" +
             varint(break_seq))
        broke = False
        item_eid = None
        dropped_item = None
        item_data = False
        while not (broke and item_eid is not None and item_data):
            pid, body = read_packet(sock, threshold)
            if pid == PLAY_BLOCK_UPDATE:
                ux, uy, uz, state = decode_block_update(body)
                if (ux, uy, uz) == (px, py, pz):
                    assert state == 0, state
                    broke = True
            elif pid == PLAY_ADD_ENTITY:
                eid, etype = decode_add_entity(body)
                if etype == case["item_entity"]:
                    item_eid = eid
                else:
                    assert etype <= case["entity_max"], (etype, case["entity_max"])
            elif pid == PLAY_SET_ENTITY_DATA:
                eid, i = rd_varint(body)
                if i < len(body):
                    index = body[i]
                    i += 1
                    serializer, i = rd_varint(body, i)
                    if index == 8 and serializer == 7 and eid == item_eid:
                        stack, i = decode_item_stack(body, i)
                        assert stack is not None and stack["item"] <= case["item_max"], stack
                        assert stack["count"] == 1, stack
                        assert i == len(body) - 1 and body[i] == 0xFF
                        dropped_item = stack["item"]
                        item_data = True
            elif pid in (PLAY_KEEPALIVE, PLAY_BLOCK_ACK, PLAY_TAKE_ITEM,
                         PLAY_REMOVE_ENTITIES):
                pass
            elif pid == PLAY_DISCONNECT:
                reason, _ = rd_nbt_component(body)
                raise AssertionError(f"{protocol}: break disconnected: {reason}")

        # Walking onto the drop must produce Take Item + Remove Entities and put
        # the item back into the hotbar through a fresh content packet.
        send(sock, threshold, PLAY_MOVE_POS,
             struct.pack(">ddd", px + 0.5, py + 1.0, pz + 0.5) + b"\x01")
        took = removed = False
        picked_content = None
        while not (took and removed and picked_content is not None):
            pid, body = read_packet(sock, threshold)
            if pid == PLAY_TAKE_ITEM:
                taken_eid, i = rd_varint(body)
                player_eid, i = rd_varint(body, i)
                amount, i = rd_varint(body, i)
                assert amount == 1 and player_eid > 0, (amount, player_eid)
                if taken_eid == item_eid:
                    took = True
            elif pid == PLAY_REMOVE_ENTITIES:
                count, i = rd_varint(body)
                ids = []
                for _ in range(count):
                    eid, i = rd_varint(body, i)
                    ids.append(eid)
                assert i == len(body)
                if item_eid in ids:
                    removed = True
            elif pid == PLAY_CONTAINER_SET_CONTENT:
                picked_content = decode_container(body)
            elif pid in (PLAY_KEEPALIVE, PLAY_BLOCK_ACK, PLAY_ADD_ENTITY,
                         PLAY_SET_ENTITY_DATA):
                pass
            elif pid == PLAY_DISCONNECT:
                reason, _ = rd_nbt_component(body)
                raise AssertionError(f"{protocol}: pickup disconnected: {reason}")
        assert dropped_item is not None
        assert any(stack is not None and stack["item"] == dropped_item and
                   stack["count"] == 1 for stack in picked_content["slots"]), (
            dropped_item, picked_content["slots"])
        assert picked_content["slots"][36] is not None
        expected_stone = 64 if dropped_item == stone_id else 63
        assert picked_content["slots"][36]["count"] == expected_stone, (
            dropped_item, picked_content["slots"][36])

        send(sock, threshold, PLAY_MOVE_POS,
             struct.pack(">ddd", 40.5, 64.0, 7.5) + b"\x01")
        moved_chunks = set()
        moved_batch = -1
        while moved_batch < 0:
            pid, body = read_packet(sock, threshold)
            if pid == PLAY_CHUNK:
                x, z = struct.unpack(">ii", body[:8])
                moved_chunks.add((x, z))
            elif pid == PLAY_BATCH_FINISHED:
                moved_batch, _ = rd_varint(body)
            elif pid == PLAY_DISCONNECT:
                reason, _ = rd_nbt_component(body)
                raise AssertionError(f"{protocol}: movement disconnected: {reason}")
        assert moved_batch == side * side, (moved_batch, side)
        assert len(moved_chunks) == side * side, (len(moved_chunks), side)
        assert (2, 0) in moved_chunks, sorted(moved_chunks)[:5]

        message = f"hello from {protocol}"
        send(sock, threshold, PLAY_CHAT, varint(len(message)) + message.encode())
        while True:
            pid, body = read_packet(sock, threshold)
            if pid == PLAY_SYSTEM_CHAT:
                text = chat_text(body)
                assert text == f"<{name}> {message}", text
                break
            if pid == PLAY_DISCONNECT:
                reason, _ = rd_nbt_component(body)
                raise AssertionError(f"{protocol}: chat disconnected: {reason}")
        print(f"{protocol}/{case['pack']}: {registries} registries, {tags} tag bytes, "
              f"{len(chunks)} chunks, Join {join_bytes}B, inventory/place/break/pickup, "
              f"chat {text!r}")
    finally:
        sock.close()


def main() -> None:
    if BIN is None:
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        return 1
    data_root = DATA_ROOT
    for version in ("26.1", "26.1.1", "26.1.2", "26.2"):
        assert (data_root / version / "clientconfig" / "tags.bin").is_file(), \
            f"the {version} client-config capture is missing"

    proc = None
    try:
        proc, port = wire_client.start_server(
            [str(BIN), "--host", HOST, "--port", "0", "--protocol", "777",
             "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
             "--view-distance", "2",
             "--data", str(data_root)],
            wait_listening)
        for case in CASES:
            run_client(port, case["protocol"], case)

        if not wire_client.skip_server_check(
                "the SIGTERM exit code (this run has no server process)"):
            proc.terminate()
            try:
                rc = proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise AssertionError("plusmc did not exit after SIGTERM")
            assert rc == 0, f"expected clean exit on SIGTERM, got {rc}"

        print("26.1/26.2 login/configuration/play entry: OK")
        print("PASS")
        return 0
    except BaseException:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        raise


if __name__ == "__main__":
    sys.exit(main() or 0)
