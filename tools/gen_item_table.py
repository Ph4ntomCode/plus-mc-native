#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates src/world/item_registry.h — the complete 26.2 item table.

Two outputs, one per input mode:

  --reports DIR   reads the vanilla data generator's reports directory and
                  writes BOTH the flattened extraction
                  (data/vanilla/26.2/item_components.tsv) and the header. This
                  is the authoritative mode; it needs the generator output, not
                  a JDK of its own (the reports are produced by
                  tools/vanilla-data's generator run — see the header comment in
                  the tool's README).
  --tsv FILE      rebuilds only the header from the committed extraction, so
                  anyone can regenerate the header without the reports dir.

Why the reports and not a Java probe: in 1.20.5+ an item's stack size,
durability, food and tool data live only in data components built in code, so
the ids alone (reports/registries.json, which the old hand-made header came
from) are not enough. `RegistryComponentsReport` writes one JSON per element
under reports/minecraft/components/<registry>/ with the element's full
DataComponentPatch, and `RegistryDumpReport` writes the ids. Both come out of the
same generator run, so the id and the attributes are guaranteed consistent.

Usage:
    gen_item_table.py --reports build/_dl/boot/generated/reports
    gen_item_table.py --tsv data/vanilla/26.2/item_components.tsv
"""

import argparse
import json
import pathlib
import sys

_ITEM = "minecraft:item"
_BLOCK = "minecraft:block"

# flags bits (mirrored in the generated header's ItemFlags enum)
FLAG_BLOCK = 1
FLAG_FOOD = 2
FLAG_DAMAGEABLE = 4
FLAG_TOOL = 8

_TSV_HEADER = "id\tname\tmax_stack_size\tmax_damage\tarmor\tnutrition\tflags"


def _component(components: dict, key: str):
    return components.get("minecraft:" + key)


def armor_value(components: dict) -> int:
    """Sum of the item's `minecraft:armor` attribute modifiers.

    Vanilla models armour points as attribute modifiers (not a dedicated
    component), so this is where a chestplate's 8 points live.
    """
    total = 0.0
    for mod in components.get("minecraft:attribute_modifiers") or []:
        if mod.get("type") == "minecraft:armor":
            total += float(mod.get("amount", 0.0))
    return int(round(total))


def rows_from_reports(reports: pathlib.Path) -> list[tuple[int, str, int, int, int, int, int]]:
    registries = json.loads((reports / "registries.json").read_text())
    items = registries[_ITEM]["entries"]
    blocks = set(registries[_BLOCK]["entries"].keys())

    comp_dir = reports / "minecraft" / "components" / "item"
    rows = []
    for name, meta in items.items():
        path = comp_dir / (name.split(":", 1)[1] + ".json")
        components = json.loads(path.read_text())["components"] if path.exists() else {}
        max_stack = int(_component(components, "max_stack_size") or 1)
        max_damage = int(_component(components, "max_damage") or 0)
        food = _component(components, "food") or {}
        flags = 0
        if name in blocks:
            flags |= FLAG_BLOCK
        if food:
            flags |= FLAG_FOOD
        if max_damage > 0:
            flags |= FLAG_DAMAGEABLE
        if _component(components, "tool"):
            flags |= FLAG_TOOL
        rows.append((int(meta["protocol_id"]), name, max_stack, max_damage,
                     armor_value(components), int(food.get("nutrition", 0)), flags))
    rows.sort()
    return rows


def rows_from_tsv(path: pathlib.Path) -> list[tuple[int, str, int, int, int, int, int]]:
    rows = []
    for i, line in enumerate(path.read_text().splitlines()):
        if i == 0 or not line.strip():
            continue  # header
        parts = line.split("\t")
        if len(parts) != 7:
            raise SystemExit(f"{path}:{i + 1}: expected 7 tab-separated fields")
        rows.append((int(parts[0]), parts[1], int(parts[2]), int(parts[3]),
                     int(parts[4]), int(parts[5]), int(parts[6])))
    rows.sort()
    return rows


def validate(rows) -> None:
    """The registry index IS the protocol id, so ids must be dense and unique."""
    seen = set()
    for want, row in enumerate(rows):
        if row[0] != want:
            raise SystemExit(f"item ids are not dense: entry {want} has id {row[0]}")
        if row[1] in seen:
            raise SystemExit(f"duplicate item name {row[1]}")
        seen.add(row[1])


def render_header(rows) -> str:
    lines = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "//",
        f"// Complete 26.2 item registry: {len(rows)} items with their protocol ids and the",
        "// attributes the engine needs (generated — do not hand-edit).",
        "//",
        "// Source: the vanilla data generator's reports — ids from",
        "// reports/registries.json (RegistryDumpReport), attributes from",
        "// reports/minecraft/components/item/*.json (RegistryComponentsReport),",
        "// flattened into data/vanilla/26.2/item_components.tsv.",
        "// Regenerate with tools/gen_item_table.py --reports <reports dir>.",
        "//",
        "// `id` is the minecraft:item registry index, i.e. the varint a 26.2 client",
        "// reads in an ItemStack. Max stack size and durability come from the",
        "// MAX_STACK_SIZE / MAX_DAMAGE data components (the same values",
        "// Item.getDefaultMaxStackSize() and ItemStack.getMaxDamage() return);",
        "// armour points are the item's minecraft:armor attribute modifiers.",
        "#pragma once",
        "",
        "#include <cstdint>",
        "",
        "namespace mc::world {",
        "",
        "// ItemFlags bit values (uint8_t flags column).",
        "constexpr uint8_t kItemIsBlock = 1;",
        "constexpr uint8_t kItemIsFood = 2;",
        "constexpr uint8_t kItemIsDamageable = 4;",
        "constexpr uint8_t kItemHasTool = 8;",
        "",
        "struct GeneratedItem {",
        "  const char* name;",
        "  int32_t id;",
        "  uint16_t max_stack_size;",
        "  uint16_t max_damage;",
        "  uint8_t armor;",
        "  uint8_t nutrition;",
        "  uint8_t flags;",
        "};",
        "",
        "// clang-format off",
        "inline constexpr GeneratedItem kItems[] = {",
    ]
    for iid, name, stack, damage, armor, nutrition, flags in rows:
        lines.append(f'    {{"{name}", {iid}, {stack}, {damage}, {armor}, {nutrition}, {flags}}},')
    lines += [
        "};",
        f"inline constexpr int kItemCount = {len(rows)};",
        "// clang-format on",
        "",
        "} // namespace mc::world",
        "",
    ]
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--reports", type=pathlib.Path,
                        help="vanilla data generator reports directory")
    parser.add_argument("--tsv", type=pathlib.Path,
                        default=pathlib.Path("data/vanilla/26.2/item_components.tsv"),
                        help="flattened extraction (written in --reports mode)")
    parser.add_argument("--header", type=pathlib.Path,
                        default=pathlib.Path("src/world/item_registry.h"),
                        help="generated header")
    args = parser.parse_args()

    if args.reports:
        rows = rows_from_reports(args.reports)
    else:
        rows = rows_from_tsv(args.tsv)
    validate(rows)

    if args.reports:
        args.tsv.parent.mkdir(parents=True, exist_ok=True)
        args.tsv.write_text("\n".join([_TSV_HEADER] +
                                     ["\t".join(str(v) for v in row) for row in rows]) + "\n")
        print(f"wrote {args.tsv} ({len(rows)} items)")

    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(render_header(rows))

    blocks = sum(1 for r in rows if r[6] & FLAG_BLOCK)
    foods = sum(1 for r in rows if r[6] & FLAG_FOOD)
    damageable = sum(1 for r in rows if r[6] & FLAG_DAMAGEABLE)
    tools = sum(1 for r in rows if r[6] & FLAG_TOOL)
    print(f"wrote {args.header} ({len(rows)} items: {blocks} block, {foods} food, "
          f"{damageable} damageable, {tools} with a tool component)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
