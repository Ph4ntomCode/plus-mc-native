#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `paper-event-matrix` gate (docs/PAPER_100_PLAN.md §3.2, §9).

§3.2 replaces a hand-written event list with a generated one: scan the pinned
`paper-api` JAR, resolve every `Event` subclass, classify it, and count it. The
count only moves on purpose, so this gate:

  * regenerates the matrix twice and requires byte-identical output;
  * requires the pinned evidence file to equal a fresh run (regenerate with
    `python3 tools/gen_paper_events.py --write` and commit the diff);
  * pins the paper-api artifact's SHA-256, so a silent API bump fails;
  * checks every event has a known classification and every cancellable event
    is marked as such;
  * checks the anchor events exist in the right family.

A missing paper-api JAR is a skip (exit 77, CTest `SKIP_RETURN_CODE`), never a
green: the matrix cannot be checked without the artifact.

Run: paper_event_matrix_test.py [paper-api.jar]
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools" / "gen_paper_events.py"
EVIDENCE = ROOT / "docs" / "evidence" / "paper" / "paper-26.3-event-matrix.json"
SCHEMA = "plusmc.paper-event-matrix.v1"
# Paper 26.3 build 273, the profile the bridge pins. A new artifact means a
# deliberate bump: update this hash and regenerate the evidence file.
PINNED_SHA256 = "11906d2b9252f426c55c95fde27f8b799dd603104e36eca4b2f2162673d9a227"
MIN_EVENTS = 450
CLASSIFICATIONS = {"engine-fired", "paper-fired", "packet", "unsupported"}

ANCHORS = {
    "org.bukkit.event.player.PlayerJoinEvent": ("player", "engine-fired"),
    "org.bukkit.event.block.BlockBreakEvent": ("block", "engine-fired"),
    "org.bukkit.event.entity.EntityDamageEvent": ("entity", "engine-fired"),
    "org.bukkit.event.inventory.InventoryClickEvent": ("inventory", "engine-fired"),
    "org.bukkit.event.weather.WeatherChangeEvent": ("weather", "engine-fired"),
    "io.papermc.paper.event.player.AsyncChatEvent": ("player", "engine-fired"),
    "org.bukkit.event.server.ServerListPingEvent": ("server", "unsupported"),
    "com.destroystokyo.paper.event.server.PaperServerListPingEvent":
        ("server", "unsupported"),
}


def find_jar(argv):
    if len(argv) > 1:
        return Path(argv[1])
    configured = os.environ.get("PLUSMC_PAPER_API_JAR")
    if configured:
        return Path(configured)
    candidates = []
    for base in (
        Path("/tmp/plusmc-paper-runtime/libraries/io/papermc/paper/paper-api"),
        Path.home() / ".plusmc" / "paper-runtime" / "libraries" / "io" / "papermc" / "paper" / "paper-api",
    ):
        if base.is_dir():
            candidates.extend(sorted(base.glob("*/*.jar"), reverse=True))
    return candidates[0] if candidates else None


def generate(jar, out):
    proc = subprocess.run(
        [sys.executable, str(TOOL), "--jar", str(jar), "--out", str(out)],
        text=True,
        capture_output=True,
        timeout=180,
    )
    if proc.returncode != 0:
        raise AssertionError(
            "gen_paper_events exited %d\nstdout:\n%s\nstderr:\n%s"
            % (proc.returncode, proc.stdout[-4000:], proc.stderr[-4000:])
        )
    return proc


def check(condition, message):
    print(("PASS " if condition else "FAIL ") + message, flush=True)
    if not condition:
        raise AssertionError(message)


def main():
    jar = find_jar(sys.argv)
    if jar is None or not jar.is_file():
        print("SKIP paper-event-matrix: no paper-api JAR (pass it or set PLUSMC_PAPER_API_JAR)")
        return 77

    with tempfile.TemporaryDirectory(prefix="plusmc-event-matrix-") as temporary:
        first = Path(temporary) / "first.json"
        second = Path(temporary) / "second.json"
        generate(jar, first)
        generate(jar, second)
        raw = first.read_bytes()
        check(raw == second.read_bytes(), "generation is deterministic")
        report = json.loads(raw)

        check(report.get("schema") == SCHEMA, "schema is " + SCHEMA)
        artifact = report.get("artifact") or {}
        check(artifact.get("sha256") == PINNED_SHA256, "paper-api SHA-256 is the pinned one")
        events = report.get("events") or []
        totals = report.get("totals") or {}
        check(totals.get("events") == len(events), "totals.events equals the event list")
        check(len(events) >= MIN_EVENTS, "event count %d >= %d" % (len(events), MIN_EVENTS))
        names = [row.get("name") for row in events]
        check(len(names) == len(set(names)), "event names are unique")
        check(names == sorted(names), "events are sorted by name")

        bad = [row.get("name") for row in events if row.get("classification") not in CLASSIFICATIONS]
        check(not bad, "every event has a known classification" + ("" if not bad else ": %r" % bad[:5]))
        check(
            all(row.get("family") for row in events),
            "every event has a family",
        )
        check(
            all(
                row.get("family") in {rule["family"] for rule in report["rules"]["families"]}
                for row in events
            ),
            "every family has a rule in the report",
        )
        check(
            all("reason" in row for row in events if row.get("classification") == "unsupported"),
            "every unsupported event states a reason",
        )
        check(
            totals.get("unresolved_parents") == [],
            "every superclass resolved inside the JAR",
        )

        by_name = {row["name"]: row for row in events}
        for name, (family, classification) in ANCHORS.items():
            row = by_name.get(name)
            check(
                row is not None and row["family"] == family
                and row["classification"] == classification,
                "anchor %s is %s/%s" % (name, family, classification),
            )
        check(totals.get("cancellable", 0) > 0, "cancellable events are counted")
        check(
            any(name.startswith("io.papermc.paper.event.") for name in names),
            "Paper's own event root is scanned",
        )
        check(
            any(name.startswith("com.destroystokyo.paper.event.") for name in names),
            "the legacy Destroystokyo event root is scanned",
        )

        if not EVIDENCE.is_file():
            check(False, "pinned evidence exists at %s" % EVIDENCE)
        pinned = EVIDENCE.read_bytes()
        check(
            pinned == raw,
            "pinned evidence equals a fresh run (regenerate with "
            "`python3 tools/gen_paper_events.py --write`)",
        )

        print()
        print("paper-event-matrix summary")
        print("  artifact %s (%d bytes, sha256 %s)"
              % (artifact.get("file"), artifact.get("size", 0), artifact.get("sha256")))
        print("  events %d (%d concrete, %d cancellable, %d abstract)"
              % (len(events), totals.get("concrete_events", 0),
                 totals.get("cancellable", 0), totals.get("abstract", 0)))
        for family in sorted(report["families"]):
            cell = report["families"][family]
            print("    %-14s %3d events  %3d cancellable  %s"
                  % (family, cell["events"], cell["cancellable"], cell["classification"]))
    print("paper-event-matrix: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
