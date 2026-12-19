#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual embedded JVM and isolate each VM lifetime in a process.

Run: bridge_jvm_test.py <host-test> <jdk-home> <bridge.jar> <javac> <jar>
No network, Paper jars, vanilla data, or running Minecraft server is required.
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

TIMEOUT = 45


def run(args: list[str | Path]) -> None:
    result = subprocess.run([str(arg) for arg in args], text=True,
                            capture_output=True, timeout=TIMEOUT)
    if result.returncode:
        raise AssertionError(
            f"command failed ({result.returncode}): {args}\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")


def fixture(directory: Path, name: str, javac: Path, jar: Path,
            *, start: str = "", ping: str = 'return "plusmc-bridge:" + input;',
            shutdown: str = "") -> Path:
    root = directory / name
    source = root / "source" / "org" / "plusmc" / "bridge" / "Bootstrap.java"
    source.parent.mkdir(parents=True)
    source.write_text(
        "package org.plusmc.bridge;\n"
        "public final class Bootstrap {\n"
        f"  public static void start() {{ {start} }}\n"
        f"  public static String ping(String input) {{ {ping} }}\n"
        "  public static String[] planPlugins(String[] names, String[] versions, "
        "String[] mains, String[] jars, boolean[] paper) { "
        "return new String[names.length * 3]; }\n"
        f"  public static void shutdown() {{ {shutdown} }}\n"
        "}\n", encoding="utf-8")
    classes = root / "classes"
    classes.mkdir()
    run([javac, "--release", "21", "-d", classes, source])
    archive = root / f"{name}.jar"
    run([jar, "--create", "--file", archive, "-C", classes, "."])
    return archive


def main() -> None:
    if len(sys.argv) != 6:
        raise SystemExit(__doc__)
    binary, jdk, bridge, javac, jar = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="plusmc-jvm-") as temporary:
        directory = Path(temporary)

        def case(name: str, home: Path = jdk, archive: Path = bridge,
                 diagnostic: str = "") -> None:
            run([binary, name, home, archive, diagnostic])
            print(f"PASS {name}: {archive.name}", flush=True)

        case("success")
        case("stop-race")
        case("start-failure", home=directory / "missing-jdk")
        case("start-failure", archive=directory / "missing.jar")
        case("start-failure", archive=directory)
        corrupt = directory / "corrupt.jar"
        corrupt.write_bytes(b"not a jar")
        case("start-failure", archive=corrupt)
        missing = directory / "missing-bootstrap.jar"
        with zipfile.ZipFile(missing, "w") as archive:
            archive.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\n")
        case("start-failure", archive=missing)
        throws = fixture(directory, "start-throws", javac, jar,
                         start='throw new IllegalStateException("fixture-start-failure");')
        case("start-failure", archive=throws, diagnostic="fixture-start-failure")
        wrong = fixture(directory, "wrong-handshake", javac, jar,
                        ping='return "wrong-protocol";')
        case("start-failure", archive=wrong)
        ping = fixture(directory, "ping-throws", javac, jar,
                       ping='if (input.equals("throw")) throw new IllegalArgumentException('
                            '"fixture-ping-failure"); return "plusmc-bridge:" + input;')
        case("ping-failure", archive=ping)
        shutdown = fixture(directory, "shutdown-throws", javac, jar,
                           shutdown='throw new IllegalStateException("fixture-shutdown-failure");')
        case("shutdown-failure", archive=shutdown)


if __name__ == "__main__":
    main()
