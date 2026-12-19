#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Rebuild the signal source header from the 26.2 compatibility table."""

import argparse
import pathlib
import re


def main():
    root = pathlib.Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--registry", type=pathlib.Path,
                        default=root / "src/world/block_states.h")
    parser.add_argument("--tsv", type=pathlib.Path,
                        default=root / "data/vanilla/26.2/signal_source_blocks.tsv")
    parser.add_argument("--header", type=pathlib.Path,
                        default=root / "src/world/signal_source_table.h")
    args = parser.parse_args()

    text = args.registry.read_text(encoding="utf-8")
    registry = set(re.findall(r'\{"(minecraft:[a-z0-9_/]+)",', text))
    names = set()
    for line in args.tsv.read_text().splitlines()[1:]:
        name, enabled = line.split("\t")
        if name not in registry or enabled != "true" or name in names:
            parser.error(f"Invalid signal source row {line!r}")
        names.add(name)
    if not names:
        parser.error("No signal sources found")

    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// clang-format off")
    out.append("//")
    out.append(f"// The blocks whose `BlockState.isSignalSource()` is true ({len(names)} blocks,")
    out.append("// generated from signal_source_blocks.tsv by tools/gen_signal_source_table.py).")
    out.append("//")
    out.append("// This is one clause of `NaturalSpawner.isValidEmptySpawnBlock`: a mob cannot")
    out.append("// spawn inside a redstone component, so a lever or a button in the spawn box")
    out.append("// refuses the spawn (world/mob_spawn.cpp).")
    out.append("//")
    out.append("// Regenerate with tools/gen_signal_source_table.py.")
    out.append("#pragma once")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("// Sorted by name, so block_is_signal_source can binary-search it.")
    out.append("inline constexpr const char* kSignalSourceBlocks[] = {")
    for name in sorted(names):
        out.append(f'    "{name}",')
    out.append("};")
    out.append(f"inline constexpr int kSignalSourceBlockCount = {len(names)};")
    out.append("")
    out.append("} // namespace mc::world")
    out.append("")
    args.header.write_text("\n".join(out) + "\n")
    print(f"wrote {args.header} ({len(names)} signal sources)")


if __name__ == "__main__":
    main()
