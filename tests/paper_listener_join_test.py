#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `paper-listener-join` gate: Paper's own join path, not the bridge join.

This gate proves the lower-level fact: a real client can log in to Paper's own
listener and Paper's `PlayerJoinEvent` reaches a loaded plugin. It does **not**
prove the +MC bridge join; `paper-bridge-join` covers that path, where a real
+MC client joins and the session fires the Paper event.

  * Paper keeps its own loopback listener (the test builds the patch with
    `--keep-listener`); the production host still patches that listener away,
    so `paper-motd-live` and `bridge-jvm-paper` keep their no-listener claims.
  * the unchanged MiniMOTD 2.2.5 JAR is loaded beside a small observer plugin;
  * a real TCP client completes the vanilla login, configuration and play
    handshake;
  * the observer plugin's `PlayerJoinEvent` handler writes the joining player's
    name, UUID, world and online count to its data folder. The gate reads that
    file, so the evidence is the plugin's own observation, not a server log.
  * MiniMOTD is still exercised through +MC's status port after the join.

MiniMOTD has no join listener, so it cannot observe a join itself. The observer
is a repository fixture; the anchor plugin stays unchanged and loaded.

Run:
  paper_listener_join_test.py --host PATH --bridge-jar PATH [--runtime DIR]
                              [--java-home DIR] [--plugin JAR]

Without the Paper runtime, MiniMOTD JAR or JDK 25 the gate prints SKIP and
exits 77.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path

VERSION = "26.3"
BUILD = 273
PAPERCLIP_SHA256 = "2279e4e07120679c8847eee24565b37494b8189b7fd9f33767a3757f2f041364"
PINNED_SERVER_SHA256 = "8f7a7e5bcf7c0554866b8786aa91255355f4e2f51c7b37dfb04c28a4b6488de8"
MINIMOTD_VERSION = "2.2.5"
MINIMOTD_SHA256 = "a1f5bff3abf4c9c90bd4417ce26612e621c83a1564f3fc7aa39848996cbea6c6"
DEFAULT_RUNTIME = "/tmp/plusmc-paper-runtime"
DEFAULT_JAVA_HOME = "/Library/Java/JavaVirtualMachines/temurin-25.jdk/Contents/Home"
DEFAULT_MINIMOTD = "/tmp/minimotd-paper-2.2.5.jar"

BOOT_TIMEOUT = 180.0
STOP_TIMEOUT = 150.0
HOLD_MS = 45000
JOIN_TIMEOUT = 60.0
OBSERVER_TIMEOUT = 20.0
BOT_NAME = "JoinBot"

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "java" / "bridge" / "src" / "org" / "plusmc" / "bridge" / "paper"
FIXTURE = HERE / "fixtures" / "paper" / "join-observer"
FIELDS = re.compile(r"(\w+)=([^\s]+)")

sys.path.insert(0, str(HERE))
import wire_client  # noqa: E402  (the shared frame reader/writer)


class Failure(AssertionError):
    pass


class Skip(Exception):
    pass


def java_home(explicit: str | None) -> Path:
    home = Path(explicit or os.environ.get("PLUSMC_JAVA_HOME") or DEFAULT_JAVA_HOME)
    if (home / "bin" / "java").is_file() and (home / "bin" / "javac").is_file():
        return home
    raise Skip(f"JDK 25 not found at {home}")


def runtime_dir(explicit: str | None) -> Path:
    return Path(explicit or os.environ.get("PLUSMC_PAPER_RUNTIME") or DEFAULT_RUNTIME)


def plugin_jar(explicit: str | None) -> Path:
    return Path(explicit or os.environ.get("PLUSMC_MINIMOTD_JAR") or DEFAULT_MINIMOTD)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def run(command: list[str], *, cwd: Path, timeout: float) -> subprocess.CompletedProcess:
    return subprocess.run(command, cwd=cwd, timeout=timeout, text=True,
                          capture_output=True, check=False)


def check_compiler(home: Path) -> None:
    result = run([str(home / "bin" / "javac"), "-version"], cwd=HERE, timeout=30)
    text = (result.stdout + result.stderr).strip()
    match = re.search(r"javac (\d+)", text)
    if result.returncode != 0 or not match or int(match.group(1)) < 25:
        raise Failure(f"the Paper boot classes need JDK 25+, got: {text}")


def library_classpath(runtime: Path) -> str:
    # paper-api references Adventure, annotations and other API-only types, so
    # the fixture compiles against the complete runtime library set, the same
    # classpath the in-process probe gates use.
    entries = sorted(str(path) for path in (runtime / "libraries").rglob("*.jar"))
    entries.append(str(runtime / "versions" / VERSION / f"paper-{VERSION}.jar"))
    return os.pathsep.join(entries)


def prepare(home: Path, runtime: Path, work: Path,
            *, keep_listener: bool = True) -> tuple[Path, Path, Path]:
    jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    if not jar.is_file():
        raise Skip(f"Paper runtime not found at {jar}")
    actual = sha256_file(jar)
    if actual != PINNED_SERVER_SHA256:
        raise Failure(f"extracted Paper server jar SHA-256 is {actual}, expected "
                      f"{PINNED_SERVER_SHA256} from paperclip build {BUILD}")
    print(f"PASS pinned Paper {VERSION} build {BUILD} server jar "
          f"sha256={actual[:16]}… (paperclip {PAPERCLIP_SHA256[:16]}…)")

    patch_classes = work / "patch-classes"
    patch_classes.mkdir()
    compiled = run([str(home / "bin" / "javac"), "--release", "25", "-d",
                    str(patch_classes), str(SOURCE / "PaperClassPatch.java")],
                   cwd=work, timeout=120)
    if compiled.returncode != 0:
        raise Failure("javac failed:\n" + compiled.stdout + compiled.stderr)
    patch = work / "patch"
    patch_args = ["--keep-listener"] if keep_listener else []
    patched = run([str(home / "bin" / "java"), "-cp", str(patch_classes),
                   "org.plusmc.bridge.paper.PaperClassPatch", str(jar), str(patch),
                   *patch_args], cwd=work, timeout=120)
    if patched.returncode != 0:
        raise Failure("PaperClassPatch failed:\n" + patched.stdout + patched.stderr)
    if keep_listener:
        if "listener_patches=0" not in patched.stdout or \
                "exit_patches=1" not in patched.stdout:
            raise Failure(f"PaperClassPatch did not keep only the exit patch: "
                          f"{patched.stdout.strip()}")
        if (patch / "net" / "minecraft" / "server" / "network" /
                "ServerConnectionListener.class").exists():
            raise Failure("the listener patch was written despite --keep-listener")
        if not (patch / "plusmc-listener-kept").is_file():
            raise Failure("the keep-listener patch wrote no marker")
    else:
        if "listener_patches=1" not in patched.stdout or \
                "exit_patches=1" not in patched.stdout:
            raise Failure(f"PaperClassPatch did not apply both production patches: "
                          f"{patched.stdout.strip()}")
        if not (patch / "net" / "minecraft" / "server" / "network" /
                "ServerConnectionListener.class").is_file():
            raise Failure("the production patch wrote no patched listener class")
        if (patch / "plusmc-listener-kept").exists():
            raise Failure("the production patch kept the test-only marker")
    print(f"PASS class patch: {patched.stdout.strip()}")

    boot_classes = work / "boot-classes"
    boot_classes.mkdir()
    compiled = run([str(home / "bin" / "javac"), "--release", "25", "-d",
                    str(boot_classes), str(SOURCE / "EmbeddedPaper.java")],
                   cwd=work, timeout=120)
    if compiled.returncode != 0:
        raise Failure("EmbeddedPaper javac failed:\n" + compiled.stdout + compiled.stderr)
    boot_jar = work / "plusmc-paper-boot.jar"
    archived = run([str(home / "bin" / "jar"), "--create", "--file", str(boot_jar),
                    "-C", str(boot_classes), "."], cwd=work, timeout=120)
    if archived.returncode != 0:
        raise Failure("paper boot jar failed:\n" + archived.stdout + archived.stderr)
    print(f"PASS paper boot jar: {boot_jar.name} ({boot_jar.stat().st_size} bytes)")
    return jar, patch, boot_jar


def build_observer(home: Path, runtime: Path, work: Path) -> Path:
    classes = work / "observer-classes"
    classes.mkdir()
    source = FIXTURE / "src" / "plusmc" / "fixtures" / "joinobserver" / "JoinObserver.java"
    compiled = run([str(home / "bin" / "javac"), "--release", "25",
                    "-cp", library_classpath(runtime), "-d", str(classes),
                    str(source)], cwd=work, timeout=120)
    if compiled.returncode != 0:
        raise Failure("JoinObserver javac failed:\n" + compiled.stdout + compiled.stderr)
    shutil.copy2(FIXTURE / "plugin.yml", classes / "plugin.yml")
    jar = work / "JoinObserver.jar"
    archived = run([str(home / "bin" / "jar"), "--create", "--file", str(jar),
                    "-C", str(classes), "."], cwd=work, timeout=120)
    if archived.returncode != 0:
        raise Failure("JoinObserver jar failed:\n" + archived.stdout + archived.stderr)
    print(f"PASS observer fixture: {jar.name} ({jar.stat().st_size} bytes)")
    return jar


def find_lsof() -> str | None:
    return shutil.which("lsof") or next(
        (path for path in ("/usr/sbin/lsof", "/usr/bin/lsof") if Path(path).is_file()), None)


def tcp_listeners(lsof: str, pid: int) -> list[str]:
    alive = run(["ps", "-p", str(pid), "-o", "pid="], cwd=HERE, timeout=30)
    if alive.returncode != 0 or not alive.stdout.strip():
        raise Failure(f"process {pid} is not alive when the listener check runs")
    result = run([lsof, "-nP", "-a", "-p", str(pid), "-iTCP", "-sTCP:LISTEN"],
                 cwd=HERE, timeout=30)
    if result.returncode not in (0, 1):
        raise Failure(f"lsof failed ({result.returncode}): {result.stderr.strip()}")
    return [line for line in result.stdout.splitlines()
            if "LISTEN" in line and not line.startswith("COMMAND")]


def paper_listener_port(lines: list[str], status_port: int) -> int:
    """The one loopback TCP listener that is not +MC's status port."""
    ports: list[int] = []
    for line in lines:
        match = re.search(r"TCP\s+(127\.0\.0\.1|\[::1\]):(\d+)\s+\(LISTEN\)", line)
        if not match:
            raise Failure(f"unexpected non-loopback listener: {line}")
        port = int(match.group(2))
        if port != status_port:
            ports.append(port)
    if len(ports) != 1:
        raise Failure("expected exactly one Paper listener beside the +MC status "
                      f"port {status_port}, got {ports}:\n" + "\n".join(lines))
    return ports[0]


def prepare_server_dir(work: Path, minimotd: Path, observer: Path) -> tuple[Path, Path]:
    data = work / "server"
    data.mkdir()
    (data / "eula.txt").write_text("eula=true\n", encoding="utf-8")
    # Port 0 lets the OS choose. The gate reads Paper's actual bound port from
    # lsof after boot, so there is no bind race and the loopback check is
    # evidence, not just a server.properties value.
    (data / "server.properties").write_text(
        "server-ip=127.0.0.1\n"
        "server-port=0\n"
        "online-mode=false\n"
        "white-list=false\n"
        "enforce-whitelist=false\n"
        "level-type=flat\n"
        "max-players=20\n"
        "spawn-protection=0\n"
        "view-distance=2\n"
        "simulation-distance=2\n"
        "motd=plusmc-join\n",
        encoding="utf-8")
    staging = work / "plugin-staging"
    staging.mkdir()
    shutil.copy2(minimotd, staging / minimotd.name)
    shutil.copy2(observer, staging / observer.name)
    return data, staging


def read_until(proc: subprocess.Popen, deadline: float, prefix: str,
               collected: list[str]) -> str | None:
    assert proc.stdout is not None
    while time.monotonic() < deadline:
        ready, _, _ = select.select([proc.stdout], [], [], 0.5)
        if not ready:
            if proc.poll() is not None:
                return None
            continue
        line = proc.stdout.readline()
        if not line:
            return None
        line = line.rstrip("\n")
        collected.append(line)
        if line.startswith(prefix + " "):
            return line
    return None


def plain_motd(motd: str) -> str:
    return re.sub(r"§.", "", re.sub(r"§x(§[0-9A-Fa-f]){6}", "", motd))


def motd_text(document: dict) -> str:
    description = document.get("description")
    if isinstance(description, str):
        return description
    if isinstance(description, dict):
        return description.get("text", "")
    return ""


def status_motd(port: int) -> dict:
    host = "127.0.0.1"
    with socket.create_connection((host, port), timeout=15) as stream:
        handshake = (wire_client.varint(0) + wire_client.varint(777)
                     + wire_client.varint(len(host)) + host.encode()
                     + struct.pack(">H", port) + wire_client.varint(1))
        stream.sendall(wire_client.varint(len(handshake)) + handshake)
        stream.sendall(wire_client.varint(1) + wire_client.varint(0))
        length, _ = wire_client.rd_varint(_read_varint(stream))
        data = _read_exact(stream, length)
    if not data or data[0] != 0:
        raise Failure(f"status response has an unexpected packet id: {data[:8]!r}")
    text_length, offset = wire_client.rd_varint(data, 1)
    text = data[offset:offset + text_length].decode("utf-8")
    return json.loads(text)


def _read_varint(stream: socket.socket) -> bytes:
    out = bytearray()
    for _ in range(5):
        byte = stream.recv(1)
        if not byte:
            raise Failure("status connection closed while reading a VarInt")
        out += byte
        if not byte[0] & 0x80:
            return bytes(out)
    raise Failure("status VarInt is too long")


def _read_exact(stream: socket.socket, count: int) -> bytes:
    data = bytearray()
    while len(data) < count:
        chunk = stream.recv(count - len(data))
        if not chunk:
            raise Failure("status connection closed mid-frame")
        data.extend(chunk)
    return bytes(data)


class LoginBot:
    """A real status/login/configuration/play client for Paper 26.3."""

    def __init__(self, port: int, name: str):
        self.port = port
        self.name = name
        self.threshold = -1
        self.sock = wire_client.transport("127.0.0.1", port, timeout=15)
        self.sock.settimeout(30)
        self.login_uuid = uuid.uuid4()

    def send(self, pid: int, body: bytes = b"") -> None:
        self.sock.sendall(wire_client.make_frame(
            wire_client.varint(pid) + body, self.threshold))

    def recv(self) -> tuple[int, bytes]:
        return wire_client.read_packet(self.sock, self.threshold)

    def login(self) -> None:
        host = "127.0.0.1"
        handshake = (wire_client.varint(0) + wire_client.varint(777)
                     + wire_client.varint(len(host)) + host.encode()
                     + struct.pack(">H", self.port) + wire_client.varint(2))
        self.sock.sendall(wire_client.make_frame(handshake, -1))
        name = self.name.encode()
        self.send(0x00, wire_client.varint(len(name)) + name + self.login_uuid.bytes)

        while True:
            pid, body = self.recv()
            if pid == 0x03:  # Set Compression
                threshold, _ = wire_client.rd_varint(body)
                self.threshold = threshold
            elif pid == 0x02:  # Login Success
                self.send(0x03)  # Login Acknowledged
                break
            elif pid == 0x00:  # Login Disconnect
                raise Failure(f"Paper refused the login: {body[:200]!r}")
            else:
                print(f"  login packet 0x{pid:02x} ({len(body)} bytes, ignored)")

    def configuration(self) -> None:
        while True:
            pid, body = self.recv()
            if pid == 0x0F:  # Clientbound Select Known Packs
                # No packs: the server sends the complete registry instead.
                self.send(0x07, wire_client.varint(0))
            elif pid == 0x03:  # Finish Configuration
                self.send(0x03)  # Acknowledge Finish Configuration
                break
            elif pid == 0x04:  # Keep Alive
                self.send(0x04, body[:8])
            elif pid == 0x05:  # Ping
                self.send(0x05, body[:4])
            elif pid == 0x14:  # Code of Conduct
                self.send(0x09, b"\x01")
            else:
                print(f"  config packet 0x{pid:02x} ({len(body)} bytes, ignored)")

    def wait_for_join(self) -> None:
        # Clientbound Login (Join Game) in Paper 26.3's play protocol.
        deadline = time.monotonic() + JOIN_TIMEOUT
        while time.monotonic() < deadline:
            pid, body = self.recv()
            if pid == 0x63:
                print(f"PASS real client reached Join Game ({len(body)} bytes)")
                return
            print(f"  play packet 0x{pid:02x} ({len(body)} bytes, ignored)")
        raise Failure("the real client did not reach Join Game")

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def run_gate(host: Path, bridge: Path, home: Path, runtime: Path,
             minimotd: Path) -> None:
    check_compiler(home)
    plugin_hash = sha256_file(minimotd)
    if plugin_hash != MINIMOTD_SHA256:
        raise Failure(f"MiniMOTD JAR SHA-256 is {plugin_hash}, expected {MINIMOTD_SHA256}")
    print(f"PASS pinned MiniMOTD {MINIMOTD_VERSION} JAR sha256={plugin_hash[:16]}…")
    lsof = find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the loopback listener claim cannot be checked")

    with tempfile.TemporaryDirectory(prefix="plusmc-paper-join-") as temporary:
        work = Path(temporary)
        jar, patch, boot_jar = prepare(home, runtime, work)
        observer = build_observer(home, runtime, work)
        data, staging = prepare_server_dir(work, minimotd, observer)
        parent = work / "parent"
        parent.mkdir()
        collected: list[str] = []
        environment = dict(os.environ)
        settings = "-Dplusmc.bridge.test-paper-listener=true"
        environment["JAVA_TOOL_OPTIONS"] = settings
        command = [
            str(host),
            "--java-home", str(home),
            "--bridge-jar", str(bridge),
            "--paper-boot-jar", str(boot_jar),
            "--server-jar", str(jar),
            "--libraries", str(runtime / "libraries"),
            "--patch-dir", str(patch),
            "--data-dir", str(data),
            "--plugins", str(staging),
            "--status-port", "0",
            "--hold-ms", str(HOLD_MS),
        ]
        proc = subprocess.Popen(command, cwd=parent, env=environment, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready_line = read_until(proc, time.monotonic() + BOOT_TIMEOUT,
                                    "BRIDGE-PAPER-READY", collected)
            if ready_line is None:
                raise Failure("the join run did not boot Paper:\n"
                              + "\n".join(collected[-40:]))
            fields = dict(FIELDS.findall(ready_line))
            if fields.get("plugins") != "2":
                raise Failure(f"expected MiniMOTD and JoinObserver, got "
                              f"{fields.get('plugins')}: " + ready_line)
            if fields.get("listener") != "true":
                raise Failure("the join run did not keep Paper's listener: "
                              + ready_line)
            print("PASS Paper booted MiniMOTD and JoinObserver: " + ready_line)

            status_line = read_until(proc, time.monotonic() + 30.0,
                                     "BRIDGE-STATUS-READY", collected)
            if status_line is None:
                raise Failure("the +MC status listener did not start:\n"
                              + "\n".join(collected[-40:]))
            status_fields = dict(FIELDS.findall(status_line))
            status_port = int(status_fields["port"])
            print(f"PASS +MC status listener on 127.0.0.1:{status_port}")

            listeners = tcp_listeners(lsof, proc.pid)
            paper_port = paper_listener_port(listeners, status_port)
            print(f"PASS Paper listener is loopback-only on 127.0.0.1:{paper_port} "
                  f"(lsof) beside +MC's status port")

            probe_line = read_until(proc, time.monotonic() + 30.0,
                                    "BRIDGE-PING-PROBE", collected)
            if probe_line is None or "changed=1" not in probe_line:
                raise Failure("MiniMOTD did not change the ping MOTD before the "
                              "join: " + str(probe_line))
            print("PASS MiniMOTD changed the ping MOTD: " + probe_line)

            bot = LoginBot(paper_port, BOT_NAME)
            try:
                bot.login()
                print("PASS real client completed login")
                bot.configuration()
                print("PASS real client completed configuration")
                bot.wait_for_join()
                observer_file = data / "plugins" / "JoinObserver" / "joins.txt"
                deadline = time.monotonic() + OBSERVER_TIMEOUT
                while not observer_file.is_file():
                    if time.monotonic() >= deadline:
                        log = data / "logs" / "latest.log"
                        tail = log.read_text(encoding="utf-8", errors="replace")[-6000:] \
                            if log.is_file() else "(no Paper log)"
                        raise Failure("JoinObserver did not record the join\n"
                                      + "\n".join(collected[-40:])
                                      + "\n--- Paper log ---\n" + tail)
                    time.sleep(0.1)
                line = observer_file.read_text(encoding="utf-8").strip().splitlines()[-1]
                print(f"PASS JoinObserver saw the join: {line}")
                parts = line.split()
                if len(parts) < 4 or parts[0] != BOT_NAME or parts[2] != "world":
                    raise Failure(f"unexpected join record: {line!r}")
                if parts[1].replace("-", "") == "0" * 32:
                    raise Failure(f"the plugin saw a zero UUID: {line!r}")
                if parts[3] != "online=1":
                    raise Failure(f"the plugin saw the wrong online count: {line!r}")

                # MiniMOTD must still be the plugin answering the ping after the
                # join; otherwise the join could have disturbed the anchor.
                motd = motd_text(status_motd(status_port))
                plain = plain_motd(motd)
                if motd == "plusmc-paper-host" or "MOTD" not in plain:
                    raise Failure("MiniMOTD no longer answers the ping after the "
                                  f"join: {motd!r}")
                print(f"PASS MiniMOTD still answers after the join: {len(motd)} "
                      f"chars, {plain!r}")
            finally:
                bot.close()

            stopped_line = read_until(proc, time.monotonic() + STOP_TIMEOUT,
                                      "BRIDGE-PAPER-STOPPED", collected)
            if stopped_line is None or "fully=true" not in stopped_line:
                raise Failure("the join run did not stop Paper cleanly:\n"
                              + "\n".join(collected[-40:]))
            code = proc.wait(timeout=60)
            if code != 0:
                raise Failure(f"the join run exited with {code}:\n"
                              + "\n".join(collected[-40:]))
            print("PASS join run stopped Paper and exited: " + stopped_line)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", type=Path, required=True,
                        help="plusmc-paper-host executable")
    parser.add_argument("--bridge-jar", type=Path, required=True)
    parser.add_argument("--runtime", default=None)
    parser.add_argument("--java-home", default=None)
    parser.add_argument("--plugin", default=None, help="MiniMOTD Paper JAR")
    args = parser.parse_args()
    try:
        home = java_home(args.java_home)
        runtime = runtime_dir(args.runtime)
        minimotd = plugin_jar(args.plugin)
        if not minimotd.is_file():
            raise Skip(f"MiniMOTD JAR not found at {minimotd}")
        run_gate(Path(args.host).resolve(), Path(args.bridge_jar).resolve(), home,
                 runtime, minimotd)
    except Skip as skip:
        print(f"SKIP {skip}")
        return 77
    except Failure as failure:
        print(f"FAIL {failure}")
        return 1
    print("PASS paper-listener-join: a real client joined Paper's own listener "
          "and a Paper plugin saw it with the unmodified MiniMOTD JAR loaded")
    return 0


if __name__ == "__main__":
    sys.exit(main())
