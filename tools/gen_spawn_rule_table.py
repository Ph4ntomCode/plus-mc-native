#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Rebuild the spawn rule and placement headers from 26.2 compatibility tables."""

import argparse
import pathlib
import re


def block_names(registry_header: pathlib.Path):
    text = registry_header.read_text(encoding="utf-8")
    return set(re.findall(r'\{"(minecraft:[a-z0-9_/]+)",', text))


def main():
    root = pathlib.Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--registry", type=pathlib.Path,
                        default=root / "src/world/block_states.h")
    parser.add_argument("--tsv", type=pathlib.Path,
                        default=root / "data/vanilla/26.2/spawn_rules.tsv")
    parser.add_argument("--header", type=pathlib.Path,
                        default=root / "src/world/spawn_rule_table.h")
    parser.add_argument("--placements-tsv", type=pathlib.Path,
                        default=root / "data/vanilla/26.2/spawn_placements.tsv")
    parser.add_argument("--placements-header", type=pathlib.Path,
                        default=root / "src/world/spawn_placement_table.h")
    parser.add_argument("--biome-spawns", type=pathlib.Path,
                        default=root / "data/vanilla/26.2/biome_spawns.tsv")
    args = parser.parse_args()

    registry = block_names(args.registry)
    rules = {}
    for line in args.tsv.read_text().splitlines()[1:]:
        name, rule = line.split("\t")
        if name in rules or name not in registry or rule not in {
                "Never", "Always", "PolarBear", "OcelotOrParrot", "FireImmune"}:
            parser.error(f"Invalid spawn rule {line!r}")
        rules[name] = rule
    if not rules:
        parser.error("No spawn rules found")

    counts = {}
    for rule in rules.values():
        counts[rule] = counts.get(rule, 0) + 1

    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// clang-format off")
    out.append("//")
    out.append(f"// `BlockStateBase.isValidSpawn`'s overrides ({len(rules)} blocks, generated —")
    out.append("// do not hand-edit), read out of the vanilla 26.2 `Blocks.java` by")
    out.append("// tools/gen_spawn_rule_table.py. This is the *ground* half of a mob's spawn")
    out.append("// position: `SpawnPlacementTypes.ON_GROUND` asks the block below the")
    out.append("// position whether the type may spawn on it, and a block with no override")
    out.append("// answers `isFaceSturdy(level, pos, Direction.UP)`.")
    out.append("//")
    out.append("// The unoverridden default is a *shape* question, and this engine's block")
    out.append("// data has no shapes (the same approximation world/light.cpp documents), so")
    out.append("// the runtime answers it with \"the block collides\" — a full cube, which is")
    out.append("// what a sturdy top face means for everything but a slab, a stair, a fence")
    out.append("// or a wall. Those four read spawnable here where vanilla reads not, and")
    out.append("// that is the whole of the error in this direction.")
    out.append("//")
    out.append("// The overrides themselves are exact, and split two ways:")
    out.append("//")
    for rule, count in sorted(counts.items()):
        detail = {
            "Never": "`Blocks::never`: no mob may spawn on it",
            "Always": "`Blocks::always`: any mob may",
            "PolarBear": "`entityType == POLAR_BEAR`",
            "OcelotOrParrot": "`entityType == OCELOT || PARROT`",
            "FireImmune": "`entityType.fireImmune()`",
        }.get(rule, rule)
        out.append(f"//   * {count} registrations are {detail}.")
    out.append("//")
    out.append("// The per-type rules are resolved against the mob's own name and flags")
    out.append("// (`block_is_valid_spawn` in world/mob_spawn.cpp), so a polar bear added to")
    out.append("// the mob table later spawns on ice without touching this table.")
    out.append("//")
    out.append("// Regenerate with tools/gen_spawn_rule_table.py.")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("// What `isValidSpawn` answers for a block. `kSpawnRuleDefault` is the")
    out.append("// unoverridden `isFaceSturdy(UP)`, which the runtime approximates as \"the")
    out.append("// block collides\"; every other value is a registration in Blocks.java.")
    out.append("enum BlockSpawnRule : uint8_t {")
    out.append("  kSpawnRuleDefault = 0,")
    out.append("  kSpawnRuleNever,")
    out.append("  kSpawnRuleAlways,")
    out.append("  kSpawnRulePolarBear,      // entityType == POLAR_BEAR")
    out.append("  kSpawnRuleOcelotOrParrot, // entityType == OCELOT || PARROT")
    out.append("  kSpawnRuleFireImmune,     // entityType.fireImmune()")
    out.append("};")
    out.append("")
    out.append("struct GeneratedSpawnRule {")
    out.append("  const char* name;")
    out.append("  uint8_t rule; // BlockSpawnRule")
    out.append("};")
    out.append("")
    out.append("// Sorted by name, so block_is_valid_spawn can binary-search it. A block")
    out.append("// with no override is absent and reads kSpawnRuleDefault.")
    out.append("inline constexpr GeneratedSpawnRule kBlockSpawnRules[] = {")
    for name in sorted(rules):
        out.append(f'    {{"{name}", kSpawnRule{rules[name]}}},')
    out.append("};")
    out.append(f"inline constexpr int kBlockSpawnRuleCount = {len(rules)};")
    out.append("")
    out.append("} // namespace mc::world")
    out.append("")
    args.header.write_text("\n".join(out) + "\n")
    print(f"{len(rules)} blocks override isValidSpawn: "
          + ", ".join(f"{rule}={count}" for rule, count in sorted(counts.items())))
    print(f"wrote {args.header}")
    write_placements(args)


def write_placements(args):
    """The per-type half: `SpawnPlacements.java`'s registration table."""
    known = set()
    if args.biome_spawns.exists():
        for line in args.biome_spawns.read_text(encoding="utf-8").splitlines()[1:]:
            parts = line.split("\t")
            if len(parts) > 2:
                known.add(parts[2])
    rows = {}
    for line in args.placements_tsv.read_text().splitlines()[1:]:
        name, placement, rule = line.split("\t")
        if (not re.fullmatch(r"minecraft:[a-z0-9_]+", name) or name in rows or
                placement not in {"ON_GROUND", "IN_WATER", "IN_LAVA", "NO_RESTRICTIONS"} or
                not re.fullmatch(r"[a-zA-Z0-9_]+::[a-zA-Z0-9_]+", rule)):
            raise SystemExit(f"Invalid placement row {line!r}")
        rows[name] = (placement, rule)
    if not rows:
        raise SystemExit("No spawn placements found")
    unknown = sorted(n for n in rows if known and n not in known)

    counts = {}
    for placement, _ in rows.values():
        counts[placement] = counts.get(placement, 0) + 1
    out = []
    out.append("// SPDX-License-Identifier: GPL-3.0-or-later")
    out.append("// clang-format off")
    out.append("//")
    out.append(f"// `SpawnPlacements`'s registration table ({len(rows)} entity types, generated —")
    out.append("// do not hand-edit), read out of the vanilla 26.2")
    out.append("// `world/entity/SpawnPlacements.java` by tools/gen_spawn_rule_table.py.")
    out.append("// This is the *per-type* half of \"may a mob of this type spawn here\":")
    out.append("//")
    out.append("//   * the placement type — `ON_GROUND` asks the block below to be a valid")
    out.append("//     spawn ground and the two cells of the mob's box to be empty,")
    out.append("//     `IN_WATER` / `IN_LAVA` ask the cell to be that fluid, and")
    out.append("//     `NO_RESTRICTIONS` asks nothing;")
    out.append("//   * the spawn-rule predicate, resolved in world/mob_spawn.cpp for the")
    out.append("//     handful of shared predicates this engine can answer")
    out.append("//     (`Mob::checkMobSpawnRules`, `Monster::checkMonsterSpawnRules`,")
    out.append("//     `Monster::checkAnyLightMonsterSpawnRules`,")
    out.append("//     `Monster::checkSurfaceMonstersSpawnRules`, `Animal::checkAnimalSpawnRules`).")
    out.append("//     The mob-specific ones (a goat's slope, an ocelot's jungle) are carried")
    out.append("//     for provenance and refused at runtime — `kSpawnRuleUnmodelled` — because")
    out.append("//     there is no mob of that type in world/mob_table.h to spawn yet.")
    out.append("//")
    out.append("// `Heightmap.Types` is not carried: the only heightmap the runtime asks for")
    out.append("// is `WORLD_SURFACE`, which `NaturalSpawner.getRandomPosWithin` names directly")
    out.append("// rather than reading from here. All %d registrations use a motion-blocking"
               % len(rows))
    out.append("// heightmap anyway, so nothing is lost.")
    out.append("//")
    out.append("// Regenerate with tools/gen_spawn_rule_table.py.")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace mc::world {")
    out.append("")
    out.append("// `SpawnPlacementTypes`' four answers.")
    out.append("enum MobSpawnPlacement : uint8_t {")
    out.append("  kPlacementOnGround = 0, // SpawnPlacementTypes.ON_GROUND")
    out.append("  kPlacementInWater,      // SpawnPlacementTypes.IN_WATER")
    out.append("  kPlacementInLava,       // SpawnPlacementTypes.IN_LAVA")
    out.append("  kPlacementNoRestrictions, // the default for an unregistered type")
    out.append("};")
    out.append("")
    out.append("// The spawn-rule predicates the runtime knows how to answer. A predicate")
    out.append("// outside this set is `kSpawnRuleUnmodelled`, which never spawns.")
    out.append("enum MobSpawnRule : uint8_t {")
    out.append("  kSpawnRuleMob = 0,        // Mob::checkMobSpawnRules (the ground alone)")
    out.append("  kSpawnRuleMonster,        // Monster::checkMonsterSpawnRules (darkness + ground)")
    out.append("  kSpawnRuleAnyLightMonster, // Monster::checkAnyLightMonsterSpawnRules (ground)")
    out.append("  kSpawnRuleSurfaceMonster, // ... && Level.canSeeSky")
    out.append("  kSpawnRuleAnimal,         // Animal::checkAnimalSpawnRules (bright + tag)")
    out.append("  kSpawnRuleUnmodelled,     // a mob-specific predicate, refused")
    out.append("};")
    out.append("")
    out.append("struct GeneratedSpawnPlacement {")
    out.append("  const char* entity;    // \"minecraft:zombie\"")
    out.append("  uint8_t placement;     // MobSpawnPlacement")
    out.append("  uint8_t rule;          // MobSpawnRule")
    out.append("  const char* source;    // the predicate as SpawnPlacements.java names it")
    out.append("};")
    out.append("")
    out.append("// Sorted by entity, so mob_spawn_placement can binary-search it.")
    out.append("inline constexpr GeneratedSpawnPlacement kSpawnPlacements[] = {")
    for name in sorted(rows):
        placement, rule = rows[name]
        out.append(f'    {{"{name}", kPlacement{placement.title().replace("_", "")}, '
                   f'{spawn_rule_id(rule)}, "{rule}"}},')
    out.append("};")
    out.append(f"inline constexpr int kSpawnPlacementCount = {len(rows)};")
    out.append("")
    out.append("} // namespace mc::world")
    out.append("")
    args.placements_header.write_text("\n".join(out) + "\n")
    print(f"{len(rows)} entity types registered in SpawnPlacements: "
          + ", ".join(f"{p}={c}" for p, c in sorted(counts.items()))
          + f"; {len(unknown)} are in no biome spawn list ("
          + ", ".join(unknown[:6]) + ")" if unknown else "")
    print(f"wrote {args.placements_header}")


# The predicate the *runtime* implements for a source name. Anything else is
# unmodelled and never spawns.
SPAWN_RULE_IDS = {
    "Mob::checkMobSpawnRules": "kSpawnRuleMob",
    "Monster::checkMonsterSpawnRules": "kSpawnRuleMonster",
    "Monster::checkAnyLightMonsterSpawnRules": "kSpawnRuleAnyLightMonster",
    "Monster::checkSurfaceMonstersSpawnRules": "kSpawnRuleSurfaceMonster",
    "Animal::checkAnimalSpawnRules": "kSpawnRuleAnimal",
}


def spawn_rule_id(source):
    return SPAWN_RULE_IDS.get(source, "kSpawnRuleUnmodelled")


if __name__ == "__main__":
    main()
