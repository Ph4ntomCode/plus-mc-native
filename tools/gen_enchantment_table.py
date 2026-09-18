#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates src/world/enchantment_table.h — the 26.2 minecraft:enchantment registry.

Sources, all of them data rather than code:

  data/minecraft/enchantment/*.json        the 43 enchantments: max_level,
                                           slots, supported_items,
                                           exclusive_set, and the
                                           `minecraft:damage_protection`
                                           entries with the
                                           `damage_source_properties` predicate
                                           that gates each one
  data/minecraft/enchantment/tags/*.json   `exclusive_set/*`, expanded to
                                           enchantment ids
  data/minecraft/tags/item/**/*.json       the `enchantable/*` tags behind
                                           supported_items, expanded to item
                                           registry ids
  clientconfig/registries/enchantment.txt  the wire order (`minecraft:enchantment`
                                           is a *datapack* registry, so unlike
                                           mob_effect there is no built-in
                                           registration order — the id in the
                                           `minecraft:enchantments` item
                                           component is this index)
  reports/registries.json                  the
                                           `minecraft:enchantment_effect_component_type`
                                           ids, so the generated `effects`
                                           bitmask can name which components an
                                           enchantment carries

The generator refuses to run if the json directory and the captured wire order
disagree, and refuses any effect component or requirement condition it does not
model — a silent skip there would read as a working enchantment that does
nothing.

Usage:
  tools/gen_enchantment_table.py \\
      --data data/vanilla/26.2/data \\
      --order data/vanilla/26.2/clientconfig/registries/enchantment.txt \\
      --items data/vanilla/26.2/item_components.tsv \\
      --reports build/_dl/boot/generated/reports
"""

import argparse
import json
import pathlib
import sys

_NS = "minecraft:"

# EquipmentSlotGroup -> the bitmask the generated header uses. The slot bits are
# the header's own order (mainhand, offhand, feet, legs, chest, head, body,
# saddle), not the protocol's.
_GROUPS = {
    "any": 0xFF,
    "mainhand": 1 << 0,
    "offhand": 1 << 1,
    "hand": (1 << 0) | (1 << 1),
    "feet": 1 << 2,
    "legs": 1 << 3,
    "chest": 1 << 4,
    "head": 1 << 5,
    "armor": (1 << 2) | (1 << 3) | (1 << 4) | (1 << 5),
    "body": 1 << 6,
    "saddle": 1 << 7,
}


def camel(name: str) -> str:
    return "".join(p.capitalize() for p in name.split(":", 1)[-1].split("_"))


def load_jsons(directory: pathlib.Path) -> dict:
    out = {}
    for path in sorted(directory.glob("*.json")):
        out[_NS + path.stem] = json.loads(path.read_text())
    return out


def load_tags(directory: pathlib.Path) -> dict:
    """{minecraft:enchantable/armor: parsed json} for a nested tag directory."""
    out = {}
    for path in sorted(directory.rglob("*.json")):
        rel = path.relative_to(directory).with_suffix("").as_posix()
        out[_NS + rel] = json.loads(path.read_text())
    return out


def expand_tag(tag: str, tags: dict, seen: set) -> list:
    """A tag's members with `#other_tag` references resolved, deduplicated in order."""
    if tag in seen:
        return []
    seen.add(tag)
    if tag not in tags:
        raise SystemExit(f"unknown tag {tag}")
    out = []
    for value in tags[tag]["values"]:
        if value.startswith("#"):
            out += expand_tag(value[1:], tags, seen)
        elif isinstance(value, dict):
            # A tag entry may carry `required: false` or an entry list.
            if "id" not in value:
                raise SystemExit(f"{tag}: unrecognized tag entry {value!r}")
            if value.get("required", True) is False:
                continue
            out.append(value["id"])
        else:
            out.append(value)
    # De-duplicate, keeping first-seen order.
    seen_values, unique = set(), []
    for v in out:
        if v not in seen_values:
            seen_values.add(v)
            unique.append(v)
    return unique


def resolve_holder_set(spec, tags: dict) -> list:
    """A `supported_items`/`exclusive_set` value: a tag, one element, or a list."""
    if spec is None:
        return []
    if isinstance(spec, list):
        out = []
        for item in spec:
            out += resolve_holder_set(item, tags)
        return out
    if spec.startswith("#"):
        return expand_tag(spec[1:], tags, set())
    return [spec]


def flatten_requirements(req: dict, out: dict, who: str) -> None:
    """Folds a requirement tree into the (required, excluded) damage-tag sets.

    Only the two conditions the vanilla data actually uses for
    `minecraft:damage_protection` are modelled: `damage_source_properties` (a
    list of `{id, expected}` damage-type tags) and `all_of` over them (Fire
    Protection wraps its single term in one). Anything else is refused.
    """
    condition = req["condition"]
    if condition == "minecraft:all_of":
        for term in req["terms"]:
            flatten_requirements(term, out, who)
        return
    if condition != "minecraft:damage_source_properties":
        raise SystemExit(f"{who}: unmodelled requirement condition {condition!r}")
    predicate = req["predicate"]
    extra = set(predicate) - {"tags"}
    if extra:
        raise SystemExit(f"{who}: unmodelled damage-source predicate keys {sorted(extra)}")
    for entry in predicate.get("tags", []):
        tag, expected = entry["id"], entry["expected"]
        (out["required"] if expected else out["excluded"]).add(tag)


def parse_protections(entries: list, who: str) -> list:
    out = []
    for entry in entries:
        effect = entry.get("effect", {})
        if effect.get("type") != "minecraft:add":
            raise SystemExit(f"{who}: unmodelled protection effect type "
                             f"{effect.get('type')!r}")
        value = effect.get("value", {})
        if value.get("type") != "minecraft:linear":
            raise SystemExit(f"{who}: unmodelled level-based value "
                             f"{value.get('type')!r}")
        tags = {"required": set(), "excluded": set()}
        if "requirements" in entry:
            flatten_requirements(entry["requirements"], tags, who)
        out.append((float(value["base"]), float(value["per_level_above_first"]),
                    tags["required"], tags["excluded"]))
    return out


def rows(enchantments: dict, order: list, item_tags: dict, enchant_tags: dict,
         item_ids: dict, component_ids: dict) -> list:
    if sorted(enchantments) != sorted(order):
        missing = sorted(set(enchantments) - set(order))
        extra = sorted(set(order) - set(enchantments))
        raise SystemExit(f"enchantment wire order disagrees with the data: "
                         f"missing={missing} extra={extra}")
    out = []
    for name in order:
        d = enchantments[name]
        slots = 0
        for group in d.get("slots", []):
            if group not in _GROUPS:
                raise SystemExit(f"{name}: unknown equipment slot group {group!r}")
            slots |= _GROUPS[group]
        components = 0
        for component in d.get("effects", {}):
            if component not in component_ids:
                raise SystemExit(f"{name}: unknown effect component {component!r}")
            components |= 1 << component_ids[component]
        items = []
        for item in resolve_holder_set(d.get("supported_items"), item_tags):
            if item not in item_ids:
                raise SystemExit(f"{name}: supported_items names unknown item {item!r}")
            items.append(item_ids[item])
        exclusive = []
        for other in resolve_holder_set(d.get("exclusive_set"), enchant_tags):
            if other not in order:
                raise SystemExit(f"{name}: exclusive_set names unknown enchantment "
                                 f"{other!r}")
            exclusive.append(order.index(other))
        out.append({
            "name": name,
            "slot_mask": slots,
            "components": components,
            "items": sorted(set(items)),
            "exclusive": sorted(set(exclusive)),
            "protections": parse_protections(
                d.get("effects", {}).get("minecraft:damage_protection", []), name),
            "max_level": int(d["max_level"]),
        })
    return out


def render(rows: list, component_ids: dict, damage_tag_bits: dict) -> str:
    protection_id = component_ids["minecraft:damage_protection"]
    lines = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "//",
        f"// The {len(rows)} 26.2 minecraft:enchantment entries, in wire order",
        "// (generated — do not hand-edit).",
        "//",
        "// minecraft:enchantment is a *datapack* registry, so the id is the index",
        "// the captured wire order (clientconfig/registries/enchantment.txt)",
        "// assigns; that index is what the `minecraft:enchantments` item component",
        "// carries on the wire.",
        "//",
        "// `effects` is a bitmask over minecraft:enchantment_effect_component_type,",
        "// keyed by that registry's own protocol id (reports/registries.json), so",
        "// the bits line up with the component names rather than with a local",
        "// ordering. Exactly one of them is modelled:",
        f"//   kEffectComponentDamageProtection (bit {protection_id}): the",
        "//     minecraft:damage_protection entries this header carries.",
        "// The other 30 components (minecraft:attributes, minecraft:damage,",
        "// minecraft:post_attack, ...) are recorded so the bits can be *tested* —",
        "// see docs/PHASE3.md for what that means for each enchantment.",
        "//",
        "// A `minecraft:damage_protection` entry is a `minecraft:linear` value",
        "// (base + per_level_above_first * (level - 1)) gated by a",
        "// `damage_source_properties` damage-type tag predicate. required_tags must",
        "// all be set on the damage type and excluded_tags must all be clear, which",
        "// is how Protection covers everything while Blast Protection covers only",
        "// minecraft:is_explosion.",
        "//",
        "// Regenerate with tools/gen_enchantment_table.py.",
        "#pragma once",
        "",
        "#include <cstdint>",
        "",
        "#include \"world/damage_table.h\"",
        "",
        "namespace mc::world {",
        "",
        "// EquipmentSlotGroup, as a bit per equipment slot. The mask exists only to",
        "// answer Enchantment.matchingSlot / EquipmentSlotGroup.test: which slots an",
        "// enchantment's effects apply in.",
        "constexpr uint8_t kEnchantSlotMainhand = 1 << 0;",
        "constexpr uint8_t kEnchantSlotOffhand = 1 << 1;",
        "constexpr uint8_t kEnchantSlotFeet = 1 << 2;",
        "constexpr uint8_t kEnchantSlotLegs = 1 << 3;",
        "constexpr uint8_t kEnchantSlotChest = 1 << 4;",
        "constexpr uint8_t kEnchantSlotHead = 1 << 5;",
        "constexpr uint8_t kEnchantSlotBody = 1 << 6;",
        "constexpr uint8_t kEnchantSlotSaddle = 1 << 7;",
        "constexpr uint8_t kEnchantSlotHand = kEnchantSlotMainhand | kEnchantSlotOffhand;",
        "constexpr uint8_t kEnchantSlotArmor = kEnchantSlotFeet | kEnchantSlotLegs |",
        "                                          kEnchantSlotChest | kEnchantSlotHead;",
        "constexpr uint8_t kEnchantSlotAny = 0xFF;",
        "",
        "// The one enchantment effect component this server models.",
        f"constexpr int kEffectComponentDamageProtection = {protection_id};",
        "",
        "struct GeneratedProtection {",
        "  float base;                    // LevelBasedValue.linear base",
        "  float per_level_above_first;   // ...and its per_level_above_first",
        "  uint64_t required_tags;        // every kDamageTag* bit must be set",
        "  uint64_t excluded_tags;        // ...and every one here must be clear",
        "};",
        "",
        "struct GeneratedEnchantment {",
        "  const char* name;              // minecraft:protection",
        "  uint8_t max_level;             // Enchantment.getMaxLevel",
        "  uint8_t slots;                 // kEnchantSlot* mask",
        "  uint32_t effects;              // bit per effect component protocol id",
        "  const GeneratedProtection* protections;",
        "  int protection_count;",
        "  const uint32_t* items;         // supported_items, as item registry ids",
        "  int item_count;",
        "  const uint32_t* exclusive_set; // exclusive_set, as enchantment ids",
        "  int exclusive_count;",
        "};",
        "",
    ]
    for r in rows:
        symbol = "k" + camel(r["name"])
        if r["protections"]:
            lines.append("// clang-format off")
            lines.append(f"inline constexpr GeneratedProtection {symbol}Protections[] = {{")
            for base, per, req, exc in r["protections"]:
                def bits(tags):
                    value = 0
                    for tag in sorted(tags):
                        if tag not in damage_tag_bits:
                            raise SystemExit(f"{r['name']}: unknown damage tag {tag!r}")
                        value |= 1 << damage_tag_bits[tag]
                    return f"0x{value:016x}ull"
                def flit(value: float) -> str:
                    # `2f` is not a float literal (it reads as a bad integer
                    # suffix), so keep a decimal point on whole numbers.
                    text = f"{value:.7g}"
                    if "." not in text and "e" not in text and "E" not in text:
                        text += ".0"
                    return text + "f"

                lines.append(f"    {{{flit(base)}, {flit(per)}, {bits(req)}, {bits(exc)}}},")
            lines.append("};")
            lines.append("// clang-format on")
        if r["items"]:
            lines.append("// clang-format off")
            lines.append(f"inline constexpr uint32_t {symbol}Items[] = {{")
            for i in range(0, len(r["items"]), 12):
                lines.append("    " + " ".join(f"{v}," for v in r["items"][i:i + 12]))
            lines.append("};")
            lines.append("// clang-format on")
        if r["exclusive"]:
            lines.append("// clang-format off")
            lines.append(f"inline constexpr uint32_t {symbol}Exclusive[] = {{"
                         + " ".join(f"{v}," for v in r["exclusive"]) + "};")
            lines.append("// clang-format on")
    lines += [
        "",
        "// clang-format off",
        "// The table index is the wire id.",
        "inline constexpr GeneratedEnchantment kEnchantments[] = {",
    ]
    for r in rows:
        symbol = "k" + camel(r["name"])
        prot = (f"{symbol}Protections, {len(r['protections'])}"
                if r["protections"] else "nullptr, 0")
        items = f"{symbol}Items, {len(r['items'])}" if r["items"] else "nullptr, 0"
        exc = (f"{symbol}Exclusive, {len(r['exclusive'])}"
               if r["exclusive"] else "nullptr, 0")
        lines.append(f'    {{"{r["name"]}", {r["max_level"]}, {r["slot_mask"]}, '
                     f'0x{r["components"]:08x}u, {prot}, {items}, {exc}}},')
    lines += [
        "};",
        f"inline constexpr int kEnchantmentCount = {len(rows)};",
        "// clang-format on",
        "",
        "} // namespace mc::world",
        "",
    ]
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--data", type=pathlib.Path,
                        default=pathlib.Path("data/vanilla/26.2/data"))
    parser.add_argument("--order", type=pathlib.Path,
                        default=pathlib.Path(
                            "data/vanilla/26.2/clientconfig/registries/enchantment.txt"))
    parser.add_argument("--items", type=pathlib.Path,
                        default=pathlib.Path("data/vanilla/26.2/item_components.tsv"))
    parser.add_argument("--reports", type=pathlib.Path,
                        default=pathlib.Path("build/_dl/boot/generated/reports"))
    parser.add_argument("--header", type=pathlib.Path,
                        default=pathlib.Path("src/world/enchantment_table.h"))
    args = parser.parse_args()

    mc = args.data / "minecraft"
    enchantments = load_jsons(mc / "enchantment")
    order = [line.strip() for line in args.order.read_text().splitlines() if line.strip()]
    item_tags = load_tags(mc / "tags" / "item")
    enchant_tags = load_tags(mc / "tags" / "enchantment")

    item_ids = {}
    for line in args.items.read_text().splitlines():
        if line.startswith("#") or line.startswith("id\t"):
            continue
        parts = line.split("\t")
        if len(parts) > 1 and parts[0].isdigit():
            item_ids[parts[1]] = int(parts[0])
    if not item_ids:
        raise SystemExit(f"{args.items}: no item ids found")

    components = json.loads((args.reports / "registries.json").read_text())[
        "minecraft:enchantment_effect_component_type"]["entries"]
    component_ids = {name: entry["protocol_id"] for name, entry in components.items()}

    # The damage-tag bit numbering must be the one damage_table.h uses, which is
    # the sorted tag-name order (gen_damage_table.py).
    damage_tags = sorted(_NS + p.stem for p in (mc / "tags" / "damage_type").glob("*.json"))
    damage_tag_bits = {tag: i for i, tag in enumerate(damage_tags)}

    rows_out = rows(enchantments, order, item_tags, enchant_tags, item_ids, component_ids)
    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(render(rows_out, component_ids, damage_tag_bits))
    protections = sum(len(r["protections"]) for r in rows_out)
    print(f"wrote {args.header} ({len(rows_out)} enchantments, "
          f"{protections} protection entries)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
