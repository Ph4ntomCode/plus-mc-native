#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Opt-in smoke test with a supplied 26.1/26.2 Java client.

The socket tests prove the wire bytes decode; this test proves a real vanilla
client accepts the translated login, configuration and initial play packets.
It is opt-in because the client jar and its Mojang libraries are not part of
the repository. Supply the jar with ``--client-jar`` or
``PLUSMC_CLIENT_JAR``; with no jar the test skips with exit code 77.

A supplied jar is not treated as optional input: an unreadable jar, a release
outside 26.1-26.2, missing libraries, or a launch that dies before reaching play
is a failure. The client is pointed at ``--quickPlayMultiplayer`` and the test
waits for the server's join line, then keeps both processes alive for a settle
period so a packet the client rejects still fails the run.

It also passes ``--test-t0-menus``: the server force-opens the translated
enchanting-table and anvil screens after the client enters play, and the test
requires the client to stay connected through both screens and the close. That
is what proves a real client accepts the new menu packets, not just the
synthetic wire client.

Library lookup defaults to the repository's vanilla cache::

    data/vanilla/_cache/real-client/<version>/libraries
    data/vanilla/_cache/real-client/<version>/natives

Use ``--libraries``/``--natives`` for an installation elsewhere. When no
extracted natives directory exists, the native classifier jars under the
library tree are unpacked into a temporary directory.
"""
from __future__ import annotations

import argparse
import json
import os
import platform
import re
import selectors
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SUPPORTED_PROTOCOLS = {775: "26.1", 776: "26.2"}
JOIN_MARKERS = ("joined the game", "entered play")
FAILURE_MARKERS = (
    "Internal Exception",
    "Failed to decode packet",
    "DecoderException",
    "Connection lost",
    "Disconnected from",
    "Client disconnected with reason",
    "Timed out while waiting for the client to load chunks",
    "Exception Connecting",
)
MENU_MARKERS = (
    "t0 menu smoke: enchanting table opened",
    "t0 menu smoke: anvil opened",
    "t0 menu smoke: closed",
)


def skip(message: str) -> int:
    print(f"SKIP: {message}", file=sys.stderr)
    return 77


def fail(message: str, *, server_log: str = "", client_log: str = "") -> int:
    print(f"FAIL: {message}", file=sys.stderr)
    for title, text in (("server", server_log), ("client", client_log)):
        if text:
            print(f"--- {title} log (tail) ---", file=sys.stderr)
            for line in text.splitlines()[-80:]:
                print(line, file=sys.stderr)
    return 1


def read_jar_version(jar: Path) -> dict:
    with zipfile.ZipFile(jar) as archive:
        if "version.json" not in archive.namelist():
            raise ValueError("jar has no version.json")
        return json.loads(archive.read("version.json"))


def native_classifier() -> str:
    system = platform.system().lower()
    machine = platform.machine().lower()
    if system == "darwin":
        return "natives-macos-arm64" if machine in ("arm64", "aarch64") else "natives-macos"
    if system == "windows":
        return "natives-windows-arm64" if machine in ("arm64", "aarch64") else "natives-windows"
    if machine in ("arm64", "aarch64"):
        return "natives-linux-arm64"
    return "natives-linux"


def extract_natives(library_jars: list[Path], destination: Path) -> None:
    """Unpack the host classifier jars (and plain jtracy native jars)."""
    classifier = native_classifier()
    destination.mkdir(parents=True, exist_ok=True)
    unpacked = 0
    for jar in library_jars:
        name = jar.name
        if "natives" not in name:
            continue
        host_jar = f"-{classifier}.jar" in name
        # jtracy publishes `natives-macos` as the x64 file and a separate
        # `natives-macos-arm64`; older layouts have no classifier in the name.
        if not host_jar and "jtracy" in name and "natives" in name:
            host_jar = ("arm64" in name) == (platform.machine().lower() in ("arm64", "aarch64"))
        if not host_jar:
            continue
        with zipfile.ZipFile(jar) as archive:
            for member in archive.namelist():
                if member.endswith("/") or member.startswith("META-INF/"):
                    continue
                archive.extract(member, destination)
                unpacked += 1
    if unpacked == 0:
        raise ValueError(f"no {classifier} native jars under {library_jars[0].parent}")


def wait_for_join(server: subprocess.Popen, client: subprocess.Popen,
                  timeout: float) -> tuple[str | None, str]:
    """Drain the server pipe until the client joins or either process exits.

    Canonical sessions log ``joined the game``; translated T0 sessions log
    ``translated <protocol> <name> entered play``. Both mean the play state
    has started.
    """
    assert server.stdout is not None
    selector = selectors.DefaultSelector()
    selector.register(server.stdout, selectors.EVENT_READ)
    lines: list[str] = []
    deadline = time.monotonic() + timeout
    join_line = None
    while time.monotonic() < deadline:
        if client.poll() is not None:
            break
        if server.poll() is not None:
            break
        for _ in selector.select(0.2):
            line = server.stdout.readline()
            if not line:
                continue
            lines.append(line)
            if any(marker in line for marker in JOIN_MARKERS):
                join_line = line
                break
        if join_line is not None:
            break
    selector.close()
    return join_line, "".join(lines)


def wait_for_markers(server: subprocess.Popen, client: subprocess.Popen,
                     markers: tuple[str, ...], timeout: float) -> tuple[set[str], str]:
    """Drain the server pipe until every forced-menu step has been logged."""
    assert server.stdout is not None
    selector = selectors.DefaultSelector()
    selector.register(server.stdout, selectors.EVENT_READ)
    lines: list[str] = []
    seen: set[str] = set()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and len(seen) < len(markers):
        if client.poll() is not None or server.poll() is not None:
            break
        for _ in selector.select(0.2):
            line = server.stdout.readline()
            if not line:
                continue
            lines.append(line)
            seen.update(marker for marker in markers if marker in line)
    selector.close()
    return seen, "".join(lines)


def listen(server: subprocess.Popen, timeout: float) -> tuple[int | None, str]:
    assert server.stdout is not None
    selector = selectors.DefaultSelector()
    selector.register(server.stdout, selectors.EVENT_READ)
    lines: list[str] = []
    deadline = time.monotonic() + timeout
    port = None
    while time.monotonic() < deadline:
        if server.poll() is not None:
            break
        for _ in selector.select(0.2):
            line = server.stdout.readline()
            if not line:
                continue
            lines.append(line)
            match = re.search(r"listening on [\d.]+:(\d+)", line)
            if match:
                port = int(match.group(1))
                break
        if port is not None:
            break
    selector.close()
    return port, "".join(lines)


def read_log(path: Path) -> str:
    try:
        return path.read_text(errors="replace")
    except OSError:
        return ""


def drain_server(server: subprocess.Popen, client: subprocess.Popen,
                 seconds: float) -> str:
    """Keep the server pipe flowing through the settle period."""
    assert server.stdout is not None
    selector = selectors.DefaultSelector()
    selector.register(server.stdout, selectors.EVENT_READ)
    lines: list[str] = []
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline and client.poll() is None and server.poll() is None:
        for _ in selector.select(0.2):
            line = server.stdout.readline()
            if line:
                lines.append(line)
    selector.close()
    return "".join(lines)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server", help="path to the plusmc binary")
    parser.add_argument("--client-jar", default=os.environ.get("PLUSMC_CLIENT_JAR"),
                        help="26.1/26.2 client jar (or set PLUSMC_CLIENT_JAR)")
    parser.add_argument("--libraries", type=Path,
                        help="directory containing the client's library jars")
    parser.add_argument("--natives", type=Path,
                        help="directory containing extracted client natives")
    parser.add_argument("--java", default="java", help="Java 21+ executable")
    parser.add_argument("--timeout", type=float, default=420.0,
                        help="seconds to reach play")
    parser.add_argument("--settle", type=float, default=20.0,
                        help="seconds to stay in play before declaring success")
    parser.add_argument("--keep", action="store_true",
                        help="keep the temporary game directory and logs")
    args = parser.parse_args(argv)

    if not args.client_jar:
        return skip("no client jar supplied (--client-jar or PLUSMC_CLIENT_JAR)")

    jar = Path(args.client_jar).expanduser().resolve()
    if not jar.is_file():
        return fail(f"client jar does not exist: {jar}")
    try:
        version_info = read_jar_version(jar)
    except (OSError, ValueError, zipfile.BadZipFile, json.JSONDecodeError) as exc:
        return fail(f"cannot read {jar}: {exc}")

    version = str(version_info.get("id", ""))
    protocol = version_info.get("protocol_version")
    if not isinstance(protocol, int):
        return fail(f"{jar} version.json has no numeric protocol_version")
    if protocol not in SUPPORTED_PROTOCOLS:
        return fail(f"client {version or jar.name} uses protocol {protocol}; "
                    "only 26.1.x/26.2 (775/776) are supported")
    if not version:
        version = SUPPORTED_PROTOCOLS[protocol]

    java = shutil.which(args.java)
    if java is None:
        return fail(f"Java executable not found: {args.java}")

    libraries = args.libraries
    if libraries is None:
        libraries = REPO / "data" / "vanilla" / "_cache" / "real-client" / version / "libraries"
    libraries = libraries.expanduser().resolve()
    if not libraries.is_dir():
        return fail(f"client libraries not found: {libraries} "
                    "(pass --libraries; 26.2 cache hint: "
                    "data/vanilla/_cache/real-client/26.2/libraries)")
    library_jars = sorted(libraries.rglob("*.jar"))
    if not library_jars:
        return fail(f"no library jars under {libraries}")

    server_path = Path(args.server).resolve()
    if not server_path.is_file():
        return fail(f"server binary does not exist: {server_path}")

    temp_root = Path(tempfile.mkdtemp(prefix="plusmc-real-client-"))
    game_dir = temp_root / "game"
    assets_dir = temp_root / "assets"
    game_dir.mkdir()
    assets_dir.mkdir()

    natives = args.natives
    if natives is None:
        cached = libraries.parent / "natives"
        natives = cached if cached.is_dir() else temp_root / "natives"
    natives = natives.expanduser().resolve()
    if not natives.is_dir():
        try:
            extract_natives(library_jars, natives)
        except (OSError, ValueError, zipfile.BadZipFile) as exc:
            shutil.rmtree(temp_root, ignore_errors=True)
            return fail(f"cannot prepare native libraries: {exc}")

    classpath = os.pathsep.join([str(jar), *(str(path) for path in library_jars)])
    server_log = ""
    client_log = ""
    server: subprocess.Popen | None = None
    client: subprocess.Popen | None = None
    server_out = temp_root / "server.log"
    client_out = temp_root / "client.out"
    try:
        server = subprocess.Popen(
            [str(server_path), "--host", "127.0.0.1", "--port", "0",
             "--offline-mode", "--test-t0-menus", "--worldgen", "42", "--view-distance", "2",
             "--data", str(REPO / "data" / "vanilla")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        port, server_log = listen(server, min(args.timeout, 30.0))
        if port is None:
            return fail("server did not report a listening port", server_log=server_log + read_log(server_out))

        command = [java]
        if platform.system() == "Darwin":
            command.append("-XstartOnFirstThread")
        command.extend([
            f"-Djava.library.path={natives}",
            f"-Dorg.lwjgl.system.SharedLibraryExtractPath={natives}",
            "-cp", classpath,
            "net.minecraft.client.main.Main",
            "--username", "RealClient",
            "--version", version,
            "--gameDir", str(game_dir),
            "--assetsDir", str(assets_dir),
            "--uuid", str(uuid.uuid5(uuid.NAMESPACE_DNS, "plusmc-real-client")),
            "--accessToken", "0",
            "--versionType", "release",
            "--quickPlayPath", str(temp_root / "quickplay.log"),
            "--quickPlayMultiplayer", f"127.0.0.1:{port}",
        ])
        with client_out.open("w") as output:
            client = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT,
                                      cwd=game_dir, env={**os.environ,
                                                         "LIBGL_ALWAYS_SOFTWARE": "1"})
            join_line, join_log = wait_for_join(server, client, args.timeout)
            server_log += join_log
            if join_line is None:
                client_log = read_log(client_out)
                if client.poll() is None:
                    return fail(f"client did not join within {args.timeout:.0f}s",
                                server_log=server_log, client_log=client_log)
                return fail("client exited before joining", server_log=server_log,
                            client_log=client_log)
            expected = f"translated {protocol} RealClient entered play"
            if expected not in join_line:
                return fail(f"client reached play without the T0 join line {expected!r}",
                            server_log=server_log,
                            client_log=read_log(game_dir / "logs" / "latest.log"))

            menu_seen, menu_log = wait_for_markers(server, client, MENU_MARKERS, 45.0)
            server_log += menu_log
            missing = [marker for marker in MENU_MARKERS if marker not in menu_seen]
            if missing:
                return fail(f"client did not accept the forced menus (missing {missing})",
                            server_log=server_log,
                            client_log=read_log(game_dir / "logs" / "latest.log"))

            server_log += drain_server(server, client, args.settle)

            client_log = read_log(client_out)
            latest = read_log(game_dir / "logs" / "latest.log")
            combined_client = client_log + latest
            if client.poll() is not None:
                return fail("client left play before the settle period ended",
                            server_log=server_log, client_log=combined_client)
            if server.poll() is not None:
                return fail("server exited while the real client was in play",
                            server_log=server_log, client_log=combined_client)
            for marker in FAILURE_MARKERS:
                if marker in combined_client or marker in server_log:
                    return fail(f"client/server reported {marker!r} during play",
                                server_log=server_log, client_log=combined_client)
            if "left the game" in server_log or "lost connection" in server_log:
                return fail("server reported the real client leaving play",
                            server_log=server_log, client_log=combined_client)
            print(f"real client {version} (protocol {protocol}) joined, stayed in play, "
                  "and accepted the enchanting-table and anvil menus")
            return 0
    finally:
        for process in (client, server):
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
        if server is not None and server.stdout is not None:
            server.stdout.close()
        if args.keep:
            server_out.write_text(server_log or read_log(server_out))
            print(f"kept real-client artifacts in {temp_root}", file=sys.stderr)
        else:
            shutil.rmtree(temp_root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
