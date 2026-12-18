#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the potion header from local compatibility metadata."""

import argparse
import pathlib
import sys

_TSV_HEADER = "name\tid\teffect\tduration\tamplifier"

def read_tsv(path: pathlib.Path) -> list:
    rows, names = [], {}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        if line == _TSV_HEADER:
            continue
        name, ident, effect, duration, amplifier = line.split("\t")
        if name not in names:
            names[name] = {"name": name, "id": int(ident), "effects": []}
        row = names[name]
        if row["id"] != int(ident):
            raise SystemExit(f"{path}: {name} is listed with two ids")
        if effect == "-":
            continue
        row["effects"].append((int(effect), int(duration), int(amplifier)))
    rows = sorted(names.values(), key=lambda r: r["id"])
    for index, row in enumerate(rows):
        if row["id"] != index:
            raise SystemExit(f"{path}: potion ids are not dense at {row['name']}")
    return rows


def render(rows: list) -> str:
    effects = sum(len(row["effects"]) for row in rows)
    lines = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "//",
        f"// The {len(rows)} 26.2 minecraft:potion entries and their {effects} effects, in",
        "// registry-id order (generated — do not hand-edit).",
        "//",
        "// minecraft:potion is a registry whose ids are synchronized to the client",
        "// (`Potion.STREAM_CODEC` is ByteBufCodecs.holderRegistry, which writes the",
        "// raw registry id), so a potion_contents component's `potion` field is the",
        "// protocol_id the data generator's registries.json assigns. The table",
        "// index *is* that id (the generator checks the ids are dense 0..N-1).",
        "//",
        "// The local potions TSV provides the effect id, duration in ticks and",
        "// amplifier for each potion. The ambient, visible and show_icon flags",
        "// are `MobEffectInstance`'s own constructor defaults (false/true/true) for",
        "// every potion in the vanilla registry, so they are not columns here.",
        "//",
        "// Regenerate with tools/gen_potion_table.py.",
        "#pragma once",
        "",
        "#include <cstdint>",
        "",
        "namespace mc::world {",
        "",
        "struct GeneratedPotionEffect {",
        "  int32_t effect;    // the minecraft:mob_effect registry id",
        "  int32_t duration;  // ticks",
        "  int32_t amplifier;",
        "};",
        "",
        "struct GeneratedPotion {",
        "  const char* name;  // \"minecraft:healing\"",
        "  int32_t id;",
        "  // The potion's effects in the order `Potion.getEffects()` returns them,",
        "  // which is the order a drink applies them.",
        "  int32_t first;",
        "  int32_t count;",
        "};",
        "",
        "// clang-format off",
        "inline constexpr GeneratedPotion kPotions[] = {",
    ]
    for row in rows:
        first = 0
        if row["effects"]:
            first = sum(len(r["effects"]) for r in rows if r["id"] < row["id"])
        lines.append(f'    {{"{row["name"]}", {row["id"]}, {first}, {len(row["effects"])}}},')
    lines += [
        "};",
        f"inline constexpr int kPotionCount = {len(rows)};",
        "",
        "inline constexpr GeneratedPotionEffect kPotionEffects[] = {",
    ]
    for row in rows:
        for effect, duration, amplifier in row["effects"]:
            lines.append(f"    {{{effect}, {duration}, {amplifier}}},  // {row['name']}")
    lines += [
        "};",
        f"inline constexpr int kPotionEffectCount = {effects};",
        "// clang-format on",
        "",
        "} // namespace mc::world",
        "",
    ]
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--tsv", type=pathlib.Path,
                        default=pathlib.Path("data/vanilla/26.2/potions.tsv"),
                        help="compatibility metadata")
    parser.add_argument("--header", type=pathlib.Path,
                        default=pathlib.Path("src/world/potion_table.h"))
    args = parser.parse_args()

    rows = read_tsv(args.tsv)

    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(render(rows))
    print(f"wrote {args.header} ({len(rows)} potions)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
