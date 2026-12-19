#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Revert each engine path the Tier-B gate pins, in a scratch build, and report
which gate step catches it.

`tests/tier_b_gate_test.py` asserts *values* now — the 1.424 of
CombatRules.getDamageAfterAbsorb, `story/mine_stone`'s `get_stone` obtained,
`mined/dirt` = 1, amplifier 1 for 400 ticks, Sharpness III on the held sword,
the instant pair's 6 points of damage and 4 of healing —
rather than the arrival of some packet. A value assertion is only worth its line
if it goes red when the value is wrong, and that is not something the gate itself
can show: it passes on a correct engine and says nothing about a broken one. This
tool closes the other direction. Each probe reverts one engine path, rebuilds,
runs the gate, and reports the step that failed and the assertion that failed in
it.

The scratch copy is the whole working tree (uncommitted changes included) without
`build*`, `data`, `.git`, `dist`, `logs` and `world`; `data/` is symlinked back
to the real one, so the 2.2 GB vanilla tree is not copied. The real tree is never
built from and never written to: every mutation is applied to the copy. The copy
lives in the user cache (`$XDG_CACHE_HOME/plusmc-probe`, `~/.cache` by default)
rather than a temporary directory, because a scratch the OS reaps costs the next
sweep a cold build; `--scratch` puts it elsewhere. A fixed location also means
two sweeps started at once share one tree, so give the second its own `--scratch`.

What "pristine" means for a run is fixed once, before the control build: the
bytes of every file a probe touches are read at the start, and both the restore
after each mutant and the closing byte-identical check work from those bytes.
This tree is edited while a sweep runs (another session, usually), and a restore
that re-read the live file would hand the next probe a baseline that is not the
one the staleness check approved — and would report an honest restore as DIFFERS
because the original changed underneath it. A file that moves during the run is
named at the end instead, since the verdicts still belong to the snapshot.

A probe only counts as a bite when the gate exits non-zero *and* the failure is
the intended one: the assertion must contain the probe's `hint` and the traceback
line must fall in the probe's `section` of the gate. A revert that trips an
earlier step (a mutation with a wider blast radius than the assertion) is
reported as OFF-TARGET, not as a pass — that distinction is what keeps the sweep
from proving something weaker than it claims.

Deleting a feature is the easy half, because any assertion catches absence. The
near misses keep the feature and move its number a few percent — the armour that absorbs a
little too little, the enchantment one level short, the effect five percent
short, a mined count of two, the instant damage one point short of its six —
and that is what tells a pin on 1.424 apart from
a pin on "some damage was taken". The gate's tolerances are the
sweep's blind spot: `abs(cost - 1.424) < 0.01` cannot see a cost of 1.430, so
`armor_near` lands at 1.495 (5% high) on purpose. It is the smallest error that
pin can see, not the smallest error there is; a near miss closer than its step's
tolerance would be a probe that proves nothing. Where the pin compares an
integer, the smallest error is the one point `instant_amount` moves, and 16.7%
of six is then the pin's real resolution rather than a number picked to look
tight.

`noop` is the control in the other direction: an edit that is compiled but
changes nothing (the same toughness arithmetic, written differently) has to
leave the gate green. Every other verdict rests on the rebuild after a restore
having really recompiled the pristine file, and a stale object would let a probe
bite on the previous probe's code.

Usage:
    tools/mutation_probe.py                       # every probe
    tools/mutation_probe.py --only armor,enchant
    tools/mutation_probe.py --list
    tools/mutation_probe.py --scratch ~/elsewhere/probe         # a copy elsewhere
    tools/mutation_probe.py --only enchant --dry-run             # check staleness

The first run pays a full build of `plusmc` in the scratch tree; later runs are
incremental, which is what the durable default location is for. Each gate run
takes a few minutes, so a full sweep is a coffee break, not a unit test — it does
not run under ctest.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
GATE = Path("tests") / "tier_b_gate_test.py"

# The scratch build outlives a run on purpose, because paying for it is the whole
# cost of a sweep. `$TMPDIR` is not a home for it: macOS deletes a temporary folder
# untouched for three days, and the next sweep then configures and builds again.
DEFAULT_SCRATCH = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "plusmc-probe"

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
    expect: str = "BITES"  # the verdict this probe has to produce (`noop`: MISSED)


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
    # Step 3b's harm direction: an instantaneous effect reached through its
    # *tick* is how `/effect give` applies one, and `def.harm` is what makes
    # instant damage damage. The step's first assertion takes any loss of health
    # as a landing, so this keeps the effect, its number and its packet and
    # still leaves the player un-hurt. Reverting the whole `if` also covers the
    # healing half: with `kHeal` on both sides, `instant_damage` tops the bar up.
    Probe(
        name="instant",
        path="src/world/effect.cpp",
        pins="status effects: instant damage takes health off the bar (the harm direction of the pair)",
        section="an instantaneous effect moves the bar",
        hint="must take health off the bar",
        old=("  if (def.harm) {\n"
             "    event.kind = EffectEventKind::kDamage;\n"
             "    event.damage_type = harm_damage_type;\n"
             "  } else {\n"
             "    event.kind = EffectEventKind::kHeal;\n"
             "  }"),
        new=("  event.kind = EffectEventKind::kHeal; // MUTATION instant: instant damage heals\n"
             "  (void)harm_damage_type;"),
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
    # --- Near misses ---------------------------------------------------------
    # The probes above delete a feature, and any assertion catches absence.
    # These keep the feature and move its number, because "1.424 exactly" is
    # the claim the gate makes and deleting the absorption does not test it.
    # Each lands outside its step's tolerance on purpose: `abs(cost - 1.424) <
    # 0.01` still passes at 1.430, so a closer near miss would prove the
    # opposite of what it is for.
    Probe(
        name="armor_near",
        path="src/world/damage.cpp",
        pins="armour near miss: a 1.495 cost (7.2/28.5) must fail; the +/-0.01 tolerance cannot see 1.430",
        section="armor:",
        hint="costs 1.424",
        old=("  const float fraction = real_armor / 25.0f;\n"
             "  return damage * (1.0f - fraction);"),
        new=("  const float fraction = real_armor / 28.5f; "
             "// MUTATION armor_near: 0.2526 absorbed\n"
             "  return damage * (1.0f - fraction);"
             "   // a 2-point hit against 8 armour costs 1.495"),
    ),
    Probe(
        name="effect_duration",
        path="src/server/session.cpp",
        pins="status effects near miss: `/effect give speed 20 1` at 380 ticks must fail",
        section="status effects:",
        hint="is amplifier 1 for 400 ticks",
        old="      duration = effect->instantaneous ? seconds : seconds * 20;",
        new=("      duration = effect->instantaneous ? seconds : seconds * 19; "
             "// MUTATION effect_duration: 5% short of 400"),
    ),
    Probe(
        name="stat_count",
        path="src/server/session.cpp",
        pins="statistics near miss: one mined block moving mined/dirt to 2 must fail",
        section="statistics:",
        hint="the mined count for dirt is 1",
        old="        award_stat(st.name, mc::world::StatKey{mc::world::kStatMined, mined_block});",
        new=("        award_stat(st.name, mc::world::StatKey{mc::world::kStatMined, mined_block}, 2); "
             "// MUTATION stat_count: two for one block"),
    ),
    Probe(
        name="enchant_level",
        path="src/world/item.cpp",
        pins="enchantments near miss: `/enchant sharpness 3` writing level 2 must fail",
        section="enchantments:",
        hint="must carry one enchantment at level 3",
        old="  entry.level = level;\n",
        new="  entry.level = level - 1; // MUTATION enchant_level: one short of the ask\n",
    ),
    # 6 is `6 << amplifier` at amplifier 0, so a point is as close as this pin
    # can be moved: the assertion is `abs(lost - 6.0) < 0.01` on an integer, and
    # 5 is the neighbouring value the engine can produce at all. Same shape as
    # `enchant_level` and `stat_count` — the feature, its packet and its
    # direction all intact, one unit off.
    Probe(
        name="instant_amount",
        path="src/world/effect.cpp",
        pins="status effects near miss: instant damage at 5 points must fail; one point is this pin's resolution",
        section="an instantaneous effect moves the bar",
        hint="Instant Damage I is 6 points",
        old="  const double magnitude = static_cast<double>((harm ? 6 : 4) << shift);",
        new=("  const double magnitude = static_cast<double>((harm ? 5 : 4) << shift); "
             "// MUTATION instant_amount: one point short of 6"),
    ),
    # The control on the other side. Every other verdict trusts that the rebuild
    # after a restore really recompiled the pristine file; a stale object would
    # let a probe bite on the previous probe's code. An edit that is compiled
    # but changes nothing (2 + t/4 as 2 + 0.25t, exact in floating point) has
    # to leave the gate green.
    Probe(
        name="noop",
        path="src/world/damage.cpp",
        expect="MISSED",
        pins="control: an edit that changes nothing must leave the gate green",
        section="",
        hint="",
        old="  const float toughness_term = 2.0f + toughness / 4.0f;\n",
        new="  const float toughness_term = 2.0f + 0.25f * toughness; // MUTATION noop: same value\n",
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


def failing_section(line: int, gate_lines: list[str]) -> str:
    """The gate's `# --- N. step: ...` header above `line`, as the step's name."""
    for text in reversed(gate_lines[:line]):
        match = SECTION_HEADER.match(text.strip())
        if match:
            return match.group(1).strip()
    return "(no section header)"


def readout(output: str, gate_lines: list[str]) -> tuple[str | None, str | None, str | None]:
    """(last step passed, failing step's section, failing assertion) of a gate run."""
    lines = output.splitlines()
    steps = [f"[{int(m.group(1)):>2}] {m.group(2)}"
             for m in map(STEP_LINE.match, lines) if m]
    assertions = [m.group(1) for m in map(ASSERTION_LINE.match, lines) if m]
    frames = GATE_FRAME.findall(output)
    return (steps[-1] if steps else None,
            failing_section(int(frames[-1][1]), gate_lines) if frames else None,
            assertions[-1] if assertions else None)


def write_pristine(scratch: Path, rel: str, pristine: dict[str, bytes]) -> None:
    """Restore a file from the snapshot and make it newer than the mutant's object."""
    (scratch / rel).write_bytes(pristine[rel])
    os.utime(scratch / rel, None)


def moved_files(touched: set[str], pristine: dict[str, bytes]) -> list[str]:
    """The files edited under REPO while the sweep ran, for which the snapshot is stale."""
    return [rel for rel in sorted(touched) if (REPO / rel).read_bytes() != pristine[rel]]


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Revert each engine path the Tier-B gate pins and report the step that catches it.")
    parser.add_argument("--only", default="", metavar="NAMES",
                        help="comma-separated probes to run (default: all)")
    parser.add_argument("--list", action="store_true", help="print the probes and exit")
    parser.add_argument("--dry-run", action="store_true", help="only check each probe's text")
    parser.add_argument("--scratch", metavar="DIR",
                        help=f"scratch tree to build in (default {DEFAULT_SCRATCH}, reused if it exists)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2, help="build parallelism")
    parser.add_argument("--timeout", type=float, default=900.0, help="per gate run, seconds")
    args = parser.parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(line_buffering=True)  # a sweep is watched in a log

    if args.list:
        for probe in PROBES:
            print(f"{probe.name:<15} {probe.expect:<7} {probe.path:<26} {probe.pins}")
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

    # The run's baseline, read once: what the staleness check approves is what the
    # restores put back and what the closing check compares against, so a later edit
    # to this tree cannot move either one.
    pristine: dict[str, bytes] = {}
    for probe in chosen:
        if probe.path not in pristine:
            pristine[probe.path] = (REPO / probe.path).read_bytes()
        if pristine[probe.path].decode().count(probe.old) != 1:
            print(f"stale probe `{probe.name}`: its text is not in {probe.path} exactly once",
                  file=sys.stderr)
            return 2
    if args.dry_run:
        print(f"{len(chosen)} probe(s) current")
        return 0

    # The gate's lines come from the same start-of-run read as the sources above: a
    # concurrent edit to the test file would otherwise put a failing line under a
    # different `# --- N.` header than the one the probe's section names.
    gate_lines = (REPO / GATE).read_text().splitlines()

    scratch = Path(args.scratch).resolve() if args.scratch else DEFAULT_SCRATCH
    prepare_scratch(scratch)
    log_dir = scratch / "probe-logs"
    log_dir.mkdir(exist_ok=True)

    # A reused scratch can hold an earlier run's mutant, or a copy taken before the
    # snapshot; the control build has to compile the snapshot, not whatever is there.
    for rel in pristine:
        if (scratch / rel).read_bytes() != pristine[rel]:
            write_pristine(scratch, rel, pristine)
            print(f"  reverted {rel} in the scratch to the start-of-run snapshot")
    print(f"pristine: {len(pristine)} file(s) as read at the start")

    print(f"=== control: pristine {scratch} ===")
    if not build(scratch, args.jobs, log_dir / "control-build.log"):
        print("the pristine build failed; nothing to probe", file=sys.stderr)
        return 1
    status, output = gate(scratch, args.timeout, log_dir / "control-gate.log")
    last_step, _section, assertion = readout(output, gate_lines)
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
            write_pristine(scratch, probe.path, pristine)
            results.append((probe, "BUILD-FAILED", "the mutant did not build"))
            continue

        status, output = gate(scratch, args.timeout, log_dir / f"{probe.name}-gate.log")
        write_pristine(scratch, probe.path, pristine)  # before the next probe's build
        last_step, section, assertion = readout(output, gate_lines)

        if status is None:
            verdict = "TIMEOUT"
        elif status == 0:
            verdict = "MISSED"
        elif (probe.expect == "BITES" and section and probe.section in section
              and assertion and probe.hint in assertion):
            verdict = "BITES"
        else:
            verdict = "OFF-TARGET"
        wants = (f"{probe.section!r} + {probe.hint!r}" if probe.expect == "BITES"
                 else "the gate to stay green")
        print(f"  last step passed: {last_step}")
        print(f"  failing step:     {section}")
        print(f"  assertion:        {assertion}")
        print(f"  verdict:          {verdict} (wants {wants})")
        results.append((probe, verdict,
                        f"after {last_step}" + (f" in {section}" if section else "")))

    print("\n=== summary ===")
    for probe, verdict, detail in results:
        state = "ok" if verdict == probe.expect else f"wanted {probe.expect}"
        print(f"{probe.name:<15} {verdict:<12} {state:<6} {detail}")

    dirty = [rel for rel in sorted(touched)
             if (scratch / rel).read_bytes() != pristine[rel]]
    print(f"\nscratch restored: {len(touched) - len(dirty)}/{len(touched)} files byte-identical "
          f"to the start-of-run snapshot" + (f"; DIFFERS: {dirty}" if dirty else ""))
    moved = moved_files(touched, pristine)
    if moved:
        print(f"note: this tree changed while the sweep ran ({', '.join(moved)}); "
              "the verdicts above are against the snapshot, not the current file")

    print(f"kept {scratch} (logs under {log_dir})")

    return 0 if not dirty and all(verdict == probe.expect
                                   for probe, verdict, _d in results) else 1


if __name__ == "__main__":
    sys.exit(main())
