#!/usr/bin/env python3
"""End to end: a server message queued for a translated peer still arrives.

`/say` reaches both registries: `fan_out_players` for canonical players and
`fan_out_legacy_chat` for translated ones. Both copy the recipients' mailboxes
under their registry lock and then queue the frame, so nothing here writes a
socket under a registry lock. Only the session's own thread writes its transport:
for a translated peer that is the play loop, which drains the queue once per
turn on its 50 ms idle tick. This test drives that path with a real canonical
operator and a real translated (26.2 / 776) client:

  * A joins as an operator and B joins on the translated wire;
  * B abandons its read side, so its spawn burst piles up in the kernel's send
    buffer and never reaches B. The line below is queued in B's mailbox and
    written by B's play loop into that same backlog;
  * A sends `/say ...`, which must come back to A promptly, and a `/msg` to B;
  * B then reads again and must receive both lines.

The last check fails when the translated queue is broken: an unset
`LegacyPeer::outbox`, a loop that never drains the box, or a frame dropped
instead of queued leaves B without the line.

The *timing* proof that a blocked transport cannot delay a publisher lives in
tests/outbound_mailbox_test.cpp. This file cannot be that proof: whether the
server's send to B actually blocks is up to the host's TCP stack, and macOS
autotunes the peer's receive buffer. The delivery check below does not depend
on that.

Usage: translated_chat_isolation_test.py /path/to/plusmc [775|776]
"""

import json
import os
import pathlib
import socket
import struct
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import join_test as jt  # noqa: E402  (the full-join canonical client, reused)
import t0_config_test as t0  # noqa: E402
import t0_neighbour_test as t0_client  # noqa: E402  (the translated join)
from wire_client import varint  # noqa: E402

HOST = jt.HOST
VIEW_DISTANCE = 5
SERVERBOUND_CHAT = 0x09
CLIENTBOUND_SYSTEM_CHAT = 0x7C
# A healthy operator must get the line in far less than the 15 s send timeout
# the old write-under-the-lock fan-out could inherit from a peer.
PROBE_BUDGET_S = 3.0
# B's backlog is a spawn burst, so this is a drain budget, not a latency claim.
DRAIN_BUDGET_S = 25.0


def send_chat(client, message: str) -> None:
    """Serverbound Chat (0x09) at 26.3: message, timestamp, salt, signature
    presence, last-seen list, and the acknowledged flag — the shape join_test
    uses, which the engine accepts as an unsigned client message. A leading '/'
    makes it a command."""
    body = (varint(len(message)) + message.encode() +
            struct.pack(">q", int(time.time() * 1000)) + struct.pack(">q", 0) +
            b"\x00" + varint(0) + b"\x00\x00\x00" + b"\x01")
    client.send_pkt(SERVERBOUND_CHAT, body)


def wait_for_canonical_chat(client, needle: str, deadline: float) -> bool:
    while time.monotonic() < deadline:
        try:
            pid, body = client.read_pkt(timeout=max(0.05, deadline - time.monotonic()))
        except socket.timeout:
            return False
        if pid == CLIENTBOUND_SYSTEM_CHAT and needle in jt.chat_text(body):
            return True
    return False


def wait_for_translated_chat(sock, threshold: int, needle: str, deadline: float) -> bool:
    """Reads the translated socket until a packet body carries `needle`.

    The body is only searched, not decoded: the T0 System Chat carries the text
    as a component whose layout is the release's own, and the check is delivery,
    not the encoding."""
    wanted = needle.encode()
    while time.monotonic() < deadline:
        sock.settimeout(max(0.05, deadline - time.monotonic()))
        try:
            _pid, body = t0.read_packet(sock, threshold)
        except (socket.timeout, OSError):
            return False
        if wanted in body:
            return True
    return False


def main() -> int:
    binary = jt.BIN
    if binary is None:
        print("usage: translated_chat_isolation_test.py /path/to/plusmc [775|776]",
              file=sys.stderr)
        return 2
    protocol = int(sys.argv[2]) if len(sys.argv) > 2 else 776
    if protocol not in t0_client.CASE_BY_PROTOCOL:
        print(f"unsupported translated protocol {protocol}: use 775 or 776",
              file=sys.stderr)
        return 2
    data_root = pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla"
    if not data_root.is_dir():
        print("SKIP: no data/vanilla extraction present; run tools/vanilla-data",
              file=sys.stderr)
        return 77

    config_dir = pathlib.Path(tempfile.mkdtemp(prefix="plusmc-translated-chat-isolation-"))
    (config_dir / "eula.txt").write_text("eula=true\n", encoding="utf-8")
    # `/say` is gated on ops.json like every other command (a non-empty list
    # restricts commands to operators, so the witness has to be one).
    (config_dir / "ops.json").write_text(json.dumps([{"name": "IsoA", "level": 4}]),
                                        encoding="utf-8")

    env = dict(os.environ)
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    proc, port = jt.wire_client.start_server(
        [str(binary), "--host", HOST, "--port", "0", "--motd", "translated chat isolation",
         "--offline-mode", "--view-distance", str(VIEW_DISTANCE),
         "--config-dir", str(config_dir), "--data", str(data_root)],
        jt.wait_for_listen_line, env=env)

    a = b_sock = None
    try:
        a = jt.Client("IsoA", port)
        a.join()

        # B is a real translated client through login, configuration and play
        # entry, but from Join Game on nothing reads its socket, so the line
        # below is queued into its mailbox rather than written to a peer that
        # is taking nothing.
        b_sock, b_threshold = t0_client.join_t0(
            port, t0_client.CASE_BY_PROTOCOL[protocol], "IsoB")
        b_sock.settimeout(30)

        probe = "translated-probe"
        start = time.monotonic()
        send_chat(a, "/say " + probe)
        received = wait_for_canonical_chat(a, "[Server] " + probe, start + PROBE_BUDGET_S)
        elapsed = time.monotonic() - start
        assert received, (f"/say never came back to the operator within "
                          f"{PROBE_BUDGET_S:.1f}s (waited {elapsed:.1f}s)")
        print(f"operator: the server message arrived in {elapsed * 1000:.0f} ms "
              f"while a translated peer was not reading")

        # A direct message takes the other translated chat path
        # (`deliver_player_message`): it is queued for the same peer, not written
        # under the registry lock.
        whisper = "translated-whisper"
        send_chat(a, f"/msg IsoB {whisper}")
        time.sleep(0.3)

        # ...and the translated peer that was not reading must still get both
        # lines once it reads again: its own play loop has to write what was
        # queued.
        assert wait_for_translated_chat(b_sock, b_threshold, probe,
                                        time.monotonic() + DRAIN_BUDGET_S), (
            "the translated peer that stopped reading never received the queued "
            "server message")
        assert wait_for_translated_chat(b_sock, b_threshold, whisper,
                                        time.monotonic() + DRAIN_BUDGET_S), (
            "the translated peer never received the direct message queued for it")
        print("translated peer: the queued server message and direct message "
              "arrived after it read again")
        print("PASS")
        return 0
    finally:
        for client in (a,):
            if client is not None:
                try:
                    client.close()
                except OSError:
                    pass
        if b_sock is not None:
            try:
                b_sock.close()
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
