#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fixture process for the Rust real-engine multi-signer integration test.

Builds two packages signed by distinct authors, starts the real plusmc server,
probes it with the real plusmc-launch to obtain the exact offered revision,
prints one JSON line, and keeps the server alive until stdin closes.

Usage: rust_real_engine_fixture.py <plusmc-mod> <greeter-module> <plusmc> \
       <plusmc-launch> <plusmc-client>
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from launcher_test import HOST  # noqa: E402
from launcher_flows_test import free_port  # noqa: E402
from launcher_security_test import (  # noqa: E402
    ServerRun,
    build_package,
    mods_dir,
    publish_template,
)
from mod_package_test import host_target, make_key  # noqa: E402


def main() -> int:
    if len(sys.argv) != 6:
        print("usage: rust_real_engine_fixture.py <plusmc-mod> <greeter-module> "
              "<plusmc> <plusmc-launch> <plusmc-client>", file=sys.stderr)
        return 2
    cli, greeter, binary, launcher, client = (Path(arg).resolve() for arg in sys.argv[1:])
    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    root = Path(tempfile.mkdtemp(prefix="plusmc-rust-real-"))
    http_servers: list = []
    server = None
    try:
        private1, public1 = make_key(cli, root, "rust-author1")
        private2, public2 = make_key(cli, root, "rust-author2")
        package_a = build_package(
            cli, root, host, greeter, public1, private1, "rust-a", "1.0.0",
            mod_id="com.example.rust.a")
        package_b = build_package(
            cli, root, host, greeter, public2, private2, "rust-b", "1.0.0",
            mod_id="com.example.rust.b")
        template = publish_template(root, "rust", [package_a, package_b], http_servers)
        mods = mods_dir(root, "rust", [package_a["package"], package_b["package"]])
        port = free_port()
        server = ServerRun(binary, root, "rust", mods, public1, template, port,
                           extra_keys=[public2])
        server.__enter__()
        probe = subprocess.run(
            [str(launcher), "--host", HOST, "--port", str(port), "--inspect", "--json"],
            text=True, capture_output=True, timeout=60)
        if probe.returncode != 0:
            raise AssertionError(f"probe failed: {probe.stdout!r} {probe.stderr!r}")
        offered = json.loads(probe.stdout)
        fixture = {
            "host": HOST,
            "port": port,
            "cache": str(root / "cache"),
            "profile": f"{HOST}_{port}",
            "keys": [str(public1), str(public2)],
            "authors": [package_a["author"], package_b["author"]],
            "revision": offered["revision"],
            "packs": [
                {"id": package_a["id"], "version": package_a["version"],
                 "sha256": package_a["sha"], "signer": package_a["author"]},
                {"id": package_b["id"], "version": package_b["version"],
                 "sha256": package_b["sha"], "signer": package_b["author"]},
            ],
            "root": str(root),
        }
        print(json.dumps(fixture), flush=True)
        sys.stdin.read()
        return 0
    finally:
        if server is not None:
            server.__exit__(None, None, None)
        for http_server in http_servers:
            http_server.shutdown()
            http_server.server_close()
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
