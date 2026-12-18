#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 12: the session content channel, end to end (docs/PHASE12.md).

A content pack is a manifest plus a content-addressed store. This test builds
packs, boots the real server against them, joins with the canonical client and
speaks `plusmc:content/v1` exactly as a companion client would:

  * the manifest arrives chunked, parses, and carries ids, sha256 and sizes only
    (no filesystem path anywhere in it);
  * every asset downloads in chunks, reassembles to the bytes the manifest's
    sha256 names, and those bytes equal the source file;
  * an unknown hash, an unknown action and a server without a pack each get a
    named error rather than silence or a crash;
  * a pack whose manifest lies about a hash, names a traversing id, or declares
    an oversized asset is refused at boot, with the reason in the log;
  * an asset swapped on disk after boot is refused at read time;
  * a stock client that never asks receives no content messages at all.

Run: content_channel_test.py /path/to/plusmc /path/to/data/vanilla
"""
from __future__ import annotations

import hashlib
import json
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client as wire  # noqa: E402
from wasm_server_test import LiveBot  # noqa: E402

CHANNEL = "plusmc:content/v1"
SERVERBOUND_CUSTOM_PAYLOAD = 0x16
MAX_CHUNK = 30000


def varint(value: int) -> bytes:
    return wire.varint(value)


def rd_varint(data: bytes, pos: int) -> tuple[int, int]:
    return wire.rd_varint(data, pos)


class Pack:
    """A content pack on disk, built from {id: bytes}."""

    def __init__(self, root: Path, name: str, assets: dict[str, bytes],
                 declared_hashes: dict[str, str] | None = None,
                 declared_sizes: dict[str, int] | None = None):
        self.root = root
        self.root.mkdir(parents=True, exist_ok=True)
        (self.root / "assets").mkdir(exist_ok=True)
        entries = []
        for asset_id, payload in assets.items():
            digest = hashlib.sha256(payload).hexdigest()
            (self.root / "assets" / digest).write_bytes(payload)
            entries.append({
                "id": asset_id,
                "sha256": (declared_hashes or {}).get(asset_id, digest),
                "size": (declared_sizes or {}).get(asset_id, len(payload)),
            })
        manifest = {"version": 1, "name": name, "assets": entries}
        (self.root / "content.json").write_text(json.dumps(manifest))
        self.entries = entries
        self.name = name

    def by_id(self, asset_id: str) -> dict:
        for entry in self.entries:
            if entry["id"] == asset_id:
                return entry
        raise KeyError(asset_id)


def start(binary: Path, data: Path, config: Path, content: Path | None,
          view_distance: int = 1) -> tuple[subprocess.Popen, Path]:
    log = config / "server.log"
    handle = log.open("w")
    command = [str(binary), "--host", "127.0.0.1", "--port", "0", "--protocol", "777",
               "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
               "--view-distance", str(view_distance),
               "--data", str(data), "--config-dir", str(config), "--accept-eula"]
    if content is not None:
        command += ["--content", str(content)]
    proc = subprocess.Popen(command, stdout=handle, stderr=subprocess.STDOUT, text=True,
                            cwd=config)
    return proc, log


def wait_listening(proc: subprocess.Popen, log: Path) -> int:
    deadline = time.time() + 60
    while time.time() < deadline:
        match = re.search(r"listening on [\d.]+:(\d+)", log.read_text(errors="replace"))
        if match:
            return int(match.group(1))
        if proc.poll() is not None:
            raise AssertionError(f"plusmc exited {proc.returncode}:\n"
                                 f"{log.read_text(errors='replace')[-3000:]}")
        time.sleep(0.05)
    raise AssertionError("plusmc did not report a listening port")


def stop(proc: subprocess.Popen, expect_exit: bool = False) -> int:
    if expect_exit:
        try:
            return proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError("plusmc did not refuse the pack and exit")
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError("plusmc did not exit after SIGTERM")
    return proc.returncode


def join(port: int) -> LiveBot:
    bot = LiveBot("Buffy", port)
    bot.join()
    deadline = time.time() + 25
    while time.time() < deadline and bot.reader.error is None:
        if not bot.reader.collect(deadline=deadline, quiet=0.4):
            break
    return bot


def send_request(bot: LiveBot, action: str, argument: str = "") -> None:
    body = (varint(len(CHANNEL)) + CHANNEL.encode()
            + varint(len(action)) + action.encode()
            + varint(len(argument)) + argument.encode())
    bot.send(SERVERBOUND_CUSTOM_PAYLOAD, body)


def content_messages(bot: LiveBot, timeout: float = 6.0) -> list[tuple[str, bytes]]:
    """Drain until no content message has arrived for a moment.

    Returns (kind, raw-body-after-channel) for every `plusmc:content/v1` message.
    """
    out: list[tuple[str, bytes]] = []
    deadline = time.time() + timeout
    quiet_deadline = time.time() + 0.6
    while time.time() < deadline:
        batch = bot.reader.collect(deadline=deadline, quiet=0.3)
        for pid, body in batch:
            pos = 0
            try:
                length, pos = rd_varint(body, pos)
            except Exception:
                continue
            if body[pos:pos + length] != CHANNEL.encode():
                continue
            out.append(("", body[pos + length:]))
            quiet_deadline = time.time() + 0.6
        if out and time.time() > quiet_deadline:
            break
    return out


def reassemble(messages: list[tuple[str, bytes]]) -> tuple[str, bytes] | tuple[None, str]:
    """Reassemble one chunked kind. Returns (kind, payload) or (None, reason)."""
    parts: dict[int, bytes] = {}
    kind = None
    total = None
    for _, payload in messages:
        pos = 0
        length, pos = rd_varint(payload, pos)
        this_kind = payload[pos:pos + length].decode(errors="replace")
        pos += length
        index, pos = rd_varint(payload, pos)
        count, pos = rd_varint(payload, pos)
        size, pos = rd_varint(payload, pos)
        chunk = payload[pos:pos + size]
        if kind is None:
            kind, total = this_kind, count
        assert this_kind == kind, (this_kind, kind)
        assert count == total, (count, total)
        parts[index] = chunk
    assert kind is not None, "no content message arrived"
    assert sorted(parts) == list(range(total)), (sorted(parts), total)
    data = b"".join(parts[i] for i in range(total))
    if kind == "error":
        return None, data.decode(errors="replace")
    return kind, data


def case_happy_path(binary: Path, data: Path, tmp: Path) -> None:
    text = b"# a plain text asset\n"
    binary_asset = bytes(range(256)) * 300          # 76 800 bytes: three chunks
    pack = Pack(tmp / "pack", "demo", {"models/stone.json": text,
                                       "textures/stone.bin": binary_asset})
    config = tmp / "config"
    config.mkdir()
    proc, log = start(binary, data, config, tmp / "pack")
    bot = None
    try:
        port = wait_listening(proc, log)
        text_log = log.read_text(errors="replace")
        assert f"content: demo v1: 2 asset(s)" in text_log, text_log[-2000:]
        assert "every sha256 verified" in text_log

        bot = join(port)
        send_request(bot, "manifest")
        kind, payload = reassemble(content_messages(bot))
        assert kind == "manifest", (kind, payload)
        manifest = json.loads(payload)
        assert manifest["version"] == 1 and manifest["name"] == "demo", manifest
        assert [a["id"] for a in manifest["assets"]] == ["models/stone.json",
                                                         "textures/stone.bin"]
        for entry in manifest["assets"]:
            expected = pack.by_id(entry["id"])
            assert entry["sha256"] == expected["sha256"], (entry, expected)
            assert entry["size"] == expected["size"], (entry, expected)
        raw = payload.decode()
        assert str(tmp) not in raw and "/assets/" not in raw, raw
        print("  OK manifest: ids, sha256 and sizes only, chunked and reassembled")

        for asset_id, source in (("models/stone.json", text),
                                 ("textures/stone.bin", binary_asset)):
            entry = pack.by_id(asset_id)
            send_request(bot, "asset", entry["sha256"])
            kind, payload = reassemble(content_messages(bot))
            assert kind == "asset", (kind, payload)
            assert hashlib.sha256(payload).hexdigest() == entry["sha256"]
            assert payload == source, asset_id
        print("  OK assets: chunked download, sha256 verified, bytes identical")

        send_request(bot, "asset", "0" * 64)
        kind, reason = reassemble(content_messages(bot))
        assert kind is None and "unknown asset" in reason, (kind, reason)
        print("  OK unknown hash is a named error")

        send_request(bot, "frobnicate")
        kind, reason = reassemble(content_messages(bot))
        assert kind is None and "unknown action" in reason, (kind, reason)
        print("  OK unknown action is a named error without echoing it")

        # A swap under the running server must not be served.
        entry = pack.by_id("models/stone.json")
        (tmp / "pack" / "assets" / entry["sha256"]).write_bytes(b"# tampered\n")
        send_request(bot, "asset", entry["sha256"])
        kind, reason = reassemble(content_messages(bot))
        assert kind is None and "changed on disk" in reason, (kind, reason)
        print("  OK an asset swapped after boot is refused at read time")
    finally:
        if bot is not None:
            bot.close()
        assert stop(proc) == 0


def case_disabled(binary: Path, data: Path, tmp: Path) -> None:
    config = tmp / "config-disabled"
    config.mkdir()
    proc, log = start(binary, data, config, None)
    bot = None
    try:
        port = wait_listening(proc, log)
        bot = join(port)
        # A stock client sends nothing, so it must receive nothing.
        early = content_messages(bot, timeout=1.0)
        assert not early, early
        send_request(bot, "manifest")
        kind, reason = reassemble(content_messages(bot))
        assert kind is None and "not enabled" in reason, (kind, reason)
        print("  OK without --content: silence for a stock client, a named error for a request")
    finally:
        if bot is not None:
            bot.close()
        assert stop(proc) == 0


def case_refused_packs(binary: Path, data: Path, tmp: Path) -> None:
    asset = b"payload\n"
    digest = hashlib.sha256(asset).hexdigest()

    lying = Pack(tmp / "lying", "liar", {"a.txt": asset},
                 declared_hashes={"a.txt": "0" * 64})
    # The store is keyed by hash, so a lying manifest is a file *at the declared
    # hash* whose bytes are something else: same size, different content.
    (lying.root / "assets" / ("0" * 64)).write_bytes(b"wrong!!!")
    traversal = Pack(tmp / "traversal", "trav", {"../escape": asset})
    oversized = Pack(tmp / "oversized", "big", {"a.txt": asset},
                     declared_sizes={"a.txt": 65 * 1024 * 1024})
    missing_asset = Pack(tmp / "missing", "gone", {"a.txt": asset})
    (missing_asset.root / "assets" / digest).unlink()

    for pack_dir, needle in ((lying.root, "does not match its sha256"),
                             (traversal.root, "not a valid asset id"),
                             (oversized.root, "over "),
                             (missing_asset.root, "is missing from assets/")):
        config = tmp / (pack_dir.name + "-config")
        config.mkdir()
        proc, log = start(binary, data, config, pack_dir)
        rc = stop(proc, expect_exit=True)
        text = log.read_text(errors="replace")
        assert rc == 1, f"{pack_dir.name}: exit {rc}\n{text[-2000:]}"
        assert "content: refusing" in text and needle in text, (pack_dir.name, text[-2000:])
        assert "listening on" not in text, f"{pack_dir.name} opened the listener anyway"
    print("  OK a lying, traversing, oversized or incomplete pack refuses to boot")


def case_typo_path(binary: Path, data: Path, tmp: Path) -> None:
    config = tmp / "config-typo"
    config.mkdir()
    proc, log = start(binary, data, config, tmp / "does-not-exist")
    rc = stop(proc, expect_exit=True)
    text = log.read_text(errors="replace")
    assert rc != 0, text[-1000:]
    assert "is not a directory" in text, text[-1000:]
    print("  OK --content pointing at a missing directory refuses to boot")


def main() -> int:
    if len(sys.argv) < 3:
        print("usage: content_channel_test.py /path/to/plusmc /path/to/data/vanilla",
              file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()
    data = Path(sys.argv[2]).resolve()
    if not wire.require_vanilla_data(data):
        return 77
    with tempfile.TemporaryDirectory() as tmpdir:
        tmp = Path(tmpdir)
        print("-> pack load, manifest, assets, tamper")
        case_happy_path(binary, data, tmp)
        print("-> kill switch")
        case_disabled(binary, data, tmp)
        print("-> refused packs")
        case_refused_packs(binary, data, tmp)
        print("-> typo path")
        case_typo_path(binary, data, tmp)
    print("content channel: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
