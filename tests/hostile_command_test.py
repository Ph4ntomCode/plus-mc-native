#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 11 slice 1: serverbound string hardening, through a live server.

Vanilla bounds a serverbound chat or command string at 256 characters. This
server drops an over-long chat message, but the bound used to be applied *after*
the `/` branch of the chat packet — and the two dedicated command packets had no
bound at all. An unknown command is echoed back to its sender
(`Unknown command '/...'`), so one hostile frame the size of the frame cap came
back as a reply of the same order, with the dispatcher, the log and the feedback
all paying for it.

This test joins a real server and sends an oversized string on all three
packets, then checks the observable behaviour: no giant SystemChat comes back,
the server's log never carries the payload, and ordinary chat and commands still
work on the same connection afterwards.

Run: hostile_command_test.py /path/to/plusmc /path/to/data/vanilla
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import nbt_component  # noqa: E402
import wire_client as wire  # noqa: E402
from wasm_server_test import LiveBot  # noqa: E402

# The server's frame cap is 8 MiB, so this is a frame it must accept and then
# refuse to act on. The command is unknown, which is exactly the branch that
# echoes its argument back.
MARKER = "z" * 400_000
PLAY_SYSTEM_CHAT = 0x7C
CHAT_COMMAND = 0x07
CHAT_COMMAND_SIGNED = 0x08
CHAT = 0x09
MAX_REPLY_BYTES = 4096
RESPONSE_TIMEOUT_ENV = "PLUSMC_TEST_RESPONSE_TIMEOUT"
RESPONSE_TIMEOUT_DEFAULT = 60.0


def start(binary: Path, data: Path, config: Path) -> tuple[subprocess.Popen, Path]:
    log = config / "server.log"
    handle = log.open("w")
    proc = subprocess.Popen(
        [str(binary), "--host", "127.0.0.1", "--port", "0", "--protocol", "777",
         "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
         "--data", str(data), "--config-dir", str(config), "--accept-eula"],
        stdout=handle, stderr=subprocess.STDOUT, text=True, cwd=config)
    deadline = time.time() + 40
    while time.time() < deadline:
        text = log.read_text(errors="replace")
        match = re.search(r"listening on [\d.]+:(\d+)", text)
        if match:
            return proc, log
        if proc.poll() is not None:
            raise AssertionError(f"plusmc exited {proc.returncode} before listening:\n{text[-3000:]}")
        time.sleep(0.05)
    raise AssertionError("plusmc did not report a listening port in time")


def stop(proc: subprocess.Popen) -> None:
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError("plusmc did not exit after SIGTERM")
    assert proc.returncode == 0, proc.returncode


def collect(bot: LiveBot, seconds: float = 2.0) -> list[tuple[int, bytes]]:
    return bot.reader.collect(deadline=time.time() + seconds, quiet=0.4)


def settle(bot: LiveBot, limit: float = 25.0) -> None:
    """Read until the join burst stops (a sanitizer build streams it slowly)."""
    deadline = time.time() + limit
    while time.time() < deadline and bot.reader.error is None:
        if not bot.reader.collect(deadline=deadline, quiet=0.4):
            return


def response_timeout() -> float:
    """The allowance for a normal command/chat reply, in seconds.

    Boot is not the only thing that can queue behind a loaded machine; a reply
    to a command sent after the hostile frames can too. Tests may override the
    default with `PLUSMC_TEST_RESPONSE_TIMEOUT`.
    """
    raw = os.environ.get(RESPONSE_TIMEOUT_ENV)
    if raw is None or not raw.strip():
        return RESPONSE_TIMEOUT_DEFAULT
    try:
        value = float(raw)
    except ValueError as exc:
        raise RuntimeError(
            f"{RESPONSE_TIMEOUT_ENV} must be a positive number of seconds, got {raw!r}") from exc
    if value <= 0:
        raise RuntimeError(
            f"{RESPONSE_TIMEOUT_ENV} must be a positive number of seconds, got {raw!r}")
    return value


def await_chats(bot: LiveBot, predicate, timeout: float | None = None) -> list[str]:
    """SystemChat lines until `predicate` matches one, or the deadline."""
    deadline = time.time() + (response_timeout() if timeout is None else timeout)
    seen: list[str] = []
    while time.time() < deadline and bot.reader.error is None:
        remaining = max(0.05, deadline - time.time())
        seen.extend(system_chats(collect(bot, min(1.0, remaining))))
        if any(predicate(text) for text in seen):
            break
    return seen


def say(bot: LiveBot, pid: int, text: str) -> None:
    encoded = text.encode()
    bot.send(pid, wire.varint(len(encoded)) + encoded)


def system_chats(packets: list[tuple[int, bytes]]) -> list[str]:
    return [nbt_component.chat_text(body) for pid, body in packets
            if pid == PLAY_SYSTEM_CHAT]


def case_oversized_commands(binary: Path, data: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp)
        proc, log = start(binary, data, config)
        bot = None
        try:
            port = int(re.search(r"listening on [\d.]+:(\d+)",
                                 log.read_text(errors="replace")).group(1))
            bot = LiveBot("Buffy", port)
            bot.join()
            settle(bot)

            for pid, payload in ((CHAT_COMMAND, MARKER),
                                 (CHAT_COMMAND_SIGNED, MARKER),
                                 (CHAT, "/" + MARKER)):
                say(bot, pid, payload)
                reply = collect(bot)
                texts = system_chats(reply)
                biggest = max((len(text.encode()) for text in texts), default=0)
                assert biggest <= MAX_REPLY_BYTES, (
                    f"packet 0x{pid:02x}: an over-long command produced a {biggest}-byte "
                    f"SystemChat reply")
                assert not any(MARKER[:64] in text for text in texts), (
                    f"packet 0x{pid:02x}: the over-long command was echoed back")

            # The connection is still live and its ordinary paths still work: a
            # dropped message must not desynchronise the packet stream.
            say(bot, CHAT_COMMAND, "time query daytime")
            texts = await_chats(bot, lambda text: text.startswith("daytime is "))
            assert any(text.startswith("daytime is ") for text in texts), texts
            say(bot, CHAT, "hello after the flood")
            texts = await_chats(bot, lambda text: text == "<Buffy> hello after the flood")
            assert any(text == "<Buffy> hello after the flood" for text in texts), texts

            # The drop itself is logged at debug (a rejected packet must not be
            # an info-level log-flood vector), so what is asserted here is log
            # hygiene: the payload never reaches the log and no line grows with
            # it. The absence of a reply above is what proves the drop happened.
            log_text = log.read_text(errors="replace")
            assert MARKER[:64] not in log_text, "the over-long command reached the server log"
            longest = max((len(line) for line in log_text.splitlines()), default=0)
            assert longest < 4096, f"a {longest}-byte log line came from the hostile command"
            print("PASS over-long commands are dropped on every packet and the session keeps working")
        finally:
            if bot is not None:
                bot.close()
            stop(proc)


def main() -> int:
    if len(sys.argv) < 3:
        print("usage: hostile_command_test.py /path/to/plusmc /path/to/data/vanilla",
              file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()
    data = Path(sys.argv[2]).resolve()
    if not wire.require_vanilla_data(data):
        return 77
    case_oversized_commands(binary, data)
    print("hostile command hardening: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
