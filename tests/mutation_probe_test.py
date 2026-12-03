#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The mutation sweep's own tests.

The sweep's closing note is the only thing that tells a reader its verdicts
belong to the start-of-run snapshot rather than the file now on disk, and the
restore after each probe is what the next probe's build compiles. These cases
run `main()` twice against a temporary copy of the two files it reads, with
`build` and `gate` stubbed so a case costs a second instead of a coffee break.

The concurrent edit is applied inside the probe's rebuild — where another
session would make it — and must be named without changing the verdict or the
exit code, while the run without it must stay silent. The real tree is only
read: a stray write would turn the sweep against a baseline it never approved.

Run: tests/mutation_probe_test.py
"""
from __future__ import annotations

import contextlib
import io
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import mutation_probe as probe  # noqa: E402  (patched per case below)

FILE = "src/world/damage.cpp"          # the probe's file: `--only armor`
GATE = "tests/tier_b_gate_test.py"     # read for the failing line's section


def readout(frame: int) -> str:
    """What the gate prints when the reverted engine costs 2.000, from `frame`."""
    return (
        "[24] armor: the attribute, and the hit it absorbs\n"
        "Traceback (most recent call last):\n"
        f'  File "/tmp/gate/{GATE}", line {frame}, in main\n'
        "AssertionError: a 2-point mob_attack against 8 armour costs 1.424 "
        "damage; got 2.000\n"
    )


def sweep(root: Path, repo: Path, scratch: Path,
          edit_during_run: bool) -> tuple[int, str, list[str]]:
    """`probe.main()` once, with the build and gate stubbed; (exit, output, builds)."""
    for rel in (FILE, GATE):
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / rel, repo / rel)   # every case starts from the tree
    frames = [n for n, line in enumerate((repo / GATE).read_text().splitlines(), 1)
              if "costs 1.424" in line]
    assert len(frames) == 1, f"{GATE} must carry costs 1.424 once, not {len(frames)}"
    builds: list[str] = []

    def prepare_scratch(tree: Path) -> None:
        for rel in (FILE, GATE):
            (tree / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(repo / rel, tree / rel)

    def build(tree, jobs, log) -> bool:
        builds.append("build")
        if edit_during_run and len(builds) == 2:   # the probe's own rebuild
            path = repo / FILE
            path.write_text(path.read_text() + "// an edit from another session\n")
        return True

    def gate(tree, timeout, log) -> tuple[int, str]:
        if len(builds) == 1:                       # the pristine control build
            return 0, "[24] armor: the attribute, and the hit it absorbs\n"
        return 1, readout(frames[0])

    probe.REPO = repo
    probe.prepare_scratch, probe.build, probe.gate = prepare_scratch, build, gate
    argv, sys.argv = sys.argv, ["mutation_probe.py", "--only", "armor",
                                "--scratch", str(scratch)]
    out = io.StringIO()
    try:
        with contextlib.redirect_stdout(out):
            code = probe.main()
    finally:
        sys.argv = argv
    return code, out.getvalue(), builds


def main() -> int:
    before = {rel: (ROOT / rel).read_bytes() for rel in (FILE, GATE)}
    with tempfile.TemporaryDirectory(prefix="plusmc-probe-test-") as tmp:
        root = Path(tmp)
        repo = root / "repo"

        exit_clean, out_clean, builds = sweep(root, repo, root / "scratch-clean", False)
        assert builds == ["build", "build"], f"expected control + one probe, got {builds}"
        assert exit_clean == 0, f"the clean sweep must exit 0, not {exit_clean}"
        assert "this tree changed" not in out_clean, \
            f"a sweep nothing edited must stay silent: {out_clean[-1200:]}"
        assert "verdict:          BITES" in out_clean, \
            f"the reverted armour must bite: {out_clean[-1200:]}"
        assert "scratch restored: 1/1" in out_clean, \
            f"the scratch must come back byte-identical: {out_clean[-1200:]}"
        print("[ok] an unedited tree leaves the sweep silent", flush=True)

        exit_edited, out_edited, builds = sweep(root, repo, root / "scratch-edited", True)
        note = ("note: this tree changed while the sweep ran (src/world/damage.cpp); "
                "the verdicts above are against the snapshot, not the current file")
        assert note in out_edited, \
            f"the concurrent edit must be named: {out_edited[-1200:]}"
        assert exit_edited == 0, \
            f"a moved file must not fail the sweep, exit {exit_edited}"
        assert "verdict:          BITES" in out_edited, \
            f"the verdict must still belong to the snapshot: {out_edited[-1200:]}"
        assert "scratch restored: 1/1" in out_edited, \
            f"a moved file must not hide a bad restore: {out_edited[-1200:]}"
        assert "an edit from another session" in (repo / FILE).read_text(), \
            "the case must edit the copy the note is about"
        print("[caught] an edit made during the sweep is named, exit still 0", flush=True)

    after = {rel: (ROOT / rel).read_bytes() for rel in (FILE, GATE)}
    assert after == before, f"the test wrote to the real tree: {[rel for rel in after if after[rel] != before[rel]]}"
    print("[ok] the real tree was only read", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
