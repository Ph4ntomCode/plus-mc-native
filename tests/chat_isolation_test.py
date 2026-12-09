#!/usr/bin/env python3
"""End to end: a chat queued for a peer that is not reading is still delivered.

Server-authored packets go into a per-session outbound mailbox, and only that
session's own pump thread writes its socket. This test drives that path with
three real clients:

  * A and C join normally;
  * B joins and then abandons its read side, so the spawn burst and a chat line
    back up behind a peer that is taking nothing;
  * A chats, C must still see the line promptly;
  * B then starts reading again and must receive *both* chat lines, in order,
    out of the box it queued into while it was not reading.

The last check is what makes this test fail when the queue is broken: a mailbox
that drops frames for a peer that is behind, or a pump that never wakes, leaves
B without the chat. It also fails if the frame does not survive the round trip
through `encode_frame` and the pump's `write_all`.

The *timing* proof that a blocked transport cannot delay a publisher lives in
tests/outbound_mailbox_test.cpp, which drives the queue with a stream that
blocks in `write_all`. This file cannot be that proof: whether the server's send
to B actually blocks is up to the host's TCP stack, and macOS autotunes the
peer's receive buffer large enough to absorb the whole spawn burst. The delivery
check below does not depend on any of that.

Usage: chat_isolation_test.py /path/to/plusmc
"""

import os
import pathlib
import socket
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import join_test as jt  # noqa: E402  (the full-join client, reused as-is)
from wire_client import varint  # noqa: E402

HOST = jt.HOST
VIEW_DISTANCE = 5
SERVERBOUND_CHAT = 0x09
CLIENTBOUND_SYSTEM_CHAT = 0x7C
# A healthy player must get the line in far less than the 15 s send timeout the
# old fan-out could inherit from a peer. Generous, since this is not the proof.
PROBE_BUDGET_S = 3.0
# B must receive what was queued for it once it reads again. Its backlog is a
# spawn burst, so this is a drain budget, not a latency claim.
DRAIN_BUDGET_S = 20.0


def send_chat(client, message: str) -> None:
    """Serverbound Chat (0x09) at 26.3: message, timestamp, salt, signature
    presence, last-seen list, and the acknowledged flag — the shape join_test
    uses, which the engine accepts as an unsigned client message."""
    body = (varint(len(message)) + message.encode() +
            struct.pack(">q", int(time.time() * 1000)) + struct.pack(">q", 0) +
            b"\x00" + varint(0) + b"\x00\x00\x00" + b"\x01")
    client.send_pkt(SERVERBOUND_CHAT, body)


def wait_for_chat(client, needle: str, deadline: float) -> bool:
    """Reads one client's system chat until `needle` arrives or time runs out."""
    while time.monotonic() < deadline:
        try:
            pid, body = client.read_pkt(timeout=max(0.05, deadline - time.monotonic()))
        except socket.timeout:
            return False
        if pid == CLIENTBOUND_SYSTEM_CHAT and needle in jt.chat_text(body):
            return True
    return False


def main() -> int:
    binary = jt.BIN
    if binary is None:
        print("usage: chat_isolation_test.py /path/to/plusmc", file=sys.stderr)
        return 2
    data_root = pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla"
    if not data_root.is_dir():
        print("SKIP: no data/vanilla extraction present; run tools/vanilla-data",
              file=sys.stderr)
        return 77

    env = dict(os.environ)
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    proc, port = jt.wire_client.start_server(
        [str(binary), "--host", HOST, "--port", "0", "--motd", "chat isolation",
         "--offline-mode", "--view-distance", str(VIEW_DISTANCE),
         "--data", str(data_root)],
        jt.wait_for_listen_line, env=env)

    a = c = b = None
    try:
        a = jt.Client("ChatA", port)
        a.join()
        c = jt.Client("ChatC", port)
        c.join()

        # B is a real client through login and configuration, but the moment
        # Join Game arrives its read side is abandoned: the spawn burst behind
        # it is never drained and the chat line below is queued, not written.
        b = jt.Client("ChatB", port)
        b.reader.start = lambda: None
        b.join()

        prime = "prime"
        probe = "isolation-probe"
        send_chat(a, prime)
        time.sleep(0.2)

        start = time.monotonic()
        send_chat(a, probe)
        received = wait_for_chat(c, probe, start + PROBE_BUDGET_S)
        elapsed = time.monotonic() - start
        assert received, (f"the chat never reached a good player within "
                          f"{PROBE_BUDGET_S:.1f}s (waited {elapsed:.1f}s)")
        print(f"healthy player: chat arrived in {elapsed * 1000:.0f} ms "
              f"while another peer was not reading")

        # ...and the peer that was not reading must still get both lines once it
        # reads again. This is the mailbox's job: the frames were queued while
        # its transport was idle, and its own pump has to deliver them.
        b.reader.start()
        deadline = time.monotonic() + DRAIN_BUDGET_S
        assert wait_for_chat(b, prime, deadline), (
            "the peer that stopped reading never received the chat queued for it")
        assert wait_for_chat(b, probe, deadline), (
            "the peer that stopped reading missed the second queued chat line")
        print("stalled peer: both queued chat lines arrived after it read again")
        print("PASS")
        return 0
    finally:
        for client in (a, c, b):
            if client is not None:
                try:
                    client.close()
                except OSError:
                    pass
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except Exception:  # noqa: BLE001 — a test teardown, not an assertion
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
