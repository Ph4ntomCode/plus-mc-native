#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates the worldgen feature/carver/structure registry headers.

The generator's noise, biome and surface stages reproduce a vanilla dump on
their own; the stages *after* them are registry-driven in vanilla. This tool is
the reading half of those registries: it walks the 26.2 data pack's own
`worldgen/**/*.json` and emits three headers —

  * `worldgen_feature_table.h` — the 226 configured features (their `type` and,
    for the kinds the stage applies, the parsed config), the 262 placed features
    with their flattened placement modifiers, and every biome's own decoration
    lists;
  * `worldgen_carver_table.h` — the configured carvers, and each biome's own
    `carvers` list;
  * `worldgen_structure_table.h` — the structures, and the structure sets with
    their weighted members.

Every id is a bare `"minecraft:..."` literal and every table is sorted by name,
so the runtime lookups are binary searches and a generated header is diffable.

Usage:
    gen_worldgen_registry_table.py [--pack DIR] [--feature-header FILE]
        [--carver-header FILE] [--structure-header FILE]
"""

import argparse
import json
import pathlib
import sys

_PACK = "data/vanilla/26.2/data/minecraft/worldgen"
_U32_MAX = 4294967295


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


def ids_of(base, suffix=".json"):
    """(id, path) for every JSON under a registry directory, sorted by id."""
    out = []
    for path in base.rglob(f"*{suffix}"):
        rel = path.relative_to(base)
        out.append(("minecraft:" + "/".join(rel.with_suffix("").parts), path))
    out.sort()
    return out


def cstr(text):
    return '"' + str(text).replace("\\", "\\\\").replace('"', '\\"') + '"'


def state_of(spec):
    """A block spec (`{"Name": ..., "Properties": {...}}`) as a WgState row."""
    name = spec.get("Name", "minecraft:air")
    props = spec.get("Properties") or {}
    text = ",".join(f"{k}={props[k]}" for k in sorted(props))
    return (name, text)


def parse_anchor(value):
    """A `VerticalAnchor` as (kind, value): 0 absolute, 1 above_bottom, 2 below_top."""
    if "absolute" in value:
        return (0, int(value["absolute"]))
    if "above_bottom" in value:
        return (1, int(value["above_bottom"]))
    if "below_top" in value:
        return (2, int(value["below_top"]))
    return (0, 0)


# --- block tags, resolved for `tag_match` predicates ------------------------

class BlockTags:
    """The pack's block tags, resolved transitively to concrete block names."""

    def __init__(self, minecraft_dir):
        self._values = {}
        base = minecraft_dir / "tags" / "block"
        for name, path in ids_of(base):
            self._values[name] = load(path).get("values", [])

    def resolve(self, tag):
        seen = set()
        out = []

        def walk(entry):
            if isinstance(entry, str):
                out.append(entry)
                return
            name = entry.get("id")
            if name is None:
                return
            if entry.get("required") is False and name not in self._values:
                return
            walk_tag(name)

        def walk_tag(name):
            if name in seen:
                return
            seen.add(name)
            for entry in self._values.get(name, []):
                walk(entry)

        walk_tag(tag)
        return sorted(set(out))


def property_suffix(props):
    if not props:
        return ""
    return ",".join(f"{k}={props[k]}" for k in sorted(props))


# --- configured features ----------------------------------------------------

_KIND_BY_TYPE = {
    "minecraft:ore": "kOre",
    "minecraft:simple_block": "kSimpleBlock",
    "minecraft:block_pile": "kBlockPile",
    "minecraft:disk": "kDisk",
    "minecraft:spring_feature": "kSpring",
    "minecraft:random_selector": "kRandomSelector",
}


def simple_state_of(config):
    """The state of a `simple_state_provider`, else None (an unparsed kind)."""
    provider = config.get("to_place") if isinstance(config, dict) else None
    if not isinstance(provider, dict):
        provider = config if isinstance(config, dict) else None
    if not isinstance(provider, dict) or provider.get("type") != "minecraft:simple_state_provider":
        return None
    return state_of(provider.get("state", {}))


def _simple_provider_state(provider):
    """The state a `BlockStateProvider` names, when it is a plain simple one
    (a rule-based provider is represented by its fallback)."""
    if not isinstance(provider, dict):
        return None
    if provider.get("type") == "minecraft:rule_based_state_provider":
        return _simple_provider_state(provider.get("fallback"))
    if provider.get("type") != "minecraft:simple_state_provider":
        return None
    return state_of(provider.get("state", {}))


def block_pile_state_of(config):
    if not isinstance(config, dict):
        return None
    return _simple_provider_state(config.get("state_provider"))


def disk_config_of(config):
    if not isinstance(config, dict):
        return None
    state = _simple_provider_state(config.get("state_provider"))
    if state is None:
        return None
    radius = config.get("radius", {})
    if isinstance(radius, dict) and radius.get("type") == "minecraft:uniform":
        radius_value = int(radius.get("max_inclusive", 0))
    elif isinstance(radius, int):
        radius_value = radius
    else:
        radius_value = 0
    half_height = config.get("half_height", 0)
    return (state, int(radius_value), int(half_height))


def ore_config_of(config):
    targets = []
    for target in config.get("targets", []):
        predicate = target.get("target", {})
        ptype = predicate.get("predicate_type")
        if ptype == "minecraft:tag_match":
            ref = ""  # filled by the caller, which knows the tag resolver
        elif ptype == "minecraft:block_match":
            ref = ""
        else:
            ref = ""
        targets.append({
            "state": state_of(target.get("state", {})),
            "predicate": "kBlocks",
            "ref": ref,
            "tag": predicate.get("tag"),
        })
    return {
        "size": int(config.get("size", 0)),
        "discard": float(config.get("discard_chance_on_air_exposure", 0.0)),
        "targets": targets,
    }


def collect_configured(pack):
    """The configured-feature rows plus the per-kind config tables.

    Returns (rows, ore_targets, ore_configs, simple_configs, pile_configs,
    disk_configs), where each row is (name, type, kind, config_index).
    """
    base = pack / "configured_feature"
    rows = []
    ore_targets = []
    ore_configs = []
    simple_configs = []
    pile_configs = []
    disk_configs = []
    for name, path in ids_of(base):
        doc = load(path)
        ftype = doc.get("type", "")
        kind = _KIND_BY_TYPE.get(ftype, "kOther")
        config = doc.get("config", {})
        index = _U32_MAX
        if kind == "kOre":
            parsed = ore_config_of(config)
            index = len(ore_configs)
            target_offset = len(ore_targets)
            for target in parsed["targets"]:
                ore_targets.append({
                    "state": target["state"],
                    "predicate": target["predicate"],
                    "ref": target["ref"],
                    "tag": target["tag"],
                })
            ore_configs.append({
                "size": parsed["size"],
                "discard": parsed["discard"],
                "offset": target_offset,
                "count": len(parsed["targets"]),
            })
        elif kind == "kSimpleBlock":
            state = simple_state_of(config)
            if state is not None:
                index = len(simple_configs)
                simple_configs.append(state)
        elif kind == "kBlockPile":
            state = block_pile_state_of(config)
            if state is not None:
                index = len(pile_configs)
                pile_configs.append(state)
        elif kind == "kDisk":
            disk = disk_config_of(config)
            if disk is not None:
                index = len(disk_configs)
                disk_configs.append(disk)
        rows.append((name, ftype, kind, index))
    return rows, ore_targets, ore_configs, simple_configs, pile_configs, disk_configs


# --- placements -------------------------------------------------------------

def _int_provider(value):
    """An `IntProvider` reduced to its upper bound (the value a spread uses)."""
    if isinstance(value, int):
        return value
    if isinstance(value, dict):
        if "max_inclusive" in value:
            return int(value["max_inclusive"])
        if "max" in value:
            return int(value["max"])
        if isinstance(value.get("value"), int):
            return int(value["value"])
    return 0


def placement_of(modifier):
    """A `PlacementModifier` as (kind, [i0..i5]); unknown kinds become kOther."""
    mtype = modifier.get("type", "")
    if mtype == "minecraft:count":
        count = modifier.get("count", 0)
        if isinstance(count, int):
            return ("kCount", [count, count, 0, 0, 0, 0])
        if isinstance(count, dict):
            if "min_inclusive" in count and "max_inclusive" in count:
                return ("kCount", [int(count["min_inclusive"]), int(count["max_inclusive"]),
                                   0, 0, 0, 0])
            if count.get("type") == "minecraft:weighted_list":
                data = [int(entry.get("data", 0)) for entry in count.get("distribution", [])]
                if data:
                    return ("kCount", [min(data), max(data), 0, 0, 0, 0])
        return ("kOther", [0] * 6)
    if mtype == "minecraft:rarity_filter":
        return ("kRarityFilter", [int(modifier.get("chance", 0)), 0, 0, 0, 0, 0])
    if mtype == "minecraft:in_square":
        return ("kInSquare", [0] * 6)
    if mtype == "minecraft:height_range":
        height = modifier.get("height", {})
        htype = height.get("type")
        if htype == "minecraft:constant":
            kind, value = parse_anchor(height.get("value", {}))
            return ("kHeightRange", [0, kind, value, 0, 0, 0])
        if htype == "minecraft:trapezoid" or "min_inclusive" in height:
            code = 2 if htype == "minecraft:trapezoid" else 1
            lo_kind, lo = parse_anchor(height.get("min_inclusive", {}))
            hi_kind, hi = parse_anchor(height.get("max_inclusive", {}))
            plateau = int(height.get("plateau", 0)) if htype == "minecraft:trapezoid" else 0
            return ("kHeightRange", [code, lo_kind, lo, hi_kind, hi, plateau])
        return ("kOther", [0] * 6)
    if mtype == "minecraft:heightmap":
        # The engine's own `HeightmapType` values; the `_WG` forms reuse the
        # live map the generation stage settles on.
        ordinal = {"WORLD_SURFACE_WG": 4, "WORLD_SURFACE": 1, "OCEAN_FLOOR_WG": 3,
                   "OCEAN_FLOOR": 3, "MOTION_BLOCKING": 4,
                   "MOTION_BLOCKING_NO_LEAVES": 5}.get(modifier.get("heightmap"), 0)
        return ("kHeightmap", [ordinal, 0, 0, 0, 0, 0])
    if mtype == "minecraft:biome":
        return ("kBiome", [0] * 6)
    if mtype == "minecraft:random_offset":
        return ("kRandomOffset", [_int_provider(modifier.get("xz_spread", 0)),
                                  _int_provider(modifier.get("y_spread", 0)), 0, 0, 0, 0])
    return ("kOther", [0] * 6)


def collect_placed(pack):
    base = pack / "placed_feature"
    rows = []
    placements = []
    for name, path in ids_of(base):
        doc = load(path)
        feature = doc.get("feature")
        target = feature if isinstance(feature, str) else name
        offset = len(placements)
        for modifier in doc.get("placement", []):
            kind, params = placement_of(modifier)
            placements.append((kind, params))
        rows.append((name, target, offset, len(doc.get("placement", []))))
    return rows, placements


def collect_biome_features(pack):
    base = pack / "biome"
    entries = []
    biomes = []
    for name, path in ids_of(base):
        features = load(path).get("features", [])
        offset = len(entries)
        count = 0
        for step, step_list in enumerate(features):
            for feature in step_list:
                entries.append((step, feature))
                count += 1
        biomes.append((name, offset, count))
    return entries, biomes


def collect_carvers(pack):
    base = pack / "configured_carver"
    return [(name, load(path).get("type", "")) for name, path in ids_of(base)]


def collect_biome_carvers(pack):
    base = pack / "biome"
    rows = []
    for name, path in ids_of(base):
        carvers = load(path).get("carvers", [])
        if isinstance(carvers, str):
            carvers = [carvers]
        for carver in carvers:
            rows.append((name, carver))
    return rows


def collect_structures(pack):
    base = pack / "structure"
    return [(name, load(path).get("type", "")) for name, path in ids_of(base)]


def collect_structure_sets(pack):
    base = pack / "structure_set"
    sets = []
    entries = []
    for name, path in ids_of(base):
        doc = load(path)
        placement = doc.get("placement", {})
        offset = len(entries)
        members = doc.get("structures", [])
        for entry in members:
            entries.append((entry.get("structure", ""), int(entry.get("weight", 1))))
        sets.append((name, placement.get("type", ""), offset, len(members)))
    return sets, entries


# --- emit -------------------------------------------------------------------

def emit_feature_table(pack, tags):
    configured, ore_targets, ore_configs, simple_cfg, pile_cfg, disk_cfg = \
        collect_configured(pack)
    placed, placements = collect_placed(pack)
    biome_entries, biomes = collect_biome_features(pack)

    for target in ore_targets:
        if target["tag"] is not None:
            target["ref"] = "|".join(tags.resolve(target["tag"]))

    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// Generated by tools/gen_worldgen_registry_table.py — do not edit by hand.")
    out.append("//")
    out.append("// The overworld's feature registries, read from the 26.2 pack: "
               f"{len(configured)} configured")
    out.append(f"// features and {len(placed)} placed features, with the parsed configs of the")
    out.append("// kinds the runtime applies and each biome's own decoration lists.")
    out.append("// clang-format off")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("struct WgState {")
    out.append("  const char* name;")
    out.append('  const char* properties; // canonical sorted "k=v,k=v" (empty when none)')
    out.append("};")
    out.append("")
    out.append("enum class WgFeatureKind : uint8_t {")
    for kind in ("kOre", "kSimpleBlock", "kBlockPile", "kDisk", "kSpring",
                 "kRandomSelector", "kOther"):
        out.append(f"  {kind},")
    out.append("};")
    out.append("")
    out.append("struct WgConfiguredFeature {")
    out.append("  const char* name;")
    out.append("  const char* type;")
    out.append("  WgFeatureKind kind;")
    out.append("  uint32_t config; // index into the kind's own config table (or UINT32_MAX)")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgConfiguredFeature kWgConfiguredFeatures[{len(configured)}] = {{")
    for name, ftype, kind, index in configured:
        out.append(f"    {{{cstr(name)}, {cstr(ftype)}, WgFeatureKind::{kind}, {index}}},")
    out.append("};")
    out.append("")
    out.append("enum class WgPredicateKind : uint8_t { kAlways = 0, kBlocks = 2 };")
    out.append("struct WgOreTarget { WgState state; WgPredicateKind predicate; const char* ref; };")
    out.append(f"inline constexpr WgOreTarget kWgOreTargets[{len(ore_targets)}] = {{")
    for target in ore_targets:
        state = target["state"]
        out.append(f"    {{{{{cstr(state[0])}, {cstr(state[1])}}}, WgPredicateKind::{target['predicate']}, "
                   f"{cstr(target['ref'])}}},")
    out.append("};")
    out.append("struct WgOreConfig { uint32_t size; float discard_on_air; uint32_t target_offset; "
               "uint32_t target_count; };")
    out.append(f"inline constexpr WgOreConfig kWgOreConfigs[{len(ore_configs)}] = {{")
    for cfg in ore_configs:
        out.append(f"    {{{cfg['size']}, {cfg['discard']}f, {cfg['offset']}, {cfg['count']}}},")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgState kWgSimpleBlockConfigs[{len(simple_cfg)}] = {{")
    for name, props in simple_cfg:
        out.append(f"    {{{cstr(name)}, {cstr(props)}}},")
    out.append("};")
    out.append(f"inline constexpr WgState kWgBlockPileConfigs[{len(pile_cfg)}] = {{")
    for name, props in pile_cfg:
        out.append(f"    {{{cstr(name)}, {cstr(props)}}},")
    out.append("};")
    out.append("struct WgDiskConfig { WgState state; uint32_t radius; uint32_t half_height; };")
    out.append(f"inline constexpr WgDiskConfig kWgDiskConfigs[{len(disk_cfg)}] = {{")
    for (name, props), radius, half in disk_cfg:
        out.append(f"    {{{{{cstr(name)}, {cstr(props)}}}, {radius}, {half}}},")
    out.append("};")
    out.append("inline constexpr WgState kWgSpringConfigs[0] = {")
    out.append("};")
    out.append("")
    out.append("enum class WgPlacementKind : uint8_t {")
    for kind in ("kCount", "kRarityFilter", "kInSquare", "kHeightRange", "kHeightmap",
                 "kBiome", "kRandomOffset", "kOther"):
        out.append(f"  {kind},")
    out.append("};")
    out.append("")
    out.append("struct WgPlacement {")
    out.append("  WgPlacementKind kind;")
    out.append("  int32_t i0, i1, i2, i3, i4, i5;")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgPlacement kWgPlacements[{len(placements)}] = {{")
    for kind, params in placements:
        values = ", ".join(str(v) for v in params)
        out.append(f"    {{WgPlacementKind::{kind}, {values}}},")
    out.append("};")
    out.append("")
    out.append("struct WgPlacedFeature {")
    out.append("  const char* name;")
    out.append("  const char* feature; // the configured feature it places")
    out.append("  uint32_t placement_offset;")
    out.append("  uint32_t placement_count;")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgPlacedFeature kWgPlacedFeatures[{len(placed)}] = {{")
    for name, target, offset, count in placed:
        out.append(f"    {{{cstr(name)}, {cstr(target)}, {offset}, {count}}},")
    out.append("};")
    out.append("")
    out.append("// Each biome's decoration lists, flattened as (generation step, placed")
    out.append("// feature) pairs. `GenerationStep.Decoration` order is the pack's own array")
    out.append("// order (raw generation 0 .. top layer 10), which is also the order the")
    out.append("// runtime applies them.")
    out.append("struct WgBiomeFeatureEntry { uint32_t step; const char* placed_feature; };")
    out.append("struct WgBiomeFeatures { const char* biome; uint32_t offset; uint32_t count; };")
    out.append("")
    out.append(f"inline constexpr WgBiomeFeatureEntry kWgBiomeFeatureEntries[{len(biome_entries)}] = {{")
    for step, feature in biome_entries:
        out.append(f"    {{{step}, {cstr(feature)}}},")
    out.append("};")
    out.append(f"inline constexpr WgBiomeFeatures kWgBiomeFeatures[{len(biomes)}] = {{")
    for name, offset, count in biomes:
        out.append(f"    {{{cstr(name)}, {offset}, {count}}},")
    out.append("};")
    out.append("")
    out.append("}  // namespace mc::world")
    out.append("// clang-format on")
    return "\n".join(out) + "\n"


def emit_carver_table(pack):
    carvers = collect_carvers(pack)
    biome_carvers = collect_biome_carvers(pack)
    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// Generated by tools/gen_worldgen_registry_table.py — do not edit by hand.")
    out.append("//")
    out.append(f"// The pack's configured carvers ({len(carvers)}). The registry is carried so the")
    out.append("// generator can name them; the carving itself is not applied yet")
    out.append("// (docs/PHASE4.md).")
    out.append("// clang-format off")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("struct WgCarver { const char* name; const char* type; };")
    out.append("")
    out.append(f"inline constexpr WgCarver kWgCarvers[{len(carvers)}] = {{")
    for name, ctype in carvers:
        out.append(f"    {{{cstr(name)}, {cstr(ctype)}}},")
    out.append("};")
    out.append("")
    out.append("}  // namespace mc::world")
    out.append("// clang-format on")
    return "\n".join(out) + "\n"


def emit_structure_table(pack):
    structures = collect_structures(pack)
    sets, entries = collect_structure_sets(pack)
    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// Generated by tools/gen_worldgen_registry_table.py — do not edit by hand.")
    out.append("//")
    out.append(f"// The pack's structures ({len(structures)}) and structure sets ({len(sets)}). The")
    out.append("// registries are carried so the generator can name and select them; the")
    out.append("// pieces are not built yet (docs/PHASE4.md).")
    out.append("// clang-format off")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("struct WgStructure { const char* name; const char* type; };")
    out.append("struct WgStructureSetEntry { const char* structure; uint32_t weight; };")
    out.append("struct WgStructureSet {")
    out.append("  const char* name;")
    out.append("  const char* placement_type;")
    out.append("  uint32_t entry_offset;")
    out.append("  uint32_t entry_count;")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgStructure kWgStructures[{len(structures)}] = {{")
    for name, stype in structures:
        out.append(f"    {{{cstr(name)}, {cstr(stype)}}},")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgStructureSetEntry kWgStructureSetEntries[{len(entries)}] = {{")
    for structure, weight in entries:
        out.append(f"    {{{cstr(structure)}, {weight}}},")
    out.append("};")
    out.append(f"inline constexpr WgStructureSet kWgStructureSets[{len(sets)}] = {{")
    for name, ptype, offset, count in sets:
        out.append(f"    {{{cstr(name)}, {cstr(ptype)}, {offset}, {count}}},")
    out.append("};")
    out.append("")
    out.append("}  // namespace mc::world")
    out.append("// clang-format on")
    return "\n".join(out) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--pack", type=pathlib.Path, default=pathlib.Path(_PACK))
    parser.add_argument("--feature-header", type=pathlib.Path,
                        default=pathlib.Path("src/world/worldgen_feature_table.h"))
    parser.add_argument("--carver-header", type=pathlib.Path,
                        default=pathlib.Path("src/world/worldgen_carver_table.h"))
    parser.add_argument("--structure-header", type=pathlib.Path,
                        default=pathlib.Path("src/world/worldgen_structure_table.h"))
    args = parser.parse_args()
    if not args.pack.is_dir():
        print(f"no worldgen tree at {args.pack}", file=sys.stderr)
        return 1

    tags = BlockTags(args.pack.parent)
    args.feature_header.parent.mkdir(parents=True, exist_ok=True)
    args.feature_header.write_text(emit_feature_table(args.pack, tags))
    args.carver_header.write_text(emit_carver_table(args.pack))
    args.structure_header.write_text(emit_structure_table(args.pack))
    print(f"wrote {args.feature_header}")
    print(f"wrote {args.carver_header}")
    print(f"wrote {args.structure_header}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
