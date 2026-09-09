#!/usr/bin/env python3
"""Login Plugin Request/Response integration test for +MC (protocol 776).

Boots plusmc with two configured plugin channels and drives a raw client
through login:

  1. Login Start -> the server sends two Login Plugin Requests (0x04) with
     message ids 1..2 and the configured channel identifiers, empty payloads
  2. the client answers request 1 with success + data and request 2 with
     success = false (refused)
  3. the server proceeds to Set Compression + Login Success regardless
  4. SIGTERM -> clean exit 0

No client-config assets are needed: the connection ends right after the
login-acknowledged ack (the server's configuration read then fails cleanly).

Usage: login_plugin_test.py /path/to/plusmc
"""
import os
import pathlib
import re
import socket
import struct
import subprocess
import sys
import time

BIN = pathlib.Path(sys.argv[1]).resolve()
HOST = "127.0.0.1"
PROTO = 776
NAME = "PluginBot"
CHANNELS = ["fml:handshake", "bungeecord:main"]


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
    v = 0
    for k in range(5):
        if i >= len(b):
            raise ValueError("varint past end")
        byte = b[i]
        v |= (byte & 0x7F) << (7 * k)
        i += 1
        if not (byte & 0x80):
            return v, i
    raise ValueError("bad varint")


def rd_string(b: bytes, i: int = 0):
    ln, i = rd_varint(b, i)
    return b[i:i + ln].decode("utf-8"), i + ln


def recvn(sock, n):
    chunks = []
    got = 0
    while got < n:
        c = sock.recv(n - got)
        if not c:
            raise AssertionError(f"unexpected EOF (wanted {n}, got {got})")
        chunks.append(c)
        got += len(c)
    return b"".join(chunks)


def read_packet(sock, threshold: int):
    raw = b""
    while True:
        c = recvn(sock, 1)
        raw += c
        if not (c[0] & 0x80):
            break
    ln, _ = rd_varint(raw)
    if threshold < 0:
        body = recvn(sock, ln)
    else:
        dl_raw = b""
        while True:
            c = recvn(sock, 1)
            dl_raw += c
            if not (c[0] & 0x80):
                break
        data_len, nbytes = rd_varint(dl_raw)
        data = recvn(sock, ln - nbytes)
        if data_len != 0:
            import zlib
            data = zlib.decompress(data)
        body = data
    pid, off = rd_varint(body)
    return pid, body[off:]


def make_frame(payload: bytes, threshold: int) -> bytes:
    if threshold < 0:
        return varint(len(payload)) + payload
    body = varint(0) + payload
    return varint(len(body)) + body


def wait_for_listen_line(proc, deadline):
    assert proc.stdout is not None
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            if proc.poll() is not None:
                raise AssertionError("plusmc exited before listening")
            continue
        m = re.search(rb"listening on [\d.]+:(\d+)", line)
        if m:
            return int(m.group(1))
    raise AssertionError("plusmc did not report a listening port in time")


def main() -> None:
    proc = subprocess.Popen(
        [str(BIN), "--host", HOST, "--port", "0", "--motd", "plugin test", "--offline-mode"] +
        [arg for ch in CHANNELS for arg in ("--login-plugin-request", ch)],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    port = wait_for_listen_line(proc, time.time() + 15)
    try:
        s = socket.create_connection((HOST, port), timeout=5)
        s.settimeout(10)
        threshold = -1

        # Handshake -> Login Start.
        s.sendall(make_frame(varint(0) + varint(PROTO) + varint(len(HOST)) + HOST.encode() +
                             struct.pack(">H", port) + varint(2), -1))
        s.sendall(make_frame(varint(0x00) + varint(len(NAME)) + NAME.encode() + b"\x00" * 16, -1))

        # The server sends one Login Plugin Request (0x04) per channel, message
        # ids 1..N, before Set Compression. The exchange is sequential: each
        # request is answered before the next is sent. Answer request 1 with
        # success + 2 bytes of data, request 2 refused.
        requests = []
        for want_id, want_channel in [(1, CHANNELS[0]), (2, CHANNELS[1])]:
            pid, body = read_packet(s, threshold)
            assert pid == 0x04, f"expected Login Plugin Request 0x04, got 0x{pid:02x}"
            msg_id, i = rd_varint(body)
            channel, i = rd_string(body, i)
            assert i == len(body), f"request payload not empty: {body[i:].hex()}"
            assert msg_id == want_id and channel == want_channel, (msg_id, channel)
            requests.append((msg_id, channel))
            if want_id == 1:
                s.sendall(make_frame(varint(0x02) + varint(want_id) + b"\x01" +
                                     varint(2) + b"ok", -1))
            else:
                s.sendall(make_frame(varint(0x02) + varint(want_id) + b"\x00", -1))
        assert requests == [(1, CHANNELS[0]), (2, CHANNELS[1])], requests
        print("login plugin: two sequential requests answered (message ids + channels OK)")

        # Server proceeds: Set Compression then Login Success.
        saw_compression = False
        saw_success = False
        for _ in range(4):
            pid, body = read_packet(s, threshold)
            if pid == 0x03 and not saw_compression:  # Set Compression (login)
                t, _ = rd_varint(body)
                threshold = t
                saw_compression = True
            elif pid == 0x02:  # Login Success
                u = body[:16]
                nm, i = rd_string(body, 16)
                assert u != b"\x00" * 16 and nm == NAME and len(body) >= i + 1 + 16
                saw_success = True
            elif pid == 0x00:
                raise AssertionError("server sent a login disconnect")
            if saw_compression and saw_success:
                break
        assert saw_compression and saw_success, (saw_compression, saw_success)
        print("login plugin: server proceeded to Set Compression + Login Success")

        s.sendall(make_frame(varint(0x03), threshold))  # login acknowledged
        s.close()
        print("login plugin: OK")

        proc.terminate()
        rc = proc.wait(timeout=5)
        assert rc == 0, f"expected clean exit on SIGTERM, got {rc}"
        print("graceful shutdown: OK")
    except BaseException:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        log = proc.stdout.read().decode("utf-8", "replace") if proc.stdout else ""
        sys.stderr.write("--- plusmc log ---\n" + log + "\n------------------\n")
        raise
    print("PASS")


if __name__ == "__main__":
    main()
