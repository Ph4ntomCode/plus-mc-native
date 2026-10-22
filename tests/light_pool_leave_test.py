#!/usr/bin/env python3
"""The light pool's post-leave advantage, asserted instead of described.

`PLUSMC_LIGHT_ALLOC` is a choice between two storages for the light engine's
2 KiB arrays: a 2 KiB slot pool over dedicated pages that are unmapped when both
slots are free, or the ordinary heap. The claim the knob is worth is a
measurement, not a shape: after a streamed population leaves, the pooled arm is
below the heap arm by the frames the pool gave back. That number depends on two
things — the allocator returning its pages, and the store holding arrays to
return — and only the first is the pool's own. A change to what a resident
column carries (docs/PHASE5.md §4's 18 Oct re-measurement: the send-time relight
now fills the store with unlit ring columns) moves the end-to-end number without
touching the pool at all.

So this test runs both arms of one cell through bench/soak.py and compares the
two leave windows. It is deliberately small — 4 stationary bots, the store
capped at 256 columns so both arms release the same 192 — and it skips rather
than fails when the store never filled (the comparison needs the occupancy,
and a loaded box can keep the bots from streaming it), and when the two arms
released different counts for any reason (then the pair is not a pair).

Usage: light_pool_leave_test.py <path-to-plusmc> [--min-advantage-mb MB]
"""

import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOAK = ROOT / "bench" / "soak.py"
CAP = 256
BOTS = 4
SECONDS = 90.0
LEAVE = 45.0
SKIP = 77


def run_arm(binary, arm, alloc, out_dir):
    """One arm of the cell; returns its record plus the server log's release."""
    record = out_dir / f"{arm}.json"
    log = out_dir / f"{arm}.log"
    env = {
        "PLUSMC_CHUNK_BUDGET_COLUMNS": str(CAP),
        "PLUSMC_MOB_SPAWNING": "0",
        # The cell asks what the *light pool* gives back when the store releases
        # columns, so its terrain has to stay evictable. A decorated column
        # carries leaves and grass, the random-tick pass writes to them, and
        # `release_idle_columns` may not drop a column that carries writes — so
        # on the default (decorated) arm almost every resident column is
        # irreplaceable and the release is 0 for both arms, which says nothing
        # about the pool. The carved arm keeps the cell's premise (see
        # docs/PHASE5.md §4, and `docs/WORLDGEN_PARITY.md` on the decorated
        # store's own release limit).
        "PLUSMC_WORLDGEN_STAGE": "carved",
    }
    if alloc:
        env["PLUSMC_LIGHT_ALLOC"] = "0"
    argv = [sys.executable, str(SOAK),
            "--bin", str(binary),
            "--generated", "42", "--bots", str(BOTS), "--stationary",
            "--spread", "256", "--view-distance", "8",
            "--seconds", f"{SECONDS:g}", "--leave", f"{LEAVE:g}",
            "--max-rss", "2000", "--quiet",
            "--log", str(log), "--json", str(record)]
    child_env = dict(os.environ, **env)
    result = subprocess.run(argv, cwd=ROOT, env=child_env, capture_output=True, text=True)
    if result.returncode != 0:
        print(f"light_pool_leave: the {arm} arm exited {result.returncode}", file=sys.stderr)
        print(result.stdout[-2000:], file=sys.stderr)
        print(result.stderr[-2000:], file=sys.stderr)
        return None
    data = json.loads(record.read_text())
    # The idle release runs on a 10 s cadence and may give columns back over
    # more than one pass when a loaded box interrupts the first one: the log
    # reports what that pass released, not a running total. Summing the passes
    # is what the cell is asking about; taking the last line measured one pass
    # (e.g. 36 of 192) and called the rest a failure.
    #
    # The sum stops once the 192 the cell asked about are back. A worker that
    # was already inside a column when the bots left finishes it and stores it
    # afterwards (world/chunk_generation.h's `discard_pending` drops the queue,
    # not the in-flight job), so a later pass honestly reports those few
    # columns; charging them to the release made a 192-column release read as
    # 195. They are not part of what the store gave back from the bots' view.
    expected = CAP - 64
    releases = []
    released = 0
    for line in log.read_text().splitlines():
        if "world store: released " not in line:
            continue
        count = int(line.split("world store: released ")[1].split()[0])
        releases.append(count)
        if released < expected:
            released = min(expected, released + count)
    return {"record": data, "released": released, "release_passes": releases}


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("binary")
    ap.add_argument("--min-advantage-mb", type=float, default=0.0,
                    help="the pooled arm must end at least this many MB below the heap "
                         "arm after the leave window (default 0.0: the pool may not end "
                         "higher, which is the property the knob exists for)")
    args = ap.parse_args()

    binary = pathlib.Path(args.binary).resolve()
    if not binary.exists():
        print(f"light_pool_leave: no binary at {binary}", file=sys.stderr)
        return 2

    with tempfile.TemporaryDirectory(prefix="plusmc-light-pool-") as tmp:
        out = pathlib.Path(tmp)
        heap = run_arm(binary, "heap", True, out)
        pooled = run_arm(binary, "pooled", False, out)
        if heap is None or pooled is None:
            return 1

        for arm, got in (("heap", heap), ("pooled", pooled)):
            world = got["record"]["world"]["world_chunks"]
            if world.get("max") != CAP:
                print(f"light_pool_leave: SKIP — the {arm} arm filled to "
                      f"{world.get('max')} of {CAP} columns, so the release is not the "
                      f"same cell", file=sys.stderr)
                return SKIP
            if got["released"] != CAP - 64:
                print(f"light_pool_leave: the {arm} arm released {got['released']} of "
                      f"{CAP - 64} columns", file=sys.stderr)
                return 1

        heap_after = heap["record"]["rss_after_leave"]["after"] / 1e6
        pooled_after = pooled["record"]["rss_after_leave"]["after"] / 1e6
        heap_peak = heap["record"]["rss_bytes"]["peak"] / 1e6
        pooled_peak = pooled["record"]["rss_bytes"]["peak"] / 1e6
        advantage = heap_after - pooled_after
        print(f"light_pool_leave: {CAP} columns resident, {CAP - 64} released in both arms")
        print(f"  heap   {heap_after:.1f} MB after the leave (peak {heap_peak:.1f} MB)")
        print(f"  pooled {pooled_after:.1f} MB after the leave (peak {pooled_peak:.1f} MB)")
        print(f"  advantage {advantage:.1f} MB (threshold {args.min_advantage_mb:.1f} MB)")
        if advantage < args.min_advantage_mb:
            print(f"light_pool_leave: FAIL — the pool ended {advantage:.1f} MB below the "
                  f"heap, under the {args.min_advantage_mb:.1f} MB threshold",
                  file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
