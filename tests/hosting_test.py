#!/usr/bin/env python3
"""Integration test: Milestone F hosting-panel compatibility + day/night.

Boots plusmc against a temp config directory (the way a hosting panel lays out
a server root) and checks:

  1. server.properties is honoured   — motd, max-players, gamemode, server-port
  2. day/night cycle                — the world clock advances and the server
                                       re-syncs clients (SetTime) while running
  3. eula.txt gate                  — eula=false refuses to start (non-zero exit)
  4. whitelist.json                 — a name not on the list is rejected at login
  5. ops.json                       — once ops exist, non-ops are denied commands

Usage: hosting_test.py /path/to/plusmc
"""
import json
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
from nbt_component import chat_text  # noqa: E402  (text components are network NBT)

PROTO = 776
HOST = "127.0.0.1"
BIN = pathlib.Path(sys.argv[1]).resolve()
DATA_ROOT = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")

FAILURES = []


def fail(msg):
    print(f"FAIL: {msg}", file=sys.stderr)
    FAILURES.append(msg)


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


def rd_varlong(buf, pos=0):
    return rd_varint(buf, pos)


def rd_string(buf, pos=0):
    ln, pos = rd_varint(buf, pos)
    return buf[pos:pos + ln].decode("utf-8", "replace"), pos + ln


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
    data_len, nbytes = rd_varint(recv_varint_bytes(sock))
    data = recv_exact(sock, ln - nbytes)
    if data_len != 0:
        data = zlib.decompress(data)
    return data


def read_packet(sock, threshold):
    frame = read_frame(sock, threshold)
    pid, off = rd_varint(frame)
    return pid, frame[off:]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Bot:
    def __init__(self, name, port):
        self.name = name
        self.sock = socket.create_connection((HOST, port), timeout=10)
        self.sock.settimeout(2.0)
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

    def start_login(self):
        hs = (varint(0) + varint(PROTO) + varint(len(HOST)) + HOST.encode() +
              struct.pack(">H", 0) + varint(2))
        self.sock.sendall(make_frame(hs, -1))
        self.send(0x00, varint(len(self.name)) + self.name.encode() + b"\x00" * 16)

    def login(self):
        """Full offline join; returns the play-state packets seen during the
        join burst (Join Game, Abilities, chunk batch, ...)."""
        self.start_login()
        while True:
            pid, body = self.recv()
            if pid == 0x03:  # Set Compression (login)
                self.threshold, _ = rd_varint(body)
            elif pid == 0x02:  # Login Success
                self.send(0x03)
                break
            elif pid == 0x00:
                raise AssertionError("login rejected: " +
                                     body[1:].decode("utf-8", "replace"))
        seen = []
        while True:
            pid, body = self.recv()
            if pid == 0x0E:  # Known Packs (config) -> echo back
                npacks, i = rd_varint(body)
                out = varint(npacks)
                for _ in range(npacks):
                    ns, i = rd_string(body, i)
                    pk, i = rd_string(body, i)
                    ver, i = rd_string(body, i)
                    out += (varint(len(ns)) + ns.encode() + varint(len(pk)) +
                            pk.encode() + varint(len(ver)) + ver.encode())
                self.send(0x07, out)
            elif pid == 0x03:  # Finish Configuration -> acknowledge
                self.send(0x03)
                break
        # Play-state join burst, up to and including the chunk batch.
        for _ in range(600):
            pid, body = self.recv()
            seen.append((pid, body))
            if pid == 0x2C:  # keep-alive
                self.send(0x1C, body[:8])
            elif pid == 0x0B:  # chunk batch finished
                n, _ = rd_varint(body)
                self.send(0x0B, varint(n))
                break
        return seen

    def drain(self, timeout=1.5):
        out, end = [], time.time() + timeout
        while time.time() < end:
            try:
                pid, body = self.recv()
                out.append((pid, body))
                if pid == 0x2C:
                    self.send(0x1C, body[:8])
            except (socket.timeout, EOFError, TimeoutError):
                break
        return out


def write_config(dirpath, properties, *, eula=True, whitelist=None, ops=None):
    dirpath.mkdir(parents=True, exist_ok=True)
    lines = [f"{k}={v}" for k, v in properties.items()]
    (dirpath / "server.properties").write_text("\n".join(lines) + "\n")
    if eula is not None:
        (dirpath / "eula.txt").write_text(f"eula={'true' if eula else 'false'}\n")
    if whitelist is not None:
        (dirpath / "whitelist.json").write_text(json.dumps(whitelist, indent=2))
    if ops is not None:
        (dirpath / "ops.json").write_text(json.dumps(ops, indent=2))


def boot(config_dir, extra=(), env_extra=None, expect_exit=None):
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "1500"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "6000"
    if env_extra:
        env.update(env_extra)
    proc = subprocess.Popen(
        [str(BIN), "--host", HOST, "--config-dir", str(config_dir),
         "--protocol", str(PROTO), "--version-name", "26.2-test",
         "--data", DATA_ROOT, "--offline-mode", *extra],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, text=True, bufsize=1)
    if expect_exit is not None:
        try:
            rc = proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            fail(f"server did not exit (wanted {expect_exit})")
            return None, None
        if rc != expect_exit:
            fail(f"server exit code {rc}, wanted {expect_exit}")
        return proc, None
    deadline = time.time() + 20
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            if proc.poll() is not None:
                fail("server exited before listening")
                return proc, None
            continue
        m = re.search(r"listening on .*:(\d+)", line)
        if m:
            return proc, int(m.group(1))
    proc.kill()
    proc.wait()
    fail("server never reported a listening port")
    return proc, None


def status_motd(port):
    """Returns (motd, max_players) from the status response."""
    sock = socket.create_connection((HOST, port), timeout=5)
    sock.settimeout(5)
    with sock:
        addr = b"localhost"
        sock.sendall(make_frame(
            varint(0) + varint(PROTO) + varint(len(addr)) + addr +
            struct.pack(">H", port) + varint(1), -1))
        sock.sendall(make_frame(varint(0), -1))
        pid, body = read_packet(sock, -1)
        assert pid == 0x00, f"expected status response, got {pid}"
        status = json.loads(rd_string(body)[0])
        return status["description"]["text"], status["players"]["max"]


def stop(proc):
    if proc is None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=6)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def test_properties_and_day_cycle():
    print("-> server.properties + day/night")
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        port = free_port()
        write_config(d, {
            "server-port": port,
            "motd": "hosting motd test",
            "max-players": 7,
            "gamemode": "creative",
            "view-distance": 4,
            "online-mode": "false",
            "level-name": "world",
        })
        proc, got_port = boot(d, env_extra={"PLUSMC_DAY_CYCLE": "1"})
        if not proc or not got_port:
            return
        try:
            # level-name names a real, persistent world: the server bootstraps
            # the 26.2 layout (vanilla generates the level too).
            level_dat = d / "world" / "level.dat"
            if not level_dat.is_file():
                fail("level-name property did not bootstrap a world (no level.dat)")
            elif not (d / "world" / "dimensions" / "minecraft" / "overworld").is_dir():
                fail("bootstrapped world is missing the 26.2 dimension layout")
            if got_port != port:
                fail(f"server-port property ignored: listening {got_port}, wanted {port}")
            motd, maxp = status_motd(got_port)
            if motd != "hosting motd test":
                fail(f"motd property ignored: {motd!r}")
            if maxp != 7:
                fail(f"max-players property ignored: {maxp}")
            bot = Bot("HostTester", got_port)
            seen = bot.login()
            # gamemode=creative -> Abilities flags include allow-flying (0x04).
            abilities = [b for p, b in seen if p == 0x40]
            if not abilities or not (abilities[0][0] & 0x04):
                fail(f"gamemode=creative not applied (abilities {abilities[:1]})")
            # Day/night: the clock advances and SetTime is re-broadcast.
            times = []
            end = time.time() + 3.5
            while time.time() < end:
                try:
                    pid, body = bot.recv()
                except (socket.timeout, EOFError, TimeoutError):
                    continue
                if pid == 0x2C:
                    bot.send(0x1C, body[:8])
                elif pid == 0x71:
                    cnt, pos = rd_varint(body, 8)
                    holder, pos = rd_varint(body, pos)
                    total, pos = rd_varlong(body, pos)
                    times.append((holder, total))
            if len(times) < 2:
                fail(f"day cycle did not re-sync the clock (SetTime x{len(times)})")
            elif times[-1][1] <= times[0][1]:
                fail(f"world clock did not advance: {times[0][1]} -> {times[-1][1]}")
            bot.close()
        finally:
            stop(proc)


def test_eula_gate():
    print("-> eula.txt gate")
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        write_config(d, {"server-port": free_port(), "motd": "x"}, eula=False)
        boot(d, expect_exit=1)
        # A missing eula.txt next to a server.properties is refused + bootstrapped.
        (d / "eula.txt").unlink()
        proc = subprocess.Popen(
            [str(BIN), "--host", HOST, "--config-dir", str(d), "--offline-mode"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            out, _ = proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            out = ""
            fail("server started without eula.txt")
        if "EULA" not in out:
            fail("no EULA message on refusal")
        if not (d / "eula.txt").exists():
            fail("eula.txt was not bootstrapped")
        else:
            body = (d / "eula.txt").read_text()
            if "eula=false" not in body:
                fail("bootstrapped eula.txt should default to false")


def test_whitelist():
    print("-> whitelist.json")
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        write_config(d, {"server-port": 0, "white-list": "true", "online-mode": "false"},
                     whitelist=[{"uuid": "11111111-1111-1111-1111-111111111111",
                                 "name": "SomeoneElse"}])
        proc, port = boot(d)
        if not proc or not port:
            return
        try:
            bot = Bot("HostTester", port)
            try:
                bot.login()
                fail("whitelisted-out player was allowed to join")
            except AssertionError as exc:
                if "not whitelisted" not in str(exc):
                    fail(f"unexpected login rejection: {exc}")
            bot.close()
            # The listed name still joins.
            ok = Bot("SomeoneElse", port)
            ok.login()
            ok.close()
        finally:
            stop(proc)


def test_ops_gate():
    print("-> ops.json command gate")
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        write_config(d, {"server-port": 0, "online-mode": "false"},
                     ops=[{"uuid": "22222222-2222-2222-2222-222222222222",
                           "name": "SomeOperator", "level": 4,
                           "bypassesPlayerLimit": False}])
        proc, port = boot(d)
        if not proc or not port:
            return
        try:
            bot = Bot("HostTester", port)
            bot.login()
            bot.drain(0.7)
            cmd = "time query daytime"
            bot.send(0x07, varint(len(cmd)) + cmd.encode())
            pkts = bot.drain(2.0)
            chat = [chat_text(b) for p, b in pkts if p == 0x79]
            if not any("permission" in c.lower() for c in chat):
                fail(f"non-op was not denied a command: {chat}")
            if any("daytime" in c.lower() and "permission" not in c.lower() for c in chat):
                fail(f"non-op command actually ran: {chat}")
            # The listed operator can run it.
            op = Bot("SomeOperator", port)
            op.login()
            op.drain(0.7)
            op.send(0x07, varint(len(cmd)) + cmd.encode())
            opkts = op.drain(2.0)
            opchat = [chat_text(b) for p, b in opkts if p == 0x79]
            if not any("daytime" in c.lower() for c in opchat):
                fail(f"operator command was not allowed: {opchat}")
            bot.close()
            op.close()
        finally:
            stop(proc)


def main():
    test_properties_and_day_cycle()
    test_eula_gate()
    test_whitelist()
    test_ops_gate()
    if FAILURES:
        print(f"\nFAIL: hosting test ({len(FAILURES)} problem(s))", file=sys.stderr)
        return 1
    print("\nPASS: hosting test")
    return 0


if __name__ == "__main__":
    sys.exit(main())
