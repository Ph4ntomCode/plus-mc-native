#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 13B: the launcher core against a real server and a real archive
(docs/PHASE13.md §2).

The launcher is driven the way a script or a future UI would drive it:

  * it probes a real server over the login-plugin channel, parses the manifest
    the server built from a package it verified, and installs nothing without
    --accept;
  * with --accept it downloads the archive from a real HTTP server, checks the
    size and SHA-256 the manifest declared, verifies the package signature with
    the 13A preflight, extracts atomically into a per-`host:port` profile, and
    removes the archive;
  * a second run is a cache hit and makes no HTTP request;
  * a server serving different bytes than its manifest is refused and writes
    nothing — no profile directory, no partial directory, no archive;
  * a required pack the probe declines is a server-side disconnect with a
    readable reason;
  * a probe to a server without --mods-url installs nothing and says so.

Usage: launcher_test.py <plusmc-mod> <greeter-module> <plusmc> <plusmc-launch>
"""
from __future__ import annotations

import http.server
import json
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mod_package_test import host_target, make_key, make_package, manifest_for  # noqa: E402

HOST = "127.0.0.1"
DATA = Path(__file__).resolve().parent.parent / "data" / "vanilla"


class CountingHandler(http.server.SimpleHTTPRequestHandler):
    requests: list[str] = []

    def do_GET(self):  # noqa: N802 (http.server's spelling)
        CountingHandler.requests.append(self.path)
        super().do_GET()

    def log_message(self, *args):  # keep the test output readable
        pass


def serve(directory: Path) -> tuple[http.server.ThreadingHTTPServer, int]:
    handler = lambda *args, **kwargs: CountingHandler(*args, directory=str(directory), **kwargs)
    server = http.server.ThreadingHTTPServer((HOST, 0), handler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, server.server_address[1]


def start_server(binary: Path, config: Path, mods: Path | None, public_key: Path | None,
                 *extra: str, port: int = 0) -> tuple[subprocess.Popen, Path]:
    config.mkdir(parents=True, exist_ok=True)
    log = config / "server.log"
    handle = log.open("w")
    command = [str(binary), "--host", HOST, "--port", str(port), "--protocol", "777",
               "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
               "--view-distance", "1", "--data", str(DATA), "--config-dir", str(config),
               "--accept-eula"]
    if mods is not None:
        command += ["--mods", str(mods)]
    if public_key is not None:
        command += ["--mod-key", str(public_key)]
    command += list(extra)
    proc = subprocess.Popen(command, stdout=handle, stderr=subprocess.STDOUT, text=True,
                            cwd=config)
    return proc, log


def wait_listening(proc: subprocess.Popen, log: Path) -> int:
    deadline = time.time() + 60
    while time.time() < deadline:
        text = log.read_text(errors="replace")
        match = re.search(r"listening on [\d.]+:(\d+)", text)
        if match:
            return int(match.group(1))
        if proc.poll() is not None:
            raise AssertionError(f"plusmc exited {proc.returncode}:\n{text[-3000:]}")
        time.sleep(0.05)
    raise AssertionError("plusmc did not report a listening port")


def stop_server(proc: subprocess.Popen) -> int:
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError("plusmc did not exit after SIGTERM")
    return proc.returncode


def launch(launcher: Path, port: int, cache: Path, *extra: str, input_text: str | None = None,
           env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(launcher), "--host", HOST, "--port", str(port), "--cache", str(cache), *extra],
        text=True, capture_output=True, timeout=180, input=input_text, env=env)


def main() -> int:
    if len(sys.argv) not in (5, 6):
        print("usage: launcher_test.py <plusmc-mod> <greeter-module> <plusmc> <plusmc-launch> "
              "[plusmc-client]",
              file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    greeter = Path(sys.argv[2]).resolve()
    binary = Path(sys.argv[3]).resolve()
    launcher = Path(sys.argv[4]).resolve()
    client = Path(sys.argv[5]).resolve() if len(sys.argv) == 6 else None

    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    with tempfile.TemporaryDirectory(prefix="plusmc-launcher-") as temporary:
        root = Path(temporary)
        private, public = make_key(cli, root, "author")
        module_bytes = greeter.read_bytes()
        module_path = f"server/{host}/{greeter.name}"
        package = make_package(cli, root, manifest=manifest_for(host, module_path, module_bytes),
                               module_path=module_path, module_bytes=module_bytes,
                               private_key=private)
        served = root / "served"
        served.mkdir()
        shutil.copyfile(package, served / "addon.pmcmod")
        httpd, http_port = serve(served)
        url = f"http://{HOST}:{http_port}/addon.pmcmod"
        archive_sha = __import__("hashlib").sha256((served / "addon.pmcmod").read_bytes()).hexdigest()

        mods = root / "mods"
        mods.mkdir()
        (mods / "addon.pmcmod").write_bytes((served / "addon.pmcmod").read_bytes())

        try:
            # --- listing only ------------------------------------------------
            config = root / "cfg"
            proc, log = start_server(binary, config, mods, public, "--mods-url", url)
            try:
                port = wait_listening(proc, log)
                cache = root / "cache"
                listed = launch(launcher, port, cache, "--json", "--key", str(public))
                assert listed.returncode == 0, listed.stderr
                report = json.loads(listed.stdout)
                assert report["offered"] is True and report["required"] is False, report
                pack = report["packs"][0]
                assert pack["id"] == "com.example.modtest" and pack["version"] == "1.0.0", pack
                assert pack["sha256"] == archive_sha, (pack, archive_sha)
                assert not cache.exists() or not any(cache.iterdir()), "listed run installed something"
                print("  OK probe lists the pack and installs nothing without --accept")

                # --- install -------------------------------------------------
                CountingHandler.requests.clear()
                installed = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert installed.returncode == 0, installed.stderr
                assert "Installed com.example.modtest 1.0.0" in installed.stdout, installed.stdout
                profile = cache / f"{HOST}_{port}" / archive_sha
                assert (profile / "+mc-plugin.toml").is_file(), profile
                assert (profile / "mod.json").is_file(), profile
                assert (profile / ".plusmc-installed").read_text().strip() == archive_sha
                assert (cache / f"{HOST}_{port}" / "active").read_text().strip() == archive_sha
                leftovers = [p.name for p in (cache / f"{HOST}_{port}").iterdir()
                             if p.name not in (archive_sha, "active")]
                assert not leftovers, leftovers
                assert CountingHandler.requests == ["/addon.pmcmod"], CountingHandler.requests
                print("  OK --accept downloads, verifies and installs into the per-server profile")

                # --- cache hit -------------------------------------------------
                CountingHandler.requests.clear()
                again = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert again.returncode == 0, again.stderr
                assert "Already installed" in again.stdout, again.stdout
                assert CountingHandler.requests == [], CountingHandler.requests
                print("  OK a second run is a cache hit and downloads nothing")
            finally:
                assert stop_server(proc) == 0

            # --- a server that serves different bytes --------------------------
            tampered_dir = root / "tampered"
            tampered_dir.mkdir()
            (tampered_dir / "addon.pmcmod").write_bytes(b"not the archive the manifest names")
            tamper_httpd, tamper_port = serve(tampered_dir)
            config = root / "cfg-tampered"
            proc, log = start_server(binary, config, mods, public, "--mods-url",
                                     f"http://{HOST}:{tamper_port}/addon.pmcmod")
            try:
                port = wait_listening(proc, log)
                cache = root / "cache-tampered"
                refused = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert refused.returncode == 1, (refused.returncode, refused.stdout, refused.stderr)
                combined = refused.stdout + refused.stderr
                assert "does not match the manifest's sha256" in combined or "bytes, the manifest" in combined, combined
                assert not cache.exists() or not any(cache.iterdir()), [
                    str(p) for p in cache.rglob("*")] if cache.exists() else []
                print("  OK a server serving different bytes is refused and leaves nothing behind")
            finally:
                assert stop_server(proc) == 0
                tamper_httpd.shutdown()

            # --- required pack, probe declines ---------------------------------
            config = root / "cfg-required"
            proc, log = start_server(binary, config, mods, public, "--mods-url", url,
                                     "--mods-required")
            try:
                port = wait_listening(proc, log)
                kicked = launch(launcher, port, root / "cache-required")
                assert kicked.returncode == 1, (kicked.returncode, kicked.stdout)
                assert "requires its content pack" in (kicked.stdout + kicked.stderr)
                print("  OK a required pack the probe declines is a readable disconnect")
            finally:
                assert stop_server(proc) == 0

            # --- server with no pack published ---------------------------------
            config = root / "cfg-none"
            proc, log = start_server(binary, config, None, None)
            try:
                port = wait_listening(proc, log)
                nothing = launch(launcher, port, root / "cache-none", "--accept")
                assert nothing.returncode == 0, nothing.stderr
                assert "publishes no content pack" in nothing.stdout, nothing.stdout
                print("  OK a server with no pack is reported, not installed")
            finally:
                assert stop_server(proc) == 0
        finally:
            httpd.shutdown()

    print("launcher: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
