#!/usr/bin/env python3
"""Integration test for the +MC Phase-1 status/ping slice.

Boots plusmc on a kernel-assigned port and acts as a Minecraft client through
the server-list-ping flow: handshake -> status request -> status response JSON
-> ping -> pong. Finally sends SIGTERM and asserts plusmc exits cleanly (0).

Usage: status_ping_test.py /path/to/plusmc
"""
import json
import pathlib
import re
import socket
import struct
import subprocess
import sys
import time

BIN = pathlib.Path(sys.argv[1]).resolve()
PROTOCOL = 776
VERSION_NAME = "26.2-test"
MOTD = "smoke motd"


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


def frame(payload: bytes) -> bytes:
    return varint(len(payload)) + payload


def recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = []
    got = 0
    while got < n:
        chunk = sock.recv(n - got)
        if not chunk:
            raise AssertionError(f"unexpected EOF (wanted {n}, got {got})")
        chunks.append(chunk)
        got += len(chunk)
    return b"".join(chunks)


def read_varint_frame(sock: socket.socket) -> bytes:
    length = 0
    for i in range(5):
        (byte,) = recv_exact(sock, 1)
        length |= (byte & 0x7F) << (7 * i)
        if not (byte & 0x80):
            break
    else:
        raise AssertionError("bad frame length varint")
    return recv_exact(sock, length)


def read_packet(sock: socket.socket):
    """Returns (packet_id, body)."""
    data = read_varint_frame(sock)
    if not data:
        raise AssertionError("empty packet frame")
    pid = 0
    pos = 0
    for i in range(5):
        byte = data[pos]
        pos += 1
        pid |= (byte & 0x7F) << (7 * i)
        if not (byte & 0x80):
            break
    return pid, data[pos:]


def read_string(payload: bytes):
    pos = 0
    length = 0
    for i in range(5):
        byte = payload[pos]
        pos += 1
        length |= (byte & 0x7F) << (7 * i)
        if not (byte & 0x80):
            break
    return payload[pos : pos + length].decode("utf-8")


def wait_for_listen_line(proc: subprocess.Popen, deadline: float):
    """Reads the server log until 'listening on <host>:<port>' appears."""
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
        [str(BIN), "--host", "127.0.0.1", "--port", "0", "--protocol",
         str(PROTOCOL), "--version-name", VERSION_NAME, "--motd", MOTD],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    try:
        port = wait_for_listen_line(proc, time.time() + 15)
        deadline = time.time() + 10
        while True:
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=3)
                break
            except OSError:
                if proc.poll() is not None:
                    raise AssertionError("plusmc exited early")
                if time.time() > deadline:
                    raise AssertionError("could not connect to plusmc")
                time.sleep(0.05)
        sock.settimeout(5)
        with sock:
            # Handshake (next_state = 1: status).
            addr = b"localhost"
            sock.sendall(
                frame(varint(0) + varint(PROTOCOL) + varint(len(addr)) + addr +
                      struct.pack(">H", port) + varint(1))
            )

            # Status request (serverbound id 0x00, empty body).
            sock.sendall(frame(varint(0)))

            pid, body = read_packet(sock)
            assert pid == 0x00, f"expected status response id 0, got {pid}"
            status = json.loads(read_string(body))
            assert status["version"]["protocol"] == PROTOCOL, status
            assert status["version"]["name"] == VERSION_NAME, status
            assert status["description"]["text"] == MOTD, status
            assert status["players"]["max"] == 20, status
            assert status["enforcesSecureChat"] is False, status

            # Ping (serverbound id 0x01, 8-byte payload) -> pong echo.
            token = 0x1234567890ABCDEF
            sock.sendall(frame(varint(1) + struct.pack(">q", token)))
            pid, body = read_packet(sock)
            assert pid == 0x01, f"expected pong id 1, got {pid}"
            (echo,) = struct.unpack(">q", body)
            assert echo == token, f"pong mismatch: {echo} != {token}"

        print("status/ping: OK")

        # Graceful shutdown: SIGTERM must produce exit code 0.
        proc.terminate()
        try:
            rc = proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError("plusmc did not exit after SIGTERM")
        assert rc == 0, f"expected clean exit on SIGTERM, got {rc}"
        print("graceful shutdown: OK")
    except BaseException:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        raise

    print("PASS")


if __name__ == "__main__":
    main()
