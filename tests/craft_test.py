#!/usr/bin/env python3
"""Integration test: crafting (Phase 3 milestone D).

Bot1 joins, is given a crafting table and oak logs, places the table and opens
it. The test then drives the *real* menu protocol — the same packets a client
sends — to craft, so an engine that only works in unit tests cannot pass:

  * 3x3 crafting table (menu 12): a log is moved into the grid with PICKUP
    clicks, the derived result slot must become 4 oak planks, the log is taken
    out with an empty cursor, and exactly one log is consumed.
  * QUICK_MOVE (shift-click) on the result slot crafts *repeatedly* while the
    grid still matches — that repeat loop lives on the server in vanilla's
    AbstractContainerMenu.doClick, and the crafted output has to land in the
    player's inventory and reach the client.
  * the player menu's own 2x2 (window 0, grid at menu slots 1..4): two planks
    stacked vertically make 4 sticks, proving the 2x2 is a real crafting menu
    and not just the table's.
  * closing the crafting table hands its grid back to the inventory.

The container_click packet carries the client's cursor as a HashedStack and the
server rejects a click whose cursor disagrees with its own (a stale client, see
handle_window_click). So the bot tracks the cursor from the server's
set_cursor_item replies and sends it back; a bot that always sent an empty
cursor could never pick a stack up.

Layout notes (verified against the 26.2 codecs, see docs/PHASE3.md):
  * open_screen (0x3b): [varint container id][varint menu id][title component]
  * container_set_content (0x12): [varint id][varint state][varint count][stacks][cursor]
  * container_set_slot (0x14): [varint id][varint state][i16 slot][stack]
  * set_cursor_item (0x60): [stack]
  * serverbound container_click (0x12): [varint id][varint state][i16 slot][i8 button]
        [varint ContainerInput][varint changed count]{[i16 slot][HashedStack]}
        [HashedStack carried]
  * serverbound close_window (0x13): [varint id]
  * a stack is [varint count]; when count > 0, [varint item id][DataComponentPatch]
  * a HashedStack is [u8 present]; when present, [varint item][varint count]
        [varint added]{[varint type][u32 hash]}[varint removed]{[varint type]}
"""

import os, socket, struct, sys, time, zlib, re, subprocess, tempfile

PROTO = 776
HOST = "127.0.0.1"

# Registry ids (generated item table, src/world/item_registry.h).
ITEM_OAK_LOG = 161
ITEM_OAK_PLANKS = 63
ITEM_STICK = 974
ITEM_CRAFTING_TABLE = 360
ITEM_SMITHING_TABLE = 1391
ITEM_NETHERITE_TEMPLATE = 1458
ITEM_DIAMOND_SWORD = 964
ITEM_NETHERITE_INGOT = 937
ITEM_NETHERITE_SWORD = 969
ITEM_COAL = 924

# Packet ids.
SB_SET_CREATIVE_SLOT = 0x38
SB_USE_ITEM_ON = 0x42
SB_CONTAINER_CLICK = 0x12
SB_CLOSE_WINDOW = 0x13
SB_KEEP_ALIVE = 0x1C
CB_BLOCK_UPDATE = 0x08
CB_CONTAINER_SET_CONTENT = 0x12
CB_CONTAINER_SET_SLOT = 0x14
CB_OPEN_SCREEN = 0x3B
CB_SET_CURSOR_ITEM = 0x60
CB_KEEP_ALIVE = 0x2C

# MenuType.crafting = 12, MenuType.smithing = 21 (SmithingMenu). The registry
# has 25 entries, so an id past 24 makes the client's open_screen decode throw.
MENU_CRAFTING = 12
MENU_SMITHING = 21
MENU_REGISTRY_SIZE = 25
CRAFTING_MENU_SIZE = 46
PLAYER_MENU_SIZE = 46
# SmithingMenu's own four slots come first: template, base, addition, result.
SM_TEMPLATE = 0
SM_BASE = 1
SM_ADDITION = 2
SM_RESULT = 3
SM_MAIN_FIRST = 4
SM_HOTBAR_FIRST = 31
SMITHING_MENU_SIZE = 40
# CraftingMenu layout: result 0, 3x3 grid 1..9, main 10..36, hotbar 37..45.
CT_GRID_FIRST = 1
CT_MAIN_FIRST = 10
CT_HOTBAR_FIRST = 37
# InventoryMenu layout: result 0, 2x2 grid 1..4, armour 5..8, main 9..35,
# hotbar 36..44, offhand 45.
PM_RESULT = 0
PM_GRID_FIRST = 1
PM_MAIN_FIRST = 9
PM_HOTBAR_FIRST = 36

# ContainerInput mode ids (the 26.2 ContainerInput enum order).
PICKUP = 0
QUICK_MOVE = 1

# Creative slot writes address the player *menu*: hotbar slot 0 is menu 36.
CREATIVE_HOTBAR0 = 36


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


def parse_open_screen(body):
    """Decodes open_screen the way ClientboundOpenScreenPacket does:
    [container id][menu type][title]. The container id comes FIRST."""
    window, i = rd_varint(body, 0)
    assert 1 <= window <= 100, (
        f"the container id must stay in vanilla's 1..100 range, got {window}")
    menu, j = rd_varint(body, i)
    assert menu < MENU_REGISTRY_SIZE, (
        f"menu type {menu} is past the end of the {MENU_REGISTRY_SIZE}-entry "
        "menu registry — the client throws while decoding and disconnects")
    return window, menu, j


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
    ln, _ = rd_varint(recv_varint_bytes(sock))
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


def position(x, y, z):
    return struct.pack(">q", ((x & 0x3FFFFFF) << 38) | ((z & 0x3FFFFFF) << 12) | (y & 0xFFF))


def read_stack(body, pos):
    """Returns ((item_id, count), new_pos). count 0 = empty stack."""
    count, pos = rd_varint(body, pos)
    if count <= 0:
        return (0, 0), pos
    item, pos = rd_varint(body, pos)
    added, pos = rd_varint(body, pos)
    for _ in range(added):
        _, pos = rd_varint(body, pos)          # component type id
        pos += 4                               # i32 value hash
    removed, pos = rd_varint(body, pos)
    for _ in range(removed):
        _, pos = rd_varint(body, pos)          # component type id
    return (item, count), pos


def write_stack(item, count):
    if count <= 0:
        return varint(0)
    return varint(count) + varint(item) + varint(0) + varint(0)


def write_hashed_stack(stack):
    """The cursor field of a container_click: [u8 present][item][count][patches]."""
    item, count = stack
    if count <= 0:
        return b"\x00"
    return bytes([1]) + varint(item) + varint(count) + varint(0) + varint(0)


def decode_content(body):
    """Decodes container_set_content -> (window, state, [stacks], cursor)."""
    window = body[0]
    state, i = rd_varint(body, 1)
    n, i = rd_varint(body, i)
    stacks = []
    for _ in range(n):
        stack, i = read_stack(body, i)
        stacks.append(stack)
    cursor, i = read_stack(body, i)
    return window, state, stacks, cursor


class Bot:
    def __init__(self, name, port):
        self.name = name
        self.sock = socket.create_connection((HOST, port), timeout=10)
        self.sock.settimeout(10)
        self.threshold = -1

    def send(self, pid, body=b""):
        self.sock.sendall(make_frame(varint(pid) + body, self.threshold))

    def recv(self):
        return read_packet(self.sock, self.threshold)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def move_to(self, x, y, z, ground=1):
        """ServerboundMovePlayerPos (0x1e): feet x/y/z + on-ground flag.

        The server measures its block interaction range (4.5 + a 1.0 lag buffer,
        from the eye to the block's box) from where the client says it is, so a
        bot has to stand next to what it clicks — as a real client always does.
        """
        self.send(0x1e, struct.pack(">ddd", x, y, z) + bytes([ground]))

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
            pid, body = self.recv()
            if pid == 0x31:
                break
        for _ in range(400):
            pid, body = self.recv()
            if pid == CB_KEEP_ALIVE:
                self.send(SB_KEEP_ALIVE, body[:8])
            elif pid == 0x0B:
                b, _ = rd_varint(body)
                self.send(0x0B, varint(b))
                break


def drain(bot, timeout=1.5):
    packets = []
    end = time.time() + timeout
    while time.time() < end:
        try:
            pid, body = bot.recv()
            packets.append((pid, body))
            if pid == CB_KEEP_ALIVE:
                bot.send(SB_KEEP_ALIVE, body[:8])
        except (socket.timeout, EOFError):
            break
    return packets


def find(packets, pid):
    for p, body in packets:
        if p == pid:
            return body
    return None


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


def place(bot, x, y, z, face, seq):
    body = (varint(0) + position(x, y, z) + varint(face)
            + struct.pack(">f", 0.5) + struct.pack(">f", 0.0) + struct.pack(">f", 0.5)
            + bytes([0]) + bytes([0]) + varint(seq))
    bot.send(SB_USE_ITEM_ON, body)


def give(bot, menu_slot, item, count):
    bot.send(SB_SET_CREATIVE_SLOT, struct.pack(">h", menu_slot) + write_stack(item, count))


class Menu:
    """Tracks the server's view of an open menu: window id, revision, slots and
    cursor. Every click must name the *current* revision and cursor or the
    server treats it as a stale client and just resyncs, so the bot has to keep
    them in step with the packets it receives."""

    def __init__(self, bot):
        self.bot = bot
        self.window = None
        self.menu_id = None
        self.state = 0
        self.slots = None
        self.cursor = (0, 0)

    def _apply(self, pid, body):
        if pid == CB_KEEP_ALIVE:
            self.bot.send(SB_KEEP_ALIVE, body[:8])
        elif pid == CB_OPEN_SCREEN:
            self.window, self.menu_id, _ = parse_open_screen(body)
        elif pid == CB_CONTAINER_SET_CONTENT:
            w, state, slots, cursor = decode_content(body)
            self.window, self.state, self.slots, self.cursor = w, state, slots, cursor
        elif pid == CB_CONTAINER_SET_SLOT:
            w, i = rd_varint(body, 0)
            state, i = rd_varint(body, i)
            slot = struct.unpack(">h", body[i:i + 2])[0]
            stack, _ = read_stack(body, i + 2)
            self.window, self.state = w, state
            if self.slots is not None and 0 <= slot < len(self.slots):
                self.slots[slot] = stack
        elif pid == CB_SET_CURSOR_ITEM:
            self.cursor, _ = read_stack(body, 0)

    def pump(self, timeout=0.8):
        packets = []
        end = time.time() + timeout
        while time.time() < end:
            try:
                pid, body = self.bot.recv()
            except (socket.timeout, EOFError):
                break
            packets.append((pid, body))
            self._apply(pid, body)
        return packets

    def click(self, slot, button, mode):
        assert self.window is not None, "no menu open"
        body = (varint(self.window) + varint(self.state) + struct.pack(">h", slot)
                + bytes([button]) + varint(mode) + varint(0)
                + write_hashed_stack(self.cursor))
        self.bot.send(SB_CONTAINER_CLICK, body)
        return self.pump()

    def slot(self, index):
        return self.slots[index]


def main():
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1])
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix="plusmc-craft-")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "1200"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "4000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    # The flat world the block-interact test uses: the surface block is at y=3,
    # so a block placed on top of it lands at y=4.
    GROUND_Y = 3

    proc = None
    try:
        print(f"world dir: {world}")
        proc = subprocess.Popen(
            [binary, "--host", "127.0.0.1", "--port", "0", "--motd", "craft test",
             "--offline-mode", "--gamemode", "1", "--data", data_root,
             "--world", world],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        port = wait_listening(proc)

        print("Connecting bot...")
        bot = Bot("CraftBot", port)
        bot.join()
        drain(bot, 1.0)
        # Stand where the table is placed (its target is (0, GROUND_Y, 0) and the
        # table lands above it, so the bot's feet go one higher still).
        bot.move_to(0.5, GROUND_Y + 2.0, 0.5)
        time.sleep(0.2)

        # Put a crafting table in hotbar 0 and place it on the ground.
        give(bot, CREATIVE_HOTBAR0, ITEM_CRAFTING_TABLE, 1)
        time.sleep(0.2)
        drain(bot, 0.5)
        place(bot, 0, GROUND_Y, 0, 1, 1)
        packets = drain(bot, 2.0)
        assert find(packets, CB_BLOCK_UPDATE) is not None, (
            f"crafting table place produced no block update: {[(hex(p)) for p, _ in packets]}")
        print("  crafting table placed at (0, 4, 0)")

        # Give logs *before* opening: a creative slot write is a creative-screen
        # packet, so the server treats it as "the client left the container" and
        # drops the window. Doing it now keeps the table open below.
        give(bot, CREATIVE_HOTBAR0, ITEM_OAK_LOG, 4)
        time.sleep(0.2)
        drain(bot, 0.5)

        # --- open the crafting table -----------------------------------------
        menu = Menu(bot)
        place(bot, 0, GROUND_Y + 1, 0, 1, 2)
        packets = menu.pump(2.0)
        opened = find(packets, CB_OPEN_SCREEN)
        assert opened is not None, (
            f"right-clicking the table produced no open_screen: "
            f"{[(hex(p)) for p, _ in packets]}")
        os_window, os_menu, _ = parse_open_screen(opened)
        assert os_menu == MENU_CRAFTING, (
            f"expected the crafting menu (12), got menu {os_menu}")
        # The content must name the *same* window open_screen just opened. A
        # crafting table has no block container behind it, so it is easy to fall
        # back to "no container => window 0" when writing the content — and a
        # real client ignores content whose container id is not the one
        # open_screen gave it, then drops every click as a stale window.
        content = find(packets, CB_CONTAINER_SET_CONTENT)
        assert content is not None, "open_screen without container_set_content"
        cw, _, _, _ = decode_content(content)
        assert cw == os_window, (
            f"container_set_content names window {cw} but open_screen opened "
            f"{os_window} — the client will ignore the content and its clicks")
        assert menu.window == os_window, (
            f"the tracked window must stay {os_window}, got {menu.window}")
        assert menu.slots is not None, "open_screen without container_set_content"
        assert len(menu.slots) == CRAFTING_MENU_SIZE, (
            f"a crafting table has {CRAFTING_MENU_SIZE} slots, got {len(menu.slots)}")
        assert menu.slots[PM_RESULT] == (0, 0), "a fresh table has an empty result"
        assert menu.slots[CT_HOTBAR_FIRST] == (ITEM_OAK_LOG, 4), (
            f"hotbar 0 is menu slot {CT_HOTBAR_FIRST} and should hold 4 logs, got "
            f"{menu.slots[CT_HOTBAR_FIRST]}")
        assert all(s == (0, 0) for i, s in enumerate(menu.slots) if i != CT_HOTBAR_FIRST), (
            "a fresh crafting table must be otherwise empty")
        print(f"  opened window {menu.window} (menu {menu.menu_id}, "
              f"{len(menu.slots)} slots, state {menu.state})")

        # --- craft one output by hand ----------------------------------------
        # Pick the logs up, right-click one into grid cell 0, put the rest back.
        menu.click(CT_HOTBAR_FIRST, 0, PICKUP)
        assert menu.cursor == (ITEM_OAK_LOG, 4), (
            f"picking up hotbar 0 should fill the cursor with 4 logs, got {menu.cursor}")
        assert menu.slot(CT_HOTBAR_FIRST) == (0, 0), "the source slot must be empty"
        menu.click(CT_GRID_FIRST, 1, PICKUP)  # right-click: one item into the grid
        assert menu.slot(CT_GRID_FIRST) == (ITEM_OAK_LOG, 1), (
            f"the grid cell should hold one log, got {menu.slot(CT_GRID_FIRST)}")
        assert menu.cursor == (ITEM_OAK_LOG, 3), (
            f"the cursor should have 3 logs left, got {menu.cursor}")
        assert menu.slot(PM_RESULT) == (ITEM_OAK_PLANKS, 4), (
            "one oak log must derive 4 oak planks in the result slot, got "
            f"{menu.slot(PM_RESULT)}")
        print("  one log in the grid derived 4 oak planks")
        menu.click(CT_HOTBAR_FIRST, 0, PICKUP)  # put the 3 logs back
        assert menu.cursor == (0, 0), f"the cursor should be empty, got {menu.cursor}"
        assert menu.slot(CT_HOTBAR_FIRST) == (ITEM_OAK_LOG, 3)

        # Take the result with an empty cursor. ResultSlot.onTake consumes one
        # item from every non-empty grid cell, so the log must go.
        menu.click(PM_RESULT, 0, PICKUP)
        assert menu.cursor == (ITEM_OAK_PLANKS, 4), (
            f"taking the result should put 4 planks on the cursor, got {menu.cursor}")
        assert menu.slot(CT_GRID_FIRST) == (0, 0), (
            f"the log must be consumed by the craft, got {menu.slot(CT_GRID_FIRST)}")
        assert menu.slot(PM_RESULT) == (0, 0), "the result must be re-derived to empty"
        print("  took the 4 planks; the grid cell was consumed")
        menu.click(CT_MAIN_FIRST, 0, PICKUP)  # deposit into the empty first main slot
        assert menu.cursor == (0, 0)
        assert menu.slot(CT_MAIN_FIRST) == (ITEM_OAK_PLANKS, 4), (
            f"the crafted planks should be in the inventory, got {menu.slot(CT_MAIN_FIRST)}")

        # --- shift-clicking an ingredient fills the grid ----------------------
        # CraftingMenu.quickMoveStack tries the 3x3 grid *before* it swaps
        # main <-> hotbar, so a shift-click on a log in the hotbar must land in
        # the grid rather than the main inventory and derive the result. (The
        # player menu's own 2x2 deliberately does not do this — vanilla only
        # auto-fills a crafting table's grid.)
        assert menu.slot(CT_HOTBAR_FIRST) == (ITEM_OAK_LOG, 3)
        menu.click(CT_HOTBAR_FIRST, 0, QUICK_MOVE)
        assert menu.slot(CT_HOTBAR_FIRST) == (0, 0), (
            f"the shift-clicked logs must leave the hotbar, got {menu.slot(CT_HOTBAR_FIRST)}")
        assert menu.slot(CT_GRID_FIRST) == (ITEM_OAK_LOG, 3), (
            "a shift-click on an ingredient must fill the crafting grid, got "
            f"{menu.slot(CT_GRID_FIRST)}")
        assert menu.slot(PM_RESULT) == (ITEM_OAK_PLANKS, 4), (
            "the auto-filled grid must derive the result, got "
            f"{menu.slot(PM_RESULT)}")
        assert menu.cursor == (0, 0), "a shift-click never touches the cursor"
        print("  shift-click filled the grid with 3 logs")

        # --- shift-click the result crafts repeatedly -------------------------
        # The server must loop, consuming one log and adding 4 planks each time.
        menu.click(PM_RESULT, 0, QUICK_MOVE)
        # 3 crafts happen (one log each) -> 12 planks, merged onto the 4 already
        # in the first main slot.
        assert menu.slot(CT_MAIN_FIRST) == (ITEM_OAK_PLANKS, 16), (
            "a shift-click on the output must craft repeatedly; the first main "
            f"slot should hold 4 + 12 planks, got {menu.slot(CT_MAIN_FIRST)}")
        assert menu.slot(CT_GRID_FIRST) == (0, 0), (
            f"all 3 logs must be consumed, got {menu.slot(CT_GRID_FIRST)}")
        assert menu.slot(PM_RESULT) == (0, 0), "the grid is empty, so the result is too"
        assert menu.cursor == (0, 0), "a shift-click never touches the cursor"
        print("  shift-click crafted 3x (12 planks) into the inventory")

        # --- the 2x2 player menu crafts too ----------------------------------
        # Closing the table hands its (empty) grid back and re-states the player
        # menu, window 0.
        bot.send(SB_CLOSE_WINDOW, varint(menu.window))
        menu.pump(1.5)
        assert menu.window == 0, f"after closing, window 0 is the player menu, got {menu.window}"
        assert menu.slots is not None and len(menu.slots) == PLAYER_MENU_SIZE, (
            f"the player menu has {PLAYER_MENU_SIZE} slots")
        # The 16 planks are main inventory slot 0, which the player menu shows at
        # slot 9 (armour 5..8 pushes main down).
        assert menu.slot(PM_MAIN_FIRST) == (ITEM_OAK_PLANKS, 16), (
            f"the planks should be in player menu slot {PM_MAIN_FIRST}, got "
            f"{menu.slot(PM_MAIN_FIRST)}")
        print("  closed the table; the player menu shows 16 planks in slot 9")

        # Two planks stacked vertically (grid cells 0 and 2 = menu slots 1 and 3)
        # make 4 sticks.
        menu.click(PM_MAIN_FIRST, 0, PICKUP)          # pick up all 16 planks
        menu.click(PM_GRID_FIRST, 1, PICKUP)          # one into cell 0
        menu.click(PM_GRID_FIRST + 2, 1, PICKUP)      # one into cell 2
        assert menu.slot(PM_GRID_FIRST) == (ITEM_OAK_PLANKS, 1)
        assert menu.slot(PM_GRID_FIRST + 2) == (ITEM_OAK_PLANKS, 1)
        assert menu.slot(PM_RESULT) == (ITEM_STICK, 4), (
            f"two stacked planks in the 2x2 must derive 4 sticks, got {menu.slot(PM_RESULT)}")
        print("  the player's 2x2 derived 4 sticks")
        menu.click(PM_MAIN_FIRST, 0, PICKUP)          # put the 14 planks back
        assert menu.slot(PM_MAIN_FIRST) == (ITEM_OAK_PLANKS, 14)
        assert menu.cursor == (0, 0)
        menu.click(PM_RESULT, 0, PICKUP)              # take the sticks
        assert menu.cursor == (ITEM_STICK, 4), (
            f"taking the sticks should fill the cursor, got {menu.cursor}")
        assert menu.slot(PM_GRID_FIRST) == (0, 0), "both planks must be consumed"
        assert menu.slot(PM_GRID_FIRST + 2) == (0, 0), "both planks must be consumed"
        menu.click(PM_MAIN_FIRST + 1, 0, PICKUP)      # deposit into the next empty main slot
        assert menu.slot(PM_MAIN_FIRST + 1) == (ITEM_STICK, 4), (
            f"the sticks should be in the inventory, got {menu.slot(PM_MAIN_FIRST + 1)}")
        assert menu.cursor == (0, 0)
        print("  crafted 4 sticks in the player's own 2x2")

        # --- smithing table ---------------------------------------------------
        # A netherite upgrade is a smithing_transform: the upgrade template in
        # slot 0, the diamond sword in slot 1, a netherite ingot in slot 2, and
        # the result at slot 3 (SmithingMenu's four own slots come *first*, so
        # the player slots shift to 4..39).
        give(bot, CREATIVE_HOTBAR0, ITEM_SMITHING_TABLE, 1)
        time.sleep(0.2)
        drain(bot, 0.5)
        place(bot, 1, GROUND_Y, 0, 1, 20)
        packets = drain(bot, 2.0)
        assert find(packets, CB_BLOCK_UPDATE) is not None, "smithing table place failed"
        # All three ingredients into the *hotbar* before opening (a creative slot
        # write drops the window): menu slots 31, 32 and 33 once the menu opens.
        give(bot, CREATIVE_HOTBAR0, ITEM_NETHERITE_TEMPLATE, 1)
        give(bot, CREATIVE_HOTBAR0 + 1, ITEM_DIAMOND_SWORD, 1)
        give(bot, CREATIVE_HOTBAR0 + 2, ITEM_NETHERITE_INGOT, 1)
        give(bot, CREATIVE_HOTBAR0 + 3, ITEM_COAL, 5)
        time.sleep(0.3)
        drain(bot, 0.8)

        place(bot, 1, GROUND_Y + 1, 0, 1, 21)
        packets = menu.pump(2.0)
        opened = find(packets, CB_OPEN_SCREEN)
        assert opened is not None, (
            f"right-clicking the smithing table produced no open_screen: "
            f"{[(hex(p)) for p, _ in packets]}")
        sm_window, sm_menu, _ = parse_open_screen(opened)
        assert sm_menu == MENU_SMITHING, (
            f"expected the smithing menu (21), got menu {sm_menu}")
        content = find(packets, CB_CONTAINER_SET_CONTENT)
        assert content is not None, "open_screen without container_set_content"
        cw, _, _, _ = decode_content(content)
        assert cw == sm_window, (
            f"container_set_content names window {cw} but open_screen opened {sm_window}")
        assert menu.slots is not None and len(menu.slots) == SMITHING_MENU_SIZE, (
            f"a smithing table has {SMITHING_MENU_SIZE} slots, got "
            f"{len(menu.slots) if menu.slots else None}")
        print(f"  opened window {sm_window} (menu {sm_menu}, {len(menu.slots)} slots)")

        # mayPlace: the template slot only takes a template. Put coal on the
        # cursor and click it there — the click must be a no-op, exactly as the
        # client's own Slot predicts.
        menu.click(SM_HOTBAR_FIRST + 3, 0, PICKUP)  # pick up the coal
        assert menu.cursor == (ITEM_COAL, 5), f"cursor should hold coal, got {menu.cursor}"
        menu.click(SM_TEMPLATE, 0, PICKUP)         # try to drop it in the template slot
        assert menu.slot(SM_TEMPLATE) == (0, 0), (
            "a smithing template slot must refuse a non-template item, got "
            f"{menu.slot(SM_TEMPLATE)}")
        assert menu.cursor == (ITEM_COAL, 5), (
            f"the refused click must leave the cursor alone, got {menu.cursor}")
        menu.click(SM_HOTBAR_FIRST + 3, 0, PICKUP)  # put the coal back
        assert menu.cursor == (0, 0)
        print("  the template slot refused a non-template item (mayPlace)")

        # Shift-clicking each ingredient routes it to the *right* input slot.
        menu.click(SM_HOTBAR_FIRST, 0, QUICK_MOVE)      # template -> slot 0
        assert menu.slot(SM_TEMPLATE) == (ITEM_NETHERITE_TEMPLATE, 1), (
            f"the template should be in input 0, got {menu.slot(SM_TEMPLATE)}")
        assert menu.slot(SM_HOTBAR_FIRST) == (0, 0), "the template must leave the hotbar"
        assert menu.slot(SM_RESULT) == (0, 0), "one input is not a smithing recipe"
        menu.click(SM_HOTBAR_FIRST + 1, 0, QUICK_MOVE)  # diamond sword -> slot 1
        assert menu.slot(SM_BASE) == (ITEM_DIAMOND_SWORD, 1), (
            f"the sword should be in input 1, got {menu.slot(SM_BASE)}")
        menu.click(SM_HOTBAR_FIRST + 2, 0, QUICK_MOVE)  # netherite ingot -> slot 2
        assert menu.slot(SM_ADDITION) == (ITEM_NETHERITE_INGOT, 1), (
            f"the ingot should be in input 2, got {menu.slot(SM_ADDITION)}")
        assert menu.slot(SM_RESULT) == (ITEM_NETHERITE_SWORD, 1), (
            "template + diamond sword + netherite ingot must derive a netherite "
            f"sword, got {menu.slot(SM_RESULT)}")
        print("  the three inputs derived a netherite sword")

        # Taking the result consumes one of each input (SmithingMenu.onTake).
        menu.click(SM_RESULT, 0, PICKUP)
        assert menu.cursor == (ITEM_NETHERITE_SWORD, 1), (
            f"taking the result should fill the cursor, got {menu.cursor}")
        assert menu.slot(SM_TEMPLATE) == (0, 0), "the template must be consumed"
        assert menu.slot(SM_BASE) == (0, 0), "the base must be consumed"
        assert menu.slot(SM_ADDITION) == (0, 0), "the addition must be consumed"
        assert menu.slot(SM_RESULT) == (0, 0), "the result must be re-derived to empty"
        # The first two main slots already hold the planks and sticks from the
        # 2x2 section, so deposit into the next free one.
        deposit = SM_MAIN_FIRST + 2
        assert menu.slot(deposit) == (0, 0), "expected a free inventory slot"
        menu.click(deposit, 0, PICKUP)
        assert menu.slot(deposit) == (ITEM_NETHERITE_SWORD, 1), (
            f"the sword should be in the inventory, got {menu.slot(deposit)}")
        assert menu.cursor == (0, 0)
        print("  taking the netherite sword consumed all three inputs")

        print("OK — crafting and smithing work end to end")
        return 0
    finally:
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


if __name__ == "__main__":
    sys.exit(main())
