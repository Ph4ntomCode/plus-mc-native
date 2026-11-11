#!/usr/bin/env python3
"""Phase 14A: the native headless client joins a real 777 plusmc server.

This is deliberately an integration test, not a parser unit test: it starts the
existing server on an ephemeral port, runs the C++ `plusmc-client`, and checks
the session the server actually served. The client must receive terrain, send
movement and chat, and see its own chat echoed. A fake `java` executable is put
ahead of the real PATH; a launcher that tried to start Java would leave a marker
file. The native client never forks, so the marker must stay absent.

Usage: native_client_test.py /path/to/plusmc-client /path/to/plusmc
"""

import json
import os
import pathlib
import re
import shlex
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wire_client  # noqa: E402

HOST = "127.0.0.1"
PROTO = 777
NAME = "NativeProbe"
CHAT = "hello from a native C++ client"


def wait_listening(proc: subprocess.Popen, timeout: float = 20) -> int:
    """The port from the server's own `listening on host:port` line."""
    assert proc.stdout is not None
    deadline = time.time() + timeout
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            if proc.poll() is not None:
                raise AssertionError("plusmc exited before listening")
            continue
        match = re.search(rb"listening on [\d.]+:(\d+)", line)
        if match:
            return int(match.group(1))
    raise AssertionError("plusmc did not report a listening port in time")


def main() -> int:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} /path/to/plusmc-client /path/to/plusmc",
              file=sys.stderr)
        return 1
    client = pathlib.Path(sys.argv[1]).resolve()
    server = pathlib.Path(sys.argv[2]).resolve()
    data_root = pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla"
    assert (data_root / "26.3" / "clientconfig" / "tags.bin").is_file(), (
        "the 26.3 client-config capture is missing")

    proc = None
    try:
        proc, port = wire_client.start_server(
            [str(server), "--host", HOST, "--port", "0", "--protocol", str(PROTO),
             "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
             "--view-distance", "2", "--data", str(data_root)],
            wait_listening)

        with tempfile.TemporaryDirectory(prefix="plusmc-native-client-") as tmp:
            marker = pathlib.Path(tmp) / "java-was-called"
            if os.name == "nt":
                fake_java = pathlib.Path(tmp) / "java.bat"
                fake_java.write_text(f"echo called> {marker}\r\nexit /b 1\r\n")
            else:
                fake_java = pathlib.Path(tmp) / "java"
                fake_java.write_text(
                    "#!/bin/sh\n: > " + shlex.quote(str(marker)) + "\nexit 1\n")
                fake_java.chmod(0o755)

            env = dict(os.environ)
            env["PATH"] = str(tmp) + os.pathsep + env.get("PATH", "")
            result = subprocess.run(
                [str(client), "--host", HOST, "--port", str(port), "--name", NAME,
                 "--chat", CHAT, "--timeout", "20000", "--json"],
                env=env, capture_output=True, text=True, timeout=120)
            if result.returncode != 0:
                raise AssertionError(
                    f"native client exited {result.returncode}\n"
                    f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
            lines = [line for line in result.stdout.splitlines() if line.strip()]
            assert lines, "native client printed no JSON report"
            report = json.loads(lines[-1])
            assert report["ok"] is True, report
            assert report["protocol"] == PROTO, report
            assert report["compression"] >= 0, report
            assert report["brand"] == "plusmc", report
            assert report["joined"] is True, report
            assert report["entity_id"] > 0, report
            assert report["view_distance"] == 2, report
            assert report["chunks"] == report["batch_count"] > 0, report
            assert report["registries"] >= 20, report
            assert report["tag_bytes"] > 1000, report
            assert report["chat_echo"] is True, report
            assert report["system_chats"] >= 1, report
            assert report["jvm"] is False, report
            assert not marker.exists(), (
                "the native client invoked the fake java launcher")
            print(
                f"native client: {report['chunks']} chunks, "
                f"entity {report['entity_id']}, {report['registries']} registries, "
                f"{report['tag_bytes']} tag bytes, chat echoed, no JVM")
    finally:
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=10)
    return 0


if __name__ == "__main__":
    sys.exit(main())
