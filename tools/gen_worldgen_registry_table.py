#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates the worldgen feature/carver/structure registry headers.

The generator's noise, biome and surface stages reproduce a vanilla dump on
their own; the stages *after* them are registry-driven in vanilla. This tool is
the reading half of those registries: it walks the 26.2 data pack's own
`worldgen/**/*.json` and emits three headers —

  * `worldgen_feature_table.h` — the 226 configured features plus the 16 inline
    definitions hoisted out of the selectors (their `type` and, for the kinds the
    stage applies, the parsed config), the 262 placed features with their
    flattened placement modifiers, and every biome's own decoration lists;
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

#-- - block tags, resolved for `tag_match` predicates -- -- -- -- -- -- -- -- -- -- -- --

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
                # A tag entry is written `#minecraft:name`; a plain entry is a
                # concrete block. This matters for `overworld_carver_replaceables`,
                # whose whole content is nested tags.
                if entry.startswith("#"):
                    walk_tag(entry[1:])
                else:
                    out.append(entry)
                return
            name = entry.get("id")
            if name is None:
                return
            if entry.get("required") is False and name.lstrip("#") not in self._values:
                return
            if name.startswith("#"):
                walk_tag(name[1:])
            else:
                out.append(name)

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


def name_list(value):
    """A `blocks`/`fluids` list serialised as a `|` list. The pack lets the
    field be a bare string for a single entry, which is *not* a list of
    characters."""
    if value is None:
        return ""
    if isinstance(value, str):
        return value
    return "|".join(str(entry) for entry in value)


def feature_ref(ref):
    """A selector child's feature reference. Inline placeholder objects
    (`{
  "feature" : "minecraft:x", "placement" : []}`) unwrap to the id; an inline
    configured-feature definition has no registry id and returns None."""
    if isinstance(ref, str):
        return ref
    if isinstance(ref, dict):
        inner = ref.get("feature")
        if isinstance(inner, str):
            return inner
    return None

# --- configured features ----------------------------------------------------

_KIND_BY_TYPE = {
    "minecraft:ore": "kOre",
    "minecraft:simple_block": "kSimpleBlock",
    "minecraft:block_pile": "kBlockPile",
    "minecraft:disk": "kDisk",
    "minecraft:spring_feature": "kSpring",
    "minecraft:random_selector": "kRandomSelector",
    "minecraft:simple_random_selector": "kSimpleRandomSelector",
    "minecraft:random_boolean_selector": "kRandomBooleanSelector",
    "minecraft:tree": "kTree",
    "minecraft:block_column": "kBlockColumn",
    "minecraft:scattered_ore": "kScatteredOre",
    "minecraft:monster_room": "kMonsterRoom",
    "minecraft:freeze_top_layer": "kFreezeTopLayer",
    "minecraft:seagrass": "kSeagrass",
    "minecraft:fallen_tree": "kFallenTree",
    "minecraft:vines": "kVines",
    "minecraft:multiface_growth": "kMultifaceGrowth",
    # The remaining kinds, each with a flat `extra_config_of` row.
    "minecraft:block_blob": "kBlockBlob",
    "minecraft:desert_well": "kDesertWell",
    "minecraft:glowstone_blob": "kGlowstoneBlob",
    "minecraft:blue_ice": "kBlueIce",
    "minecraft:bonus_chest": "kBonusChest",
    "minecraft:end_platform": "kEndPlatform",
    "minecraft:end_island": "kEndIsland",
    "minecraft:end_gateway": "kEndGateway",
    "minecraft:end_spike": "kEndSpike",
    "minecraft:chorus_plant": "kChorusPlant",
    "minecraft:kelp": "kKelp",
    "minecraft:sea_pickle": "kSeaPickle",
    "minecraft:basalt_pillar": "kBasaltPillar",
    "minecraft:basalt_columns": "kBasaltColumns",
    "minecraft:netherrack_replace_blobs": "kReplaceBlobs",
    "minecraft:delta_feature": "kDelta",
    "minecraft:nether_forest_vegetation": "kNetherForestVegetation",
    "minecraft:twisting_vines": "kTwistingVines",
    "minecraft:weeping_vines": "kWeepingVines",
    "minecraft:bamboo": "kBamboo",
    "minecraft:iceberg": "kIceberg",
    "minecraft:lake": "kLake",
    "minecraft:vegetation_patch": "kVegetationPatch",
    "minecraft:waterlogged_vegetation_patch": "kVegetationPatch",
    "minecraft:sculk_patch": "kSculkPatch",
    "minecraft:root_system": "kRootSystem",
    "minecraft:underwater_magma": "kUnderwaterMagma",
    "minecraft:speleothem": "kSpeleothem",
    "minecraft:speleothem_cluster": "kSpeleothemCluster",
    "minecraft:large_dripstone": "kLargeDripstone",
    "minecraft:huge_brown_mushroom": "kHugeMushroom",
    "minecraft:huge_red_mushroom": "kHugeMushroom",
    "minecraft:huge_fungus": "kHugeFungus",
    "minecraft:coral_tree": "kCoral",
    "minecraft:coral_claw": "kCoral",
    "minecraft:coral_mushroom": "kCoral",
    "minecraft:sequence": "kSequence",
    "minecraft:weighted_random_selector": "kWeightedSelector",
    "minecraft:spike": "kSpike",
    "minecraft:geode": "kGeode",
    "minecraft:void_start_platform": "kVoidStartPlatform",
}

# The kinds whose configs share the flat `extra_config_of` row. `fossil` is not
# among them: its placement is a structure template, and the template engine is
# the same piece the 34 carried structures need (docs/PHASE4.md); it stays
# `kOther` and is counted rather than silently dropped. Every other configured
# feature kind in the 26.2 pack is mapped above and applied by the runtime.
_EXTRA_KINDS = frozenset([
    "kBlockBlob", "kDesertWell", "kGlowstoneBlob", "kBlueIce", "kBonusChest",
    "kEndPlatform", "kEndIsland", "kEndGateway", "kEndSpike", "kChorusPlant",
    "kKelp", "kSeaPickle", "kBasaltPillar", "kBasaltColumns", "kReplaceBlobs",
    "kDelta", "kNetherForestVegetation", "kTwistingVines", "kWeepingVines",
    "kBamboo", "kIceberg", "kLake", "kVegetationPatch", "kSculkPatch",
    "kRootSystem", "kUnderwaterMagma", "kSpeleothem", "kSpeleothemCluster",
    "kLargeDripstone", "kHugeMushroom", "kHugeFungus", "kCoral", "kSequence",
    "kWeightedSelector", "kVoidStartPlatform", "kSpike", "kGeode",
])

# `Direction`'s own ordinal order (down, up, north, south, west, east), which is
# what a block column's `direction` resolves to.
_DIRECTION_KIND = {
    "down": 0,
    "up": 1,
    "north": 2,
    "south": 3,
    "west": 4,
    "east": 5,
}

# The `IntProvider` kinds the runtime samples. A provider outside this set (a
# trapezoid, a clamped one, ...) makes the whole config unparsed, and the
# runtime counts that as a kind it cannot apply rather than guessing.
_INT_PROVIDER_KIND = {
    "minecraft:constant": "kConstant",
    "minecraft:uniform": "kUniform",
    "minecraft:biased_to_bottom": "kBiasedToBottom",
    "minecraft:weighted_list": "kWeightedList",
}

# Trunk placers the runtime models. Anything else folds to straight (the height
# formula is shared), which the header names.
_TRUNK_KIND = {
    "minecraft:straight_trunk_placer": 0,
    "minecraft:fancy_trunk_placer": 1,
    "minecraft:dark_oak_trunk_placer": 2,
    "minecraft:mega_jungle_trunk_placer": 3,
    "minecraft:giant_trunk_placer": 4,
}

# Foliage placers the runtime models. Anything else folds to a blob.
_FOLIAGE_KIND = {
    "minecraft:blob_foliage_placer": 0,
    "minecraft:fancy_foliage_placer": 1,
    "minecraft:pine_foliage_placer": 2,
    "minecraft:spruce_foliage_placer": 3,
    "minecraft:acacia_foliage_placer": 4,
    "minecraft:dark_oak_foliage_placer": 5,
    "minecraft:jungle_foliage_placer": 6,
    "minecraft:cherry_foliage_placer": 7,
    "minecraft:bush_foliage_placer": 8,
    "minecraft:mega_pine_foliage_placer": 9,
    "minecraft:random_spread_foliage_placer": 0,
}


def _as_int(value, default=0):
    """An int or an `IntProvider` reduced to its upper bound."""
    if isinstance(value, bool):
        return default
    if isinstance(value, int):
        return value
    if isinstance(value, dict):
        for key in ("max_inclusive", "max", "value"):
            if isinstance(value.get(key), int):
                return value[key]
    return default


def tree_config_of(config):
    """A `tree` config's trunk/foliage providers and placers, flattened. The
    runtime's tree placer reads exactly these fields."""
    trunk = _simple_provider_state(config.get("trunk_provider"))
    foliage = _simple_provider_state(config.get("foliage_provider"))
    tp = config.get("trunk_placer", {}) or {
    }
    fp = config.get("foliage_placer", {}) or {}
    return {
      "trunk" : trunk,
      "foliage" : foliage,
      "trunk_kind" : _TRUNK_KIND.get(tp.get("type"), 0),
      "base_height" : _as_int(tp.get("base_height", tp.get("height", 4)), 4),
      "height_rand_a" : _as_int(tp.get("height_rand_a"), 0),
      "height_rand_b" : _as_int(tp.get("height_rand_b"), 0),
      "foliage_kind" : _FOLIAGE_KIND.get(fp.get("type"), 0),
      "radius" : _as_int(fp.get("radius"), 2),
      "foliage_height" : _as_int(fp.get("height"), 3),
      "offset" : _as_int(fp.get("offset"), 0),
    }

def _child_ref(ref, add_inline=None):
    """A selector child's `feature`: a placed-feature id, a configured-feature
    id, an inline `{"feature": <configured>, "placement": [...]}`, or an inline
    configured-feature definition. Returns (name, is_placed) or None when the
    reference cannot be named."""
    if isinstance(ref, dict):
        inner = ref.get("feature")
        if isinstance(inner, str):
            return (inner, False)
        if "type" in ref and add_inline is not None:
            name = add_inline(ref)
            if name is not None:
                return (name, False)
        return None
    if isinstance(ref, str):
        return (ref, True)  # resolved against the two registries by the caller
    return None


def selector_config_of(config, kind_code, add_inline=None):
    """A selector config -> (kind, children, default). Children are
    (feature, chance, is_placed); the boolean selector's two children share
    `chance` 0.5 and its kind code is 2 (0 random_selector,
    1 simple_random_selector, 2 random_boolean_selector)."""
    if kind_code == 2:
        true_ref = _child_ref(config.get("feature_true"), add_inline)
        false_ref = _child_ref(config.get("feature_false"), add_inline)
        children = []
        for ref in (true_ref, false_ref):
            if ref is not None:
                children.append((ref[0], 0.5, ref[1]))
        return (2, children, None)
    entries = config.get("features", []) or []
    children = []
    for entry in entries:
        if isinstance(entry, dict):
            ref = _child_ref(entry.get("feature"), add_inline)
            chance = float(entry["chance"]) if "chance" in entry else 1.0
        else:
            ref = _child_ref(entry, add_inline)
            chance = 1.0
        if ref is not None:
            children.append((ref[0], chance, ref[1]))
    default = _child_ref(config["default"], add_inline) if "default" in config else None
    return (kind_code, children, default)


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


def _block_predicate_names(pred, tags):
    """A `matching_block_tag`/`matching_blocks` predicate reduced to its `|`
    name list, or "" when the predicate is not a plain membership test."""
    if not isinstance(pred, dict):
        return ""
    ptype = pred.get("type")
    if ptype == "minecraft:matching_block_tag":
        return "|".join(sorted(tags.resolve(pred.get("tag", ""))))
    if ptype == "minecraft:matching_blocks":
        blocks = pred.get("blocks") or ([pred["block"]] if "block" in pred else [])
        return name_list(blocks)
    return ""


def multiface_config_of(config, tags):
    """A `multiface_growth` config: the growth block (whose default state is
    what placement starts from), the three face flags the valid-direction list
    is built from, the search range, the spreading chance, and the blocks the
    growth may sit against.

    `can_be_placed_on` is a `HolderSet<Block>`, so an entry may be a tag; the
    tag is resolved here and the result serialised as one `|` name list.
    """
    if not isinstance(config, dict):
        return None
    block = config.get("block")
    if not isinstance(block, str):
        return None
    entries = config.get("can_be_placed_on") or []
    if isinstance(entries, str):
        entries = [entries]
    names = []
    for entry in entries:
        if not isinstance(entry, str):
            continue
        if entry.startswith("#"):
            names.extend(tags.resolve(entry[1:]))
        else:
            names.append(entry)
    return {
        "state": (block, ""),
        "search_range": int(config.get("search_range", 10)),
        "can_place_on_floor": int(bool(config.get("can_place_on_floor", False))),
        "can_place_on_ceiling": int(bool(config.get("can_place_on_ceiling", False))),
        "can_place_on_wall": int(bool(config.get("can_place_on_wall", False))),
        "chance": float(config.get("chance_of_spreading", 0.5)),
        "can_be_placed_on": "|".join(sorted(set(names))),
    }


def disk_config_of(config, tags):
    if not isinstance(config, dict):
        return None
    state = _simple_provider_state(config.get("state_provider"))
    if state is None:
        return None
    radius = config.get("radius", {})
    if isinstance(radius, dict):
        radius_min = int(radius.get("min_inclusive", radius.get("value", 0)))
        radius_max = int(radius.get("max_inclusive", radius_min))
    elif isinstance(radius, int):
        radius_min = radius_max = radius
    else:
        radius_min = radius_max = 0
    half_height = int(config.get("half_height", 0))
    target = _block_predicate_names(config.get("target"), tags)
    return (state, radius_min, radius_max, half_height, target)


def spring_config_of(config, tags):
    """A `spring_feature` config: (state, valid-block name list, requires block
    below, rock count, hole count)."""
    state = state_of(config.get("state", {}))
    valid = config.get("valid_blocks", [])
    if isinstance(valid, str):
        names = sorted(tags.resolve(valid[1:])) if valid.startswith("#") else [valid]
    else:
        names = list(valid)
    return (state, "|".join(sorted(names)),
            int(bool(config.get("requires_block_below", True))),
            int(config.get("rock_count", 4)),
            int(config.get("hole_count", 1)))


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


class IntProviders:
    """A flat `IntProvider` table for a block column's layer heights: each row is
    (kind, lo, hi, offset, count), a weighted list's children are its own
    entries, and each entry names a provider index and a weight."""

    def __init__(self):
        self.rows = []
        self.entries = []

    def add(self, value):
        """An `IntProvider` (a bare int is a constant) as a row index, or None
        when the runtime has no sampler for it."""
        if isinstance(value, bool):
            return None
        if isinstance(value, int):
            kind, lo, hi = "kConstant", value, value
        elif isinstance(value, dict):
            kind = _INT_PROVIDER_KIND.get(value.get("type"))
            if kind is None:
                return None
            if kind == "kConstant":
                lo = hi = int(value.get("value", 0))
            elif kind == "kWeightedList":
                offset = len(self.entries)
                for entry in value.get("distribution", []):
                    child = self.add(entry.get("data"))
                    if child is None:
                        return None
                    self.entries.append((child, int(entry.get("weight", 1))))
                count = len(self.entries) - offset
                if count == 0:
                    return None
                self.rows.append((kind, 0, 0, offset, count))
                return len(self.rows) - 1
            else:
                lo = int(value.get("min_inclusive", 0))
                hi = int(value.get("max_inclusive", lo))
        else:
            return None
        self.rows.append((kind, lo, hi, 0, 0))
        return len(self.rows) - 1


class StateProviders:
    """A flat `BlockStateProvider` table for a block column's layers. A row is
    (kind, state, offset, count, source, values, property): a simple provider is
    its state, a weighted one an offset/count into the weighted state list, and
    a `randomized_int_state_provider` its source row, the IntProvider its int
    property is drawn from, and that property's name."""

    def __init__(self):
        self.rows = []
        self.entries = []

    def add(self, provider, ints):
        if not isinstance(provider, dict):
            return None
        ptype = provider.get("type")
        if ptype == "minecraft:simple_state_provider":
            self.rows.append(("kSimple", state_of(provider.get("state", {})),
                              0, 0, 0, 0, ""))
            return len(self.rows) - 1
        if ptype == "minecraft:weighted_state_provider":
            offset = len(self.entries)
            for entry in provider.get("entries", []):
                data = entry.get("data")
                if not isinstance(data, dict):
                    return None
                self.entries.append((state_of(data), int(entry.get("weight", 1))))
            count = len(self.entries) - offset
            if count == 0:
                return None
            self.rows.append(("kWeighted", ("minecraft:air", ""), offset, count,
                              0, 0, ""))
            return len(self.rows) - 1
        if ptype == "minecraft:randomized_int_state_provider":
            source = self.add(provider.get("source"), ints)
            values = ints.add(provider.get("values"))
            property_name = provider.get("property")
            if source is None or values is None or not isinstance(property_name, str):
                return None
            self.rows.append(("kRandomizedInt", ("minecraft:air", ""), 0, 0,
                              source, values, property_name))
            return len(self.rows) - 1
        return None


def column_config_of(config, providers, ints):
    """A `block_column` config -> (layers, direction, allowed placement,
    prioritize tip), or None when any part of it is not modellable. The allowed
    placement is still the pack's own predicate object; the caller turns it
    into a predicate-table index once that table has the placement modifiers."""
    if not isinstance(config, dict):
        return None
    direction = _DIRECTION_KIND.get(config.get("direction"))
    if direction is None:
        return None
    layers = []
    for layer in config.get("layers", []):
        if not isinstance(layer, dict):
            return None
        provider = providers.add(layer.get("provider"), ints)
        height = ints.add(layer.get("height"))
        if provider is None or height is None:
            return None
        layers.append((provider, height))
    if not layers:
        return None
    return {
        "layers": layers,
        "direction": direction,
        "allowed": config.get("allowed_placement", {}),
        "prioritize_tip": int(bool(config.get("prioritize_tip", False))),
    }


def seagrass_config_of(config):
    """`SeagrassFeature`'s config is a single probability (`ProbabilityFeatureConfiguration`)."""
    value = config.get("probability", 0.0)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def fallen_tree_config_of(config, providers, ints):
    """A `fallen_tree` config: the trunk and log-length providers, the stump
    decorator (`trunk_vine` at most once -- vanilla runs each list entry once,
    and the pack's own five configs use it zero or one time) and the log
    decorator (`attached_to_logs` at most once, with the single `up` direction
    all five use). Anything else -- a second decorator, another direction list,
    a provider the state-provider table cannot model -- returns None, so the
    whole config is counted as an unapplied kind rather than approximated."""
    if not isinstance(config, dict):
        return None
    trunk = providers.add(config.get("trunk_provider"), ints)
    length = ints.add(config.get("log_length"))
    if trunk is None or length is None:
        return None
    stump_vine = 0
    for decorator in config.get("stump_decorators", []) or []:
        if not isinstance(decorator, dict) or decorator.get("type") != "minecraft:trunk_vine":
            return None
        stump_vine += 1
        if stump_vine > 1:
            return None
    log_provider = None
    probability = 0.0
    for decorator in config.get("log_decorators", []) or []:
        if not isinstance(decorator, dict) or decorator.get("type") != "minecraft:attached_to_logs":
            return None
        if log_provider is not None:
            return None
        directions = decorator.get("directions") or []
        if list(directions) != ["up"]:
            return None
        log_provider = providers.add(decorator.get("block_provider"), ints)
        chance = decorator.get("probability")
        if log_provider is None or isinstance(chance, bool) or not isinstance(chance, (int, float)):
            return None
        probability = float(chance)
    return {
        "trunk": trunk,
        "length": length,
        "stump_vine": stump_vine,
        "log_provider": _U32_MAX if log_provider is None else log_provider,
        "probability": probability,
    }


# --- the remaining configured-feature kinds ---------------------------------
#
# Every kind the runtime applies has its own flat row; these are the ones whose
# configs fit the shared shape below. `a`/`b`/`c` are the three states the kind
# reads (in the order its algorithm names them), `ref`/`ref2` are `|` name
# lists, `child`/`child2` are placed-feature references (the kinds that recurse
# into another placed feature), and the ints/floats go into the shared pools in
# the order the runtime indexes them (named in worldgen_feature.cpp at each
# use, and in docs/PHASE4.md).


def _tag_or_names(value, tags):
    """A tag reference (`"#minecraft:x"`) resolved, or a name list as-is."""
    if value is None:
        return ""
    if isinstance(value, str):
        if value.startswith("#"):
            return "|".join(sorted(tags.resolve(value[1:])))
        return value
    return name_list(value)


def _provider_state(value):
    """A `BlockStateProvider` reduced to a simple state, or None."""
    if isinstance(value, dict) and value.get("type") == "minecraft:simple_state_provider":
        return state_of(value.get("state", {}))
    return _simple_provider_state(value)


def _ref_name(value):
    """A placed-feature reference: a plain id, or `{\"feature\": id}`."""
    if isinstance(value, str):
        return value
    if isinstance(value, dict):
        return feature_ref(value) or ""
    return ""


def _int_pair_provider(value):
    """An `IntProvider` as (lo, hi); a constant is (v, v)."""
    if isinstance(value, int):
        return (value, value)
    if isinstance(value, dict):
        if "value" in value and isinstance(value["value"], int):
            return (value["value"], value["value"])
        lo = value.get("min_inclusive", value.get("min", 0))
        hi = value.get("max_inclusive", value.get("max", lo))
        return (int(lo), int(hi))
    return (0, 0)


def _float_pair_provider(value):
    if isinstance(value, (int, float)):
        return (float(value), float(value))
    if isinstance(value, dict):
        if "value" in value:
            return (float(value["value"]), float(value["value"]))
        lo = value.get("min_inclusive", value.get("min", 0.0))
        hi = value.get("max_inclusive", value.get("max", lo))
        return (float(lo), float(hi))
    return (0.0, 0.0)


def extra_config_of(ftype, config, tags):
    """The flat config for a kind outside the older per-kind tables."""
    if not isinstance(config, dict):
        config = {}
    row = {"a": None, "b": None, "c": None, "d": None, "e": None,
           "ref": "", "ref2": "", "child": "", "child2": "",
           "ints": [], "floats": []}
    ints = row["ints"]
    floats = row["floats"]

    if ftype == "minecraft:block_blob":
        row["a"] = _provider_state(config.get("state"))
        row["ref"] = _tag_or_names(_block_predicate_names(config.get("can_place_on"), tags), tags)
    elif ftype == "minecraft:iceberg":
        row["a"] = _provider_state(config.get("state"))
    elif ftype == "minecraft:lake":
        row["a"] = _provider_state(config.get("fluid"))
        row["b"] = _provider_state(config.get("barrier"))
    elif ftype == "minecraft:delta_feature":
        row["a"] = _provider_state(config.get("contents"))
        row["b"] = _provider_state(config.get("rim"))
        ints.extend(_int_pair_provider(config.get("size")))
        ints.extend(_int_pair_provider(config.get("rim_size")))
    elif ftype == "minecraft:netherrack_replace_blobs":
        row["a"] = state_of(config.get("target_state", {}))
        row["b"] = state_of(config.get("state", {}))
        ints.extend(_int_pair_provider(config.get("radius")))
    elif ftype == "minecraft:sea_pickle":
        ints.extend(_int_pair_provider(config.get("count")))
    elif ftype == "minecraft:basalt_columns":
        ints.extend(_int_pair_provider(config.get("height")))
        ints.extend(_int_pair_provider(config.get("reach")))
    elif ftype == "minecraft:bamboo":
        floats.append(float(config.get("probability", 0.0)))
    elif ftype == "minecraft:nether_forest_vegetation":
        row["a"] = _provider_state(config.get("state_provider"))
        ints.extend([int(config.get("spread_width", 0)), int(config.get("spread_height", 0))])
    elif ftype == "minecraft:twisting_vines":
        ints.extend([int(config.get("spread_width", 0)), int(config.get("spread_height", 0)),
                     int(config.get("max_height", 0))])
    elif ftype in ("minecraft:vegetation_patch", "minecraft:waterlogged_vegetation_patch"):
        row["a"] = _provider_state(config.get("ground_state"))
        row["ref"] = _tag_or_names(config.get("replaceable"), tags)
        row["child"] = _ref_name(config.get("vegetation_feature"))
        ints.extend(_int_pair_provider(config.get("xz_radius")))
        ints.extend(_int_pair_provider(config.get("depth")))
        ints.append(int(config.get("vertical_range", 0)))
        ints.append(1 if config.get("surface") == "ceiling" else 0)
        ints.append(1 if ftype == "minecraft:waterlogged_vegetation_patch" else 0)
        floats.append(float(config.get("extra_edge_column_chance", 0.0)))
        floats.append(float(config.get("extra_bottom_block_chance", 0.0)))
        floats.append(float(config.get("vegetation_chance", 0.0)))
    elif ftype == "minecraft:sculk_patch":
        ints.extend([
            int(config.get("charge_count", 0)), int(config.get("amount_per_charge", 0)),
            int(config.get("spread_rounds", 0)), int(config.get("growth_rounds", 0)),
            int(config.get("spread_attempts", 0)),
        ])
        ints.extend(_int_pair_provider(config.get("extra_rare_growths")))
        floats.append(float(config.get("catalyst_chance", 0.0)))
    elif ftype == "minecraft:root_system":
        row["child"] = _ref_name(config.get("tree_feature"))
        row["a"] = _provider_state(config.get("root_state_provider"))
        row["b"] = _provider_state(config.get("hanging_root_state_provider"))
        row["ref"] = _tag_or_names(config.get("root_replaceable"), tags)
        ints.extend([
            int(config.get("root_radius", 0)), int(config.get("root_placement_attempts", 0)),
            int(config.get("hanging_root_radius", 0)),
            int(config.get("hanging_roots_vertical_span", 0)),
            int(config.get("hanging_root_placement_attempts", 0)),
            int(config.get("required_vertical_space_for_tree", 0)),
            int(config.get("allowed_vertical_water_for_tree", 0)),
            int(config.get("level_test_distance", 0)), int(config.get("max_level_deviation", 0)),
            int(config.get("root_column_max_height", 0)),
        ])
    elif ftype == "minecraft:underwater_magma":
        ints.extend([int(config.get("floor_search_range", 0)),
                     int(config.get("placement_radius_around_floor", 0))])
        floats.append(float(config.get("placement_probability_per_valid_position", 0.0)))
    elif ftype == "minecraft:speleothem":
        # `base_block`/`pointed_block` are already full block-state objects
        # (`{"Name": ..., "Properties": ...}`), not names to wrap: wrapping one
        # made the row's name the *string* of the object, which no block table
        # knows, so any column a speleothem touched could not be encoded.
        row["a"] = state_of(config.get("base_block") or {})
        row["b"] = state_of(config.get("pointed_block") or {})
        row["ref"] = _tag_or_names(config.get("replaceable_blocks"), tags)
        floats.extend([float(config.get("chance_of_taller_generation", 0.0)),
                       float(config.get("chance_of_directional_spread", 0.0)),
                       float(config.get("chance_of_spread_radius2", 0.0)),
                       float(config.get("chance_of_spread_radius3", 0.0))])
    elif ftype == "minecraft:speleothem_cluster":
        row["a"] = state_of(config.get("base_block") or {})
        row["b"] = state_of(config.get("pointed_block") or {})
        row["ref"] = _tag_or_names(config.get("replaceable_blocks"), tags)
        ints.extend(_int_pair_provider(config.get("height")))
        ints.extend(_int_pair_provider(config.get("radius")))
        ints.extend(_int_pair_provider(config.get("speleothem_block_layer_thickness")))
        ints.extend(_int_pair_provider(config.get("floor_to_ceiling_search_range")))
        ints.append(int(config.get("max_stalagmite_stalactite_height_diff", 0)))
        floats.extend(_float_pair_provider(config.get("wetness")))
        floats.extend(_float_pair_provider(config.get("density")))
        floats.append(float(config.get("chance_of_speleothem_at_max_distance_from_center", 0.0)))
        floats.append(float(config.get("max_distance_from_edge_affecting_chance_of_speleothem", 0.0)))
        floats.append(float(config.get("max_distance_from_center_affecting_height_bias", 0.0)))
        floats.append(float(config.get("height_deviation", 0.0)))
    elif ftype == "minecraft:large_dripstone":
        row["ref"] = _tag_or_names(config.get("replaceable_blocks"), tags)
        ints.extend(_int_pair_provider(config.get("column_radius")))
        ints.extend([int(config.get("floor_to_ceiling_search_range", 0)),
                     int(config.get("min_radius_for_wind", 0))])
        floats.extend(_float_pair_provider(config.get("height_scale")))
        floats.extend(_float_pair_provider(config.get("stalactite_bluntness")))
        floats.extend(_float_pair_provider(config.get("stalagmite_bluntness")))
        floats.extend(_float_pair_provider(config.get("wind_speed")))
        floats.append(float(config.get("max_column_radius_to_cave_height_ratio", 0.0)))
        floats.append(float(config.get("min_bluntness_for_wind", 0.0)))
    elif ftype in ("minecraft:huge_brown_mushroom", "minecraft:huge_red_mushroom"):
        row["a"] = _provider_state(config.get("stem_provider"))
        row["b"] = _provider_state(config.get("cap_provider"))
        row["ref"] = _tag_or_names(_block_predicate_names(config.get("can_place_on"), tags), tags)
        ints.append(int(config.get("foliage_radius", 0)))
        ints.append(1 if ftype == "minecraft:huge_brown_mushroom" else 0)
    elif ftype == "minecraft:huge_fungus":
        row["a"] = _provider_state(config.get("stem_provider"))
        row["b"] = state_of(config.get("hat_state", {}))
        row["c"] = state_of(config.get("decor_state", {}))
        row["ref"] = _tag_or_names(config.get("replaceable_blocks"), tags)
        row["ref2"] = state_of(config.get("valid_base_block", {}))[0]
        ints.append(1 if config.get("planted") else 0)
    elif ftype in ("minecraft:coral_tree", "minecraft:coral_claw", "minecraft:coral_mushroom"):
        row["a"] = state_of({"Name": config.get("block", "minecraft:air")})
        ints.append({"minecraft:coral_tree": 0, "minecraft:coral_claw": 1,
                     "minecraft:coral_mushroom": 2}[ftype])
    elif ftype == "minecraft:sequence":
        children = [_ref_name(ref) for ref in config.get("features", [])]
        row["child"] = children[0] if children else ""
        row["child2"] = "|".join(children)
    elif ftype == "minecraft:weighted_random_selector":
        children = []
        for entry in config.get("features", []):
            name = _ref_name(entry.get("data") if isinstance(entry, dict) else entry)
            weight = int(entry.get("weight", 1)) if isinstance(entry, dict) else 1
            if name:
                children.append(f"{name},{weight}")
        row["child2"] = "|".join(children)
    elif ftype == "minecraft:geode":
        # `GeodeConfiguration`: the five layer/state providers, the two name
        # lists its writes are gated by, and the inner placements (each one a
        # state, encoded as `name;props` in the `|`-joined `child2`). Its
        # ints/floats are the provider bounds, the two gen offsets, the layer
        # thicknesses and the crack settings, in that order (the runtime's own
        # slot comments name each).
        blocks = config.get("blocks", {}) or {}
        row["a"] = _provider_state(blocks.get("filling_provider"))
        row["b"] = _provider_state(blocks.get("inner_layer_provider"))
        row["c"] = _provider_state(blocks.get("alternate_inner_layer_provider"))
        row["d"] = _provider_state(blocks.get("middle_layer_provider"))
        row["e"] = _provider_state(blocks.get("outer_layer_provider"))
        row["ref"] = _tag_or_names(blocks.get("cannot_replace"), tags)
        row["ref2"] = _tag_or_names(blocks.get("invalid_blocks"), tags)
        placements = []
        for state in blocks.get("inner_placements", []):
            name, props = state_of(state)
            placements.append(f"{name};{props}")
        row["child2"] = "|".join(placements)
        # The pack omits most of these and relies on the codec's defaults, so
        # each fallback is the codec's own (GeodeConfiguration's optionalFieldOf
        # values), not zero.
        ints.extend(_int_pair_provider(config.get("outer_wall_distance",
                                                 {"min_inclusive": 4, "max_inclusive": 5})))
        ints.extend(_int_pair_provider(config.get("distribution_points",
                                                 {"min_inclusive": 3, "max_inclusive": 4})))
        ints.extend(_int_pair_provider(config.get("point_offset",
                                                 {"min_inclusive": 1, "max_inclusive": 2})))
        ints.append(int(config.get("min_gen_offset", -16)))
        ints.append(int(config.get("max_gen_offset", 16)))
        ints.append(int(config.get("invalid_blocks_threshold", 0)))
        layers = config.get("layers", {}) or {}
        crack = config.get("crack", {}) or {}
        floats.extend([
            float(config.get("noise_multiplier", 0.05)),
            float(config.get("use_potential_placements_chance", 0.35)),
            float(config.get("use_alternate_layer0_chance", 0.0)),
            1.0 if config.get("placements_require_layer0_alternate", True) else 0.0,
            float(layers.get("filling", 1.7)),
            float(layers.get("inner_layer", 2.2)),
            float(layers.get("middle_layer", 3.2)),
            float(layers.get("outer_layer", 4.2)),
            float(crack.get("generate_crack_chance", 1.0)),
            float(crack.get("base_crack_size", 2.0)),
            float(crack.get("crack_point_offset", 2)),
        ])
    elif ftype == "minecraft:spike":
        # `SpikeConfiguration`: the packed-ice state, the block the spike may
        # start on, and the blocks (a tag here) it may write over.
        row["a"] = state_of(config.get("state", {}))
        row["ref"] = _tag_or_names(_block_predicate_names(config.get("can_place_on"), tags), tags)
        row["ref2"] = _tag_or_names(_block_predicate_names(config.get("can_replace"), tags), tags)
    return row


def collect_configured(pack, tags, preds):
    """The configured-feature rows plus the per-kind config tables.

    Returns (rows, ore_targets, ore_configs, simple_configs, pile_configs,
    disk_configs, tree_configs, spring_configs, selector_rows,
    selector_children, column_configs, column_layers, state_providers,
    int_providers, seagrass_configs), where each row is
    (name, type, kind, config_index).
    """
    base = pack / "configured_feature"
    rows = []
    fallen_tree_configs = []
    fallen_raw = []
    ore_targets = []
    ore_configs = []
    simple_configs = []
    pile_configs = []
    disk_configs = []
    tree_configs = []
    spring_configs = []
    selector_rows = []
    selector_children = []
    column_configs = []
    column_layers = []
    seagrass_configs = []
    multiface_configs = []
    extra_configs = []
    state_providers = StateProviders()
    int_providers = IntProviders()

    def register(name, ftype, config):
        kind = _KIND_BY_TYPE.get(ftype, "kOther")
        index = _U32_MAX
        if kind == "kOre" or kind == "kScatteredOre":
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
            disk = disk_config_of(config, tags)
            if disk is not None:
                index = len(disk_configs)
                disk_configs.append(disk)
        elif kind == "kSpring":
            index = len(spring_configs)
            spring_configs.append(spring_config_of(config, tags))
        elif kind == "kSeagrass":
            probability = seagrass_config_of(config)
            if probability is not None:
                index = len(seagrass_configs)
                seagrass_configs.append(probability)
        elif kind == "kFallenTree":
            # Registered after the loop: its providers join the shared tables
            # *after* the block columns' own rows, so those keep their indices
            # and the generated header stays diffable.
            fallen_raw.append((name, config))
        elif kind == "kBlockColumn":
            column = column_config_of(config, state_providers, int_providers)
            if column is not None:
                offset = len(column_layers)
                column_layers.extend(column["layers"])
                index = len(column_configs)
                column_configs.append({
                    "offset": offset,
                    "count": len(column["layers"]),
                    "direction": column["direction"],
                    "prioritize_tip": column["prioritize_tip"],
                    "allowed": column["allowed"],
                })
        elif kind == "kMultifaceGrowth":
            growth = multiface_config_of(config, tags)
            if growth is not None:
                index = len(multiface_configs)
                multiface_configs.append(growth)
        elif kind in _EXTRA_KINDS:
            index = len(extra_configs)
            extra_configs.append(extra_config_of(ftype, config, tags))
        elif kind == "kTree":
            tree = tree_config_of(config)
            if tree["trunk"] is not None and tree["foliage"] is not None:
                index = len(tree_configs)
                tree_configs.append(tree)
        elif kind in ("kRandomSelector", "kSimpleRandomSelector", "kRandomBooleanSelector"):
            kind_code = {"kRandomSelector": 0, "kSimpleRandomSelector": 1,
                         "kRandomBooleanSelector": 2}[kind]

            def add_inline(defn):
                if not isinstance(defn, dict) or "type" not in defn:
                    return None
                inline_name = f"minecraft:inline/{len(rows)}"
                register(inline_name, defn.get("type", ""), defn.get("config", {}))
                return inline_name

            skind, children, default = selector_config_of(config, kind_code, add_inline)
            offset = len(selector_children)
            for feature, chance, is_placed in children:
                selector_children.append((feature, chance, is_placed))
            index = len(selector_rows)
            selector_rows.append((skind, offset, len(children),
                                  default[0] if default else ""))
        rows.append((name, ftype, kind, index))
        return index

    for name, path in ids_of(base):
        doc = load(path)
        register(name, doc.get("type", ""), doc.get("config", {}))
    for name, config in fallen_raw:
        fallen = fallen_tree_config_of(config, state_providers, int_providers)
        if fallen is None:
            continue
        index = len(fallen_tree_configs)
        fallen_tree_configs.append(fallen)
        for i, row in enumerate(rows):
            if row[0] == name:
                rows[i] = (row[0], row[1], row[2], index)
                break
    rows.sort(key=lambda row: row[0])
    return (rows, ore_targets, ore_configs, simple_configs, pile_configs,
            disk_configs, tree_configs, spring_configs, selector_rows,
            selector_children, column_configs, column_layers, state_providers,
            int_providers, seagrass_configs, fallen_tree_configs, multiface_configs,
            extra_configs)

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


def placement_of(modifier, add_predicate=None):
    """A `PlacementModifier` as (kind, [i0..i5]); unknown kinds become kOther."""
    mtype = modifier.get("type", "")
    if mtype == "minecraft:surface_water_depth_filter":
        return ("kSurfaceWaterDepthFilter", [int(modifier.get("max_water_depth", 0)),
                                            0, 0, 0, 0, 0])
    if mtype == "minecraft:block_predicate_filter" and add_predicate is not None:
        index = add_predicate(modifier.get("predicate", {}))
        return ("kBlockPredicateFilter", [index, 0, 0, 0, 0, 0])
    if mtype == "minecraft:noise_threshold_count":
        return ("kNoiseThresholdCount", [int(modifier.get("above_noise", 0)),
                                         int(modifier.get("below_noise", 0)),
                                         int(round(float(modifier.get("noise_level", 0.0)) * 1000)),
                                         0, 0, 0])
    if mtype == "minecraft:count_on_every_layer":
        count = modifier.get("count", 1)
        if isinstance(count, int):
            return ("kCountOnEveryLayer", [count, count, 0, 0, 0, 0])
        return ("kCountOnEveryLayer", [_int_provider(count), _int_provider(count), 0, 0, 0, 0])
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
    if mtype == "minecraft:surface_relative_threshold_filter":
        ordinal = {"WORLD_SURFACE_WG": 4, "WORLD_SURFACE": 1, "OCEAN_FLOOR_WG": 3,
                   "OCEAN_FLOOR": 3, "MOTION_BLOCKING": 4,
                   "MOTION_BLOCKING_NO_LEAVES": 5}.get(modifier.get("heightmap"), 0)
        low = modifier.get("min_inclusive")
        high = modifier.get("max_inclusive")
        return ("kSurfaceRelativeThresholdFilter",
                [ordinal, int(low) if low is not None else 0, int(low is not None),
                 int(high) if high is not None else 0, int(high is not None), 0])
    if mtype == "minecraft:random_offset":
        return ("kRandomOffset", [_int_provider(modifier.get("xz_spread", 0)),
                                  _int_provider(modifier.get("y_spread", 0)), 0, 0, 0, 0])
    return ("kOther", [0] * 6)


class Predicates:
    """A flat predicate table: each row is (kind, a, b, ref); containers hold a
    range of child indices in `children`, `would_survive` holds a state index.
    Kind codes: 0 always, 1 blocks, 2 all_of, 3 any_of, 4 not, 5 would_survive,
    6 solid, 7 has_sturdy_face, 8 replaceable, 9 fluids."""

    def __init__(self, tags):
        self.tags = tags
        self.rows = []
        self.children = []
        self.states = []

    def add(self, pred):
        ptype = pred.get("type")
        offset = pred.get("offset") or [0, 0, 0]
        offset = tuple(int(v) if isinstance(v, int) else 0 for v in offset)[:3]
        if len(offset) < 3:
            offset = offset + (0,) * (3 - len(offset))
        if ptype == "minecraft:matching_block_tag":
            return self._emit(1, 0, 0, name_list(self.tags.resolve(pred.get("tag", ""))), offset)
        if ptype == "minecraft:matching_blocks":
            blocks = pred.get("blocks") or ([pred["block"]] if "block" in pred else [])
            return self._emit(1, 0, 0, name_list(blocks), offset)
        if ptype in ("minecraft:all_of", "minecraft:any_of"):
            index = len(self.rows)
            self.rows.append(None)  # reserve before recursing
            child_offset = len(self.children)
            self.children.extend(self.add(p) for p in pred.get("predicates", []))
            self.rows[index] = (2 if ptype.endswith("all_of") else 3, child_offset,
                                len(self.children) - child_offset, "", offset[0],
                                offset[1], offset[2])
            return index
        if ptype == "minecraft:not":
            child = self.add(pred.get("predicate", {}))
            return self._emit(4, child, 0, "", offset)
        if ptype == "minecraft:would_survive":
            state_index = len(self.states)
            self.states.append(state_of(pred.get("state", {})))
            return self._emit(5, state_index, 0, "", offset)
        if ptype == "minecraft:solid":
            return self._emit(6, 0, 0, "", offset)
        if ptype == "minecraft:has_sturdy_face":
            return self._emit(7, 0, 0, "", offset)
        if ptype == "minecraft:replaceable":
            return self._emit(8, 0, 0, "", offset)
        if ptype == "minecraft:matching_fluids":
            fluids = pred.get("fluids") or ([pred["fluid"]] if "fluid" in pred else [])
            return self._emit(9, 0, 0, name_list(fluids), offset)
        return self._emit(0, 0, 0, "", offset)

    def _emit(self, kind, a, b, ref, offset=(0, 0, 0)):
        self.rows.append((kind, a, b, ref, offset[0], offset[1], offset[2]))
        return len(self.rows) - 1


def collect_placed(pack, preds):
    base = pack / "placed_feature"
    rows = []
    placements = []
    for name, path in ids_of(base):
        doc = load(path)
        feature = doc.get("feature")
        target = feature if isinstance(feature, str) else name
        offset = len(placements)
        for modifier in doc.get("placement", []):
            kind, params = placement_of(modifier, preds.add)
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
    rows = []
    for name, path in ids_of(base):
        doc = load(path)
        rows.append((name, doc.get("type", ""), doc.get("config", {})))
    return rows


# A `FloatProvider` as (kind, min, max, plateau). The three shapes the carver
# configs use; `constant` keeps its value in `min` and ignores the rest.
def parse_float_provider(value):
    if isinstance(value, (int, float)):
        return ("kConstant", float(value), 0.0, 0.0)
    kind = value.get("type")
    if kind == "minecraft:constant":
        return ("kConstant", float(value["value"]), 0.0, 0.0)
    if kind == "minecraft:uniform":
        return ("kUniform", float(value["min_inclusive"]), float(value["max_exclusive"]), 0.0)
    if kind == "minecraft:trapezoid":
        return ("kTrapezoid", float(value["min"]), float(value["max"]),
                float(value["plateau"]))
    raise ValueError(f"unparsed carver float provider: {value}")


def parse_height_provider(value):
    """A `HeightProvider` as ((kind, value) min, (kind, value) max).

    Every carver config in the pack is a `uniform` over two anchors; a
    constant height folds onto a zero-width uniform so the runtime samples one
    shape (`Mth.randomBetweenInclusive` with `min == max` is `min`).
    """
    if "min_inclusive" in value:
        return (parse_anchor(value["min_inclusive"]), parse_anchor(value["max_inclusive"]))
    if value.get("type") == "minecraft:constant":
        anchor = parse_anchor(value["value"])
        return (anchor, anchor)
    anchor = parse_anchor(value)
    return (anchor, anchor)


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
    preds = Predicates(tags)
    (configured, ore_targets, ore_configs, simple_cfg, pile_cfg, disk_cfg,
     tree_cfg, spring_cfg, selector_rows, selector_children, column_cfg,
     column_layers, state_providers, int_providers, seagrass_cfg,
     fallen_tree_cfg, multiface_cfg, extra_cfg) = collect_configured(pack, tags, preds)
    placed, placements = collect_placed(pack, preds)
    # The block columns' own placement predicates join the table *after* the
    # placement modifiers' rows, so every existing row keeps its index.
    for cfg in column_cfg:
        cfg["allowed"] = preds.add(cfg["allowed"])
    biome_entries, biomes = collect_biome_features(pack)

# The soils a plant may survive on, as a name list: the pack's own
# `#minecraft:dirt` and `#minecraft:sand` tags plus the few blocks vanilla's
# `canSurvive` special-cases. `would_survive` reads it (an approximation,
# named in docs/PHASE4.md).
    soil = set(tags.resolve("minecraft:dirt")) | set(tags.resolve("minecraft:sand"))
    soil |= {"minecraft:grass_block", "minecraft:farmland", "minecraft:moss_block",
             "minecraft:pale_moss_block", "minecraft:mud",
             "minecraft:muddy_mangrove_roots", "minecraft:rooted_dirt"}
    soil_list = "|".join(sorted(soil))

    for target in ore_targets:
        if target["tag"] is not None:
            target["ref"] = "|".join(tags.resolve(target["tag"]))

    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// Generated by tools/gen_worldgen_registry_table.py — do not edit by hand.")
    out.append("//")
    out.append("// The overworld's feature registries, read from the 26.2 pack: "
               f"{len(configured)} configured")
    n_inline = sum(1 for row in configured if row[0].startswith("minecraft:inline/"))
    out.append(f"// features ({n_inline} of them inline definitions hoisted out of selectors) and")
    out.append(f"// {len(placed)} placed features, with the parsed configs of the")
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
    # `kOther` stays last: it is the one kind the runtime never applies, and
    # every kind added before it leaves the existing ordinals untouched (the
    # runtime's `applied_by_kind` indexes into this order).
    kinds = ("kOre", "kScatteredOre", "kSimpleBlock", "kBlockPile", "kDisk", "kSpring",
             "kBlockColumn", "kMonsterRoom", "kFreezeTopLayer", "kSeagrass",
             "kRandomSelector", "kSimpleRandomSelector", "kRandomBooleanSelector", "kTree",
             "kFallenTree", "kVines", "kMultifaceGrowth",
             "kBlockBlob", "kDesertWell", "kGlowstoneBlob", "kBlueIce", "kBonusChest",
             "kEndPlatform", "kEndIsland", "kEndGateway", "kEndSpike", "kChorusPlant",
             "kKelp", "kSeaPickle", "kBasaltPillar", "kBasaltColumns", "kReplaceBlobs",
             "kDelta", "kNetherForestVegetation", "kTwistingVines", "kWeepingVines",
             "kBamboo", "kIceberg", "kLake", "kVegetationPatch", "kSculkPatch",
             "kRootSystem", "kUnderwaterMagma", "kSpeleothem", "kSpeleothemCluster",
             "kLargeDripstone", "kHugeMushroom", "kHugeFungus", "kCoral", "kSequence",
             "kWeightedSelector", "kVoidStartPlatform", "kSpike", "kGeode", "kOther")
    for kind in kinds:
        out.append(f"  {kind},")
    out.append("};")
    out.append(f"inline constexpr uint32_t kWgFeatureKindCount = {len(kinds)};")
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
    out.append("struct WgDiskConfig { WgState state; const char* target;"
               " uint16_t radius_min; uint16_t radius_max; uint8_t half_height; };")
    out.append(f"inline constexpr WgDiskConfig kWgDiskConfigs[{len(disk_cfg)}] = {{")
    for (name, props), rmin, rmax, half, target in disk_cfg:
        out.append(f"    {{{{{cstr(name)}, {cstr(props)}}}, {cstr(target)}, {rmin}, {rmax}, {half}}},")
    out.append("};")
    out.append("struct WgSpringConfig { WgState state; const char* valid_blocks;"
               " uint8_t requires_block_below; uint8_t rock_count; uint8_t hole_count; };")
    out.append(f"inline constexpr WgSpringConfig kWgSpringConfigs[{len(spring_cfg)}] = {{")
    for (name, props), valid, req, rock, hole in spring_cfg:
        out.append(f"    {{{{{cstr(name)}, {cstr(props)}}}, {cstr(valid)}, {req}, {rock}, {hole}}},")
    out.append("};")
    out.append("// `MultifaceGrowthFeature`'s config: the growth block's state, the search")
    out.append("// range, the three face flags `validDirections` is built from (UP for the")
    out.append("// ceiling, DOWN for the floor, the four horizontals for walls, in that")
    out.append("// build order), the spreading chance, and the blocks the growth may sit")
    out.append("// against as a `|` name list.")
    out.append("struct WgMultifaceGrowthConfig {")
    out.append("  WgState state;")
    out.append("  uint32_t search_range;")
    out.append("  const char* can_be_placed_on;")
    out.append("  float chance_of_spreading;")
    out.append("  uint8_t can_place_on_floor;")
    out.append("  uint8_t can_place_on_ceiling;")
    out.append("  uint8_t can_place_on_wall;")
    out.append("};")
    out.append(f"inline constexpr WgMultifaceGrowthConfig "
               f"kWgMultifaceGrowthConfigs[{len(multiface_cfg)}] = {{")
    for cfg in multiface_cfg:
        name, props = cfg["state"]
        out.append(f"    {{{{{cstr(name)}, {cstr(props)}}}, {cfg['search_range']}, "
                   f"{cstr(cfg['can_be_placed_on'])}, {cfg['chance']}f, "
                   f"{cfg['can_place_on_floor']}, {cfg['can_place_on_ceiling']}, "
                   f"{cfg['can_place_on_wall']}}},")
    out.append("};")
    out.append("")
    out.append("// `SeagrassFeature`'s config (`ProbabilityFeatureConfiguration`): the one")
    out.append("// probability drawn per candidate cell that holds water, which picks the")
    out.append("// tall two-block plant over the one-block one.")
    out.append("struct WgSeagrassConfig { float probability; };")
    out.append(f"inline constexpr WgSeagrassConfig kWgSeagrassConfigs[{len(seagrass_cfg)}] = {{")
    for probability in seagrass_cfg:
        out.append(f"    {{{probability}f}},")
    out.append("};")
    out.append("")
    out.append("// `FallenTreeFeature`'s config: the trunk's and the log decorator's state")
    out.append("// providers (into `kWgStateProviders`), the log-length provider (into")
    out.append("// `kWgIntProviders`), the stump decorator (0 or 1 `trunk_vine`) and the")
    out.append("// log decorator's own probability for its single `up` direction.")
    out.append("struct WgFallenTreeConfig {")
    out.append("  uint32_t trunk;        // state-provider row for the logs")
    out.append("  uint32_t log_length;   // int-provider row, sampled then reduced by 2")
    out.append("  uint32_t log_block;    // state-provider row for `attached_to_logs` (UINT32_MAX when none)")
    out.append("  float probability;     // that decorator's own draw")
    out.append("  uint8_t stump_vine;    // `trunk_vine` on the stump (0 or 1)")
    out.append("};")
    out.append(f"inline constexpr WgFallenTreeConfig kWgFallenTreeConfigs[{len(fallen_tree_cfg)}] = {{")
    for cfg in fallen_tree_cfg:
        out.append(f"    {{{cfg['trunk']}, {cfg['length']}, {cfg['log_provider']}, "
                   f"{cfg['probability']}f, {cfg['stump_vine']}}},")
    out.append("};")
    out.append("")
    int_entries = int_providers.entries or [(0, 0)]
    int_rows = int_providers.rows or [("kConstant", 0, 0, 0, 0)]
    state_entries = state_providers.entries or [(('minecraft:air', ''), 0)]
    state_rows = state_providers.rows or [("kSimple", ('minecraft:air', ''), 0, 0, 0, 0, "")]
    layer_rows = column_layers or [(0, 0)]
    column_rows = column_cfg or [{"offset": 0, "count": 0, "direction": 1,
                                  "prioritize_tip": 0, "allowed": 0}]
    out.append("// A block column's layer heights (`IntProvider`s) and its block-state")
    out.append("// providers, flattened. A weighted list points at its own entries:")
    out.append("// `kWgWeightedInts` names a provider row per entry, `kWgWeightedStates`")
    out.append("// a state per entry, both with the entry's weight.")
    out.append("enum class WgIntProviderKind : uint8_t { kConstant, kUniform,")
    out.append("                                        kBiasedToBottom, kWeightedList };")
    out.append("struct WgIntProvider { WgIntProviderKind kind; int32_t lo; int32_t hi;")
    out.append("                        uint32_t offset; uint32_t count; };")
    out.append("struct WgWeightedInt { uint32_t provider; int32_t weight; };")
    out.append(f"inline constexpr WgWeightedInt kWgWeightedInts[{len(int_entries)}] = {{")
    for provider, weight in int_entries:
        out.append(f"    {{{provider}, {weight}}},")
    out.append("};")
    out.append(f"inline constexpr WgIntProvider kWgIntProviders[{len(int_rows)}] = {{")
    for kind, lo, hi, offset, count in int_rows:
        out.append(f"    {{WgIntProviderKind::{kind}, {lo}, {hi}, {offset}, {count}}},")
    out.append("};")
    out.append("")
    out.append("// A layer's `BlockStateProvider`: kind 0 is the one state it names, kind 1")
    out.append("// a weighted list (`offset`/`count` into `kWgWeightedStates`), kind 2 a")
    out.append("// `randomized_int_state_provider` (`source` sampled first, then `values`)")
    out.append("// written into `property`).")
    out.append("enum class WgStateProviderKind : uint8_t { kSimple, kWeighted,")
    out.append("                                        kRandomizedInt };")
    out.append("struct WgWeightedState { WgState state; int32_t weight; };")
    out.append("struct WgStateProvider { WgStateProviderKind kind; WgState state;")
    out.append("                        uint32_t offset; uint32_t count; uint32_t source;")
    out.append("                        uint32_t values; const char* property; };")
    out.append(f"inline constexpr WgWeightedState kWgWeightedStates[{len(state_entries)}] = {{")
    for (name, props), weight in state_entries:
        out.append(f"    {{{{{cstr(name)}, {cstr(props)}}}, {weight}}},")
    out.append("};")
    out.append(f"inline constexpr WgStateProvider kWgStateProviders[{len(state_rows)}] = {{")
    for kind, (name, props), offset, count, source, values, prop in state_rows:
        out.append(f"    {{WgStateProviderKind::{kind}, {{{cstr(name)}, {cstr(props)}}}, "
                   f"{offset}, {count}, {source}, {values}, {cstr(prop)}}},")
    out.append("};")
    out.append("")
    out.append("// `BlockColumnFeature`: the layers in order, the direction they stack along")
    out.append("// (Direction's own ordinal), the predicate the column is truncated by, and")
    out.append("// whether the tip is what survives truncation.")
    out.append("struct WgColumnLayer { uint32_t provider; uint32_t height; };")
    out.append("struct WgColumnConfig { uint32_t layer_offset; uint32_t layer_count;")
    out.append("                        uint8_t direction; uint8_t prioritize_tip;")
    out.append("                        uint32_t allowed_placement; };")
    out.append(f"inline constexpr WgColumnLayer kWgColumnLayers[{len(layer_rows)}] = {{")
    for provider, height in layer_rows:
        out.append(f"    {{{provider}, {height}}},")
    out.append("};")
    out.append(f"inline constexpr WgColumnConfig kWgColumnConfigs[{len(column_rows)}] = {{")
    for cfg in column_rows:
        out.append(f"    {{{cfg['offset']}, {cfg['count']}, {cfg['direction']}, "
                   f"{cfg['prioritize_tip']}, {cfg['allowed']}}},")
    out.append("};")
    out.append("")
# --- the flat extra configs --------------------------------------------------
    extra_ints = []
    extra_floats = []
    extra_rows = []
    for cfg in extra_cfg:
        int_offset = len(extra_ints)
        extra_ints.extend(cfg["ints"])
        float_offset = len(extra_floats)
        extra_floats.extend(cfg["floats"])
        extra_rows.append((cfg, int_offset, float_offset))
    out.append("// One flat config row per kind outside the older per-kind tables: five")
    out.append("// states in the order the kind's algorithm names them (most kinds use the")
    out.append("// first three; the geode's layer stack needs all five), two `|` name lists,")
    out.append("// two recursed placed-feature references, and its ints/floats pooled out of")
    out.append("// line (each kind's header in worldgen_feature.cpp names what each slot is).")
    out.append("struct WgExtraConfig {")
    out.append("  WgState a;\n  WgState b;\n  WgState c;\n  WgState d;\n  WgState e;")
    out.append("  const char* ref;\n  const char* ref2;")
    out.append("  const char* child;\n  const char* child2;")
    out.append("  uint32_t int_offset;\n  uint32_t int_count;")
    out.append("  uint32_t float_offset;\n  uint32_t float_count;")
    out.append("};")
    int_default = extra_ints or [0]
    float_default = extra_floats or [0.0]
    out.append(f"inline constexpr int32_t kWgExtraInts[{len(int_default)}] = {{")
    out.append("    " + ", ".join(str(v) for v in int_default) + ",")
    out.append("};")
    out.append(f"inline constexpr float kWgExtraFloats[{len(float_default)}] = {{")
    out.append("    " + ", ".join(f"{v}f" for v in float_default) + ",")
    out.append("};")
    out.append(f"inline constexpr WgExtraConfig kWgExtraConfigs[{max(len(extra_rows), 1)}] = {{")
    if extra_rows:
        for cfg, int_offset, float_offset in extra_rows:
            a = cfg["a"] or ("minecraft:air", "")
            b = cfg["b"] or ("minecraft:air", "")
            c = cfg["c"] or ("minecraft:air", "")
            d = cfg["d"] or ("minecraft:air", "")
            e = cfg["e"] or ("minecraft:air", "")
            out.append(
                f"    {{{{{cstr(a[0])}, {cstr(a[1])}}}, {{{cstr(b[0])}, {cstr(b[1])}}},"
                f" {{{cstr(c[0])}, {cstr(c[1])}}}, {{{cstr(d[0])}, {cstr(d[1])}}},"
                f" {{{cstr(e[0])}, {cstr(e[1])}}},"
                f" {cstr(cfg['ref'])}, {cstr(cfg['ref2'])},"
                f" {cstr(cfg['child'])}, {cstr(cfg['child2'])},"
                f" {int_offset}, {len(cfg['ints'])}, {float_offset}, {len(cfg['floats'])}}},")
    else:
        out.append("    {{\"\", \"\"}, {\"\", \"\"}, {\"\", \"\"}, {\"\", \"\"}, {\"\", \"\"}, "
                   "\"\", \"\", \"\", \"\", 0, 0, 0, 0},")
    out.append("};")
    out.append("")
# --- trees ------------------------------------------------------------------
    out.append("// A tree's trunk and foliage: the two providers and the placers' own")
    out.append("// parameters. The runtime's tree placer (world/worldgen_feature.cpp)")
    out.append("// reads exactly these; the foliage shapes are modelled from the decoded")
    out.append("// placers and are a plausible approximation, not a byte-for-byte match")
    out.append("// (the decoration random is this port's own; see the stage header).")
    out.append("struct WgTreeConfig {")
    out.append("  WgState trunk;")
    out.append("  WgState foliage;")
    out.append("  uint8_t trunk_kind;\n  uint8_t foliage_kind;")
    out.append("  uint8_t base_height;\n  uint8_t height_rand_a;\n  uint8_t height_rand_b;")
    out.append("  uint8_t foliage_radius;\n  uint8_t foliage_height;\n  uint8_t foliage_offset;")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgTreeConfig kWgTreeConfigs[{len(tree_cfg)}] = {{")
    for tree in tree_cfg:
        trunk = tree["trunk"]
        foliage = tree["foliage"]
        out.append(
            f"    {{{{{cstr(trunk[0])}, {cstr(trunk[1])}}},"
            f" {{{cstr(foliage[0])}, {cstr(foliage[1])}}},"
            f" {tree['trunk_kind']}, {tree['foliage_kind']}, {tree['base_height']},"
            f" {tree['height_rand_a']}, {tree['height_rand_b']}, {tree['radius']},"
            f" {tree['foliage_height']}, {tree['offset']}}},")
    out.append("};")
    out.append("")
# --- selectors --------------------------------------------------------------
    out.append("// random_selector / simple_random_selector / random_boolean_selector:")
    out.append("// a child list (`chance` is a probability for the weighted selector, a")
    out.append("// weight for the simple one, and ignored for the boolean one) plus the")
    out.append("// weighted selector's default feature.")
    placed_names = {name for name, _t, _o, _c in placed}
    configured_names = {name for name, _t, _k, _i in configured}

    def child_kind(name, is_placed):
        if not is_placed:
            return 1  # an inline placed feature -> its configured feature
        if name in placed_names:
            return 0
        if name in configured_names:
            return 1
        return 0

    out.append("// `kind`: 0 a placed feature (run its own placement first), "
               "1 a configured feature placed directly.")
    out.append("struct WgSelectorChild { const char* feature; float chance; uint8_t kind; };")
    out.append("struct WgSelector {")
    out.append("  uint8_t kind; // 0 random_selector, 1 simple_random_selector, 2 boolean")
    out.append("  uint32_t offset;\n  uint32_t count;")
    out.append("  const char* default_feature;")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgSelectorChild kWgSelectorChildren[{len(selector_children)}] = {{")
    for feature, chance, is_placed in selector_children:
        out.append(f"    {{{cstr(feature)}, {chance}f, {child_kind(feature, is_placed)}}},")
    out.append("};")
    out.append(f"inline constexpr WgSelector kWgSelectors[{len(selector_rows)}] = {{")
    for skind, offset, count, default in selector_rows:
        out.append(f"    {{{skind}, {offset}, {count}, {cstr(default)}}},")
    out.append("};")
    out.append("")
# --- block predicates -------------------------------------------------------
    out.append("// Block predicates (`block_predicate_filter`), flattened. kind: 0 always,")
    out.append("// 1 blocks (`ref` is a `|` list), 2 all_of, 3 any_of, 4 not, 5 would_survive")
    out.append("// (`a` is a state index), 6 solid, 7 has_sturdy_face, 8 replaceable, 9 fluids.")
    out.append("// Every row carries the predicate's own `offset`, which the runtime applies")
    out.append("// before testing the position (containers included, as vanilla's")
    out.append("// `BlockPredicate.of` does).")
    out.append("struct WgPredicate {")
    out.append("  uint8_t kind;\n  uint32_t a;\n  uint32_t b;\n  const char* ref;")
    out.append("  int8_t ox;\n  int8_t oy;\n  int8_t oz;")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgPredicate kWgPredicates[{len(preds.rows)}] = {{")
    for kind, a, b, ref, ox, oy, oz in preds.rows:
        out.append(f"    {{{kind}, {a}, {b}, {cstr(ref)}, {ox}, {oy}, {oz}}},")
    out.append("};")
    if preds.children:
        out.append(f"inline constexpr uint32_t kWgPredicateChildren[{len(preds.children)}] = {{")
        out.append("    " + ", ".join(str(v) for v in preds.children) + ",")
        out.append("};")
    else:
        out.append("inline constexpr uint32_t kWgPredicateChildren[1] = {0};")
    out.append(f"inline constexpr WgState kWgPredicateStates[{max(1, len(preds.states))}] = {{")
    if preds.states:
        for name, props in preds.states:
            out.append(f"    {{{cstr(name)}, {cstr(props)}}},")
    else:
        out.append('    {"minecraft:air", ""},')
    out.append("};")
    out.append("")
    out.append("// The soils a `would_survive` plant may sit on (the pack's dirt/sand tags")
    out.append("// plus vanilla's special cases), as a `|` list.")
    out.append(f"inline constexpr const char* kWgPlantSoil = {cstr(soil_list)};")
    out.append("")
    out.append("enum class WgPlacementKind : uint8_t {")
    for kind in ("kCount", "kRarityFilter", "kInSquare", "kHeightRange", "kHeightmap",
                 "kBiome", "kRandomOffset", "kSurfaceWaterDepthFilter",
                 "kBlockPredicateFilter", "kNoiseThresholdCount", "kCountOnEveryLayer",
                 "kSurfaceRelativeThresholdFilter", "kOther"):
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


def emit_carver_table(pack, tags):
    carvers = collect_carvers(pack)
    biome_carvers = collect_biome_carvers(pack)

    # The `replaceable` block sets, deduped: every overworld carver points at
    # `#minecraft:overworld_carver_replaceables`, and the nether pair at its own
    # tag. The runtime turns the names into a code mask once at startup.
    replaceables = {}
    for _, _, cfg in carvers:
        ref = cfg.get("replaceable", "")
        if isinstance(ref, str):
            names = tuple(tags.resolve(ref.lstrip("#")))
        else:
            names = tuple(sorted(ref))
        replaceables.setdefault(names, len(replaceables))
    replaceable_rows = sorted(replaceables, key=lambda names: replaceables[names])
    replaceable_offset = {names: sum(len(n) for n in replaceable_rows[:index])
                          for index, names in enumerate(replaceable_rows)}

    def anchor_name(anchor):
        return ("kAbsolute", "kAboveBottom", "kBelowTop")[anchor[0]]

    def float_literal(value):
        # C++ needs `1.0f`, not `1f`; `:.9g` drops the fraction on whole floats.
        text = f"{float(value):.9g}"
        if "." not in text and "e" not in text and "E" not in text:
            text += ".0"
        return text + "f"

    def float_row(provider):
        return (f"{{WgFloatProviderKind::{provider[0]}, {float_literal(provider[1])}, "
                f"{float_literal(provider[2])}, {float_literal(provider[3])}}}")

    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// Generated by tools/gen_worldgen_registry_table.py — do not edit by hand.")
    out.append("//")
    out.append(f"// The pack's configured carvers ({len(carvers)}) with the config fields the")
    out.append("// carving stage samples, the blocks each one may replace, and every biome's")
    out.append("// own `carvers` list in the order that list indexes the carver seeds.")
    out.append("// clang-format off")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("enum class WgCarverKind : uint8_t { kCave, kCanyon, kNetherCave };")
    out.append("enum class WgFloatProviderKind : uint8_t { kConstant, kUniform, kTrapezoid };")
    out.append("enum class WgAnchorKind : uint8_t { kAbsolute, kAboveBottom, kBelowTop };")
    out.append("")
    out.append("// `FloatProvider`: a constant, a uniform [min, max), or a trapezoid over")
    out.append("// [min, max] with a `plateau`-wide top.")
    out.append("struct WgFloatProvider {")
    out.append("  WgFloatProviderKind kind;")
    out.append("  float min;")
    out.append("  float max;")
    out.append("  float plateau;")
    out.append("};")
    out.append("")
    out.append("// `HeightProvider.uniform`: a `Mth.randomBetweenInclusive` between two")
    out.append("// resolved `VerticalAnchor`s.")
    out.append("struct WgHeightProvider {")
    out.append("  WgAnchorKind min_kind;")
    out.append("  int32_t min_value;")
    out.append("  WgAnchorKind max_kind;")
    out.append("  int32_t max_value;")
    out.append("};")
    out.append("")
    out.append("struct WgCarver {")
    out.append("  const char* name;")
    out.append("  WgCarverKind kind;")
    out.append("  float probability;")
    out.append("  WgHeightProvider y;")
    out.append("  WgFloatProvider y_scale;")
    out.append("  WgAnchorKind lava_kind;")
    out.append("  int32_t lava_value;")
    out.append("  // The cave half: `CaveCarverConfiguration`'s three providers.")
    out.append("  WgFloatProvider horizontal_radius_multiplier;")
    out.append("  WgFloatProvider vertical_radius_multiplier;")
    out.append("  WgFloatProvider floor_level;")
    out.append("  // The canyon half: `CanyonCarverConfiguration` and its shape.")
    out.append("  WgFloatProvider vertical_rotation;")
    out.append("  WgFloatProvider canyon_distance_factor;")
    out.append("  WgFloatProvider canyon_thickness;")
    out.append("  WgFloatProvider canyon_horizontal_radius_factor;")
    out.append("  int32_t canyon_width_smoothness;")
    out.append("  float canyon_vertical_radius_default_factor;")
    out.append("  float canyon_vertical_radius_center_factor;")
    out.append("  uint32_t replaceable_offset;")
    out.append("  uint32_t replaceable_count;")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgCarver kWgCarvers[{len(carvers)}] = {{")
    constant = ("kConstant", 0.0, 0.0, 0.0)
    for name, ctype, cfg in carvers:
        kind = {
            "minecraft:cave": "kCave",
            "minecraft:canyon": "kCanyon",
            "minecraft:nether_cave": "kNetherCave",
        }[ctype]
        y = parse_height_provider(cfg["y"])
        lava = parse_anchor(cfg["lava_level"])
        replaceable = replaceables[tuple(
            tags.resolve(cfg["replaceable"].lstrip("#"))
            if isinstance(cfg["replaceable"], str) else sorted(cfg["replaceable"]))]
        rows = sum(len(names) for names in replaceable_rows[:replaceable])
        out.append("    {")
        out.append(f"        {cstr(name)}, WgCarverKind::{kind}, "
                   f"{float_literal(cfg['probability'])},")
        out.append(f"        {{WgAnchorKind::{anchor_name(y[0])}, {y[0][1]}, "
                   f"WgAnchorKind::{anchor_name(y[1])}, {y[1][1]}}},")
        out.append(f"        {float_row(parse_float_provider(cfg['yScale']))},")
        out.append(f"        WgAnchorKind::{anchor_name(lava)}, {lava[1]},")
        out.append(f"        {float_row(parse_float_provider(cfg.get('horizontal_radius_multiplier', 0.0)))},")
        out.append(f"        {float_row(parse_float_provider(cfg.get('vertical_radius_multiplier', 0.0)))},")
        out.append(f"        {float_row(parse_float_provider(cfg.get('floor_level', 0.0)))},")
        shape = cfg.get("shape", {})
        out.append(f"        {float_row(parse_float_provider(cfg.get('vertical_rotation', 0.0)))},")
        out.append(f"        {float_row(parse_float_provider(shape.get('distance_factor', 0.0)))},")
        out.append(f"        {float_row(parse_float_provider(shape.get('thickness', 0.0)))},")
        out.append(f"        {float_row(parse_float_provider(shape.get('horizontal_radius_factor', 0.0)))},")
        out.append(f"        {int(shape.get('width_smoothness', 0))}, "
                   f"{float_literal(shape.get('vertical_radius_default_factor', 0.0))}, "
                   f"{float_literal(shape.get('vertical_radius_center_factor', 0.0))},")
        out.append(f"        {rows}, {len(replaceable_rows[replaceable])},")
        out.append("    },")
    out.append("};")
    out.append("")
    out.append("// Every distinct `replaceable` tag, expanded to concrete block names, in")
    out.append("// carver-table order; `WgCarver.replaceable_offset` counts into it.")
    total_replaceable = sum(len(names) for names in replaceable_rows)
    out.append(f"inline constexpr const char* kWgCarverReplaceables[{max(total_replaceable, 1)}] = {{")
    for names in replaceable_rows:
        for block in names:
            out.append(f"    {cstr(block)},")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr uint32_t kWgCarverCount = {len(carvers)};")
    out.append("")
    out.append("// One biome's `carvers` list: `count` entries at `offset` in")
    out.append("// `kWgBiomeCarverRefs`, in the biome JSON's own order (the index is part")
    out.append("// of the carver seed: `seed + index`).")
    out.append("struct WgBiomeCarvers {")
    out.append("  const char* biome;")
    out.append("  uint32_t offset;")
    out.append("  uint32_t count;")
    out.append("};")
    out.append("")
    grouped = {}
    for biome, carver in biome_carvers:
        grouped.setdefault(biome, []).append(carver)
    ordered = sorted(grouped)
    out.append(f"inline constexpr const char* kWgBiomeCarverRefs[{max(len(biome_carvers), 1)}] = {{")
    for biome in ordered:
        for carver in grouped[biome]:
            out.append(f"    {cstr(carver)},")
    out.append("};")
    out.append("")
    out.append(f"inline constexpr WgBiomeCarvers kWgBiomeCarvers[{max(len(ordered), 1)}] = {{")
    offset = 0
    for biome in ordered:
        out.append(f"    {{{cstr(biome)}, {offset}, {len(grouped[biome])}}},")
        offset += len(grouped[biome])
    out.append("};")
    out.append(f"inline constexpr uint32_t kWgBiomeCarversCount = {len(ordered)};")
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
    args.carver_header.write_text(emit_carver_table(args.pack, tags))
    args.structure_header.write_text(emit_structure_table(args.pack))
    print(f"wrote {args.feature_header}")
    print(f"wrote {args.carver_header}")
    print(f"wrote {args.structure_header}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
