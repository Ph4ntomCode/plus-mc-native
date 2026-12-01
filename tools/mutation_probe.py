#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Revert each engine path the Tier-B gate pins, in a scratch build, and report
which gate step catches it.

`tests/tier_b_gate_test.py` asserts *values* now — the 1.424 of
CombatRules.getDamageAfterAbsorb, `story/mine_stone`'s `get_stone` obtained,
`mined/dirt` = 1, amplifier 1 for 400 ticks, Sharpness III on the held sword —
rather than the arrival of some packet. A value assertion is only worth its line
if it goes red when the value is wrong, and that is not something the gate itself
can show: it passes on a correct engine and says nothing about a broken one. This
tool closes the other direction. Each probe reverts one engine path, rebuilds,
runs the gate, and reports the step that failed and the assertion that failed in
it.

The scratch copy is the whole working tree (uncommitted changes included) without
`build*`, `data`, `.git`, `dist`, `logs` and `world`; `data/` is symlinked back
to the real one, so the 2.2 GB vanilla tree is not copied. The real tree is never
built from and never written to: every mutation is applied to the copy, and the
copy is thrown away unless `--keep`/`--scratch` says otherwise.

A probe only counts as a bite when the gate exits non-zero *and* the failure is
the intended one: the assertion must contain the probe's `hint` and the traceback
line must fall in the probe's `section` of the gate. A revert that trips an
earlier step (a mutation with a wider blast radius than the assertion) is
reported as OFF-TARGET, not as a pass — that distinction is what keeps the sweep
from proving something weaker than it claims.

Usage:
    tools/mutation_probe.py                       # every probe
    tools/mutation_probe.py --only armor,enchant
    tools/mutation_probe.py --list
    tools/mutation_probe.py --scratch /tmp/plusmc-probe --keep   # reuse a copy
    tools/mutation_probe.py --only enchant --dry-run             # check staleness

The first run pays a full build of `plusmc` in the scratch tree; later runs with
the same `--scratch` are incremental. Each gate run takes a few minutes, so a
full sweep is a coffee break, not a unit test — it does not run under ctest.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
GATE = Path("tests") / "tier_b_gate_test.py"

# What a scratch copy does not need at its top level: build outputs, the vanilla
# data (symlinked), VCS state, and the run artefacts the tools here leave behind.
# These names are skipped only at the top level — `src/world` is source, and a
# basename match would drop it.
SKIP_AT_TOP = {".git", "data", "dist", "logs", "world", "Testing"}

STEP_LINE = re.compile(r"^\[ *(\d+)\] (.*)$")
ASSERTION_LINE = re.compile(r"^AssertionError: ?(.*)$")
GATE_FRAME = re.compile(r'File "([^"]*tier_b_gate_test\.py)", line (\d+), in ')
SECTION_HEADER = re.compile(r"^# --- (.+?) -*$")


@dataclass(frozen=True)
class Probe:
    """One reverted engine path, and how the gate is expected to catch it."""

    name: str
    path: str          # file in the scratch copy to revert
    old: str           # the pristine text, which must appear exactly once
    new: str           # what replaces it
    section: str       # a fragment of the gate's `# --- N. step: ...` header
    hint: str          # a fragment of the assertion the revert must trip
    pins: str          # what the gate step asserts, for --list


PROBES = [
    Probe(
        name="armor",
        path="src/world/damage.cpp",
        pins="armour absorption: a 2-point mob_attack costs 1.424 against 8 armour / 2 toughness",
        section="armor:",
        hint="costs 1.424",
        old=("  const float real_armor = std::clamp(armor - damage / toughness_term, "
             "armor * 0.2f, 20.0f);\n"
             "  const float fraction = real_armor / 25.0f;\n"
             "  return damage * (1.0f - fraction);"),
        new=("  (void)armor;\n"
             "  (void)toughness_term;\n"
             "  return damage; // MUTATION armor: nothing is absorbed"),
    ),
    Probe(
        name="mine_stone",
        path="src/world/advancement.cpp",
        pins="advancements: story/mine_stone's `get_stone` is granted for a mined stone item",
        section="advancements:",
        hint="must complete story/mine_stone",
        old="  const std::string changed(ItemRegistry::instance().name_of(changed_item));",
        new=("  (void)changed_item;\n"
             "  const std::string changed; // MUTATION mine_stone: the changed item is forgotten"),
    ),
    Probe(
        name="stat",
        path="src/server/session.cpp",
        pins="statistics: mining a block awards mined/<that block> = 1",
        section="statistics:",
        hint="must award mined/dirt",
        old="        award_stat(st.name, mc::world::StatKey{mc::world::kStatMined, mined_block});",
        new="        (void)mined_block; // MUTATION stat: mining awards no mined stat",
    ),
    Probe(
        name="effect",
        path="src/server/session.cpp",
        pins="status effects: `/effect give speed 20 1` is duration 400 ticks (seconds x 20)",
        section="status effects:",
        hint="is amplifier 1 for 400 ticks",
        old="      duration = effect->instantaneous ? seconds : seconds * 20;",
        new=("      duration = effect->instantaneous ? seconds : seconds; "
             "// MUTATION effect: seconds kept as ticks"),
    ),
    # The amplifier half of the same assertion. It is reverted on the *wire*, not
    # in `instance.amplifier`: the gate gives Instant Health at amplifier 10 to
    # refill the bar before the armour step, so an engine-side revert would be
    # caught by that step first and would prove nothing about the effect numbers.
    Probe(
        name="amplifier",
        path="src/server/entity_packets.h",
        pins="status effects: `/effect give speed 20 1` reaches the wire at amplifier 1",
        section="status effects:",
        hint="is amplifier 1 for 400 ticks",
        old=("  w.varint(static_cast<uint32_t>(effect_id));\n"
             "  w.varint(static_cast<uint32_t>(amplifier));"),
        new=("  w.varint(static_cast<uint32_t>(effect_id));\n"
             "  (void)amplifier; // MUTATION amplifier: the packet never carries it\n"
             "  w.varint(0u);"),
    ),
    # The enchantment step's own value: `/enchant sharpness 3` on a fresh sword
    # takes ItemStack::set_enchantment's insert branch, so a level that is not the
    # one asked for is exactly the "one enchantment at level 3" assertion failing.
    Probe(
        name="enchant",
        path="src/world/item.cpp",
        pins="enchantments: `/enchant sharpness 3` puts one enchantment at level 3 on the sword",
        section="enchantments:",
        hint="must carry one enchantment at level 3",
        old="  entry.level = level;\n",
        new="  entry.level = 1; // MUTATION enchant: the requested level is dropped\n",
    ),
]


def skip_ignored(directory: str, names: list[str]) -> set[str]:
    top = Path(directory) == REPO
    # Only the build *trees* (`build`, `build-buffy`, ...) are matched by prefix:
    # a bare `build*` would also drop `third_party/SDL3/include/build_config/`,
    # whose .cmake templates configure_file needs.
    return {name for name in names
            if name == "__pycache__"
            or (top and (name in SKIP_AT_TOP or name == "build" or name.startswith("build-")))}


def prepare_scratch(scratch: Path) -> None:
    if scratch.exists():
        return
    print(f"scratching {scratch} (a copy of {REPO}, data/ symlinked)")
    shutil.copytree(REPO, scratch, ignore=skip_ignored, symlinks=True)
    if (REPO / "data").is_dir():
        os.symlink(REPO / "data", scratch / "data")
    copied = len(list(scratch.glob("src/**/*.cpp")))
    sources = len(list((REPO / "src").glob("**/*.cpp")))
    if copied != sources:
        raise SystemExit(f"the copy at {scratch} has {copied}/{sources} sources; remove it and retry")
    print(f"  {sources} sources under src/")


def as_text(chunk: str | bytes | None) -> str:
    """A timeout hands its partial output back as bytes on some Pythons."""
    return chunk if isinstance(chunk, str) else (chunk or b"").decode(errors="replace")


def run(cmd: list[str], cwd: Path, timeout: float | None = None) -> tuple[int | None, str]:
    """A command's (exit status, combined output); the status is None on a timeout."""
    try:
        proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return proc.returncode, proc.stdout + proc.stderr
    except subprocess.TimeoutExpired as expired:
        return None, as_text(expired.stdout) + as_text(expired.stderr)


def checked(cmd: list[str], cwd: Path, log: Path, timeout: float | None = None) -> bool:
    """`run` one build step with its output in `log`; print the tail when it fails."""
    started = time.time()
    status, output = run(cmd, cwd, timeout)
    log.write_text(output)
    outcome = "TIMEOUT" if status is None else f"exit {status}"
    print(f"  {' '.join(cmd[:3])}... {outcome} in {time.time() - started:.0f}s")
    if status != 0:
        print("\n".join("    " + line for line in output.strip().splitlines()[-15:]))
    return status == 0


def build(scratch: Path, jobs: int, log: Path) -> bool:
    out = scratch / "build"
    if not (out / "CMakeCache.txt").exists():
        configure = ["cmake", "-S", str(scratch), "-B", str(out), "-G", "Ninja",
                     "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=OFF"]
        if not checked(configure, scratch, log.with_name(log.stem + "-configure.log")):
            return False
    return checked(["ninja", "-C", str(out), "-j", str(jobs), "plusmc"], scratch, log)


def gate(scratch: Path, timeout: float, log: Path) -> tuple[int | None, str]:
    """The Tier-B gate against the scratch binary, its output kept in `log`."""
    binary = scratch / "build" / "src" / "plusmc"
    status, output = run([sys.executable, str(GATE), str(binary)], scratch, timeout)
    log.write_text(output)
    return status, output


def failing_section(line: int) -> str:
    """The gate's `# --- N. step: ...` header above `line`, as the step's name."""
    for text in reversed((REPO / GATE).read_text().splitlines()[:line]):
        match = SECTION_HEADER.match(text.strip())
        if match:
            return match.group(1).strip()
    return "(no section header)"


def readout(output: str) -> tuple[str | None, str | None, str | None]:
    """(last step passed, failing step's section, failing assertion) of a gate run."""
    lines = output.splitlines()
    steps = [f"[{int(m.group(1)):>2}] {m.group(2)}"
             for m in map(STEP_LINE.match, lines) if m]
    assertions = [m.group(1) for m in map(ASSERTION_LINE.match, lines) if m]
    frames = GATE_FRAME.findall(output)
    return (steps[-1] if steps else None,
            failing_section(int(frames[-1][1])) if frames else None,
            assertions[-1] if assertions else None)


def write_pristine(scratch: Path, rel: str) -> None:
    """Restore a file from the real tree and make it newer than the mutant's object."""
    shutil.copyfile(REPO / rel, scratch / rel)
    os.utime(scratch / rel, None)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Revert each engine path the Tier-B gate pins and report the step that catches it.")
    parser.add_argument("--only", default="", metavar="NAMES",
                        help="comma-separated probes to run (default: all)")
    parser.add_argument("--list", action="store_true", help="print the probes and exit")
    parser.add_argument("--dry-run", action="store_true", help="only check each probe's text")
    parser.add_argument("--scratch", metavar="DIR", help="scratch tree to build in (reused if it exists)")
    parser.add_argument("--keep", action="store_true", help="keep the scratch tree")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2, help="build parallelism")
    parser.add_argument("--timeout", type=float, default=900.0, help="per gate run, seconds")
    args = parser.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(line_buffering=True)  # a sweep is watched in a log

    if args.list:
        for probe in PROBES:
            print(f"{probe.name:<11} {probe.path:<30} {probe.pins}")
        return 0

    probes = {probe.name: probe for probe in PROBES}
    chosen = PROBES
    if args.only:
        names = [name.strip() for name in args.only.split(",") if name.strip()]
        unknown = [name for name in names if name not in probes]
        if unknown:
            print(f"unknown probe(s) {', '.join(unknown)}; --list shows them", file=sys.stderr)
            return 2
        chosen = [probes[name] for name in names]

    for probe in chosen:
        if (REPO / probe.path).read_text().count(probe.old) != 1:
            print(f"stale probe `{probe.name}`: its text is not in {probe.path} exactly once",
                  file=sys.stderr)
            return 2
    if args.dry_run:
        print(f"{len(chosen)} probe(s) current")
        return 0

    scratch = Path(args.scratch).resolve() if args.scratch else \
        Path(tempfile.mkdtemp(prefix="plusmc-probe-"))
    prepare_scratch(scratch)
    log_dir = scratch / "probe-logs"
    log_dir.mkdir(exist_ok=True)

    print(f"=== control: pristine {scratch} ===")
    if not build(scratch, args.jobs, log_dir / "control-build.log"):
        print("the pristine build failed; nothing to probe", file=sys.stderr)
        return 1
    status, output = gate(scratch, args.timeout, log_dir / "control-gate.log")
    last_step, _section, assertion = readout(output)
    if status != 0:
        print(f"the gate is not green before any probe (exit {status}); "
              f"this sweep would prove nothing: {assertion}", file=sys.stderr)
        return 1
    print(f"  gate PASS, last step {last_step}")

    results: list[tuple[Probe, str, str]] = []   # (probe, verdict, summary detail)
    touched = {probe.path for probe in chosen}
    for probe in chosen:
        print(f"=== probe {probe.name}: revert {probe.path} ===")
        source = scratch / probe.path
        source.write_text(source.read_text().replace(probe.old, probe.new))

        if not build(scratch, args.jobs, log_dir / f"{probe.name}-build.log"):
            write_pristine(scratch, probe.path)
            results.append((probe, "BUILD-FAILED", "the mutant did not build"))
            continue

        status, output = gate(scratch, args.timeout, log_dir / f"{probe.name}-gate.log")
        write_pristine(scratch, probe.path)  # before the next probe's build
        last_step, section, assertion = readout(output)

        if status is None:
            verdict = "TIMEOUT"
        elif status == 0:
            verdict = "MISSED"
        elif section and probe.section in section and assertion and probe.hint in assertion:
            verdict = "BITES"
        else:
            verdict = "OFF-TARGET"
        print(f"  last step passed: {last_step}")
        print(f"  failing step:     {section}")
        print(f"  assertion:        {assertion}")
        print(f"  verdict:          {verdict} (wants {probe.section!r} + {probe.hint!r})")
        results.append((probe, verdict, f"after {last_step} in {section}"))

    print("\n=== summary ===")
    for probe, verdict, detail in results:
        print(f"{probe.name:<11} {verdict:<12} {detail}")

    dirty = [rel for rel in sorted(touched)
             if (scratch / rel).read_bytes() != (REPO / rel).read_bytes()]
    print(f"\nscratch restored: {len(touched) - len(dirty)}/{len(touched)} files byte-identical "
          f"to the real tree" + (f"; DIFFERS: {dirty}" if dirty else ""))

    if not args.keep and not args.scratch:
        shutil.rmtree(scratch)
        print(f"removed {scratch}")
    else:
        print(f"kept {scratch} (logs under {log_dir})")

    return 0 if not dirty and all(verdict == "BITES" for _p, verdict, _d in results) else 1


if __name__ == "__main__":
    sys.exit(main())
