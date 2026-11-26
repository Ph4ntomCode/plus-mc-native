#!/usr/bin/env python3
"""Integration test: a translated placement and break reach the plugin block
events, and a denial behaves exactly as it does on the canonical path.

The greeter plugin is the witness. Its `[greeter] block place/break at (x, y, z):
<block> (was <previous>)` line names the cell and both canonical states, its
`/blockguard` denies either kind server-wide, and a denied action has to leave
the world and the held stack alone. The actor is a real translated session —
26.1/26.2 (775/776) over the T0 wire or 1.21.11 (774) over T1 — placing and
digging; a canonical 26.3 bot sets the scene, flips the policy and watches the
broadcast.

The two tiers share the server's single `t0_play || t1_play` handler, so the
same event has to arrive with the tier's own packet ids and its own block-state
numbering, and the restore has to be the tier's own state. Before the translated
paths fired these events a plugin could neither see nor veto a legacy client's
edits, which is the last item of `docs/PHASE9.md` §5's world-side-effects gap.

Run: translated_plugin_block_test.py /path/to/plusmc /path/to/greeter.dylib \\
        /path/to/+mc-plugin.toml [774|775|776]
"""
import math
import os
import re
import socket
import struct
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import fluid_retract_test as fixture  # noqa: E402
import plugin_test as greeter  # noqa: E402
import t0_config_test as t0  # noqa: E402
import t0_neighbour_test as t0_client  # noqa: E402
import t1_config_test as t1  # noqa: E402
import t1_neighbour_test as t1_client  # noqa: E402
import wire_client  # noqa: E402

HOST = "127.0.0.1"
STEP_TIMEOUT = 40.0
OBSERVE_SECONDS = 4.0
FIELD_RE = re.compile(r"at (-?[\d.]+), (-?[\d.]+), (-?[\d.]+)")
SUPPORTED = (774, 775, 776)

POLICY = {"place": "allow", "break": "allow"}


class Peer:
    """The translated session under test, one codec per tier."""

    def __init__(self, port, protocol, name):
        self.protocol = protocol
        self.case = t0_client.CASE_BY_PROTOCOL.get(protocol)
        if self.case is not None:
            # 775/776: the T0 wire, a raw socket the test owns.
            self.bot = None
            self.sock, self.threshold = t0_client.join_t0(port, self.case, name)
            self.sock.settimeout(1.0)
        else:
            # 774: the T1 wire, a reader-threaded bot (1.21.11 packet ids).
            self.bot = t1_client.join_t1(port, name)
            self.sock = None
            self.threshold = None

    def send(self, pid, body):
        if self.bot is not None:
            self.bot.send(pid, body)
        else:
            t0.send(self.sock, self.threshold, pid, body)

    def varint(self, value):
        return t1.varint(value) if self.bot is not None else t0.varint(value)

    def move(self, position):
        self.send(t1.PLAY_MOVE_POS if self.bot is not None else t0.PLAY_MOVE_POS,
                  struct.pack(">ddd", *position) + b"\x01")

    def carried(self, slot):
        """Select a hotbar slot on this tier's own serverbound id.

        `set_carried_item` is 0x34 on 1.21.11, 0x35 on 26.1/26.2 and 0x36 on 26.3 —
        using the canonical id on a translated wire dispatched the *wrong* packet,
        which went unnoticed while every scene sat on its starter slot 0.
        """
        if self.bot is not None:
            pid = 0x34
        else:
            pid = 0x35 if self.protocol in (775, 776) else 0x34
        self.send(pid, struct.pack(">h", slot))

    def use_item_on(self, cell, face, sequence):
        x, y, z = cell
        if self.bot is not None:
            body = (t1.varint(0) + struct.pack(">q", t1.block_position(x, y, z)) +
                    t1.varint(face) + struct.pack(">fff", 0.5, 0.5, 0.5) + b"\x00\x00" +
                    t1.varint(sequence))
            self.send(t1.SB_USE_ITEM_ON, body)
        else:
            t0.send_use_item_on(self.sock, self.threshold, x, y, z, face, sequence)

    def dig(self, cell, sequence):
        """A real STOP_DESTROY_BLOCK on this tier's own packet layout."""
        x, y, z = cell
        if self.bot is not None:
            body = (t1.varint(2) + struct.pack(">q", t1.block_position(x, y, z)) + b"\x01" +
                    t1.varint(sequence))
            self.send(t1.PLAY_PLAYER_ACTION, body)
        else:
            body = (t0.varint(2) + struct.pack(">q", t0.pack_block_pos(x, y, z)) +
                    t0.varint(0) + t0.varint(sequence))
            self.send(t0.PLAY_PLAYER_ACTION, body)

    def packets(self, seconds):
        """Every packet this client receives in a window, in arrival order."""
        if self.bot is not None:
            packets = list(wire_client.drain_quiet(self.bot, quiet=0.3, limit=seconds))
            for pid, body in packets:
                if pid == t1.PLAY_DISCONNECT:
                    raise AssertionError("the translated client was disconnected")
            return packets
        out = []
        deadline = time.time() + seconds
        while time.time() < deadline:
            try:
                pid, body = t0.read_packet(self.sock, self.threshold)
            except (socket.timeout, TimeoutError):
                continue
            if pid == t0.PLAY_DISCONNECT:
                raise AssertionError("the translated client was disconnected")
            out.append((pid, body))
        return out

    def block_update_pid(self):
        return t1.PLAY_BLOCK_UPDATE if self.bot is not None else t0.PLAY_BLOCK_UPDATE

    def updates(self, seconds):
        """Every block_update this client receives, in arrival order."""
        out = []
        for pid, body in self.packets(seconds):
            if pid != self.block_update_pid():
                continue
            if self.bot is not None:
                raw = struct.unpack(">q", body[:8])[0]
                state, _ = t1.rd_varint(body, 8)
                out.append((t1.decode_block_position(raw), state))
            else:
                out.append(fixture.read_block_update(body))
        return out

    def close(self):
        if self.bot is not None:
            self.bot.close()
        else:
            try:
                self.sock.close()
            except OSError:
                pass


def wait_for_log(log_path, needle, minimum=1, what=None):
    deadline = time.time() + STEP_TIMEOUT
    while time.time() < deadline:
        if greeter.read_log(log_path).count(needle) >= minimum:
            return
        time.sleep(0.1)
    raise AssertionError(
        f"{what or needle!r} never reached the log: {greeter.read_log(log_path)[-1500:]}")


def setblock(bot, cell, block):
    """`/setblock` one cell from the canonical bot and return the state id."""
    bot.send_chat(f"/setblock {cell[0]} {cell[1]} {cell[2]} {block}")
    updates = greeter.block_updates(greeter.drain(bot))
    assert cell in updates, f"/setblock {block} at {cell} sent no update: {updates}"
    return updates[cell]


def policy(bot, kind, mode):
    """Set one half of the greeter's block policy and wait for its reply, so the
    following packet cannot overtake the command on the wire."""
    POLICY[kind] = mode
    expected = f"(blockguard) place={POLICY['place']} break={POLICY['break']}"
    greeter.wait_for_chat(bot, lambda line: line == expected,
                          f"/blockguard {kind} {mode}", what=f"/blockguard {kind} {mode}")


def feet_cell(bot):
    """The bot's feet cell from the plugin's own `/whereami` reply."""
    seen = greeter.wait_for_chat(bot, lambda line: line.startswith("(whereami) "),
                                 "/whereami", what="/whereami reply")
    line = next(line for line in seen if line.startswith("(whereami) "))
    match = FIELD_RE.search(line)
    assert match, f"/whereami did not report a position: {line}"
    return tuple(int(math.floor(float(value))) for value in match.groups())


def states_at(updates, cell):
    return [state for at, state in updates if at == cell]


def main():
    if len(sys.argv) not in (4, 5):
        print(f"Usage: {sys.argv[0]} /path/to/plusmc /path/to/greeter.so "
              "/path/to/+mc-plugin.toml [774|775|776]", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1])
    library = os.path.realpath(sys.argv[2])
    manifest = os.path.realpath(sys.argv[3])
    protocol = int(sys.argv[4]) if len(sys.argv) > 4 else 776
    if protocol not in SUPPORTED:
        print(f"unsupported protocol {protocol}: use one of {SUPPORTED}", file=sys.stderr)
        return 1
    data_root = os.path.realpath(os.path.join(os.path.dirname(manifest), "..", "..",
                                              "data", "vanilla"))

    root = tempfile.mkdtemp(prefix=f"plusmc-translated-plugin-block-{protocol}-")
    world = os.path.join(root, "world")
    plugins_dir = greeter.write_plugin(root, manifest, library)
    log_path = os.path.join(root, "server.log")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "2000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "60000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    env["PLUSMC_AUTOSAVE_SECS"] = "0"

    proc = None
    observer = None
    peer = None
    try:
        proc, port = greeter.start(
            binary, data_root,
            ["--plugins", plugins_dir, "--world", world, "--view-distance", "2"],
            log_path, env)
        wait_for_log(log_path, "plugins: enabled greeter")

        observer = greeter.Bot("TPlugObs", port)
        observer.join()
        bx, by, bz = feet_cell(observer)

        # A support two blocks out and one up, and the air cell above it: the
        # translated client clicks the support's top face from its spawn.
        support = (bx + 2, by + 1, bz)
        target = (bx + 2, by + 2, bz)
        stone_id = setblock(observer, support, "minecraft:stone")
        assert stone_id != fixture.AIR_STATE, "stone should not be the air state"

        peer = Peer(port, protocol, f"TPlug{protocol}")
        # A session that never moved has no position of its own, so every reach
        # check would refuse the click; packets on one connection are handled in
        # order, so the click behind this move cannot overtake it.
        peer.move((bx + 0.5, float(by), bz + 0.5))
        peer.carried(0)
        time.sleep(0.3)
        peer.updates(0.5)

        # 1. A denied placement. The event's own line has to name the cell and
        # both canonical states, the client has to be sent the existing air back
        # (it predicted stone away), and no stone may appear for anyone.
        policy(observer, "place", "deny")
        peer.use_item_on(support, 1, 1)
        wait_for_log(log_path,
                     f"[greeter] block place at ({target[0]}, {target[1]}, {target[2]}): "
                     "minecraft:stone (was minecraft:air) [denied]",
                     what="the denied translated placement")
        translated = peer.updates(OBSERVE_SECONDS)
        assert states_at(translated, target) == [fixture.AIR_STATE], (
            f"the translated {protocol} client was not sent the air back: "
            f"{states_at(translated, target)}")
        updates = greeter.block_updates(greeter.drain(observer))
        assert updates.get(target) == fixture.AIR_STATE, (
            f"a denied translated placement changed the world: {updates.get(target)}")
        print(f"[A] a denied translated {protocol} placement fired the event and "
              "restored the cell", flush=True)

        # 2. The same click with the policy open lands the stone, which also
        # proves the denial did not consume the held stack.
        policy(observer, "place", "allow")
        peer.use_item_on(support, 1, 2)
        wait_for_log(log_path,
                     f"[greeter] block place at ({target[0]}, {target[1]}, {target[2]}): "
                     "minecraft:stone (was minecraft:air)",
                     minimum=2, what="the allowed translated placement")
        translated = peer.updates(OBSERVE_SECONDS)
        placed = states_at(translated, target)
        assert placed and placed[0] != fixture.AIR_STATE, (
            f"the translated {protocol} client never saw the stone: {placed}")
        # 1.20.5-1.21.11 and 26.1/26.2 number their own block states, so the
        # peer's id is the translated view of the same block, not `stone_id`.
        stone_translated = placed[0]
        updates = greeter.block_updates(greeter.drain(observer))
        assert updates.get(target) == stone_id, (
            f"the allowed translated placement did not land: {updates.get(target)}")
        print(f"[B] the same click with the policy open landed the stone ({protocol})",
              flush=True)

        # 3. A denied break. The event fires before every side effect, so the
        # block goes back out to the client that predicted it away.
        policy(observer, "break", "deny")
        peer.dig(target, 3)
        wait_for_log(log_path,
                     f"[greeter] block break at ({target[0]}, {target[1]}, {target[2]}): "
                     "minecraft:stone (was minecraft:stone) [denied]",
                     what="the denied translated break")
        translated = peer.updates(OBSERVE_SECONDS)
        assert states_at(translated, target) == [stone_translated], (
            f"the translated {protocol} client was not sent the stone back: "
            f"{states_at(translated, target)}")
        updates = greeter.block_updates(greeter.drain(observer))
        assert updates.get(target) == stone_id, (
            f"a denied translated break removed the block: {updates.get(target)}")
        print(f"[C] a denied translated {protocol} break fired the event and kept "
              "the block", flush=True)

        # 4. With the policy open the same dig clears it.
        policy(observer, "break", "allow")
        peer.dig(target, 4)
        wait_for_log(log_path,
                     f"[greeter] block break at ({target[0]}, {target[1]}, {target[2]}): "
                     "minecraft:stone (was minecraft:stone)",
                     minimum=2, what="the allowed translated break")
        translated = peer.updates(OBSERVE_SECONDS)
        assert states_at(translated, target) == [fixture.AIR_STATE], (
            f"the allowed translated break did not clear the cell: "
            f"{states_at(translated, target)}")
        updates = greeter.block_updates(greeter.drain(observer))
        assert updates.get(target) == fixture.AIR_STATE, (
            f"the allowed translated break left the block: {updates.get(target)}")
        print(f"[D] translated {protocol} placement and breaking fire the plugin "
              "block events", flush=True)
    finally:
        if peer is not None:
            peer.close()
        if observer is not None:
            observer.close()
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=20)
            except Exception:  # noqa: BLE001 - the assertions above are the report
                proc.kill()
    return 0


if __name__ == "__main__":
    sys.exit(main())
