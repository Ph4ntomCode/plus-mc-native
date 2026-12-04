#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The mutation sweep's own tests.

The sweep's closing note is the only thing that tells a reader its verdicts
belong to the start-of-run snapshot rather than the file now on disk, and the
restore after each probe is what the next probe's build compiles. These cases
run `main()` twice against a temporary copy of the two files it reads, with
`build` and `gate` stubbed so a case costs a second instead of a coffee break.

The concurrent edit is applied inside the probe's rebuild — where another
session would make it — and must be named without failing the sweep, while the
run without it must stay silent. The real tree is only read: a stray write
would turn the sweep against a baseline it never approved.

Run: tests/mutation_probe_test.py
"""
from __future__ import annotations

import contextlib
import inspect
import io
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import mutation_probe as probe  # noqa: E402  (patched per case below)

FILE = "src/world/damage.cpp"          # the probe's file: `--only armor`
GATE = "tests/tier_b_gate_test.py"     # carries the failing line's section

# The names the cases below patch on the module, and the arguments each takes.
# The stubs replace `build` and `gate`, so a rename or signature change here
# would otherwise run the real build (or gate) inside a case, or leave `REPO`
# unpatched and have the stub edit another tree — an attribute error at best,
# a coffee break at worst.
SEAM = {"main": 0, "REPO": None, "prepare_scratch": 1, "build": 3, "gate": 3}


def check_seam() -> None:
    """Stop with a readable message when `mutation_probe`'s seam has moved."""
    problems = [f"{name} is gone" for name in SEAM if not hasattr(probe, name)]
    for name, arity in SEAM.items():
        if arity is None or not hasattr(probe, name):
            continue
        try:
            got = len(inspect.signature(getattr(probe, name)).parameters)
        except (TypeError, ValueError):   # not callable, or no signature to read
            problems.append(f"{name} cannot be introspected")
            continue
        if got != arity:
            problems.append(f"{name} takes {got} argument(s), not {arity}")
    if problems:
        raise SystemExit(f"mutation_probe's seam moved ({'; '.join(problems)}); "
                         "this test stubs it, so change both together")


check_seam()   # at import, before any case pays for a sweep


def seam_call(name: str, stub):
    """A stub that names a call `main()` makes with a shape it cannot take.

    The import-time guard only sees the definitions, so a call site that grows
    an argument or a keyword would otherwise end inside the sweep as a bare
    TypeError from the stub's own signature.
    """
    def called(*args: object, **kwargs: object) -> object:
        if len(args) == SEAM[name] and not kwargs:
            return stub(*args)
        shape = f"{len(args)} argument(s)"
        if kwargs:
            shape += f" and keyword(s) {', '.join(sorted(kwargs))}"
        raise SystemExit(f"mutation_probe.main calls {name} with {shape}, "
                         f"not {SEAM[name]} positional; change the stub with it")

    return called


def gate_output(frame: int) -> str:
    """What the gate prints for its `costs 1.424` assertion at `frame`."""
    return (
        "[24] armor: the attribute, and the hit it absorbs\n"
        "Traceback (most recent call last):\n"
        f'  File "/tmp/gate/{GATE}", line {frame}, in main\n'
        "AssertionError: a 2-point mob_attack against 8 armour costs 1.424 "
        "damage; got 2.000\n"
    )


def armour_frame(repo: Path) -> int:
    """The line in `repo`'s gate copy where the armour step's 1.424 assertion runs.

    Looked up rather than hardcoded so the case follows the gate when its lines
    move. The sweep's `armor` probe only counts as a bite if this line's
    traceback falls in the armour step, so a moved assertion has to fail here
    with a readable message instead of surfacing as a verdict in the wrong step.
    """
    frames = [n for n, line in enumerate((repo / GATE).read_text().splitlines(), 1)
              if "costs 1.424" in line]
    assert len(frames) == 1, f"{GATE} must pin \"costs 1.424\" once, not {len(frames)}"
    return frames[0]


def sweep(repo: Path, scratch: Path, edit_during_run: bool) -> tuple[int, str]:
    """`probe.main()` once, with the build and gate stubbed; (exit, output)."""
    for rel in (FILE, GATE):
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / rel, repo / rel)   # every case starts from the tree

    gates = 0        # the control gate is the first one, on the pristine build
    built_after = 0  # builds after the control gate: the probe's rebuild

    def prepare_scratch(tree: Path) -> None:
        for rel in (FILE, GATE):
            (tree / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(repo / rel, tree / rel)

    def build(tree: Path, jobs: int, log: Path) -> bool:
        nonlocal built_after
        if gates:
            built_after += 1
            if edit_during_run and built_after == 1:   # the probe's rebuild
                path = repo / FILE
                path.write_text(path.read_text() + "// an edit from another session\n")
        return True

    def gate(tree: Path, timeout: float, log: Path) -> tuple[int, str]:
        nonlocal gates
        gates += 1
        if gates == 1:      # the pristine control build
            return 0, "[24] armor: the attribute, and the hit it absorbs\n"
        return 1, gate_output(armour_frame(repo))

    probe.REPO = repo
    probe.prepare_scratch = seam_call("prepare_scratch", prepare_scratch)
    probe.build = seam_call("build", build)
    probe.gate = seam_call("gate", gate)
    argv, sys.argv = sys.argv, ["mutation_probe.py", "--only", "armor",
                                "--scratch", str(scratch)]
    out = io.StringIO()
    try:
        with contextlib.redirect_stdout(out):
            code = probe.main()
    finally:
        sys.argv = argv
    return code, out.getvalue()


def main() -> int:
    before = {rel: (ROOT / rel).read_bytes() for rel in (FILE, GATE)}
    with tempfile.TemporaryDirectory(prefix="plusmc-probe-test-") as tmp:
        root = Path(tmp)
        repo = root / "repo"

        exit_clean, out_clean = sweep(repo, root / "scratch-clean", False)
        assert exit_clean == 0, \
            f"the clean sweep must not fail: {out_clean[-1200:]}"
        assert "this tree changed" not in out_clean, \
            f"a sweep nothing edited must stay silent: {out_clean[-1200:]}"
        print("[ok] an unedited tree leaves the sweep silent", flush=True)

        exit_edited, out_edited = sweep(repo, root / "scratch-edited", True)
        note = ("note: this tree changed while the sweep ran (src/world/damage.cpp); "
                "the verdicts above are against the snapshot, not the current file")
        assert note in out_edited, \
            f"the concurrent edit must be named: {out_edited[-1200:]}"
        assert exit_edited == 0, \
            f"a moved file must not fail the sweep: {out_edited[-1200:]}"
        assert "an edit from another session" in (repo / FILE).read_text(), \
            "the case must edit the copy the note is about"
        print("[caught] an edit made during the sweep is named, exit still 0", flush=True)

    after = {rel: (ROOT / rel).read_bytes() for rel in (FILE, GATE)}
    assert after == before, \
        f"the test wrote to the real tree: {[rel for rel in after if after[rel] != before[rel]]}"
    print("[ok] the real tree was only read", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
