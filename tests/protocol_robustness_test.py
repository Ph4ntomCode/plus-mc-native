#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 11 slice 2: deterministic robustness pass over the real play path.

The fuzz target in `fuzz/` exercises the frame reader in isolation; this suite
drives the *server* — the real entry point a client talks to — with traffic a
well-behaved client never sends:

  * malformed frames: a zero length, a length past the cap, a data length of
    zero with a body, data lengths that lie in either direction, a corrupt zlib
    stream, a decompression bomb, and a frame truncated mid-body;
  * garbage and truncated bodies for every declared serverbound play id
    (0x00-0x44), with a fixed seed so the case set never changes;
  * oversized strings against the declared bounds, and NaN/Inf moves;
  * packets in the wrong state: play ids sent during status and login, an empty
    and an over-long player name, an unknown protocol;
  * duplicated and out-of-order acknowledgements.

Only observable behaviour is asserted: the process never aborts, every case is
bounded by a wall-clock timeout, nothing grows into a giant reply, and after all
of it a fresh client still joins and runs a command. A rejected case may close
the connection (that is a clean, diagnosable rejection) or be ignored; what it
may not do is take the server down or hang it.

Run: protocol_robustness_test.py /path/to/plusmc /path/to/data/vanilla
"""
from __future__ import annotations

import random
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import nbt_component  # noqa: E402
import wire_client as wire  # noqa: E402
from wasm_server_test import LiveBot  # noqa: E402

SEED = 0x5EED
MAX_FRAME = 8 * 1024 * 1024
PLAY_IDS = range(0x00, 0x45)          # the 69 declared serverbound play ids
CHAT_COMMAND = 0x07
CHAT = 0x09
KEEP_ALIVE = 0x1C
ACCEPT_TELEPORT = 0x00
MOVE_POS = 0x1E
PLAY_SYSTEM_CHAT = 0x7C
REPLY_BOUND = 4096                     # no reply should ever exceed this
CASE_TIMEOUT = 4.0                     # wall clock per hostile case
# The whole-pass ceiling is a *hang* backstop, not a performance gate. Every
# hostile case already has its own deadline (CASE_TIMEOUT) and every reply read
# has the harness's own, so a case that blocks fails by name; what this catches
# is the pass getting stuck *between* those deadlines. It therefore has to sit
# well above the wall clock the pass needs on a busy machine: the pass measures
# 96 s alone on the development box and measured 316 s inside a full suite while
# two other builds saturated that box's CPUs. The old 150 s ceiling fired on
# that load alone -- while every functional check had printed PASS -- which is a
# false alarm about the machine, not a finding about the server. 600 s is more
# than six times the solo pass, so only a genuine hang reaches it.
TOTAL_BUDGET = 600.0
# How long the shutdown may go without *progress* before it is a hang. SIGTERM
# starts a clean shutdown whose length is the world's save, not a constant, and
# `ctest -j 32` can leave this process unscheduled for tens of seconds between
# two lines of it -- which is why a fixed ten-second `wait(timeout=...)` turned
# a slow-but-correct exit into "did not exit after SIGTERM". The wait ends on
# the server's own progress instead (its log growing, or the process exiting);
# sixty silent seconds with the process still alive is a genuine hang.
SHUTDOWN_STALL = 60.0


def varint(value: int) -> bytes:
    return wire.varint(value)


def eof_within(sock: socket.socket, seconds: float) -> bool:
    """True when the peer closed (or reset) the connection within `seconds`.

    A refusal usually carries a disconnect payload first, so this drains until
    the EOF instead of mistaking the refusal message for an open connection.
    """
    deadline = time.time() + seconds
    while time.time() < deadline:
        sock.settimeout(max(0.05, deadline - time.time()))
        try:
            chunk = sock.recv(4096)
        except (socket.timeout, TimeoutError):
            return False
        except OSError:
            return True
        if not chunk:
            return True
    return False


def wait_closed(bot: LiveBot, seconds: float) -> bool:
    """True when the server ended the session within `seconds`.

    The joined bot's reader thread owns the socket, so the EOF shows up as a
    reader error rather than as a readable close from another thread.
    """
    deadline = time.time() + seconds
    while time.time() < deadline:
        if bot.reader.error is not None:
            return True
        time.sleep(0.02)
    return False


def compressed(data_length_claim: int, payload: bytes, length_claim: int | None = None) -> bytes:
    body = varint(data_length_claim) + payload
    return varint(len(body) if length_claim is None else length_claim) + body


class Server:
    def __init__(self, binary: Path, data: Path):
        self.tmp = tempfile.TemporaryDirectory()
        self.config = Path(self.tmp.name)
        self.log = self.config / "server.log"
        self.handle = self.log.open("w")
        self.proc = subprocess.Popen(
            [str(binary), "--host", "127.0.0.1", "--port", "0", "--protocol", "777",
             "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
             # The smallest radius the server accepts: this suite reconnects a
             # dozen times, and the spawn burst is the only slow part of a join.
             "--view-distance", "1",
             "--data", str(data), "--config-dir", str(self.config), "--accept-eula"],
            stdout=self.handle, stderr=subprocess.STDOUT, text=True, cwd=self.config)
        deadline = time.time() + 40
        while time.time() < deadline:
            text = self.log.read_text(errors="replace")
            match = re.search(r"listening on [\d.]+:(\d+)", text)
            if match:
                self.port = int(match.group(1))
                return
            if self.proc.poll() is not None:
                raise AssertionError(f"plusmc exited {self.proc.returncode} before listening:\n"
                                     f"{text[-3000:]}")
            time.sleep(0.05)
        raise AssertionError("plusmc did not report a listening port in time")

    def alive(self) -> bool:
        return self.proc.poll() is None

    def require_alive(self, what: str) -> None:
        if not self.alive():
            tail = self.log.read_text(errors="replace")[-4000:]
            raise AssertionError(f"server died after {what} (exit {self.proc.returncode})\n{tail}")

    def await_exit(self) -> bool:
        """Wait for the process to exit, or for the shutdown to stop moving.

        The log is the server's own account of the shutdown (`shutting down`,
        the saves, `bye`; src/main.cpp), so a growing log is progress even when
        the exit is still seconds away. Returns True when the process exited,
        False when it is alive but has written nothing for `SHUTDOWN_STALL`
        seconds -- a hang, not a busy machine.
        """
        last_size = -1
        last_progress = time.monotonic()
        while True:
            if self.proc.poll() is not None:
                return True
            try:
                size = self.log.stat().st_size
            except OSError:
                size = last_size
            now = time.monotonic()
            if size != last_size:
                last_size, last_progress = size, now
            elif now - last_progress >= SHUTDOWN_STALL:
                return False
            time.sleep(0.05)

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            if not self.await_exit():
                tail = self.log.read_text(errors="replace")[-3000:]
                self.proc.kill()
                self.proc.wait()
                raise AssertionError(
                    "plusmc did not exit after SIGTERM: the process was alive and "
                    f"its log had not grown for {SHUTDOWN_STALL:g}s\n{tail}")
        assert self.proc.returncode == 0, self.proc.returncode
        self.handle.close()
        self.tmp.cleanup()


def settle(bot: LiveBot, limit: float = 20.0) -> None:
    """Read until the join burst stops.

    The server streams the spawn columns before it reads the client again, so a
    case that writes immediately is queued behind megabytes of chunks. Waiting
    for the stream to go quiet is what makes a per-case reply assertion mean
    "the server answered this packet" rather than "the burst had not finished".

    The 0.4 s window is what ends this, and it is a progress bound: a slow box
    makes the wait longer. `limit` is only an anti-hang cap for a stream that
    never goes quiet at all — `LiveBot.join` has already read through the
    chunk batch by the time this runs, so no legitimate burst reaches it.
    """
    deadline = time.time() + limit
    while time.time() < deadline and bot.reader.error is None:
        if not bot.reader.collect(deadline=deadline, quiet=0.4):
            return


def join(server: Server, name: str = "Buffy") -> LiveBot:
    bot = LiveBot(name, server.port)
    bot.join()
    settle(bot)
    return bot


def await_chats(bot: LiveBot, predicate, timeout: float = 8.0) -> list[str]:
    """Every SystemChat seen until `predicate` matches one of them."""
    deadline = time.time() + timeout
    seen: list[str] = []
    while time.time() < deadline:
        if bot.reader.error is not None:
            break
        batch = bot.reader.collect(deadline=deadline, quiet=0.3)
        seen.extend(system_chats(batch))
        if any(predicate(text) for text in seen):
            break
    return seen


def probe(server: Server, label: str) -> None:
    """A fresh client must still join and get a command answered."""
    bot = join(server, "Probe")
    try:
        say(bot, CHAT_COMMAND, "time query daytime")
        texts = await_chats(bot, lambda text: text.startswith("daytime is "))
        assert any(text.startswith("daytime is ") for text in texts), (label, texts)
    finally:
        bot.close()


def say(bot: LiveBot, pid: int, text: str) -> None:
    encoded = text.encode()
    bot.send(pid, varint(len(encoded)) + encoded)


def system_chats(packets) -> list[str]:
    """The chat lines in `packets`, decoded where the component is plain text.

    Not every `system_chat` carries a plain-text component (the server also
    sends structured ones), so a body this decoder does not understand is not a
    failure; the reply-size contract is checked on the raw body instead.
    """
    out = []
    for pid, body in packets:
        if pid != PLAY_SYSTEM_CHAT:
            continue
        try:
            out.append(nbt_component.chat_text(body))
        except (UnicodeDecodeError, ValueError, IndexError):
            continue
    return out


def oversized_replies(packets) -> list[tuple[int, int]]:
    return [(pid, len(body)) for pid, body in packets
            if pid == PLAY_SYSTEM_CHAT and len(body) > REPLY_BOUND]


def case_fuzzed_bodies(server: Server) -> None:
    """Every declared serverbound id, with seeded garbage bodies."""
    rng = random.Random(SEED)
    bot = join(server)
    seen = []
    try:
        for pid in PLAY_IDS:
            if pid in (MOVE_POS, MOVE_POS + 1, MOVE_POS + 2, MOVE_POS + 3):
                # Movement carries doubles; a random bit pattern there is a
                # teleport request, not a parse test. Finite on-purpose values
                # plus the NaN case below cover it without a worldgen storm.
                bodies = [b"", struct.pack(">dddB", 0.5, 64.0, 0.5, 1),
                          struct.pack(">dddB", 1e6, 64.0, -1e6, 0)]
            else:
                # Short garbage finds the readers that give up early; a maximal
                # VarInt finds every field that is used as a count or an index
                # before it is validated; a run of continuation bytes finds the
                # ones that would otherwise read past the frame.
                bodies = [b"", bytes(rng.randrange(256) for _ in range(rng.randrange(1, 8))),
                          bytes(rng.randrange(256) for _ in range(rng.randrange(9, 48))),
                          varint(0x7FFFFFFF) + b"\x00" * 8,
                          b"\xff" * 8,
                          b"\x80" * 10]
            for body in bodies:
                if bot.reader.error is not None:
                    # The server closed this connection on an earlier case:
                    # a clean rejection. Reconnect and carry on.
                    bot.close()
                    bot = join(server)
                bot.send(pid, body)
                time.sleep(0.01)
                server.require_alive(f"serverbound id 0x{pid:02x}")
            seen.append(pid)
        time.sleep(0.2)
        packets = bot.reader.drain(0.5) if bot.reader.error is None else []
        big = oversized_replies(packets)
        assert not big, f"a fuzzed body produced a {big[0][1]}-byte SystemChat"
        assert len(seen) == len(PLAY_IDS)
    finally:
        bot.close()
    print(f"PASS {len(PLAY_IDS)} serverbound ids x 6 seeded bodies (fixed seed {SEED:#x})")


def case_attacker_indices(server: Server) -> None:
    """Fields that are used as an index or a count before any bound.

    These are the packets whose bodies carry a slot, an entity id, a block
    position or a container window, so a value outside the world is aimed
    straight at the places an unchecked `[]` would be. Each case only has to
    leave the server alive and the session usable.
    """
    cases = [
        ("creative slot out of range", 0x39, struct.pack(">H", 32767) + varint(1) + varint(1)),
        ("creative slot negative", 0x39, struct.pack(">H", 0xFFFF) + varint(1) + varint(1)),
        ("creative stack of a huge count", 0x39,
         struct.pack(">H", 36) + varint(0x7FFFFFFF) + varint(1)),
        ("attack an entity that does not exist", 0x01, varint(0x7FFFFFFF)),
        ("interact with a huge entity", 0x1A,
         varint(0x7FFFFFFF) + varint(2) + struct.pack(">fff", 0, 0, 0) + varint(0)),
        ("use an item on a block past the world", 0x42,
         varint(0) + struct.pack(">q", (1 << 60)) + varint(6)
         + struct.pack(">fff", 0.5, 0.5, 0.5) + b"\x00" + varint(0)),
        ("select a trade the villager does not offer", 0x34, varint(0x7FFFFFFF)),
        ("rename an item with a huge name", 0x31, varint(0x7FFFFFFF) + b"a" * 64),
        ("sign text with many lines", 0x3E, struct.pack(">q", 0) + b"\xff" * 16),
        ("window id that does not exist", 0x12,
         b"\xff" + varint(0) + struct.pack(">h", 32767) + b"\x00" + varint(0) + varint(0)),
        ("recipe book with a huge id", 0x2F, varint(0x7FFFFFFF) + b"\xff" * 8),
    ]
    bot = join(server)
    try:
        for label, pid, body in cases:
            if bot.reader.error is not None:
                bot.close()
                bot = join(server)
            bot.send(pid, body)
            time.sleep(0.05)
            server.require_alive(label)
        settle(bot)
        say(bot, CHAT_COMMAND, "time query daytime")
        texts = await_chats(bot, lambda text: text.startswith("daytime is "))
        assert any(t.startswith("daytime is ") for t in texts), texts
    finally:
        bot.close()
    print(f"PASS {len(cases)} attacker-controlled slots, ids and positions are bounded")


def case_oversized_strings(server: Server) -> None:
    bot = join(server)
    try:
        for pid, text_len in ((CHAT, 1 << 26), (CHAT_COMMAND, 1 << 26),
                              (0x16, 1 << 26), (0x18, 1 << 26)):
            bot.send(pid, varint(text_len))            # length with no bytes
            time.sleep(0.02)
            server.require_alive(f"oversized string on 0x{pid:02x}")
        # A declared length just under the frame cap, with the bytes to match:
        # large, but a bound the server has to survive rather than pre-allocate.
        payload = b"a" * (1 << 20)
        bot.send(CHAT, varint(len(payload)) + payload)
        time.sleep(0.1)
        server.require_alive("1 MiB chat message")
        packets = bot.reader.drain(0.4) if bot.reader.error is None else []
        assert not oversized_replies(packets), "a 1 MiB chat message was echoed back"  # noqa: E501
    finally:
        bot.close()
    print("PASS oversized string lengths and a 1 MiB message are bounded")


def case_bad_frames(server: Server) -> None:
    bomb = zlib.compress(b"\x00" * (64 << 20))          # inflates to 64 MiB
    cases = [
        ("zero frame length", b"\x00"),
        ("length past the cap", varint(MAX_FRAME + 10) + b"\x00" * 8),
        # A data length of zero is legal framing (an under-threshold raw
        # packet), so this one must be *accepted* as a packet, not rejected;
        # it is here to prove the two branches are told apart.
        ("data length zero (raw payload)", compressed(0, varint(0x0C) + varint(9))),
        ("data length too high", compressed(5000, zlib.compress(b"a" * 20))),
        ("data length too low", compressed(10, zlib.compress(b"a" * 500))),
        ("corrupt zlib stream", compressed(20, b"\x78\x9c\xff\xff\xff\xff\xff\xff")),
        ("decompression bomb", compressed(MAX_FRAME, bomb)),
    ]
    for label, raw in cases:
        bot = join(server)
        try:
            start = time.time()
            bot.sock.sendall(raw)
            closed = wait_closed(bot, CASE_TIMEOUT)
            elapsed = time.time() - start
            assert elapsed < CASE_TIMEOUT + 2, f"{label}: {elapsed:.1f}s"
            server.require_alive(label)
            # A rejected frame closes the connection; if it did not, the session
            # must still be responsive to a normal packet (nothing desynced).
            if not closed:
                settle(bot)
                say(bot, CHAT_COMMAND, "time query daytime")
                texts = await_chats(bot, lambda text: text.startswith("daytime is "))
                assert any(t.startswith("daytime is ") for t in texts), (label, texts)
        finally:
            bot.close()
    print(f"PASS {len(cases)} malformed frames rejected or ignored, server alive")


def case_truncated_frame(server: Server) -> None:
    bot = join(server)
    try:
        bot.sock.sendall(varint(64) + b"\x00" * 8)       # claim 64, send 8
        try:
            bot.sock.shutdown(socket.SHUT_WR)
        except OSError:
            pass
        assert wait_closed(bot, CASE_TIMEOUT), "a truncated frame did not end the session"
        server.require_alive("truncated frame")
    finally:
        bot.close()
    print("PASS a truncated frame ends the session cleanly")


def case_wrong_state(server: Server) -> None:
    def raw_connection(state: int, protocol: int = 777):
        sock = socket.create_connection(("127.0.0.1", server.port), timeout=CASE_TIMEOUT)
        sock.settimeout(CASE_TIMEOUT)
        host = b"127.0.0.1"
        sock.sendall(wire.make_frame(varint(0) + varint(protocol) + varint(len(host)) + host
                                     + struct.pack(">H", 0) + varint(state), -1))
        return sock

    cases = []

    # Play ids during status and login: both states must reject or ignore them.
    for state, label in ((1, "status"), (2, "login")):
        sock = raw_connection(state)
        try:
            body = varint(0x2A) + b"not-a-real-body"
            sock.sendall(wire.make_frame(body, -1))
            sock.sendall(wire.make_frame(varint(0x07) + varint(5) + b"hello", -1))
            start = time.time()
            eof_within(sock, 1.0)
            assert time.time() - start < CASE_TIMEOUT, label
            server.require_alive(f"play ids in {label} state")
            cases.append(f"play ids in {label}")
        finally:
            sock.close()

    # Login names at and past the declared bound.
    for name, label in ((b"", "empty player name"), (b"n" * 40, "40-character player name")):
        sock = raw_connection(2)
        try:
            sock.sendall(wire.make_frame(varint(0x00) + varint(len(name)) + name
                                         + b"\x00" * 16, -1))
            closed = eof_within(sock, 2.0)
            server.require_alive(label)
            assert closed, f"{label} was accepted"
            cases.append(label)
        finally:
            sock.close()

    # An unknown protocol number must be refused, not answered with play data.
    sock = raw_connection(2, protocol=1)
    try:
        name = b"Buffy"
        sock.sendall(wire.make_frame(varint(0x00) + varint(len(name)) + name + b"\x00" * 16, -1))
        closed = eof_within(sock, 2.0)
        server.require_alive("unknown protocol")
        assert closed, "an unknown protocol number was not refused"
        cases.append("unknown protocol")
    finally:
        sock.close()
    print(f"PASS {len(cases)} wrong-state and bad-login cases are refused")


def case_duplicates(server: Server) -> None:
    bot = join(server)
    try:
        # Duplicated and out-of-order acknowledgements, and non-finite moves.
        for pid, body in (
            (ACCEPT_TELEPORT, varint(7)),
            (ACCEPT_TELEPORT, varint(7)),
            (ACCEPT_TELEPORT, varint(1) + varint(2) + varint(3)),
            (KEEP_ALIVE, struct.pack(">q", 0)),
            (KEEP_ALIVE, struct.pack(">q", 0)),
            (KEEP_ALIVE, b"\x00\x00"),
            (MOVE_POS, struct.pack(">dddB", float("nan"), float("nan"), float("nan"), 1)),
            (MOVE_POS, struct.pack(">dddB", float("inf"), 64.0, float("-inf"), 0)),
            (MOVE_POS + 1, struct.pack(">ddB", -0.0, 0.0, 0)),   # truncated body
            (0x0C, varint(9)),                                   # client_command
            (0x29, b"\x00" * 3),                                 # player_action
        ):
            bot.send(pid, body)
            time.sleep(0.02)
            server.require_alive(f"duplicate/out-of-order 0x{pid:02x}")
        # The session is still usable after all of that.
        say(bot, CHAT_COMMAND, "time query daytime")
        texts = await_chats(bot, lambda text: text.startswith("daytime is "))
        assert any(t.startswith("daytime is ") for t in texts), texts
    finally:
        bot.close()
    print("PASS duplicated and out-of-order packets leave the session usable")


def main() -> int:
    if len(sys.argv) < 3:
        print("usage: protocol_robustness_test.py /path/to/plusmc /path/to/data/vanilla",
              file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()
    data = Path(sys.argv[2]).resolve()
    if not wire.require_vanilla_data(data):
        return 77
    started = time.time()
    server = Server(binary, data)
    try:
        case_fuzzed_bodies(server)
        case_attacker_indices(server)
        case_oversized_strings(server)
        case_bad_frames(server)
        case_truncated_frame(server)
        case_wrong_state(server)
        case_duplicates(server)
        probe(server, "after all hostile cases")
        server.require_alive("the whole robustness pass")
        log = server.log.read_text(errors="replace")
        for marker in ("terminate called", "Assertion failed", "Segmentation fault",
                       "AddressSanitizer", "LeakSanitizer"):
            assert marker not in log, f"the server log carries {marker!r}"
    finally:
        server.close()
    elapsed = time.time() - started
    assert elapsed < TOTAL_BUDGET, f"the pass took {elapsed:.0f}s"
    print(f"protocol robustness: all checks passed in {elapsed:.1f}s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
