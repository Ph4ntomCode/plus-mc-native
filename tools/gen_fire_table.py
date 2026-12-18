#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Rebuild flammability from the 26.2 compatibility table."""

import argparse
import pathlib
import re
import sys

def block_names(header_path):
    text = header_path.read_text()
    body = text.split("kDefaultBlockStates[]", 1)[1].split("};", 1)[0]
    return {m for m in re.findall(r'\{"([^"]+)"', body)}


def write_header(path, rows):
    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// clang-format off")
    out.append("//")
    out.append(f"// FireBlock's flammability table ({len(rows)} blocks, generated —")
    out.append("// do not hand-edit): block name -> `igniteOdds`, `burnOdds`.")
    out.append("//")
    out.append("// `FireBlock.bootStrap()` is code, not a datapack in this version, so the")
    out.append("// table is transcribed from that one method. `canBurn` — the ignite odds")
    out.append("// being non-zero — is what decides whether a block feeds fire, so it is what")
    out.append("// fire placement and fire survival ask (world/fire.cpp). Both columns are")
    out.append("// read: the ignite odds by the spread, the burn odds by the burn-out that")
    out.append("// consumes what a fire is sitting on (`fire_tick`).")
    out.append("//")
    out.append("// Regenerate with tools/gen_fire_table.py.")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("struct FireFlammability {")
    out.append("  const char* name; // \"minecraft:oak_planks\"")
    out.append("  int16_t ignite_odds;")
    out.append("  int16_t burn_odds;")
    out.append("};")
    out.append("")
    out.append("// Sorted by name, so fire_ignite_odds can binary-search it.")
    out.append("inline constexpr FireFlammability kFireFlammability[] = {")
    for name, ignite, burn in rows:
        out.append(f'    {{"{name}", {ignite}, {burn}}},')
    out.append("};")
    out.append(f"inline constexpr int kFireFlammabilityCount = {len(rows)};")
    out.append("")
    out.append("} // namespace mc::world")
    out.append("")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(out))


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--blocks", type=pathlib.Path,
                        default=pathlib.Path("src/world/default_block_states.h"),
                        help="the generated per-block default-state table")
    parser.add_argument("--tsv", type=pathlib.Path,
                        default=pathlib.Path(
                            "data/vanilla/26.2/fire_flammability.tsv"),
                        help="the flattened extraction")
    parser.add_argument("--header", type=pathlib.Path,
                        default=pathlib.Path("src/world/fire_table.h"))
    args = parser.parse_args()

    known = block_names(args.blocks)
    rows = []
    for line in args.tsv.read_text().splitlines()[1:]:
        name, ignite, burn = line.split("\t")
        if name not in known or not 0 <= int(ignite) <= 32767 or not 0 <= int(burn) <= 32767:
            parser.error(f"Invalid flammability row {line!r}")
        rows.append((name, int(ignite), int(burn)))
    if not rows or len({r[0] for r in rows}) != len(rows):
        parser.error("Empty or duplicate flammability data")
    rows.sort()
    write_header(args.header, rows)
    ignites = sorted({ignite for _, ignite, _ in rows})
    print(f"wrote {args.header}: {len(rows)} blocks, ignite odds {ignites}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
