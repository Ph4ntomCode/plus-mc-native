#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build block placement data from the item and block compatibility table."""

import argparse
import os
import pathlib
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ITEM_HEADER = os.path.join(ROOT, "src", "world", "item_registry.h")
STATE_TABLE = os.path.join(ROOT, "src", "world", "block_states.h")
OUT = os.path.join(ROOT, "src", "world", "block_item_table.h")

def pairs_from_tsv(path: pathlib.Path):
    """The game's own `item\tblock` dump."""
    pairs = {}
    for line in path.read_text().splitlines():
        if not line or line.startswith("item\t"):
            continue
        item, block = line.split("\t", 1)
        pairs[item] = block
    return pairs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsv", type=pathlib.Path, required=True)
    parser.add_argument("--header", type=pathlib.Path, default=pathlib.Path(OUT))
    args = parser.parse_args()
    pairs = pairs_from_tsv(args.tsv)
    if not pairs:
        print("NO BLOCK ITEMS PARSED", file=sys.stderr)
        sys.exit(1)

    # ---- cross-check against the project's registries ------------------------
    items = set(re.findall(r'\{"([a-z0-9_]+:[a-z0-9_/]+)",', pathlib.Path(ITEM_HEADER).read_text()))
    blocks = set(re.findall(r'\{"([a-z0-9_]+:[a-z0-9_/]+)",', pathlib.Path(STATE_TABLE).read_text()))
    unknown_items = sorted(set(pairs) - items)
    unknown_blocks = sorted(set(pairs.values()) - blocks)
    if unknown_items:
        print("ITEMS NOT IN THE PROJECT REGISTRY (%d): %s" % (len(unknown_items), unknown_items[:20]),
              file=sys.stderr)
        sys.exit(1)
    if unknown_blocks:
        print("BLOCKS NOT IN THE PROJECT REGISTRY (%d): %s" % (len(unknown_blocks), unknown_blocks[:20]),
              file=sys.stderr)
        sys.exit(1)

    # The interesting half: the items whose block has a different name.
    renamed = sorted((item, block) for item, block in pairs.items() if item != block)
    print("block items: %d; of those renamed: %d" % (len(pairs), len(renamed)))
    for item, block in renamed:
        print("   %s -> %s" % (item, block))

    with open(args.header, "w", encoding="utf-8") as f:
        f.write("""// SPDX-License-Identifier: GPL-3.0-or-later
// clang-format off
//
// Every 26.3 item that places a block (%d of them, generated — do not
// hand-edit), and the block it places. The pairs come from the game's own
// BlockItem registry (item -> block) via the compatibility TSV.
//
// Most entries map an item to the block of the same name; the %d that do not are
// the plantables (`minecraft:wheat_seeds` -> `minecraft:wheat`,
// `minecraft:carrot` -> `minecraft:carrots`) and two custom-named ones
// (`minecraft:redstone` -> `minecraft:redstone_wire`, `minecraft:string` ->
// `minecraft:tripwire`). The table is what the placement path resolves a held
// item through (world/block_items.h), and it is also what marks an item as a
// block item at all — the item whose *name* happens to match a block
// (`minecraft:wheat`, the harvested crop) is not one.
#pragma once

#include <cstdint>

namespace mc::world {

struct GeneratedBlockItem {
  const char* item;
  const char* block;
};

// Sorted by item name, so block_item_block (world/block_items.h) can
// binary-search it.
inline constexpr GeneratedBlockItem kBlockItems[] = {
""" % (len(pairs), len(renamed)))
        for item in sorted(pairs):
            f.write('    {"%s", "%s"},\n' % (item, pairs[item]))
        f.write("};\n")
        f.write("inline constexpr int kBlockItemCount = %d;\n" % len(pairs))
        f.write("\n} // namespace mc::world\n")

    print("wrote %s" % os.path.relpath(args.header, ROOT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
