#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 11: repeated join/play/disconnect cycles against one server process.

A leak shows up as a resident set that keeps climbing while the same session is
created and destroyed. This drives `--cycles` joins (default 10), each with a
command that must be answered and a chat message, then disconnects and samples
the server's RSS from /proc-equivalent (`ps -o rss=`) after the leave has been
logged. The verdict is growth, not an absolute number: the first cycle is the
warm-up (page cache, generation pool, command tree), and every later sample is
compared against it.

Run against a sanitizer build by passing a larger `--max-growth-kb`: ASan's
quarantine keeps freed blocks resident on purpose, so the interesting signal is
an unbounded climb across many cycles, not the absolute figure.

Run: soak_cycles_test.py /path/to/plusmc /path/to/data/vanilla [--cycles N]
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client as wire  # noqa: E402
from protocol_robustness_test import say, system_chats, CHAT_COMMAND  # noqa: E402
from wasm_server_test import LiveBot  # noqa: E402

# The waits below end on the event each one is waiting for: the listening line,
# the command reply, the leave line, and the spawn chunk batch, whose last
# packet (`LiveBot.join` reads through Chunk Batch Finished) has to already be
# behind the client before a command is sent. That last one used to be a "read
# until the stream goes quiet" loop capped at 20 s, which measures the box
# rather than the server: a run carrying other suites read one join burst for
# 16.14 s and would have truncated it at the cap, leaving the reply queued
# behind chunks that cycle had given up on. The remaining bounds are
# progress-free windows (a reply, a log line, a SIGTERM) and scale through
# PLUSMC_TEST_SLOWDOWN.
SLOWDOWN = float(os.environ.get("PLUSMC_TEST_SLOWDOWN", "1") or 1.0)
START_SECONDS = 60.0 * SLOWDOWN
REPLY_SECONDS = 8.0 * SLOWDOWN
LEAVE_SECONDS = 15.0 * SLOWDOWN
TERM_SECONDS = 15.0 * SLOWDOWN
CHUNK_BATCH_FINISHED = 0x0B


def start(binary: Path, data: Path, config: Path) -> tuple[subprocess.Popen, Path]:
    log = config / "server.log"
    handle = log.open("w")
    proc = subprocess.Popen(
        [str(binary), "--host", "127.0.0.1", "--port", "0", "--protocol", "777",
         "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
         "--view-distance", "1",
         "--data", str(data), "--config-dir", str(config), "--accept-eula"],
        stdout=handle, stderr=subprocess.STDOUT, text=True, cwd=config)
    deadline = time.time() + START_SECONDS
    while time.time() < deadline:
        match = re.search(r"listening on [\d.]+:(\d+)", log.read_text(errors="replace"))
        if match:
            return proc, log
        if proc.poll() is not None:
            raise AssertionError(f"plusmc exited {proc.returncode} before listening:\n"
                                 f"{log.read_text(errors='replace')[-3000:]}")
        time.sleep(0.05)
    raise AssertionError("plusmc did not report a listening port in time")


def require_spawn_batch(bot: LiveBot) -> None:
    """Confirm the join burst reached its chunk batch.

    `LiveBot.join` reads the play burst through Chunk Batch Finished (0x0B) and
    raises if the burst stalls, so by the time it returns the batch is behind
    the client and the command reply is not queued behind chunks. Checking the
    packet instead of waiting on a clock is what keeps a slow box from
    truncating the burst at a deadline and failing a later cycle on a reply
    that was merely late.
    """
    if not any(pid == CHUNK_BATCH_FINISHED for pid, _ in bot.seen):
        raise AssertionError("the join burst ended before its chunk batch finished")


def rss_kb(proc: subprocess.Popen) -> int:
    out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(proc.pid)], text=True)
    return int(out.strip())


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("data")
    parser.add_argument("--cycles", type=int, default=10)
    parser.add_argument("--max-growth-kb", type=int, default=32768)
    args = parser.parse_args()

    binary = Path(args.binary).resolve()
    data = Path(args.data).resolve()
    if not wire.require_vanilla_data(data):
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp)
        proc, log = start(binary, data, config)
        try:
            samples: list[int] = []
            for cycle in range(args.cycles):
                port = int(re.search(r"listening on [\d.]+:(\d+)",
                                     log.read_text(errors="replace")).group(1))
                bot = LiveBot("Buffy", port)
                bot.join()
                require_spawn_batch(bot)
                try:
                    say(bot, CHAT_COMMAND, "time query daytime")
                    deadline = time.time() + REPLY_SECONDS
                    seen: list[str] = []
                    while time.time() < deadline:
                        batch = bot.reader.collect(deadline=deadline, quiet=0.3)
                        seen.extend(system_chats(batch))
                        if any(text.startswith("daytime is ") for text in seen):
                            break
                    assert any(text.startswith("daytime is ") for text in seen), (cycle, seen)
                    say(bot, 0x09, f"cycle {cycle}")
                    bot.reader.collect(deadline=time.time() + 1.0, quiet=0.2)
                finally:
                    bot.close()
                # Wait for the leave line so the sample is taken after the
                # session's own state has been torn down.
                deadline = time.time() + LEAVE_SECONDS
                while time.time() < deadline:
                    if log.read_text(errors="replace").count("disconnected") > cycle:
                        break
                    time.sleep(0.05)
                assert log.read_text(errors="replace").count("disconnected") > cycle, \
                    f"cycle {cycle}: the leave was never logged"
                time.sleep(0.2)
                assert proc.poll() is None, f"server died on cycle {cycle}"
                samples.append(rss_kb(proc))
                print(f"cycle {cycle}: rss {samples[-1] // 1024} MiB")

            log_text = log.read_text(errors="replace")
            for marker in ("terminate called", "Assertion failed", "Segmentation fault",
                           "AddressSanitizer", "LeakSanitizer", "runtime error:"):
                assert marker not in log_text, f"the server log carries {marker!r}"
            assert samples[0] > 0
            baseline = min(samples[:2])
            growth = max(samples[1:]) - baseline
            final_growth = samples[-1] - baseline
            print(f"baseline {baseline // 1024} MiB, peak growth {growth // 1024} MiB, "
                  f"final growth {final_growth // 1024} MiB over {args.cycles} cycles")
            assert growth <= args.max_growth_kb, (
                f"resident set grew {growth} KiB (limit {args.max_growth_kb} KiB) over "
                f"{args.cycles} join/leave cycles: {samples}")
            assert final_growth <= args.max_growth_kb, (
                f"resident set ended {final_growth} KiB above the baseline: {samples}")
            print(f"PASS {args.cycles} join/play/disconnect cycles, no abort, "
                  f"no unbounded growth")
            return 0
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=TERM_SECONDS)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    raise AssertionError("plusmc did not exit after SIGTERM")
            assert proc.returncode == 0, proc.returncode


if __name__ == "__main__":
    sys.exit(main())
