#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 13B, server half: the join-time mod advertisement (docs/PHASE13.md).

A server with verified `.pmcmod` packages and `--mods-url` answers the login
plugin channel `plusmc:mods/v1` with a small session manifest. This test drives
that exchange against the real server with a scripted launcher:

  * accept  -> the manifest names the archive hash/size/host the server verified,
               and the session proceeds;
  * decline -> optional pack: the client joins in vanilla fallback;
  * silence -> a stock client (success=false) joins an optional pack and is
               disconnected by a required one, with a reason it can read;
  * a wrong hash in the accept -> treated as a refusal, not consent;
  * no `--mods-url` -> no probe is sent at all;
  * an unpublishable URL -> the server refuses to boot.

Usage: mods_advert_test.py <plusmc-mod> <greeter-module> <plusmc>
"""
from __future__ import annotations

import json
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client as wire  # noqa: E402
import hashlib
from mod_package_test import run, host_target, make_key, make_package, manifest_for  # noqa: E402

CHANNEL = "plusmc:mods/v1"
HOST = "127.0.0.1"


def start_server(binary: Path, config: Path, mods: Path | None, public_key: Path | None,
                 *extra: str) -> tuple[subprocess.Popen, Path]:
    config.mkdir(parents=True, exist_ok=True)
    log = config / "server.log"
    handle = log.open("w")
    command = [str(binary), "--host", HOST, "--port", "0", "--protocol", "777",
               "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
               "--view-distance", "1", "--data", str(DATA), "--config-dir", str(config),
               "--accept-eula"]
    if mods is not None:
        command += ["--mods", str(mods)]
    if public_key is not None:
        command += ["--mod-key", str(public_key)]
    command += list(extra)
    proc = wire.start_process(command, stdout=handle, stderr=subprocess.STDOUT, text=True,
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


def login(port: int, policy: str) -> dict:
    """Run one login exchange. `policy` is accept/decline/wrong/extra/silent/none."""
    sock = socket.create_connection((HOST, port), timeout=20)
    sock.settimeout(20)
    try:
        host = HOST.encode()
        handshake = (wire.varint(0) + wire.varint(777) + wire.varint(len(host)) + host
                     + struct.pack(">H", port) + wire.varint(2))
        sock.sendall(wire.make_frame(handshake, -1))
        name = b"AdvertBot"
        sock.sendall(wire.make_frame(wire.varint(0x00) + wire.varint(len(name)) + name
                                     + b"\x00" * 16, -1))

        result: dict = {"probe": None, "answered": False, "outcome": None, "reason": None}
        while True:
            pid, body = wire.read_packet(sock, -1)
            if pid == 0x04:  # Login Plugin Request
                msg_id, pos = wire.rd_varint(body)
                length, pos = wire.rd_varint(body, pos)
                channel = body[pos:pos + length].decode()
                pos += length
                payload = body[pos:]
                if channel != CHANNEL:
                    # Not ours: refuse it so the handshake keeps moving.
                    sock.sendall(wire.make_frame(wire.varint(0x02) + wire.varint(msg_id)
                                                 + b"\x00", -1))
                    continue
                result["probe"] = json.loads(payload.decode())
                if policy == "silent":
                    sock.sendall(wire.make_frame(wire.varint(0x02) + wire.varint(msg_id)
                                                 + b"\x00", -1))
                else:
                    hashes = [p["sha256"] for p in result["probe"]["packs"]]
                    if policy == "accept":
                        answer = {"accept": True, "sha256": hashes}
                    elif policy == "decline":
                        answer = {"accept": False}
                    elif policy == "wrong":
                        answer = {"accept": True, "sha256": ["0" * 64]}
                    elif policy == "extra":
                        answer = {"accept": True, "sha256": hashes + ["0" * 64]}
                    else:
                        raise AssertionError(f"unknown policy {policy}")
                    data = json.dumps(answer).encode()
                    out = (wire.varint(0x02) + wire.varint(msg_id) + b"\x01"
                           + wire.varint(len(data)) + data)
                    sock.sendall(wire.make_frame(out, -1))
                result["answered"] = True
                continue
            if pid == 0x00:  # Login Disconnect
                length, pos = wire.rd_varint(body)
                text = body[pos:pos + length].decode()
                try:
                    result["reason"] = json.loads(text)
                except json.JSONDecodeError:
                    result["reason"] = text
                result["outcome"] = "disconnect"
                return result
            if pid == 0x03:  # Set Compression; the rest is framed with a threshold
                threshold, _ = wire.rd_varint(body)
                pid, body = wire.read_packet(sock, threshold)
            if pid == 0x02:  # Login Success
                result["outcome"] = "success"
                return result
            if pid == 0x05:  # Login Plugin Request in the compressed stream: not expected
                raise AssertionError("unexpected second probe")
            raise AssertionError(f"unexpected login packet 0x{pid:02x}")
    finally:
        sock.close()


def reason_text(reason) -> str:
    """Flatten a chat component's text for an assertion."""
    if isinstance(reason, str):
        return reason
    if isinstance(reason, dict):
        return str(reason.get("text", "")) + "".join(reason_text(e) for e in reason.get("extra", []))
    if isinstance(reason, list):
        return "".join(reason_text(e) for e in reason)
    return str(reason)


DATA = Path(".")


def main() -> int:
    global DATA
    if len(sys.argv) != 4:
        print("usage: mods_advert_test.py <plusmc-mod> <greeter-module> <plusmc>",
              file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    greeter = Path(sys.argv[2]).resolve()
    binary = Path(sys.argv[3]).resolve()
    DATA = Path(__file__).resolve().parent.parent / "data" / "vanilla"

    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    with tempfile.TemporaryDirectory(prefix="plusmc-mods-advert-") as temporary:
        root = Path(temporary)
        private, public = make_key(cli, root, "author")
        module_bytes = greeter.read_bytes()
        module_path = f"server/{host}/{greeter.name}"
        package = make_package(cli, root, manifest=manifest_for(host, module_path, module_bytes),
                               module_path=module_path, module_bytes=module_bytes,
                               private_key=private)
        mods = root / "mods"
        mods.mkdir()
        (mods / package.name).write_bytes(package.read_bytes())
        url = "https://example.test/downloads/addon.pmcmod"
        archive_sha = None

        # --- optional pack, accepted -----------------------------------------
        config = root / "cfg-optional"
        proc, log = start_server(binary, config, mods, public, "--mods-url", url)
        try:
            port = wait_listening(proc, log)
            result = login(port, "accept")
            assert result["probe"] is not None, "no probe was sent"
            manifest = result["probe"]
            assert manifest["version"] == 1 and manifest["channel"] == CHANNEL, manifest
            assert manifest["url"] == url and manifest["required"] is False, manifest
            assert str(root) not in json.dumps(manifest), manifest
            pack = manifest["packs"][0]
            assert pack["id"] and pack["version"] and len(pack["sha256"]) == 64, pack
            assert manifest["delivery"] == "client-v1", manifest
            export = root / "offer.pmcpack"
            run([cli, "client-pack", package, "--key", public, "--out", export])
            assert pack["size"] == export.stat().st_size and pack["host"] == host, pack
            assert pack["sha256"] == hashlib.sha256(export.read_bytes()).hexdigest(), pack
            assert pack["size"] < package.stat().st_size
            assert "api" in pack and "engine" in pack and "signature" in pack, pack
            archive_sha = pack["sha256"]
            assert result["outcome"] == "success", result
            text = log.read_text(errors="replace")
            assert "mods: advertising 1 pack(s) on plusmc:mods/v1" in text, text[-2000:]
            assert "mods: launcher accepted 1 pack(s)" in text, text[-2000:]
            print("  OK accepted: manifest has the verified hash/size/host, session proceeds")
        finally:
            assert stop_server(proc) == 0

        # --- optional pack, declined and silent ------------------------------
        for policy, needle in (("decline", "the launcher declined the pack"),
                               ("silent", "no +MC launcher answered the mod probe")):
            config = root / f"cfg-{policy}"
            proc, log = start_server(binary, config, mods, public, "--mods-url", url)
            try:
                port = wait_listening(proc, log)
                result = login(port, policy)
                assert result["outcome"] == "success", result
                assert needle in log.read_text(errors="replace"), \
                    (policy, log.read_text(errors="replace")[-1500:])
            finally:
                assert stop_server(proc) == 0
        print("  OK optional pack: a declining and a silent client both join in vanilla fallback")

        # --- an accept that names another archive is a refusal ---------------
        config = root / "cfg-wrong-hash"
        proc, log = start_server(binary, config, mods, public, "--mods-url", url)
        try:
            port = wait_listening(proc, log)
            result = login(port, "wrong")
            assert result["outcome"] == "success", result
            assert "acknowledged a different pack" in log.read_text(errors="replace")
        finally:
            assert stop_server(proc) == 0
        print("  OK an accept naming a different archive is not treated as consent")

        # --- an accept with an unrelated extra archive is also a refusal -----
        config = root / "cfg-extra-hash"
        proc, log = start_server(binary, config, mods, public, "--mods-url", url)
        try:
            port = wait_listening(proc, log)
            result = login(port, "extra")
            assert result["outcome"] == "success", result
            assert "acknowledged a different pack" in log.read_text(errors="replace")
        finally:
            assert stop_server(proc) == 0
        print("  OK an accept with an extra archive is not treated as consent")

        # --- a required pack needs a launcher that acknowledged it -----------
        for policy, needle in (("silent", "requires its content pack"),
                               ("decline", "requires its content pack")):
            config = root / f"cfg-required-{policy}"
            proc, log = start_server(binary, config, mods, public, "--mods-url", url,
                                     "--mods-required")
            try:
                port = wait_listening(proc, log)
                result = login(port, policy)
                assert result["outcome"] == "disconnect", (policy, result)
                message = reason_text(result["reason"])
                assert needle in message and "com.example.modtest" in message and "+MC launcher" in message, message
            finally:
                assert stop_server(proc) == 0
        print("  OK required pack: silent and declining answers are refused with a reason")

        # --- no --mods-url: no probe at all ----------------------------------
        config = root / "cfg-unadvertised"
        proc, log = start_server(binary, config, mods, public)
        try:
            port = wait_listening(proc, log)
            result = login(port, "none")
            assert result["probe"] is None and result["outcome"] == "success", result
            assert "advertising" not in log.read_text(errors="replace")
        finally:
            assert stop_server(proc) == 0
        print("  OK without --mods-url the server sends no probe and the client just joins")

        # --- an unpublishable URL refuses to boot ----------------------------
        for bad, needle in (("ftp://example.test/x.pmcmod", "not an absolute http(s) URL"),
                            ("https://user:pw@example.test/x.pmcmod", "not an absolute http(s) URL"),
                            ("https://example.test/a b.pmcmod", "not an absolute http(s) URL")):
            config = root / "cfg-bad-url"
            config.mkdir(exist_ok=True)
            proc, log = start_server(binary, config, mods, public, "--mods-url", bad)
            rc = proc.wait(timeout=30)
            text = log.read_text(errors="replace")
            assert rc != 0 and needle in text, (bad, rc, text[-1000:])
            assert "listening on" not in text, bad
        print("  OK an ftp, credential-bearing or spaced download URL refuses to boot")

        proc, log = start_server(binary, root / "cfg-missing-mods", None, None,
                                 "--mods-url", url, "--mods-required")
        try:
            assert proc.wait(timeout=30) != 0
            message = log.read_text(errors="replace")
            assert "needs --mods" in message and "listening on" not in message, message
        finally:
            stop_server(proc)
        print("  OK required advertising without any package source fails before listening")

        # --- a required pack with no download URL refuses to boot -------------
        config = root / "cfg-required-no-url"
        proc, log = start_server(binary, config, mods, public, "--mods-required")
        rc = proc.wait(timeout=30)
        text = log.read_text(errors="replace")
        assert rc != 0, (rc, text[-1000:])
        assert "needs --mods-url" in text, text[-1000:]
        assert "listening on" not in text, "the listener opened before the refusal"
        print("  OK --mods-required without --mods-url refuses to boot before listening")

    print("mods advert: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
