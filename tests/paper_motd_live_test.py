#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `paper-motd-live` gate: a real status client sees a plugin's MOTD.

This gate boots the unchanged MiniMOTD JAR in the real status path: +MC's
Paper host owns a real status listener, a real
TCP client sends the vanilla handshake/status request, and the JSON response
comes from Paper's `PaperServerListPingEvent` after the unchanged MiniMOTD JAR
has handled it. Paper itself still opens no listener.

The second run proves the fallback and the queue cap: `EmbeddedPaper.ping` has
a one-shot test hook that makes the first ping carrying the base MOTD sleep
past the host's bound. The reply must then keep the base MOTD and arrive inside
the bound. While that slow event still runs, the host allows one outstanding
ping: a second request must be refused at once with a full-queue error and keep
the base MOTD. After the slow event finishes, the following request must show
the plugin's MOTD again, so the slot was freed.

The third run closes the production gap: the real `plusmc` server binary boots
Paper with `--bridge-paper` and owns the status listener. A real status client
sends the vanilla handshake/status request to that production port, and the
response must carry MiniMOTD's MOTD from Paper's `PaperServerListPingEvent`
while Paper still owns no listener. A second production boot forces its first
ping slow with the same test hook: the reply must keep the base MOTD inside
+MC's 2 s ping bound, and a later request must return MiniMOTD's MOTD again.

Run:
  paper_motd_live_test.py --host PATH --server PATH --data DIR \
                          --bridge-jar PATH [--runtime DIR]
                          [--java-home DIR] [--plugin JAR]

Without the Paper runtime, MiniMOTD JAR, production `plusmc` binary, vanilla
data or JDK 25 the gate prints SKIP and exits 77.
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

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "java" / "bridge" / "src" / "org" / "plusmc" / "bridge" / "paper"
FIELDS = re.compile(r"(\w+)=([^\s]+)")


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


def find_lsof() -> str | None:
    return shutil.which("lsof") or next(
        (path for path in ("/usr/sbin/lsof", "/usr/bin/lsof") if Path(path).is_file()), None)


def check_compiler(home: Path) -> None:
    result = run([str(home / "bin" / "javac"), "-version"], cwd=HERE, timeout=30)
    text = (result.stdout + result.stderr).strip()
    match = re.search(r"javac (\d+)", text)
    if result.returncode != 0 or not match or int(match.group(1)) < 25:
        raise Failure(f"the Paper boot classes need JDK 25+, got: {text}")


def prepare(home: Path, runtime: Path, work: Path) -> tuple[Path, Path, Path]:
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
    patched = run([str(home / "bin" / "java"), "-cp", str(patch_classes),
                   "org.plusmc.bridge.paper.PaperClassPatch", str(jar), str(patch)],
                  cwd=work, timeout=120)
    if patched.returncode != 0:
        raise Failure("PaperClassPatch failed:\n" + patched.stdout + patched.stderr)
    if "listener_patches=1" not in patched.stdout or "exit_patches=1" not in patched.stdout:
        raise Failure(f"PaperClassPatch did not report both patches: {patched.stdout.strip()}")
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


def prepare_server_dir(work: Path, minimotd: Path) -> tuple[Path, Path]:
    data = work / "server"
    data.mkdir()
    (data / "eula.txt").write_text("eula=true\n", encoding="utf-8")
    (data / "server.properties").write_text(
        "server-port=0\n"
        "online-mode=false\n"
        "level-type=flat\n"
        "max-players=20\n"
        "spawn-protection=0\n",
        encoding="utf-8")
    staging = work / "plugin-staging"
    staging.mkdir()
    shutil.copy2(minimotd, staging / minimotd.name)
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


def varint(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def read_varint(stream: socket.socket) -> int:
    result = 0
    for shift in range(0, 35, 7):
        byte = stream.recv(1)
        if not byte:
            raise Failure("status connection closed while reading a VarInt")
        result |= (byte[0] & 0x7F) << shift
        if not byte[0] & 0x80:
            return result
    raise Failure("status VarInt is too long")


def read_exact(stream: socket.socket, count: int) -> bytes:
    data = bytearray()
    while len(data) < count:
        chunk = stream.recv(count - len(data))
        if not chunk:
            raise Failure("status connection closed mid-frame")
        data.extend(chunk)
    return bytes(data)


def status_motd(port: int) -> dict:
    host = "127.0.0.1"
    with socket.create_connection((host, port), timeout=15) as stream:
        handshake = (varint(0) + varint(777) + varint(len(host))
                     + host.encode() + struct.pack(">H", port) + varint(1))
        stream.sendall(varint(len(handshake)) + handshake)
        stream.sendall(varint(1) + varint(0))
        length = read_varint(stream)
        data = read_exact(stream, length)
    # The response payload is [packet id][JSON string].
    if not data or data[0] != 0:
        raise Failure(f"status response has an unexpected packet id: {data[:8]!r}")
    offset = 1
    string_length = 0
    shift = 0
    while True:
        byte = data[offset]
        offset += 1
        string_length |= (byte & 0x7F) << shift
        if not byte & 0x80:
            break
        shift += 7
    text = data[offset:offset + string_length].decode("utf-8")
    return json.loads(text)


def motd_text(document: dict) -> str:
    description = document.get("description")
    if isinstance(description, str):
        return description
    if isinstance(description, dict):
        return description.get("text", "")
    return ""


def plain_motd(motd: str) -> str:
    # MiniMOTD's default uses section-sign hex colours between every letter.
    return re.sub(r"§.", "", re.sub(r"§x(§[0-9A-Fa-f]){6}", "", motd))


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


def run_timeout_gate(host: Path, bridge: Path, home: Path, runtime: Path, jar: Path,
                     patch: Path, boot_jar: Path, data: Path, staging: Path,
                     work: Path) -> None:
    """The fallback half: one slow ping keeps the base MOTD, the next one is
    refused by the cap, then the ping path recovers."""
    parent = work / "parent-timeout"
    parent.mkdir()
    collected: list[str] = []
    settings = ("-Dplusmc.bridge.test-ping-delay-motd=plusmc-paper-host "
                "-Dplusmc.bridge.test-ping-delay-ms=2000")
    environment = dict(os.environ)
    environment["JAVA_TOOL_OPTIONS"] = settings
    environment["_JAVA_OPTIONS"] = settings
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
        "--ping-timeout-ms", "250",
        "--ping-queue-cap", "1",
        "--hold-ms", "20000",
    ]
    proc = subprocess.Popen(command, cwd=parent, env=environment, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            bufsize=1)
    try:
        ready_line = read_until(proc, time.monotonic() + BOOT_TIMEOUT,
                                "BRIDGE-PAPER-READY", collected)
        if ready_line is None:
            raise Failure("the timeout run did not boot Paper:\n"
                          + "\n".join(collected[-40:]))
        if dict(FIELDS.findall(ready_line)).get("plugins") != "1":
            raise Failure("the timeout run did not load MiniMOTD: " + ready_line)
        print("PASS timeout run booted Paper with MiniMOTD: " + ready_line)

        status_line = read_until(proc, time.monotonic() + 30.0,
                                 "BRIDGE-STATUS-READY", collected)
        if status_line is None:
            raise Failure("the timeout run did not start the status listener:\n"
                          + "\n".join(collected[-40:]))
        status_fields = dict(FIELDS.findall(status_line))
        try:
            port = int(status_fields["port"])
        except (KeyError, ValueError):
            raise Failure("the timeout run did not report a port: " + status_line)
        if status_fields.get("ping_queue_cap") != "1":
            raise Failure("the timeout run did not apply the 1-slot ping cap: "
                          + status_line)
        print("PASS the timeout run capped outstanding pings at 1: " + status_line)

        probe_line = read_until(proc, time.monotonic() + 30.0,
                                "BRIDGE-PING-PROBE", collected)
        if probe_line is None or "changed=1" not in probe_line:
            raise Failure("the sentinel probe must not take the delay hook: "
                          + str(probe_line) + "\n" + "\n".join(collected[-30:]))
        print("PASS the sentinel probe stayed fast under the delay hook: " + probe_line)

        started = time.monotonic()
        motd = motd_text(status_motd(port))
        elapsed = time.monotonic() - started
        if motd != "plusmc-paper-host":
            raise Failure("the slow ping did not fall back to the base MOTD: "
                          f"{motd!r}")
        if elapsed > 2.0:
            raise Failure(f"the reply ignored the 250 ms ping bound ({elapsed:.3f} s)")
        print(f"PASS the timed-out ping kept the base MOTD in {elapsed:.3f} s")

        # The timed-out call still holds the only queue slot: the next client
        # must be refused at once instead of piling a second event on the
        # worker. Its reply keeps the base MOTD.
        started = time.monotonic()
        motd = motd_text(status_motd(port))
        elapsed = time.monotonic() - started
        if motd != "plusmc-paper-host":
            raise Failure("the over-cap ping did not keep the base MOTD: "
                          f"{motd!r}")
        if elapsed > 1.0:
            raise Failure(f"the over-cap ping waited {elapsed:.3f} s instead of "
                          "being refused at once")
        print(f"PASS the ping past the cap kept the base MOTD in {elapsed:.3f} s")

        # The slow event needs 2000 ms and starts asynchronously. Poll for the
        # plugin MOTD instead of assuming a fixed delay: the freed slot must let
        # a real ping through again. Refused polls answer at once and are safe.
        deadline = time.monotonic() + 15.0
        while True:
            motd = motd_text(status_motd(port))
            if motd != "plusmc-paper-host" and "MOTD" in plain_motd(motd):
                break
            if time.monotonic() >= deadline:
                raise Failure("the ping path did not recover after the cap "
                              f"refusal: {motd!r}")
            time.sleep(0.25)
        print(f"PASS the ping path recovered after the cap refusal: {motd[:60]!r}")

        stopped_line = read_until(proc, time.monotonic() + STOP_TIMEOUT,
                                  "BRIDGE-PAPER-STOPPED", collected)
        if stopped_line is None or "fully=true" not in stopped_line:
            raise Failure("the timeout run did not stop Paper cleanly:\n"
                          + "\n".join(collected[-40:]))
        code = proc.wait(timeout=60)
        if code != 0:
            raise Failure(f"the timeout run exited with {code}:\n"
                          + "\n".join(collected[-40:]))
        print("PASS timeout run stopped Paper and exited: " + stopped_line)
        # The provider writes both reasons to stderr, merged into this pipe.
        refused = [line for line in collected if "queue is full" in line]
        if not refused:
            raise Failure("the over-cap ping was not refused with a full-queue "
                          "error:\n" + "\n".join(collected[-40:]))
        if not any("timed out" in line for line in collected):
            raise Failure("the first ping did not report its timeout:\n"
                          + "\n".join(collected[-40:]))
        print("PASS the host refused the over-cap ping: " + refused[0])
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=30)


def run_production_gate(server: Path, data_root: Path, bridge: Path, home: Path,
                        runtime: Path, jar: Path, patch: Path, boot_jar: Path,
                        minimotd: Path, work: Path, lsof: str) -> None:
    """The production half: the real plusmc binary boots Paper and its own
    status listener forwards the request through Paper's ping event."""
    production = work / "production"
    production.mkdir()
    paper_data, staging = prepare_server_dir(production, minimotd)
    config = production / "config"
    config.mkdir()
    parent = production / "cwd"
    parent.mkdir()
    base_motd = "plusmc-live-base"
    command = [
        str(server),
        "--host", "127.0.0.1",
        "--port", "0",
        "--motd", base_motd,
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

    def run_server(extra_environment: dict[str, str], label: str,
                   check_status) -> None:
        environment = dict(os.environ)
        # Never inherit the probe host's delay hook or listener opt-in.
        environment.pop("JAVA_TOOL_OPTIONS", None)
        environment.pop("_JAVA_OPTIONS", None)
        environment.update(extra_environment)
        collected: list[str] = []
        proc = subprocess.Popen(command, cwd=parent, env=environment, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready_line = read_log_until(proc, time.monotonic() + BOOT_TIMEOUT,
                                        "bridge: Paper ready", collected)
            if ready_line is None:
                raise Failure(f"the {label} server did not boot Paper:\n"
                              + "\n".join(collected[-60:]))
            fields = dict(FIELDS.findall(ready_line))
            if fields.get("plugins") != "1":
                raise Failure(f"the {label} server did not load MiniMOTD: " + ready_line)
            if fields.get("levels") != "3":
                raise Failure(f"the {label} Paper boot did not prepare three levels: "
                              + ready_line)
            if fields.get("listener") != "false":
                raise Failure(f"the {label} boot left Paper a listener: " + ready_line)
            print(f"PASS {label} plusmc booted Paper headless with MiniMOTD, no "
                  "listener: " + ready_line)

            listen_line = read_log_until(proc, time.monotonic() + 30.0,
                                         "listening on", collected)
            if listen_line is None:
                raise Failure(f"the {label} +MC listener did not start:\n"
                              + "\n".join(collected[-60:]))
            match = re.search(r"listening on [\d.]+:(\d+)", listen_line)
            if not match:
                raise Failure(f"cannot parse the +MC port: {listen_line!r}")
            port = int(match.group(1))
            print(f"PASS {label} +MC status listener on 127.0.0.1:{port}")

            listeners = tcp_listeners(lsof, proc.pid)
            ports: list[int] = []
            for line in listeners:
                match = re.search(r"TCP\s+127\.0\.0\.1:(\d+)\s+\(LISTEN\)", line)
                if not match:
                    raise Failure(f"unexpected non-loopback listener: {line}")
                ports.append(int(match.group(1)))
            if ports != [port]:
                raise Failure(f"expected only +MC's listener {port}, got {ports}:\n"
                              + "\n".join(listeners))
            print(f"PASS {label} Paper owns no TCP listener (lsof: only +MC's {port})")

            check_status(port, collected, label)

            proc.terminate()
            try:
                rest, _ = proc.communicate(timeout=STOP_TIMEOUT)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=30)
                raise Failure(f"the {label} server did not stop after SIGTERM:\n"
                              + "\n".join(collected[-60:]))
            collected.extend(rest.splitlines())
            if proc.returncode != 0:
                raise Failure(f"the {label} server exited with {proc.returncode}:\n"
                              + "\n".join(collected[-60:]))
            joined = "\n".join(collected)
            if "bridge: Paper stopped (paper:STOPPED fully=true" not in joined:
                raise Failure(f"the {label} run did not stop Paper cleanly:\n"
                              + "\n".join(collected[-60:]))
            if "bridge: JVM stopped" not in joined:
                raise Failure(f"the {label} run did not stop the bridge JVM cleanly:\n"
                              + "\n".join(collected[-60:]))
            stop_line = next((line for line in collected
                              if "bridge: Paper stopped" in line), "")
            print(f"PASS {label} plusmc stopped Paper and the JVM cleanly: "
                  + stop_line.strip())
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)

    def check_plugin_motd(port: int, collected: list[str], label: str) -> None:
        document = status_motd(port)
        motd = motd_text(document)
        if motd == base_motd:
            raise Failure(f"the {label} status kept the base MOTD; the Paper "
                          "ping event did not reach MiniMOTD\n"
                          + "\n".join(collected[-60:]))
        plain = plain_motd(motd)
        if "MOTD" not in plain or len(plain) < 10:
            raise Failure(f"the {label} status MOTD is not MiniMOTD's text: "
                          f"{motd!r}")
        print(f"PASS {label} status client saw MiniMOTD's MOTD: {motd[:120]!r}")

    def check_fallback(port: int, collected: list[str], label: str) -> None:
        started = time.monotonic()
        motd = motd_text(status_motd(port))
        elapsed = time.monotonic() - started
        if motd != base_motd:
            raise Failure(f"the slow {label} ping did not fall back to the base "
                          f"MOTD: {motd!r}")
        if elapsed > 5.0:
            raise Failure(f"the {label} reply ignored the 2 s ping bound "
                          f"({elapsed:.3f} s)")
        print(f"PASS the slow {label} ping kept the base MOTD in {elapsed:.3f} s")
        # The slow event needs 3000 ms and starts asynchronously. Poll for the
        # plugin MOTD rather than assuming a fixed delay: the freed worker must
        # let a later status request reach MiniMOTD again.
        deadline = time.monotonic() + 15.0
        while True:
            motd = motd_text(status_motd(port))
            if motd != base_motd and "MOTD" in plain_motd(motd):
                break
            if time.monotonic() >= deadline:
                raise Failure(f"the {label} status path did not recover after "
                              f"the slow event: {motd!r}")
            time.sleep(0.25)
        print(f"PASS the {label} status path recovered after the slow event: "
              f"{motd[:60]!r}")

    run_server({}, "production", check_plugin_motd)
    delay = (f"-Dplusmc.bridge.test-ping-delay-motd={base_motd} "
             "-Dplusmc.bridge.test-ping-delay-ms=3000")
    run_server({"JAVA_TOOL_OPTIONS": delay, "_JAVA_OPTIONS": delay},
               "production-timeout", check_fallback)


def run_gate(host: Path, server: Path, data_root: Path, bridge: Path, home: Path,
             runtime: Path, minimotd: Path) -> None:
    check_compiler(home)
    plugin_hash = sha256_file(minimotd)
    if plugin_hash != MINIMOTD_SHA256:
        raise Failure(f"MiniMOTD JAR SHA-256 is {plugin_hash}, expected {MINIMOTD_SHA256}")
    print(f"PASS pinned MiniMOTD {MINIMOTD_VERSION} JAR sha256={plugin_hash[:16]}…")

    lsof = find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the no-Paper-listener claim cannot be checked")
    if not server.is_file():
        raise Skip(f"plusmc executable not found at {server}")
    if not data_root.is_dir():
        raise Skip(f"vanilla data not found at {data_root}")

    with tempfile.TemporaryDirectory(prefix="plusmc-paper-motd-") as temporary:
        work = Path(temporary)
        jar, patch, boot_jar = prepare(home, runtime, work)
        data, staging = prepare_server_dir(work, minimotd)
        parent = work / "parent"
        parent.mkdir()
        collected: list[str] = []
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
        proc = subprocess.Popen(command, cwd=parent, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready_line = read_until(proc, time.monotonic() + BOOT_TIMEOUT,
                                    "BRIDGE-PAPER-READY", collected)
            if ready_line is None:
                raise Failure("JvmHost did not boot Paper:\n" + "\n".join(collected[-40:]))
            fields = dict(FIELDS.findall(ready_line))
            print("PASS JvmHost booted Paper: " + ready_line)
            if fields.get("plugins") != "1":
                log = data / "logs" / "latest.log"
                tail = log.read_text(encoding="utf-8", errors="replace")[-6000:] \
                    if log.is_file() else "(no Paper log)"
                raise Failure(f"expected one loaded plugin, got {fields.get('plugins')}; "
                              f"plugins dir={list((data / 'plugins').iterdir())}\n"
                              + "\n".join(collected[-40:]) + "\n--- Paper log ---\n" + tail)
            if fields.get("levels") != "3":
                raise Failure(f"expected three levels, got {fields.get('levels')}")
            if fields.get("listener") != "false":
                raise Failure("Paper reported its own network listener")

            status_line = read_until(proc, time.monotonic() + 30.0,
                                     "BRIDGE-STATUS-READY", collected)
            if status_line is None:
                raise Failure("the +MC status listener did not start:\n"
                              + "\n".join(collected[-40:]))
            status_fields = dict(FIELDS.findall(status_line))
            try:
                port = int(status_fields["port"])
            except (KeyError, ValueError):
                raise Failure("status listener did not report a port: " + status_line)
            if port <= 0:
                raise Failure("status listener reported no bound port: " + status_line)
            print(f"PASS +MC status listener on 127.0.0.1:{port}")

            probe_line = read_until(proc, time.monotonic() + 30.0,
                                    "BRIDGE-PING-PROBE", collected)
            if probe_line is None:
                raise Failure("the direct Paper ping probe did not report:\n"
                              + "\n".join(collected[-30:]))
            if "changed=1" not in probe_line:
                raise Failure("the Paper ping event did not change the MOTD: " + probe_line)
            print("PASS direct ping probe changed the MOTD: " + probe_line)

            document = status_motd(port)
            motd = motd_text(document)
            print(f"PASS status JSON: {json.dumps(document)[:400]}")
            if motd == "plusmc-paper-host":
                raise Failure("the status response kept the base MOTD; the Paper ping "
                              "event did not reach MiniMOTD\n"
                              + "\n".join(collected[-40:]))
            plain = plain_motd(motd)
            # MiniMOTD's generated default varies ("Another MOTD" or
            # "MiniMOTD Default ..."), but both contain "MOTD" and neither is
            # the host's base text.
            if "MOTD" not in plain or len(plain) < 10:
                raise Failure(f"the status MOTD is not MiniMOTD's text: {motd!r}")
            print(f"PASS real client saw MiniMOTD's MOTD: {motd[:120]!r}")

            listeners = tcp_listeners(lsof, proc.pid)
            if len(listeners) != 1 or f":{port}" not in listeners[0]:
                raise Failure("expected exactly the +MC status listener, got:\n"
                              + "\n".join(listeners))
            print(f"PASS the only TCP LISTEN socket is the +MC status port (lsof)")

            stopped_line = read_until(proc, time.monotonic() + STOP_TIMEOUT,
                                      "BRIDGE-PAPER-STOPPED", collected)
            if stopped_line is None:
                raise Failure("Paper did not report a clean stop:\n"
                              + "\n".join(collected[-40:]))
            if "fully=true" not in stopped_line:
                raise Failure("Paper did not reach hasFullyShutdown: " + stopped_line)
            code = proc.wait(timeout=60)
            if code != 0:
                raise Failure(f"host exited with {code}:\n" + "\n".join(collected[-40:]))
            print(f"PASS clean Paper stop and host exit: {stopped_line}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)

        run_timeout_gate(host, bridge, home, runtime, jar, patch, boot_jar, data,
                         staging, work)
        run_production_gate(server, data_root, bridge, home, runtime, jar, patch,
                            boot_jar, minimotd, work, lsof)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", type=Path, required=True,
                        help="plusmc-paper-host executable")
    parser.add_argument("--server", type=Path, required=True,
                        help="production plusmc executable")
    parser.add_argument("--data", type=Path, required=True,
                        help="vanilla data root (data/vanilla)")
    parser.add_argument("--bridge-jar", type=Path, required=True)
    parser.add_argument("--runtime", default=None)
    parser.add_argument("--java-home", default=None)
    parser.add_argument("--plugin", default=None,
                        help="MiniMOTD Paper JAR")
    args = parser.parse_args()
    try:
        home = java_home(args.java_home)
        runtime = runtime_dir(args.runtime)
        minimotd = plugin_jar(args.plugin)
        if not minimotd.is_file():
            raise Skip(f"MiniMOTD JAR not found at {minimotd}")
        run_gate(args.host.resolve(), args.server.resolve(), args.data.resolve(),
                 args.bridge_jar.resolve(), home, runtime, minimotd)
    except Skip as skip:
        print(f"SKIP {skip}")
        return 77
    except Failure as failure:
        print(f"FAIL {failure}")
        return 1
    print("PASS paper-motd-live: a real status client received the unmodified "
          "MiniMOTD plugin's MOTD from both the Paper host probe and the "
          "production plusmc server")
    return 0


if __name__ == "__main__":
    sys.exit(main())
