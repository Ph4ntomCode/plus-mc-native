#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the effect header from local compatibility metadata."""

import argparse
import pathlib
import sys

_TSV_HEADER = ("name\tid\tcategory\tcolor\tkind\tinstantaneous\tharm\t"
               "blend_in\tblend_out\tblend_out_advance")
_TSV_ATTR_HEADER = "effect\tattribute\tamount\toperation"


def read_tsv(path: pathlib.Path) -> list:
    rows, attrs = [], []
    mode = None
    for line in path.read_text().splitlines():
        line = line.rstrip("\n")
        if not line:
            continue
        if line.startswith("#"):
            mode = line.lstrip("#").strip()
            continue
        # The section headers are written unprefixed as well as commented, so a
        # line with no tab is a marker rather than a row.
        if "\t" not in line:
            mode = line.strip()
            continue
        parts = line.split("\t")
        if parts[0] in ("name", "effect"):
            continue  # the column headers, repeated here for readability
        if mode == "ATTRIBUTES":
            if len(parts) != 4:
                raise SystemExit(f"{path}: bad attribute row: {line!r}")
            attrs.append((parts[0], parts[1], float(parts[2]), parts[3]))
        else:
            if len(parts) != 10:
                raise SystemExit(f"{path}: bad effect row: {line!r}")
            rows.append({
                "name": parts[0],
                "id": int(parts[1]),
                "category": parts[2],
                "color": int(parts[3]),
                "kind": parts[4],
                "instantaneous": int(parts[5]),
                "harm": int(parts[6]),
                "blend": (int(parts[7]), int(parts[8]), int(parts[9])),
                "attributes": [],
            })
    for owner, attr, amount, op in attrs:
        for row in rows:
            if row["name"] == owner:
                row["attributes"].append((attr, amount, op))
                break
        else:
            raise SystemExit(f"{path}: attribute for unknown effect {owner}")
    if not rows:
        raise SystemExit(f"{path}: no effects")
    return rows


def render(rows: list) -> str:
    lines = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "//",
        f"// The {len(rows)} 26.2 minecraft:mob_effect entries, in protocol-id order",
        "// (generated — do not hand-edit).",
        "//",
        "// minecraft:mob_effect is a *built-in* registry, so the wire id in an",
        "// update_mob_effect / remove_mob_effect packet is the protocol_id the",
        "// data generator's registries.json assigns — which for this registry is",
        "// also the registration order (the generator checks that the ids are",
        "// dense 0..N-1). The table index *is* that id.",
        "//",
        "// The local effect TSV supplies particle colours, categories, attribute",
        "// modifiers and blend durations.",
        "//",
        "// `amount` on a modifier is *per level*: MobEffect.AttributeTemplate",
        "// .create multiplies it by (amplifier + 1) at runtime, which is why",
        "// Speed II is +40% and not +20%.",
        "//",
        "// Regenerate with tools/gen_effect_table.py.",
        "#pragma once",
        "",
        "#include <cstdint>",
        "",
        "namespace mc::world {",
        "",
        "// MobEffectCategory. The ordinal is vanilla's enum order.",
        "constexpr uint8_t kEffectCategoryBeneficial = 0;",
        "constexpr uint8_t kEffectCategoryHarmful = 1;",
        "constexpr uint8_t kEffectCategoryNeutral = 2;",
        "",
        "// The applyEffectTick subclass an effect is built from, i.e. what it does",
        "// on the ticks it fires. `plain` is MobEffect itself (a no-op that returns",
        "// true), which is what an effect with no server-visible behaviour ticks on.",
        "constexpr uint8_t kEffectPlain = 0;",
        "constexpr uint8_t kEffectRegeneration = 1;",
        "constexpr uint8_t kEffectPoison = 2;",
        "constexpr uint8_t kEffectWither = 3;",
        "constexpr uint8_t kEffectHunger = 4;",
        "constexpr uint8_t kEffectSaturation = 5;",
        "constexpr uint8_t kEffectInstantHealthOrHarm = 6;",
        "constexpr uint8_t kEffectAbsorption = 7;",
        "constexpr int kEffectKindCount = 8;",
        "",
        "// AttributeModifier.Operation, in vanilla's enum order.",
        "constexpr uint8_t kModifierAddValue = 0;",
        "constexpr uint8_t kModifierAddMultipliedBase = 1;",
        "constexpr uint8_t kModifierAddMultipliedTotal = 2;",
        "",
        "struct GeneratedEffectModifier {",
        "  const char* attribute;   // minecraft:movement_speed",
        "  float amount;            // per level: scaled by (amplifier + 1) at runtime",
        "  uint8_t operation;       // kModifier*",
        "};",
        "",
        "struct GeneratedMobEffect {",
        "  const char* name;                // minecraft:speed",
        "  uint8_t category;                // kEffectCategory*",
        "  uint8_t kind;                    // kEffect*",
        "  bool instantaneous;              // MobEffect.isInstantaneous()",
        "  bool harm;                      // HealOrHarmMobEffect's isHarm flag",
        "                                  // (instant_damage rather than _health)",
        "  uint8_t blend_in;                // MobEffect.getBlendInDurationTicks",
        "  uint8_t blend_out;               // ...setBlendDuration's out ticks",
        "  uint8_t blend_out_advance;       // ...and the advance, for Darkness",
        "  uint32_t color;                  // MobEffect.getColor (the client's tint)",
        "  const GeneratedEffectModifier* modifiers;",
        "  int modifier_count;",
        "};",
        "",
    ]
    if not any(r["attributes"] for r in rows):
        lines += [
            "inline constexpr GeneratedEffectModifier kEffectModifiersNone[] = {};",
            "",
        ]
    for r in rows:
        if not r["attributes"]:
            continue
        symbol = "k" + "".join(p.capitalize() for p in r["name"].split(":", 1)[1].split("_"))
        lines.append(f"// clang-format off")
        lines.append(f"inline constexpr GeneratedEffectModifier {symbol}Modifiers[] = {{")
        for attr, amount, op in r["attributes"]:
            # 0.0 reads as an int literal without a decimal point.
            text = f"{amount:.7g}"
            if "." not in text and "e" not in text and "E" not in text:
                text += ".0"
            lines.append(f'    {{"{attr}", {text}f, kModifier'
                         + "".join(p.capitalize() for p in op.split("_"))
                         + "},")
        lines.append("};")
        lines.append("// clang-format on")
    lines += [
        "",
        "// clang-format off",
        "// The table index is the protocol id.",
        "inline constexpr GeneratedMobEffect kMobEffects[] = {",
    ]
    kinds = {
        "plain": "kEffectPlain",
        "regeneration": "kEffectRegeneration",
        "poison": "kEffectPoison",
        "wither": "kEffectWither",
        "hunger": "kEffectHunger",
        "saturation": "kEffectSaturation",
        "instant_health_or_harm": "kEffectInstantHealthOrHarm",
        "absorption": "kEffectAbsorption",
    }
    for r in rows:
        if r["attributes"]:
            symbol = "k" + "".join(p.capitalize() for p in r["name"].split(":", 1)[1].split("_"))
            mods = f"{symbol}Modifiers"
            count = len(r["attributes"])
        else:
            mods, count = "nullptr", 0
        lines.append(
            f'    {{"{r["name"]}", {r["category"].replace("beneficial", "kEffectCategoryBeneficial").replace("harmful", "kEffectCategoryHarmful").replace("neutral", "kEffectCategoryNeutral")}, '
            f'{kinds[r["kind"]]}, {"true" if r["instantaneous"] else "false"}, '
            f'{"true" if r["harm"] else "false"}, '
            f'{r["blend"][0]}, {r["blend"][1]}, {r["blend"][2]}, 0x{r["color"]:08x}u, '
            f'{mods}, {count}}},')
    lines += [
        "};",
        f"inline constexpr int kMobEffectCount = {len(rows)};",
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
                        default=pathlib.Path("data/vanilla/26.2/mob_effects.tsv"),
                        help="compatibility metadata")
    parser.add_argument("--header", type=pathlib.Path,
                        default=pathlib.Path("src/world/effect_table.h"))
    args = parser.parse_args()

    rows = read_tsv(args.tsv)

    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(render(rows))
    print(f"wrote {args.header} ({len(rows)} effects)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
