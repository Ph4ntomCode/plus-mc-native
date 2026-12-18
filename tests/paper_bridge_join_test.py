#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `paper-bridge-join` gate: a real +MC login fires Paper's PlayerJoinEvent.

This gate proves the bridge join, not Paper's own listener path (which
`paper-listener-join` covers):

  * the production `plusmc` server boots Paper headless with both production
    class patches, so Paper owns no TCP listener;
  * the unchanged MiniMOTD 2.2.5 JAR and the repository JoinObserver fixture
    are copied into Paper's data directory and enabled;
  * a real +MC protocol client sends login, configuration and Join Game to the
    +MC listener;
  * the session's native join event calls the bridge observer, which asks
    Paper to fire a real `PlayerJoinEvent` on its server thread;
  * JoinObserver writes the event's player name, UUID, world and online count,
    so the evidence is the plugin's own observation;
  * when the +MC client disconnects, the session's native leave calls the
    bridge observer, which removes the real Paper player so Paper fires its own
    `PlayerQuitEvent` and JoinObserver records it in `quits.txt`;
  * one Paper tick later JoinObserver records `online=0 player=false` in
    `quits-after.txt`, proving Paper's online list has no ghost player.

The bridge places the session in Paper as a real `ServerPlayer` with the
session's name and an offline UUID derived from it. Paper's player list contains
the joining player, so the fixture records `online=1` and the player's runtime
class is `org.bukkit.craftbukkit.entity.CraftPlayer`. The event is Paper's own
`PlayerJoinEvent`, fired by `PlayerList.placeNewPlayer` on the server thread.
On leave, `PlayerList.remove` fires Paper's own `PlayerQuitEvent`.

Run:
  paper_bridge_join_test.py --host PATH --data DIR --bridge-jar PATH
                            [--runtime DIR] [--java-home DIR] [--plugin JAR]

Without the Paper runtime, MiniMOTD JAR or JDK 25 the gate prints SKIP and
exits 77.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import select
import struct
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import paper_listener_join_test as paper_gate  # noqa: E402
import wire_client  # noqa: E402

BOOT_TIMEOUT = 180.0
STOP_TIMEOUT = 150.0
JOIN_TIMEOUT = 60.0
OBSERVER_TIMEOUT = 20.0
BOT_NAME = "BridgeBot"


def rd_string(body: bytes, offset: int = 0) -> tuple[str, int]:
    length, offset = wire_client.rd_varint(body, offset)
    return body[offset:offset + length].decode("utf-8"), offset + length


Failure = paper_gate.Failure
Skip = paper_gate.Skip


def offline_uuid(name: str) -> str:
    """Java's UUID.nameUUIDFromBytes("OfflinePlayer:" + name), as a string."""
    digest = bytearray(hashlib.md5(("OfflinePlayer:" + name).encode("utf-8")).digest())
    digest[6] = (digest[6] & 0x0F) | 0x30
    digest[8] = (digest[8] & 0x3F) | 0x80
    return str(uuid.UUID(bytes=bytes(digest)))


def read_log_until(proc: subprocess.Popen, deadline: float, needle: str,
                   collected: list[str]) -> str | None:
    """Read plusmc's `[level] message` lines until one contains `needle`."""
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
        if needle in line:
            return line
    return None


class BridgeBot:
    """A real +MC status-free login/configuration/play client."""

    def __init__(self, port: int, name: str):
        self.port = port
        self.name = name
        self.threshold = -1
        self.sock = wire_client.transport("127.0.0.1", port, timeout=15)
        self.sock.settimeout(30)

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
        # A zero UUID asks the server for the offline UUID of the name, the
        # same identity the bridge Player view uses.
        self.send(0x00, wire_client.varint(len(name)) + name + b"\x00" * 16)

        while True:
            pid, body = self.recv()
            if pid == 0x03:  # Set Compression
                threshold, _ = wire_client.rd_varint(body)
                self.threshold = threshold
            elif pid == 0x02:  # Login Success
                self.send(0x03)  # Login Acknowledged
                break
            elif pid == 0x00:  # Login Disconnect
                raise Failure(f"+MC refused the login: {body[:200]!r}")
            else:
                print(f"  login packet 0x{pid:02x} ({len(body)} bytes, ignored)")

    def configuration(self) -> None:
        while True:
            pid, body = self.recv()
            if pid == 0x0F:  # Select Known Packs -> echo them back
                count, offset = wire_client.rd_varint(body)
                packs = []
                for _ in range(count):
                    namespace, offset = rd_string(body, offset)
                    pack, offset = rd_string(body, offset)
                    version, offset = rd_string(body, offset)
                    packs.append((namespace, pack, version))
                out = wire_client.varint(len(packs))
                for namespace, pack, version in packs:
                    for value in (namespace, pack, version):
                        encoded = value.encode()
                        out += wire_client.varint(len(encoded)) + encoded
                self.send(0x07, out)
            elif pid == 0x03:  # Finish Configuration
                self.send(0x03)  # Acknowledge Finish Configuration
                break
            elif pid == 0x04:  # Keep Alive
                self.send(0x04, body[:8])
            else:
                print(f"  config packet 0x{pid:02x} ({len(body)} bytes, ignored)")

    def wait_for_join(self) -> None:
        deadline = time.monotonic() + JOIN_TIMEOUT
        while time.monotonic() < deadline:
            pid, body = self.recv()
            if pid == 0x32:  # +MC play Join Game
                print(f"PASS real +MC client reached Join Game ({len(body)} bytes)")
                return
            if pid == 0x2D:  # Keep Alive
                self.send(0x1C, body[:8])
            else:
                print(f"  play packet 0x{pid:02x} ({len(body)} bytes, ignored)")
        raise Failure("the real +MC client did not reach Join Game")

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def run_gate(host: Path, data_root: Path, bridge: Path, home: Path,
             runtime: Path, minimotd: Path) -> None:
    paper_gate.check_compiler(home)
    plugin_hash = paper_gate.sha256_file(minimotd)
    if plugin_hash != paper_gate.MINIMOTD_SHA256:
        raise Failure(f"MiniMOTD JAR SHA-256 is {plugin_hash}, expected "
                      f"{paper_gate.MINIMOTD_SHA256}")
    print(f"PASS pinned MiniMOTD {paper_gate.MINIMOTD_VERSION} JAR "
          f"sha256={plugin_hash[:16]}…")
    if not bridge.is_file():
        raise Skip(f"bridge JAR not found at {bridge}")
    if not data_root.is_dir():
        raise Skip(f"vanilla data not found at {data_root}")
    lsof = paper_gate.find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the no-listener claim cannot be checked")

    with tempfile.TemporaryDirectory(prefix="plusmc-paper-bridge-join-") as temporary:
        work = Path(temporary)
        # Production patches: the listener is removed and the marker is not
        # written, so Paper can never bind a port.
        jar, patch, boot_jar = paper_gate.prepare(home, runtime, work,
                                                  keep_listener=False)
        observer = paper_gate.build_observer(home, runtime, work)
        paper_data, staging = paper_gate.prepare_server_dir(work, minimotd, observer)
        config = work / "config"
        config.mkdir()
        parent = work / "cwd"
        parent.mkdir()
        collected: list[str] = []
        environment = dict(os.environ)
        # This gate must never inherit the listener test's opt-in.
        environment.pop("JAVA_TOOL_OPTIONS", None)
        environment.pop("_JAVA_OPTIONS", None)
        environment["PLUSMC_SURVIVAL_CLOCK"] = "packet"
        command = [
            str(host),
            "--host", "127.0.0.1",
            "--port", "0",
            "--motd", "bridge join",
            "--offline-mode",
            "--view-distance", "1",
            "--data", str(data_root),
            "--config-dir", str(config),
            "--accept-eula",
            "--bridge-jvm", str(home),
            "--bridge-classpath", str(bridge),
            "--bridge-plugins", str(staging),
            "--bridge-paper",
            "--paper-boot-jar", str(boot_jar),
            "--paper-server-jar", str(jar),
            "--paper-libraries", str(runtime / "libraries"),
            "--paper-patch-dir", str(patch),
            "--paper-data-dir", str(paper_data),
        ]
        proc = subprocess.Popen(command, cwd=parent, env=environment, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready_line = read_log_until(proc, time.monotonic() + BOOT_TIMEOUT,
                                        "bridge: Paper ready", collected)
            if ready_line is None:
                raise Failure("the bridge join run did not boot Paper:\n"
                              + "\n".join(collected[-60:]))
            fields = dict(paper_gate.FIELDS.findall(ready_line))
            if fields.get("plugins") != "2":
                raise Failure(f"expected MiniMOTD and JoinObserver, got "
                              f"{fields.get('plugins')}: " + ready_line)
            if fields.get("listener") != "false":
                raise Failure("the production boot left Paper a listener: "
                              + ready_line)
            print("PASS Paper booted headless with MiniMOTD and JoinObserver, "
                  "no listener: " + ready_line)

            listen_line = read_log_until(proc, time.monotonic() + 30.0,
                                         "listening on", collected)
            if listen_line is None:
                raise Failure("the +MC listener did not start:\n"
                              + "\n".join(collected[-60:]))
            match = re.search(r"listening on [\d.]+:(\d+)", listen_line)
            if not match:
                raise Failure(f"cannot parse the +MC port: {listen_line!r}")
            port = int(match.group(1))
            print(f"PASS +MC listener on 127.0.0.1:{port}")

            listeners = paper_gate.tcp_listeners(lsof, proc.pid)
            ports: list[int] = []
            for line in listeners:
                match = re.search(r"TCP\s+127\.0\.0\.1:(\d+)\s+\(LISTEN\)", line)
                if not match:
                    raise Failure(f"unexpected non-loopback listener: {line}")
                ports.append(int(match.group(1)))
            if ports != [port]:
                raise Failure(f"expected only +MC's listener {port}, got {ports}:\n"
                              + "\n".join(listeners))
            print(f"PASS Paper owns no TCP listener (lsof: only +MC's {port})")

            bot = BridgeBot(port, BOT_NAME)
            try:
                bot.login()
                print("PASS real +MC client completed login")
                bot.configuration()
                print("PASS real +MC client completed configuration")
                bot.wait_for_join()
                observer_file = paper_data / "plugins" / "JoinObserver" / "joins.txt"
                deadline = time.monotonic() + OBSERVER_TIMEOUT
                while not observer_file.is_file():
                    if time.monotonic() >= deadline:
                        log = paper_data / "logs" / "latest.log"
                        tail = log.read_text(encoding="utf-8",
                                             errors="replace")[-6000:] \
                            if log.is_file() else "(no Paper log)"
                        raise Failure("JoinObserver did not record the join\n"
                                      + "\n".join(collected[-60:])
                                      + "\n--- Paper log ---\n" + tail)
                    time.sleep(0.1)
                line = observer_file.read_text(encoding="utf-8").strip().splitlines()[-1]
                print(f"PASS JoinObserver saw the bridge join: {line}")
                parts = line.split()
                expected_uuid = offline_uuid(BOT_NAME)
                if len(parts) < 4 or parts[0] != BOT_NAME or parts[2] != "world":
                    raise Failure(f"unexpected join record: {line!r}")
                if parts[1] != expected_uuid:
                    raise Failure(f"the plugin saw UUID {parts[1]}, expected the "
                                  f"offline UUID {expected_uuid}: {line!r}")
                if parts[3] != "online=1":
                    raise Failure("the bridge player is not in Paper's player "
                                  f"list; expected online=1: {line!r}")
                if len(parts) < 5 or parts[4] != (
                        "class=org.bukkit.craftbukkit.entity.CraftPlayer"):
                    raise Failure("the join did not carry a real CraftPlayer: "
                                  f"{line!r}")

                print("PASS the session's join fired Paper's PlayerJoinEvent "
                      "through the bridge (observed by the plugin)")

                bot.close()
                quit_file = paper_data / "plugins" / "JoinObserver" / "quits.txt"
                deadline = time.monotonic() + OBSERVER_TIMEOUT
                while not quit_file.is_file():
                    if time.monotonic() >= deadline:
                        log = paper_data / "logs" / "latest.log"
                        tail = log.read_text(encoding="utf-8",
                                             errors="replace")[-6000:] \
                            if log.is_file() else "(no Paper log)"
                        raise Failure("JoinObserver did not record the quit\n"
                                      + "\n".join(collected[-60:])
                                      + "\n--- Paper log ---\n" + tail)
                    time.sleep(0.1)
                quit_line = quit_file.read_text(encoding="utf-8").strip().splitlines()[-1]
                print(f"PASS JoinObserver saw the bridge quit: {quit_line}")
                quit_parts = quit_line.split()
                if (len(quit_parts) < 4 or quit_parts[0] != BOT_NAME
                        or quit_parts[1] != expected_uuid or quit_parts[2] != "world"):
                    raise Failure(f"unexpected quit record: {quit_line!r}")
                if not any(part == "class=org.bukkit.craftbukkit.entity.CraftPlayer"
                           for part in quit_parts):
                    raise Failure("the quit did not carry a real CraftPlayer: "
                                  f"{quit_line!r}")
                quit_log = read_log_until(
                    proc, time.monotonic() + 10.0,
                    f"bridge: Paper PlayerQuitEvent for {BOT_NAME}", collected)
                if quit_log is None:
                    raise Failure("no native bridge log line proved Paper fired "
                                  "PlayerQuitEvent:\n"
                                  + "\n".join(collected[-60:]))
                if "paper:LEAVE removed=true" not in quit_log:
                    raise Failure("Paper did not report removing the player: "
                                  + quit_log)
                print("PASS the session's leave fired Paper's PlayerQuitEvent "
                      "through the bridge and removed the Paper player: "
                      + quit_log.strip())
                after_file = paper_data / "plugins" / "JoinObserver" / "quits-after.txt"
                deadline = time.monotonic() + OBSERVER_TIMEOUT
                while not after_file.is_file():
                    if time.monotonic() >= deadline:
                        log = paper_data / "logs" / "latest.log"
                        tail = log.read_text(encoding="utf-8",
                                             errors="replace")[-6000:] \
                            if log.is_file() else "(no Paper log)"
                        raise Failure("JoinObserver did not record the post-quit "
                                      "online state\n"
                                      + "\n".join(collected[-60:])
                                      + "\n--- Paper log ---\n" + tail)
                    time.sleep(0.1)
                after_line = after_file.read_text(encoding="utf-8").strip().splitlines()[-1]
                if (f"{BOT_NAME} {expected_uuid} online=0 player=false" not in after_line):
                    raise Failure("Paper still had a ghost player after quit: "
                                  f"{after_line!r}")
                print("PASS Paper's online list is empty after the quit: "
                      + after_line)
            finally:
                bot.close()

            proc.terminate()
            try:
                rest, _ = proc.communicate(timeout=STOP_TIMEOUT)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=30)
                raise Failure("plusmc did not stop after SIGTERM:\n"
                              + "\n".join(collected[-60:]))
            collected.extend(rest.splitlines())
            if proc.returncode != 0:
                raise Failure(f"plusmc exited with {proc.returncode}:\n"
                              + "\n".join(collected[-60:]))
            joined = "\n".join(collected)
            if "bridge: Paper stopped (paper:STOPPED fully=true" not in joined:
                raise Failure("Paper did not report a clean stop:\n"
                              + "\n".join(collected[-60:]))
            if "bridge: JVM stopped" not in joined:
                raise Failure("the bridge JVM did not report a clean stop:\n"
                              + "\n".join(collected[-60:]))
            stop_line = next((line for line in collected
                              if "bridge: Paper stopped" in line), "")
            print("PASS plusmc stopped Paper and the bridge JVM cleanly: "
                  + stop_line.strip())
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", type=Path, required=True,
                        help="production plusmc executable")
    parser.add_argument("--data", type=Path, required=True,
                        help="vanilla data root (data/vanilla)")
    parser.add_argument("--bridge-jar", type=Path, required=True)
    parser.add_argument("--runtime", default=None)
    parser.add_argument("--java-home", default=None)
    parser.add_argument("--plugin", default=None, help="MiniMOTD Paper JAR")
    args = parser.parse_args()
    try:
        home = paper_gate.java_home(args.java_home)
        runtime = paper_gate.runtime_dir(args.runtime)
        minimotd = paper_gate.plugin_jar(args.plugin)
        if not minimotd.is_file():
            raise Skip(f"MiniMOTD JAR not found at {minimotd}")
        run_gate(Path(args.host).resolve(), Path(args.data).resolve(),
                 Path(args.bridge_jar).resolve(), home, runtime, minimotd)
    except Skip as skip:
        print(f"SKIP {skip}")
        return 77
    except Failure as failure:
        print(f"FAIL {failure}")
        return 1
    print("PASS paper-bridge-join: a real +MC client's login fired Paper's "
          "PlayerJoinEvent and its disconnect fired PlayerQuitEvent and left no "
          "ghost player through the bridge with the unmodified MiniMOTD JAR loaded")
    return 0


if __name__ == "__main__":
    sys.exit(main())
