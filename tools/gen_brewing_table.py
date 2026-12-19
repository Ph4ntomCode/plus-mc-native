#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the brewing header from local compatibility metadata."""

import argparse
import pathlib
import re
import sys

_NS = "minecraft:"

_TSV_HEADER = "kind\ta\tb\tc"
_KIND_CONTAINER = "container"
_KIND_CONTAINER_MIX = "container_mix"
_KIND_POTION_MIX = "potion_mix"
_KIND_FUEL = "fuel"

def load_item_ids(header_path: pathlib.Path) -> dict:
    """{name: item id} from the generated item table's kItems[] array."""
    text = header_path.read_text()
    body = text.split("kItems[]", 1)[1].split("};", 1)[0]
    pairs = re.findall(r'\{"([^"]+)", (\d+),', body)
    if not pairs:
        raise SystemExit(f"{header_path}: no kItems[] entries found")
    return {name: int(i) for name, i in pairs}


def load_potion_ids_tsv(path: pathlib.Path) -> dict:
    """{name: potion id} from the local potions TSV."""
    ids = {}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#") or line == "name\tid\teffect\tduration\tamplifier":
            continue
        name, ident = line.split("\t")[:2]
        ids[name] = int(ident)
    if not ids:
        raise SystemExit(f"{path}: no potions found")
    return ids


def read_tsv(path: pathlib.Path) -> list:
    rows = []
    for line in path.read_text().splitlines():
        if not line or line.startswith("#") or line == _TSV_HEADER:
            continue
        parts = line.split("\t")
        if len(parts) != 4:
            raise SystemExit(f"{path}: expected four columns, got {line!r}")
        if parts[0] not in (_KIND_CONTAINER, _KIND_CONTAINER_MIX, _KIND_POTION_MIX,
                            _KIND_FUEL):
            raise SystemExit(f"{path}: unknown kind {parts[0]!r}")
        rows.append(tuple(parts))
    if not rows:
        raise SystemExit(f"{path}: no rows")
    return rows


def render(rows: list, item_ids: dict, potion_ids: dict) -> str:
    def item(name):
        if name not in item_ids:
            raise SystemExit(f"item {name} is not in the item table")
        return item_ids[name]

    def potion(name):
        if name not in potion_ids:
            raise SystemExit(f"potion {name} is not in the potion table")
        return potion_ids[name]

    containers = [a for kind, a, _b, _c in rows if kind == _KIND_CONTAINER]
    container_mixes = [(a, b, c) for kind, a, b, c in rows if kind == _KIND_CONTAINER_MIX]
    potion_mixes = [(a, b, c) for kind, a, b, c in rows if kind == _KIND_POTION_MIX]
    fuels = [a for kind, a, _b, _c in rows if kind == _KIND_FUEL]
    if not containers or not potion_mixes or not fuels:
        raise SystemExit("the brewing table is missing a required row kind")

    lines = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "//",
        f"// The 26.2 brewing table ({len(containers)} containers, {len(container_mixes)} item mixes,",
        f"// {len(potion_mixes)} potion mixes, {len(fuels)} fuel — generated, do not hand-edit).",
        "//",
        "// The local brewing TSV supplies the mix and fuel rows. Ids are registry ids",
        "// (world/item_registry.h and world/potion_table.h), because they are what a",
        "// stack and a potion_contents component carry at runtime.",
        "//",
        "// Order is registration order and therefore lookup order. `Builder.addStartMix`",
        "// contributes two entries — water plus the ingredient is mundane, awkward plus",
        "// it is the named potion — which is why water appears more than once as a",
        "// `from`. `mix` and `hasMix` take the *first* entry whose `from` and",
        "// `ingredient` both match, so the order is preserved verbatim.",
        "//",
        "// Regenerate with tools/gen_brewing_table.py.",
        "#pragma once",
        "",
        "#include <cstdint>",
        "",
        "namespace mc::world {",
        "",
        "// PotionBrewing.BREWING_TIME_SECONDS = 20, in ticks: the data slot the client",
        "// counts down from when a brew starts.",
        "inline constexpr int kBrewingTimeTicks = 400;",
        "// BrewingStandBlockEntity.FUEL_USES: the `Fuel` one unit of the fuel tag is",
        "// worth. One use is spent to start a brew, not per tick.",
        "inline constexpr int kBrewingFuelUses = 20;",
        "",
        "// PotionBrewing.hasMix: the item a mix may start from (the three potion",
        "// items, `Builder.addContainer`).",
        "inline constexpr int32_t kBrewingContainers[] = {",
    ]
    for name in containers:
        lines.append(f"    {item(name)},  // {name}")
    lines += [
        "};",
        f"inline constexpr int kBrewingContainerCount = {len(containers)};",
        "",
        "// The `minecraft:brewing_fuel` tag, expanded (FuelSlot.mayPlaceItem).",
        "inline constexpr int32_t kBrewingFuels[] = {",
    ]
    for name in fuels:
        lines.append(f"    {item(name)},  // {name}")
    lines += [
        "};",
        f"inline constexpr int kBrewingFuelCount = {len(fuels)};",
        "",
        "// PotionBrewing.hasContainerMix / Mix<Item>: changing the container rather",
        "// than the potion — `source` is the item, the potion it holds is untouched.",
        "struct GeneratedContainerMix {",
        "  int32_t from;",
        "  int32_t ingredient;",
        "  int32_t to;",
        "};",
        "",
        "inline constexpr GeneratedContainerMix kBrewingContainerMixes[] = {",
    ]
    for a, b, c in container_mixes:
        lines.append(f"    {{{item(a)}, {item(b)}, {item(c)}}},  // {_short(a)} + {_short(b)}"
                     f" -> {_short(c)}")
    lines += [
        "};",
        f"inline constexpr int kBrewingContainerMixCount = {len(container_mixes)};",
        "",
        "// PotionBrewing.hasPotionMix / Mix<Potion>: changing the potion, in the",
        "// container the stack already is.",
        "struct GeneratedPotionMix {",
        "  int32_t from;",
        "  int32_t ingredient;",
        "  int32_t to;",
        "};",
        "",
        "inline constexpr GeneratedPotionMix kBrewingPotionMixes[] = {",
    ]
    for a, b, c in potion_mixes:
        lines.append(f"    {{{potion(a)}, {item(b)}, {potion(c)}}},  // {_short(a)} + {_short(b)}"
                     f" -> {_short(c)}")
    lines += [
        "};",
        f"inline constexpr int kBrewingPotionMixCount = {len(potion_mixes)};",
        "",
        "} // namespace mc::world",
        "",
    ]
    return "\n".join(lines)


def _short(name: str) -> str:
    return name[len(_NS):] if name.startswith(_NS) else name


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--item-header", type=pathlib.Path,
                        default=pathlib.Path("src/world/item_registry.h"))
    parser.add_argument("--tsv", type=pathlib.Path,
                        default=pathlib.Path("data/vanilla/26.2/brewing.tsv"),
                        help="compatibility metadata")
    parser.add_argument("--potions", type=pathlib.Path,
                        default=pathlib.Path("data/vanilla/26.2/potions.tsv"),
                        help="local potion ID compatibility table")
    parser.add_argument("--header", type=pathlib.Path,
                        default=pathlib.Path("src/world/brewing_table.h"))
    args = parser.parse_args()

    rows = read_tsv(args.tsv)
    potion_ids = load_potion_ids_tsv(args.potions)

    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(render(rows, load_item_ids(args.item_header), potion_ids))
    print(f"wrote {args.header} ({len(rows)} rows)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
