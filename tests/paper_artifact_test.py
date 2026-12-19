#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `paper-artifact` gate (docs/PAPER_100_PLAN.md §11.1).

The bridge may only inherit Paper's compatibility from Paper's own classes, and
Paper is never bundled. This test proves the front door to that jar: a build is
resolved from Fill's v3 shape, its SHA-256 is pinned in a profile, a download is
verified before it is renamed into the cache, and every refusal (no EULA, a
tampered byte stream, an offline miss) leaves nothing behind.

No network is used: a local `http.server` speaks the Fill v3 endpoints and
serves a fake jar. The tool is pointed at it with `--api-base` and
`--download-base`, which are the same switches an operator can use behind a
mirror.

Run: python3 tests/paper_artifact_test.py
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

VERSION = "26.3"
STABLE_BUILD = 273
BETA_BUILD = 274
JAR = bytes(range(256)) * 256
TAMPERED = JAR[:-1] + bytes([JAR[-1] ^ 0xFF])
SHA = hashlib.sha256(JAR).hexdigest()
TOOL = Path(__file__).resolve().parent.parent / "tools" / "paper_artifact.py"
TIMEOUT = 60


def inside(root, path):
    try:
        Path(path).resolve().relative_to(Path(root).resolve())
    except ValueError:
        return False
    return True


class FixtureHandler(BaseHTTPRequestHandler):
    server_version = "plusmc-paper-fixture/1"

    def log_message(self, *args):  # keep the test output deterministic
        pass

    def do_GET(self):
        state = self.server.state
        route = self.path.split("?", 1)[0]
        state["requests"].append(route)
        if route == f"/v3/projects/paper/versions/{VERSION}/builds":
            self.send_json(state["builds"])
            return
        if route == f"/v3/projects/paper/versions/{VERSION}":
            self.send_json(
                {"version": {"id": VERSION, "java": {"version": {"minimum": 25}}}}
            )
            return
        if route == f"/paper-{VERSION}-{STABLE_BUILD}.jar":
            self.send_bytes(TAMPERED if state["tampered"] else JAR)
            return
        if route == f"/paper-{VERSION}-{BETA_BUILD}.jar":
            self.send_bytes(JAR)
            return
        self.send_error(404)

    def send_json(self, payload):
        body = json.dumps(payload).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def send_bytes(self, body):
        self.send_response(200)
        self.send_header("Content-Type", "application/java-archive")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def builds_payload(base):
    """Fill v3 shape: a list, newest first, with a `server:default` download."""

    def entry(build, channel, name):
        return {
            "id": build,
            "time": "2026-12-01T09:41:35Z",
            "channel": channel,
            "commits": [{"sha": "f9a9898347343ac23a52f51fa1ac31180b560177", "time": "", "message": ""}],
            "downloads": {
                "server:default": {
                    "name": name,
                    "checksums": {"sha256": SHA},
                    "size": len(JAR),
                    "url": f"{base}/{name}",
                }
            },
        }

    return [
        entry(BETA_BUILD, "BETA", f"paper-{VERSION}-{BETA_BUILD}.jar"),
        entry(STABLE_BUILD, "STABLE", f"paper-{VERSION}-{STABLE_BUILD}.jar"),
    ]


def start_server():
    server = ThreadingHTTPServer(("127.0.0.1", 0), FixtureHandler)
    server.daemon_threads = True
    base = f"http://127.0.0.1:{server.server_address[1]}"
    server.state = {"requests": [], "tampered": False, "builds": builds_payload(base)}
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server, base


def stop_server(server):
    server.shutdown()
    server.server_close()


def run(args, env, expect=0):
    proc = subprocess.run(
        [sys.executable, str(TOOL), *[str(arg) for arg in args]],
        text=True,
        capture_output=True,
        timeout=TIMEOUT,
        env=env,
        cwd=str(TOOL.parent.parent),
    )
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"paper_artifact exited {proc.returncode}, expected {expect}: {args}\n"
            f"stdout:\n{proc.stdout[-3000:]}\nstderr:\n{proc.stderr[-3000:]}"
        )
    return proc


def main():
    if not TOOL.is_file():
        raise SystemExit(f"missing tool: {TOOL}")
    with tempfile.TemporaryDirectory(prefix="plusmc-paper-artifact-") as temporary:
        root = Path(temporary)
        env = os.environ.copy()
        env["PLUSMC_CONFIG_DIR"] = str(root / "config")
        cache = root / "cache"

        server, base = start_server()
        try:
            # (a) resolve pins the stable build and its hash, and downloads nothing.
            profile = json.loads(run(["resolve", "--version", VERSION, "--api-base", base], env).stdout)
            assert profile["schema"] == "plusmc.paper-artifact-profile.v1", profile
            assert profile["version"] == VERSION, profile
            assert profile["build"] == STABLE_BUILD, profile
            assert profile["channel"] == "STABLE", profile
            assert profile["sha256"] == SHA, profile
            assert profile["size"] == len(JAR), profile
            assert profile["file"] == f"paper-{VERSION}-{STABLE_BUILD}.jar", profile
            assert profile["url"] == f"{base}/paper-{VERSION}-{STABLE_BUILD}.jar", profile
            assert profile["java_minimum"] == 25, profile
            assert profile["source"].endswith(f"/versions/{VERSION}/builds"), profile
            requests = list(server.state["requests"])
            assert not any(path.endswith(".jar") for path in requests), requests
            print("PASS resolve prefers the stable build and pins its SHA-256")

            # The `--build` switch reaches a beta build when the operator asks.
            beta = json.loads(
                run(["resolve", "--version", VERSION, "--build", BETA_BUILD, "--api-base", base], env).stdout
            )
            assert beta["build"] == BETA_BUILD and beta["channel"] == "BETA", beta
            print("PASS resolve --build selects an exact build")

            unknown = run(
                ["resolve", "--version", VERSION, "--build", 999999, "--api-base", base],
                env,
                expect=1,
            )
            assert "not published" in unknown.stderr, unknown.stderr
            print("PASS resolve refuses an unpublished build")

            # (d) fetch without consent is refused before any request or write.
            before = len(server.state["requests"])
            refused = run(["fetch", "--version", VERSION, "--api-base", base,
                           "--cache-dir", cache], env, expect=1)
            assert "--accept-eula" in refused.stderr, refused.stderr
            assert len(server.state["requests"]) == before, server.state["requests"]
            assert not cache.exists(), list(cache.iterdir()) if cache.exists() else []
            print("PASS fetch refuses without --accept-eula")

            # (b) fetch verifies the bytes and writes the jar and its profile.
            fetched = run(
                ["fetch", "--version", VERSION, "--api-base", base,
                 "--download-base", base, "--cache-dir", cache, "--accept-eula"],
                env,
            )
            assert "fetched" in fetched.stdout, fetched.stdout
            jar = cache / VERSION / str(STABLE_BUILD) / f"paper-{VERSION}-{STABLE_BUILD}.jar"
            stored = cache / VERSION / str(STABLE_BUILD) / "artifact.profile.json"
            assert jar.is_file(), list(cache.rglob("*"))
            assert stored.is_file(), list(cache.rglob("*"))
            assert hashlib.sha256(jar.read_bytes()).hexdigest() == SHA
            assert json.loads(stored.read_text())["sha256"] == SHA
            assert inside(cache, jar), jar
            assert inside(cache, stored), stored
            assert not list(cache.rglob("*.part")), list(cache.rglob("*.part"))
            print("PASS fetch verifies SHA-256 and caches jar plus profile")

            # A cache hit must not touch the network: stop the server first.
            stop_server(server)
            hit = run(["fetch", "--version", VERSION, "--build", STABLE_BUILD,
                       "--cache-dir", cache, "--accept-eula"], env)
            assert "cache hit" in hit.stdout, hit.stdout
            print("PASS cache hit works with the network gone")

            # (e) offline uses the same cache and never asks the API.
            offline_hit = run(["fetch", "--offline", "--version", VERSION,
                               "--cache-dir", cache, "--accept-eula"], env)
            assert "cache hit" in offline_hit.stdout, offline_hit.stdout
            print("PASS --offline serves a cache hit without --build")

            # (c) a tampered byte stream is refused and leaves no file behind.
            server, base = start_server()
            server.state["tampered"] = True
            tamper_cache = root / "tamper-cache"
            tampered = run(
                ["fetch", "--version", VERSION, "--build", STABLE_BUILD, "--api-base", base,
                 "--download-base", base, "--cache-dir", tamper_cache, "--accept-eula"],
                env, expect=1,
            )
            assert "SHA-256 mismatch" in tampered.stderr, tampered.stderr
            assert not list(tamper_cache.rglob("*.jar")), list(tamper_cache.rglob("*"))
            assert not list(tamper_cache.rglob("*.part")), list(tamper_cache.rglob("*"))
            assert not list(tamper_cache.rglob("artifact.profile.json")), list(tamper_cache.rglob("*"))
            print("PASS tampered download is refused and leaves nothing")

            # (e) an offline miss refuses without a request.
            miss_cache = root / "miss-cache"
            before = len(server.state["requests"])
            missed = run(["fetch", "--offline", "--version", VERSION, "--build", STABLE_BUILD,
                          "--cache-dir", miss_cache, "--accept-eula"], env, expect=1)
            assert "offline" in missed.stderr, missed.stderr
            assert len(server.state["requests"]) == before, server.state["requests"]
            assert not list(miss_cache.rglob("*.jar")), list(miss_cache.rglob("*"))
            print("PASS --offline refuses a cache miss without a request")

            # (f) the cache stays where it was told to, and a version cannot escape it.
            escape_cache = root / "escape-cache"
            escaped = run(["fetch", "--version", "../escape", "--cache-dir", escape_cache,
                           "--accept-eula"], env, expect=1)
            assert "invalid Paper version" in escaped.stderr, escaped.stderr
            assert not (root / "escape").exists(), list(root.rglob("*"))
            assert not escape_cache.exists()
            for path in cache.rglob("*"):
                assert inside(root, path), path
            print("PASS cache paths stay inside the requested cache directory")
        finally:
            try:
                stop_server(server)
            except Exception:
                pass

    print("paper-artifact: all checks passed")


if __name__ == "__main__":
    main()
