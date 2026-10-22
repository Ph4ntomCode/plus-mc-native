#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Play the server as a named player and render what that player sees.

The premium server rejects unauthenticated clients, so this starts its own
loopback instance of the same binary (``--offline-mode``, creative, seed 1) and
drives it through the real serverbound play packets: join, chat, walk, break a
block, place it back.  Everything reported below is what the *server* sent in
answer -- the chunk stream, the block updates, the chat echo -- not a reading of
the generator.

The identity is the local player's name.  On an offline instance the server
derives the UUID from that name (``OfflinePlayer:<name>``), which is exactly
what a premium login would replace with the account's Mojang UUID; the real
profile UUID is printed for reference only.

First-person frames are ray-cast from the client's own received chunk data, so
they show the same world the client's mesher would: one ray per pixel, DDA
through the block grid, face-shaded, with distance fog.

Usage:
    player_session.py /path/to/plusmc out_dir [player-name]
"""

import math
import pathlib
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid as uuidlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "tests"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import join_test as JT  # noqa: E402
import chunk_decode as CD  # noqa: E402

from PIL import Image  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parent.parent
SEED = 1
VIEW_DISTANCE = 4
FOV = 70.0
EYE_HEIGHT = 1.62
WHITE = (255, 255, 255)

# 26.2 wire ids (protocol/packet_ids.generated.h, 776).
SB_CHAT = 0x09
SB_POSITION = 0x1E
SB_POSITION_LOOK = 0x1F
SB_LOOK = 0x20
SB_PLAYER_ACTION = 0x29
SB_SWING = 0x3F
SB_USE_ITEM_ON = 0x42
SB_SET_CREATIVE_SLOT = 0x38
SB_SET_CARRIED = 0x35
CB_KEEP_ALIVE = 0x2C
CB_CHUNK = 0x2D
CB_BATCH_FINISHED = 0x0B
CB_BLOCK_UPDATE = 0x08
CB_SYSTEM_CHAT = 0x79
CB_ENTITY_TELEPORT = 0x7D
SB_KEEP_ALIVE = 0x1C


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def block_table() -> dict:
    text = (REPO / "src/world/block_states.h").read_text()
    entries = re.findall(r'\{"([^"]+)", "([^"]*)", (\d+)\}', text)
    return {int(sid): (name if not props else f"{name}[{props}]")
            for name, props, sid in entries}


IDS = block_table()


def base_name(state: str) -> str:
    return state.split("[")[0]


def decode_cells(section: dict) -> list:
    bits = section["states_bits"]
    if bits == 0:
        return [section["states"][0]] * 4096
    per, mask = 64 // bits, (1 << bits) - 1
    raw, entries = section["states_raw"], section["states"]
    return [entries[(raw[i // per] >> ((i % per) * bits)) & mask] for i in range(4096)]


class VoxelWorld:
    """The joined client's view of the world: only chunks it was actually sent."""

    def __init__(self, bodies: dict):
        self.bodies = bodies
        self.decoded = {}
        self.cells = {}
        self.overrides = {}  # (x, y, z) -> state name, from block updates

    def chunk(self, cx: int, cz: int):
        if (cx, cz) in self.decoded:
            return self.decoded[(cx, cz)]
        body = self.bodies.get((cx, cz))
        if body is None:
            return None
        dec = CD.decode(body)
        self.decoded[(cx, cz)] = dec
        return dec

    def apply_update(self, x: int, y: int, z: int, state: str) -> None:
        """A clientbound block update: the client replaces that cell."""
        self.overrides[(x, y, z)] = state

    def state(self, x: int, y: int, z: int):
        if y < -64 or y > 319:
            return "minecraft:air"
        override = self.overrides.get((x, y, z))
        if override is not None:
            return override
        dec = self.chunk(x >> 4, z >> 4)
        if dec is None:
            return None  # outside what the server streamed
        sy = (y + 64) // 16
        if sy < 0 or sy >= len(dec["sections"]):
            return "minecraft:air"
        key = (x >> 4, z >> 4, sy)
        cells = self.cells.get(key)
        if cells is None:
            cells = decode_cells(dec["sections"][sy])
            self.cells[key] = cells
        return IDS.get(cells[((y + 64) % 16 * 16 + (z & 15)) * 16 + (x & 15)], "?")

    def ground(self, x: int, z: int):
        """Lowest y of open sky down to the first non-air block (water counts)."""
        for y in range(200, -64, -1):
            if self.state(x, y, z) not in ("minecraft:air", None, "?"):
                return y
        return None

    def solid(self, x: int, y: int, z: int) -> bool:
        name = self.state(x, y, z)
        if name is None or name in ("minecraft:air", "?"):
            return False
        return not base_name(name).startswith("minecraft:water")


# --- block colours ---------------------------------------------------------
COLORS = {
    "minecraft:grass_block": (95, 159, 53),
    "minecraft:dirt": (134, 96, 67),
    "minecraft:stone": (125, 125, 125),
    "minecraft:gravel": (128, 122, 118),
    "minecraft:sand": (219, 207, 163),
    "minecraft:water": (48, 95, 190),
    "minecraft:bedrock": (85, 85, 85),
    "minecraft:deepslate": (80, 80, 84),
    "minecraft:snow_block": (240, 245, 250),
    "minecraft:packed_ice": (141, 180, 250),
    "minecraft:mycelium": (111, 99, 105),
    "minecraft:podzol": (91, 63, 24),
    "minecraft:terracotta": (152, 94, 67),
    "minecraft:tuff": (108, 109, 102),
}


def color_for(state: str):
    name = base_name(state)
    if name in COLORS:
        return COLORS[name]
    h = 0
    for ch in name:
        h = (h * 131 + ord(ch)) & 0xFFFFFFFF
    return (70 + (h & 0x3F), 70 + ((h >> 6) & 0x3F), 70 + ((h >> 12) & 0x3F))


def sky_color(dy: float):
    t = max(0.0, min(1.0, (dy + 0.35) / 1.35))
    return (int(200 + (102 - 200) * t), int(220 + (153 - 220) * t), int(255 + (255 - 255) * t))


def ray_dir(yaw: float, pitch: float, nx: float, ny: float, aspect: float):
    """Camera ray for a screen point in [-1, 1] x [-1, 1].

    Minecraft yaw 0 faces +Z and yaw increases clockwise seen from above, so
    forward = (-sin, 0, cos) and right = (-cos, 0, -sin). Pitch is positive
    downward, as on the wire.
    """
    yr, pr = math.radians(yaw), math.radians(pitch)
    half = math.tan(math.radians(FOV) / 2.0)
    vx = math.cos(pr) * -math.sin(yr) + (-math.cos(yr)) * (nx * half * aspect)
    vy = -math.sin(pr) + ny * half
    vz = math.cos(pr) * math.cos(yr) + (-math.sin(yr)) * (nx * half * aspect)
    n = (vx * vx + vy * vy + vz * vz) ** 0.5
    return vx / n, vy / n, vz / n


def cast(world: VoxelWorld, ox: float, oy: float, oz: float, dx: float, dy: float, dz: float,
         max_dist: float = 96.0):
    """DDA. Returns (state, face_axis, distance) of the first solid block."""
    import math
    x, y, z = math.floor(ox), math.floor(oy), math.floor(oz)
    step = (1 if dx > 0 else -1, 1 if dy > 0 else -1, 1 if dz > 0 else -1)
    t_max, t_delta = [0.0, 0.0, 0.0], [0.0, 0.0, 0.0]
    o = (ox, oy, oz)
    d = (dx, dy, dz)
    for i in range(3):
        if abs(d[i]) < 1e-9:
            t_max[i] = 1e30
            t_delta[i] = 1e30
        else:
            nxt = (x, y, z)[i] + (1 if step[i] > 0 else 0)
            t_max[i] = (nxt - o[i]) / d[i]
            t_delta[i] = abs(1.0 / d[i])
    t = 0.0
    last_axis = 1
    for _ in range(512):
        axis = 0 if t_max[0] < t_max[1] else 1
        if t_max[2] < t_max[axis]:
            axis = 2
        t = t_max[axis]
        if t > max_dist:
            return None
        pos = [x, y, z]
        pos[axis] += step[axis]
        x, y, z = pos
        t_max[axis] += t_delta[axis]
        state = world.state(x, y, z)
        if state is None:
            return None
        name = base_name(state)
        if name == "minecraft:water":
            last_axis = axis
            continue
        if state != "minecraft:air" and state != "?":
            return state, axis, t
        last_axis = axis
    return None


def render(world: VoxelWorld, cam_x: float, cam_y: float, cam_z: float,
           yaw: float, pitch: float, width: int = 400, height: int = 225):
    img = Image.new("RGB", (width, height))
    px = img.load()
    aspect = width / height
    for j in range(height):
        sy = (0.5 - (j + 0.5) / height) * 2.0
        for i in range(width):
            sx = ((i + 0.5) / width - 0.5) * 2.0
            dx, dy, dz = ray_dir(yaw, pitch, sx, sy, aspect)
            hit = cast(world, cam_x, cam_y, cam_z, dx, dy, dz)
            sky = sky_color(dy)
            if hit is None:
                px[i, j] = sky
                continue
            state, axis, dist = hit
            base = base_name(state)
            r, g, b = color_for(state)
            if base.startswith("minecraft:grass"):
                # the top face is the grass colour, the sides are dirt
                r, g, b = ((95, 159, 53) if axis == 1 and dy < 0 else (134, 96, 67))
            shade = 1.0 if axis == 1 else (0.80 if axis == 2 else 0.66)
            fog = min(1.0, max(0.0, (dist - 40.0) / 56.0))
            px[i, j] = tuple(int((c * shade) * (1 - fog) + s * fog) for c, s in zip((r, g, b), sky))
    return img


# --- server / player -------------------------------------------------------
def start_server(binary: pathlib.Path, log_path: pathlib.Path):
    port = free_port()
    cfg = pathlib.Path(tempfile.mkdtemp(prefix="plusmc-play-"))
    log = log_path.open("wb")
    proc = subprocess.Popen(
        [str(binary), "--host", "127.0.0.1", "--port", str(port),
         "--motd", "+MC playtest", "--offline-mode", "--gamemode", "1",
         "--view-distance", str(VIEW_DISTANCE), "--worldgen", str(SEED),
         "--data", str(REPO / "data" / "vanilla"), "--accept-eula",
         "--config-dir", str(cfg)],
        stdout=log, stderr=subprocess.STDOUT, env={**__import__("os").environ})
    spawn = None
    deadline = time.time() + 25
    while time.time() < deadline:
        text = log_path.read_text(errors="replace") if log_path.exists() else ""
        m = re.search(r"worldgen: seed -?\d+; spawn (-?\d+),(-?\d+),(-?\d+)", text)
        if m:
            spawn = tuple(int(v) for v in m.groups())
        if f"listening on 127.0.0.1:{port}" in text:
            break
        if proc.poll() is not None:
            raise AssertionError(f"server exited:\n{text[-4000:]}")
        time.sleep(0.2)
    assert spawn is not None, "no worldgen spawn line in the server log"
    return proc, port, spawn, log


def drain(client, seconds: float, ids=None):
    """Reads for `seconds`; returns {packet id: [bodies]} and acks keep-alives."""
    out = {}
    end = time.time() + seconds
    while time.time() < end:
        try:
            pid, body = client.read_pkt(timeout=max(0.01, end - time.time()))
        except socket.timeout:
            break
        if pid == CB_KEEP_ALIVE:
            JT.unpack_keepalive(client, body)
        if ids is None or pid in ids:
            out.setdefault(pid, []).append(body)
    return out


def chat(client, text: str):
    payload = JT.varint(len(text)) + text.encode()
    client.send_pkt(SB_CHAT, payload)


def step_to(client, x, y, z, yaw, pitch, ground=True):
    body = struct.pack(">ddd", x, y, z) + struct.pack(">ff", yaw, pitch) + bytes([1 if ground else 0])
    client.send_pkt(SB_POSITION_LOOK, body)


def dig(client, x, y, z, face, seq):
    pos = ((x & 0x3FFFFFF) << 38) | ((z & 0x3FFFFFF) << 12) | (y & 0xFFF)
    client.send_pkt(SB_PLAYER_ACTION, JT.varint(0) + struct.pack(">q", pos) + bytes([face]) +
                    JT.varint(seq))
    client.send_pkt(SB_SWING, JT.varint(0))
    client.send_pkt(SB_PLAYER_ACTION, JT.varint(2) + struct.pack(">q", pos) + bytes([face]) +
                    JT.varint(seq + 1))


def decode_block_update(body: bytes):
    pos = struct.unpack(">q", body[:8])[0]
    x = pos >> 38
    z = (pos >> 12) & 0x3FFFFFF
    y = pos & 0xFFF
    if x >= 1 << 25:
        x -= 1 << 26
    if z >= 1 << 25:
        z -= 1 << 26
    if y >= 1 << 11:
        y -= 1 << 12
    sid, off = JT.rd_varint(body, 8)
    return x, y, z, sid


def pixels_differing(a: Image.Image, b: Image.Image) -> int:
    pa, pb = a.tobytes(), b.tobytes()
    return sum(1 for i in range(0, len(pa), 3) if pa[i:i + 3] != pb[i:i + 3])


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    binary = pathlib.Path(sys.argv[1]).resolve()
    out_dir = pathlib.Path(sys.argv[2]).resolve()
    name = sys.argv[3] if len(sys.argv) > 3 else "Zaidrivaz"
    out_dir.mkdir(parents=True, exist_ok=True)
    log_path = out_dir / "server.log"

    print(f"player_session: {name} joining seed {SEED} on a loopback instance "
          f"(view distance {VIEW_DISTANCE})")
    proc, port, spawn, log = start_server(binary, log_path)
    sx, sy, sz = spawn
    client = None
    try:
        client = JT.Client(name, port)
        join_body, flags, comp = client.join()
        info = JT.decode_login_body(join_body)
        print(f"joined: entity {client.entity_id}, dimension {info['dimension']}, "
              f"game type {info['game_type']}, view distance {info['chunk_radius']}, "
              f"seed {info['seed']}, online-mode {info['online_mode']}, compression {comp}")

        chunks = {}
        expected = (2 * VIEW_DISTANCE + 1) ** 2
        deadline = time.time() + 120
        while time.time() < deadline and len(chunks) < expected:
            pid, body = client.read_pkt(timeout=10)
            if pid == CB_CHUNK:
                cx, cz = struct.unpack(">ii", body[:8])
                chunks[(cx, cz)] = body
            elif pid == CB_BATCH_FINISHED:
                break
            elif pid == CB_KEEP_ALIVE:
                JT.unpack_keepalive(client, body)
        print(f"chunks: {len(chunks)}/{expected} streamed")
        assert len(chunks) >= expected, sorted(chunks)

        world = VoxelWorld(chunks)
        feet_y = world.ground(sx, sz) + 1 if world.ground(sx, sz) is not None else sy
        if feet_y != sy:
            print(f"note: spawn line said y={sy}; terrain top puts feet at y={feet_y}")
        ground_name = world.state(sx, feet_y - 1, sz)
        print(f"standing on {ground_name} at ({sx}, {feet_y}, {sz})")

        # Look around from the spawn column: four cardinal frames. The one with
        # the most open sky becomes spawn.png (a view of the spawn, not the inside
        # of whatever hill faces one of the four ways).
        views = []
        for yaw in (0.0, 90.0, 180.0, 270.0):
            step_to(client, sx + 0.5, feet_y, sz + 0.5, yaw, 15.0)
            time.sleep(0.15)
            drain(client, 0.05)
            img = render(world, sx + 0.5, feet_y + EYE_HEIGHT, sz + 0.5, yaw, 15.0)
            img.save(out_dir / f"view_yaw{int(yaw)}.png")
            top = img.crop((0, 0, img.width, img.height // 4)).tobytes()
            sky = sum(1 for p in range(0, len(top), 3) if top[p + 2] > top[p] + 40)
            views.append((sky, img, yaw))
        cam = max(views, key=lambda v: v[0])[1]
        cam.save(out_dir / "spawn.png")
        print(f"frames: view_yaw0/90/180/270.png + spawn.png ({cam.width}x{cam.height}, "
              f"openest heading yaw {max(views, key=lambda v: v[0])[2]:.0f})")

        # A direction to walk: pick the heading whose path stays on dry land at a
        # walkable gradient for the next 24 blocks (a player picks a way they can
        # actually go, rather than walking into a cliff).
        best = None
        for yaw in range(0, 360, 45):
            dx, dz = -math.sin(math.radians(yaw)), math.cos(math.radians(yaw))
            last = feet_y - 1
            score, ok = 0.0, True
            for d in range(1, 25):
                tx, tz = int(math.floor(sx + 0.5 + dx * d)), int(math.floor(sz + 0.5 + dz * d))
                g = world.ground(tx, tz)
                if g is None or base_name(world.state(tx, g, tz)).startswith("minecraft:water"):
                    ok = False
                    break
                if abs(g - last) > 1:
                    score += abs(g - last)
                last = g
            if ok and (best is None or score < best[0]):
                best = (score, yaw, dx, dz)
        assert best is not None, "no walkable heading at spawn"
        _, yaw, dx, dz = best
        print(f"walking yaw {yaw} (path score {best[0]:.0f})")

        start_cx, start_cz = int(math.floor((sx + 0.5) / 16)), int(math.floor((sz + 0.5) / 16))
        px_, pz_, feet_y = sx + 0.5, sz + 0.5, feet_y
        new_chunks = 0
        ticks, walked = 90, 0.0
        for _ in range(ticks):
            nx, nz = px_ + dx * 0.28, pz_ + dz * 0.28
            g = world.ground(int(math.floor(nx)), int(math.floor(nz)))
            if g is None:
                break
            # Step up/down like a walking player: feet follow the terrain top.
            feet_y = g + 1
            step_to(client, nx, feet_y, nz, yaw, 0.0)
            px_, pz_ = nx, nz
            walked += 0.28
            got = drain(client, 0.02, ids={CB_CHUNK})
            new_chunks += len(got.get(CB_CHUNK, []))
        hero_chunk = (int(math.floor(px_ / 16)), int(math.floor(pz_ / 16)))
        print(f"walked {walked:.1f} blocks to ({px_:.1f}, {feet_y:.0f}, {pz_:.1f}); "
              f"chunks streamed while moving: {new_chunks}; "
              f"left spawn chunk: {hero_chunk != (start_cx, start_cz)}")
        step_to(client, px_, feet_y, pz_, yaw, 0.0)
        time.sleep(0.1)
        render(world, px_, feet_y + EYE_HEIGHT, pz_, yaw, 0.0).save(out_dir / "walked_horizon.png")

        # Chat: the server echoes it to every player (itself included).
        chat(client, f"hello from {name}'s stand-in")
        got = drain(client, 1.2, ids={CB_SYSTEM_CHAT})
        echoed = got.get(CB_SYSTEM_CHAT, [])
        print(f"chat: sent 1 message, server echoed {len(echoed)} system_chat packet(s)")

        # Break the ground block two steps ahead, in view.
        target = None
        for d in (2, 2.5, 3, 1.5):
            bx, bz = int(math.floor(px_ + dx * d)), int(math.floor(pz_ + dz * d))
            for y in range(feet_y, feet_y - 4, -1):
                if world.solid(bx, y, bz):
                    target = (bx, y, bz)
                    break
            if target:
                break
        assert target is not None, "no solid block in front to break"
        bx, by, bz = target
        # look right at it, so the "after" frame shows the hole
        pitch = math.degrees(math.atan2(EYE_HEIGHT, max(0.6, math.hypot(bx + 0.5 - px_, bz + 0.5 - pz_)))) * 0.75
        step_to(client, px_, feet_y, pz_, yaw, pitch)
        time.sleep(0.15)
        drain(client, 0.1)
        before = render(world, px_, feet_y + EYE_HEIGHT, pz_, yaw, pitch)
        before.save(out_dir / "before_break.png")
        broke_state = world.state(bx, by, bz)
        print(f"breaking {broke_state} at ({bx}, {by}, {bz})")
        dig(client, bx, by, bz, 1, 1)
        got = drain(client, 1.0, ids={CB_BLOCK_UPDATE, CB_KEEP_ALIVE})
        updates = [decode_block_update(b) for b in got.get(CB_BLOCK_UPDATE, [])]
        changed = [u for u in updates if u[:3] == (bx, by, bz)]
        for ux, uy, uz, sid_ in updates:
            world.apply_update(ux, uy, uz, IDS.get(sid_, "?"))
        print(f"block updates received: {len(updates)}; for the dug block: {len(changed)}"
              + (f" -> {IDS.get(changed[0][3])}" if changed else ""))

        after = render(world, px_, feet_y + EYE_HEIGHT, pz_, yaw, pitch)
        after.save(out_dir / "after_break.png")
        diff = pixels_differing(before, after)
        print(f"first-person frame changed by {diff} of {before.width * before.height} pixels "
              f"after the break")

        # Put it back (creative): fill hotbar slot 0 with the broken block, then
        # right-click the layer below it.
        sid = None
        for k, v in IDS.items():
            if v == broke_state:
                sid = k
                break
        placed = False
        if sid is not None and changed:
            stack = JT.varint(1) + JT.varint(sid) + JT.varint(0) + JT.varint(0)
            client.send_pkt(SB_SET_CREATIVE_SLOT, struct.pack(">h", 36) + stack)
            client.send_pkt(SB_SET_CARRIED, struct.pack(">h", 0))
            pos = ((bx & 0x3FFFFFF) << 38) | ((bz & 0x3FFFFFF) << 12) | ((by - 1) & 0xFFF)
            body = (JT.varint(0) + struct.pack(">q", pos) + JT.varint(1) +
                    struct.pack(">fff", 0.5, 1.0, 0.5) + b"\x00\x00" + JT.varint(5))
            client.send_pkt(SB_USE_ITEM_ON, body)
            got = drain(client, 1.0, ids={CB_BLOCK_UPDATE})
            for ux, uy, uz, sid_ in (decode_block_update(b) for b in got.get(CB_BLOCK_UPDATE, [])):
                world.apply_update(ux, uy, uz, IDS.get(sid_, "?"))
                if (ux, uy, uz) == (bx, by, bz):
                    placed = True
            print(f"place back on top of ({bx}, {by - 1}, {bz}): "
                  f"{'block update received' if placed else 'no block update'}")
        restored = render(world, px_, feet_y + EYE_HEIGHT, pz_, yaw, pitch)
        restored.save(out_dir / "restored.png")
        diff2 = pixels_differing(before, restored)
        print(f"frame vs the pre-break frame after placing: {diff2} pixels differ")
        print(f"frames: before_break.png, after_break.png, restored.png, walked_horizon.png")

        offline = str(uuidlib.UUID(bytes=JT.offline_uuid(name)))
        print(f"identity: {name} on an offline instance -> uuid {offline}; "
              f"a premium login would carry d604dd63-7d97-42ed-b1bc-07c7caa9d08b instead")
        drain(client, 0.3)
        return 0
    finally:
        if client is not None:
            client.close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        log.close()


if __name__ == "__main__":
    sys.exit(main())
