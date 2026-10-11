// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the advancement model (Phase 4 milestone N):
//   * the generated registry: 1,688 advancements and 3,689 criteria from the
//     26.2 pack, 126 displays, and the table's own invariants (every
//     advancement's criteria run and requirement indices stay inside the
//     arrays — a regeneration that shifts a column fails here, not on a
//     client);
//   * one advancement read field by field: `story/root`'s parent, display,
//     criterion, item predicate and telemetry bit;
//   * `AdvancementProgress`: the requirements test (an OR set completes on any
//     member, an AND of sets needs every one), grant/revoke idempotence and
//     the obtained timestamp;
//   * the trigger events: an inventory change completes `story/mine_stone`
//     (its `#minecraft:stone_tool_materials` predicate was expanded at
//     generation), a tick completes the crafting table's recipe advancement,
//     a consume records one criterion of `husbandry/balanced_diet` without
//     completing it, and a kill does complete `adventure/kill_a_mob`;
//   * the three trigger families this milestone wired late — recipe_unlocked,
//     recipe_crafted and bred_animals — including each call's *count*: the
//     handlers promise "how many criteria it granted", so a multi-criterion
//     event (a trim's recipe names one in each trim advancement; a cow's birth
//     also matches the condition-less `bred`) must report two, not one;
//   * the visibility walk and the flush: earning `story/mine_stone` reveals
//     its branch (the root, itself and the two nodes within the two-generation
//     window) with `reset` set, and the next flush has nothing to say.
#include <cstdio>
#include <string>

#include "world/advancement.h"
#include "world/inventory.h"
#include "world/item.h"

using namespace mc::world;

static int failures = 0;

#define CHECK(cond)                                                                        \
  do {                                                                                     \
    if (!(cond)) {                                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
      ++failures;                                                                          \
    }                                                                                      \
  } while (0)

#define CHECK_EQ(a, b)                                                                    \
  do {                                                                                     \
    const long long va = static_cast<long long>(a), vb = static_cast<long long>(b);        \
    if (va != vb) {                                                                        \
      std::fprintf(stderr, "FAIL %s:%d: %s == %lld, want %lld\n", __FILE__, __LINE__, #a,  \
                   va, vb);                                                                \
      ++failures;                                                                          \
    }                                                                                      \
  } while (0)

#define CHECK_STR(a, b)                                                                   \
  do {                                                                                     \
    const std::string va = (a), vb = (b);                                                  \
    if (va != vb) {                                                                        \
      std::fprintf(stderr, "FAIL %s:%d: %s == \"%s\", want \"%s\"\n", __FILE__, __LINE__, \
                   #a, va.c_str(), vb.c_str());                                            \
      ++failures;                                                                          \
    }                                                                                      \
  } while (0)

int main() {
  // ---- the registry --------------------------------------------------------
  CHECK_EQ(advancement_count(), kAdvancementCount);
  CHECK_EQ(kAdvancementCount, 1688);
  CHECK_EQ(kAdvancementCriteriaCount, 3689);
  CHECK_EQ(kAdvancementDisplayCount, 126);
  CHECK(advancement_at(0) == &kAdvancements[0]);
  CHECK(advancement_at(kAdvancementCount) == nullptr);
  CHECK(advancement_at(-1) == nullptr);
  CHECK_EQ(advancement_index(&kAdvancements[7]), 7);
  CHECK_EQ(advancement_index(nullptr), -1);

  // Every row's pointers stay inside their arrays, and every requirement names
  // a criterion the advancement actually has.
  int displayed = 0;
  for (int i = 0; i < kAdvancementCount; ++i) {
    const GeneratedAdvancement& row = kAdvancements[i];
    CHECK(advancement_at(i) == &row);
    CHECK(row.criteria_first + row.criteria_count <= kAdvancementCriteriaCount);
    CHECK(row.requirement_sets_first + row.requirement_set_count <=
          kAdvancementRequirementSetCount);
    CHECK(row.requirement_criteria_first + row.criteria_count <=
          kAdvancementRequirementCriteriaCount);
    if (row.display != nullptr)
      ++displayed;
    for (int s = 0; s < row.requirement_set_count; ++s) {
      const uint8_t size = kAdvancementRequirementSizes[row.requirement_sets_first + s];
      for (uint8_t c = 0; c < size; ++c) {
        const uint8_t local = kAdvancementRequirementCriteria[row.requirement_criteria_first + c];
        CHECK(local < row.criteria_count);
      }
    }
  }
  CHECK_EQ(displayed, 126);

  // `story/root`, field by field.
  const GeneratedAdvancement* root = advancement_by_id("minecraft:story/root");
  CHECK(root != nullptr);
  if (root != nullptr) {
    CHECK(root->parent == nullptr);
    CHECK(root->display != nullptr);
    CHECK_STR(root->display->title, "advancements.story.root.title");
    CHECK_STR(root->display->description, "advancements.story.root.description");
    CHECK_STR(root->display->icon, "minecraft:grass_block");
    CHECK_EQ(root->display->frame, 0); // AdvancementType.TASK
    CHECK_STR(root->display->background, "minecraft:gui/advancements/backgrounds/stone");
    CHECK(!root->display->show_toast);
    CHECK(!root->display->announce_chat);
    CHECK(!root->display->hidden);
    CHECK_EQ(root->criteria_count, 1);
    CHECK_EQ(root->requirement_set_count, 1);
    const GeneratedCriterion& criterion = kAdvancementCriteria[root->criteria_first];
    CHECK_STR(criterion.name, "crafting_table");
    CHECK_EQ(criterion.trigger, kAdvTriggerInventoryChanged);
    CHECK_EQ(criterion.item_count, 1);
    CHECK_STR(criterion.items[0], "minecraft:crafting_table");
    CHECK_EQ(root->reward_recipe_count, 0);
    CHECK_EQ(root->reward_experience, 0);
    CHECK(root->sends_telemetry_event);
    CHECK(advancement_root(*root) == root);
  }
  // Lookup is namespace- and case-insensitive, and a miss is a miss.
  CHECK(advancement_by_id("story/root") == root);
  CHECK(advancement_by_id("STORY/ROOT") == root);
  CHECK(advancement_by_id("minecraft:not/real") == nullptr);
  CHECK(advancement_by_id("") == nullptr);

  const GeneratedAdvancement* mine_stone = advancement_by_id("minecraft:story/mine_stone");
  CHECK(mine_stone != nullptr);
  CHECK(root != nullptr && mine_stone != nullptr);
  if (root != nullptr && mine_stone != nullptr) {
    // The pack's story root has exactly one child, and the whole story tree
    // hangs off it.
    CHECK_EQ(advancement_children(*root).size(), 1u);
    CHECK(advancement_children(*root)[0] == mine_stone);
    CHECK(advancement_root(*mine_stone) == root);
    // `#minecraft:stone_tool_materials` expanded to its three items.
    const GeneratedCriterion& stone = kAdvancementCriteria[mine_stone->criteria_first];
    CHECK_STR(stone.name, "get_stone");
    CHECK_EQ(stone.trigger, kAdvTriggerInventoryChanged);
    CHECK_EQ(stone.item_count, 3);
    CHECK_STR(stone.items[0], "minecraft:blackstone");
    CHECK_STR(stone.items[1], "minecraft:cobbled_deepslate");
    CHECK_STR(stone.items[2], "minecraft:cobblestone");
  }

  // An unmodelled criterion is marked and never matches: the location triggers
  // are the big family (210 criteria in all).
  int unsupported = 0;
  for (int i = 0; i < kAdvancementCriteriaCount; ++i)
    if ((kAdvancementCriteria[i].flags & kAdvConditionUnsupported) != 0)
      ++unsupported;
  CHECK_EQ(unsupported, 210);

  // ---- progress and requirements ------------------------------------------
  {
    AdvancementProgress progress;
    progress.update(*mine_stone);
    CHECK(!progress.is_done());
    CHECK(!progress.has_progress());
    CHECK_EQ(progress.requirement_count(), 1);
    CHECK_EQ(progress.completed_requirements(), 0);
    CHECK(progress.grant("get_stone", 4242));
    CHECK(progress.is_done());
    CHECK(progress.has_progress());
    CHECK_EQ(progress.completed_requirements(), 1);
    CHECK(progress.criterion_done("get_stone"));
    CHECK_EQ(progress.criteria().at("get_stone").obtained_ms, 4242);
    CHECK(!progress.grant("get_stone", 1)); // already done: no second grant
    CHECK(!progress.grant("not_a_criterion", 1));
    CHECK(progress.revoke("get_stone"));
    CHECK(!progress.is_done());
    CHECK(!progress.revoke("get_stone"));
  }
  {
    // A recipe advancement's requirement set is OR over its two criteria, so
    // either one completes it.
    const GeneratedAdvancement* andesite = advancement_by_id("minecraft:recipes/building_blocks/andesite");
    CHECK(andesite != nullptr);
    if (andesite != nullptr) {
      CHECK_EQ(andesite->criteria_count, 2);
      CHECK_EQ(andesite->requirement_set_count, 1);
      CHECK_EQ(kAdvancementRequirementSizes[andesite->requirement_sets_first], 2);
      AdvancementProgress progress;
      progress.update(*andesite);
      CHECK(progress.grant("has_the_recipe", 7));
      CHECK(progress.is_done());
      // The reward recipe lives on the row, not the progress.
      CHECK_EQ(andesite->reward_recipe_count, 1);
      CHECK_STR(andesite->reward_recipes[0], "minecraft:andesite");
    }
  }

  // ---- the trigger events --------------------------------------------------
  Inventory inventory(kPlayerInventorySize);
  {
    PlayerAdvancements advancements;
    const std::optional<int32_t> cobblestone = ItemRegistry::instance().id_of("minecraft:cobblestone");
    CHECK(cobblestone.has_value());
    if (cobblestone.has_value()) {
      CHECK(advancements.handle_inventory_changed(inventory, *cobblestone) >= 1u);
      // The pickup also satisfies the `has_*` criteria of every recipe
      // advancement whose ingredients include cobblestone (the slab, the wall,
      // the stairs...), so the story advancement is one completion among many
      // display-less ones.
      bool completed_stone = false;
      for (const GeneratedAdvancement* advancement : advancements.completed())
        if (std::string(advancement->id) == "minecraft:story/mine_stone")
          completed_stone = true;
      CHECK(completed_stone);
      CHECK(advancements.is_done(*mine_stone));
      // Until the flush, nothing is visible.
      CHECK(!advancements.is_visible(*mine_stone));
    }
    // The flush: reset on the first packet that says anything, the branch the
    // completion revealed, and the progress of every visible node.
    PlayerAdvancements::Update update = advancements.flush(true);
    CHECK(update.reset);
    CHECK(update.show);
    CHECK(update.removed.empty());
    // The root and the two nodes within two generations of the done node are
    // visible; so are the done display-less recipe advancements (vanilla sends
    // them and the client keeps them hidden).
    const auto added = [&](const char* id) {
      for (const GeneratedAdvancement* advancement : update.added)
        if (std::string(advancement->id) == id)
          return true;
      return false;
    };
    CHECK(added("minecraft:story/mine_stone"));
    CHECK(added("minecraft:story/root"));
    CHECK(added("minecraft:story/smelt_iron"));
    CHECK(added("minecraft:story/upgrade_tools"));
    bool progress_stone = false;
    for (const auto& entry : update.progress) {
      CHECK(advancements.is_visible(*entry.first));
      if (std::string(entry.first->id) == "minecraft:story/mine_stone")
        progress_stone = true;
    }
    CHECK(progress_stone);
    // The second flush has nothing to say and no reset bit.
    PlayerAdvancements::Update again = advancements.flush(true);
    CHECK(again.empty());
    CHECK(!again.reset);
    // The visibility is real: the nodes are visible now, and an unrelated
    // branch (the nether root) is not.
    CHECK(advancements.is_visible(*mine_stone));
    CHECK(advancements.is_visible(*root));
    const GeneratedAdvancement* nether_root = advancement_by_id("minecraft:nether/root");
    CHECK(nether_root != nullptr);
    if (nether_root != nullptr)
      CHECK(!advancements.is_visible(*nether_root));
  }
  {
    // The tick trigger: the crafting table's recipe advancement unlocks on the
    // player's own timer (`unlock_right_away`), whose requirement set is OR
    // with the recipe's `has_the_recipe`.
    PlayerAdvancements advancements;
    const GeneratedAdvancement* table =
        advancement_by_id("minecraft:recipes/decorations/crafting_table");
    CHECK(table != nullptr);
    CHECK_EQ(advancements.handle_tick(), 1u);
    CHECK_EQ(advancements.completed().size(), 1u);
    if (table != nullptr) {
      CHECK_STR(advancements.completed()[0]->id, "minecraft:recipes/decorations/crafting_table");
      CHECK(advancements.is_done(*table));
      CHECK_EQ(table->reward_recipe_count, 1);
      CHECK_STR(table->reward_recipes[0], "minecraft:crafting_table");
    }
  }
  {
    // A consume drives two criteria: `husbandry/root`'s condition-less
    // `consumed_item` (which completes the root) and `balanced_diet`'s `apple`
    // (one of its 40 AND requirement sets, so the item alone does not finish
    // it).
    PlayerAdvancements advancements;
    const GeneratedAdvancement* diet = advancement_by_id("minecraft:husbandry/balanced_diet");
    const GeneratedAdvancement* husbandry_root = advancement_by_id("minecraft:husbandry/root");
    const std::optional<int32_t> apple = ItemRegistry::instance().id_of("minecraft:apple");
    CHECK(diet != nullptr && husbandry_root != nullptr && apple.has_value());
    if (diet != nullptr && husbandry_root != nullptr && apple.has_value()) {
      CHECK(advancements.handle_consume_item(*apple) >= 1u);
      bool completed_root = false;
      bool completed_diet = false;
      for (const GeneratedAdvancement* advancement : advancements.completed()) {
        if (std::string(advancement->id) == "minecraft:husbandry/root")
          completed_root = true;
        if (std::string(advancement->id) == "minecraft:husbandry/balanced_diet")
          completed_diet = true;
      }
      CHECK(completed_root);
      CHECK(!completed_diet);
      CHECK(advancements.is_done(*husbandry_root));
      const AdvancementProgress* progress = advancements.progress_of(*diet);
      CHECK(progress != nullptr);
      if (progress != nullptr) {
        CHECK(progress->criterion_done("apple"));
        CHECK(!progress->is_done());
        CHECK_EQ(progress->requirement_count(), 40);
        CHECK_EQ(progress->completed_requirements(), 1);
      }
    }
  }
  {
    // A kill: `kill_a_mob`'s criteria are the victim types (one OR set) and
    // `adventure/root`'s `killed_something` carries no predicate at all, so one
    // zombie kill completes both.
    PlayerAdvancements advancements;
    const GeneratedAdvancement* kill_a_mob = advancement_by_id("minecraft:adventure/kill_a_mob");
    const GeneratedAdvancement* adventure_root = advancement_by_id("minecraft:adventure/root");
    CHECK(kill_a_mob != nullptr && adventure_root != nullptr);
    if (kill_a_mob != nullptr && adventure_root != nullptr) {
      CHECK(advancements.handle_player_killed_entity("minecraft:zombie") >= 1u);
      bool completed_mob = false;
      for (const GeneratedAdvancement* advancement : advancements.completed())
        if (std::string(advancement->id) == "minecraft:adventure/kill_a_mob")
          completed_mob = true;
      CHECK(completed_mob);
      CHECK(advancements.is_done(*kill_a_mob));
      CHECK(advancements.is_done(*adventure_root));
      CHECK(advancements.completed().size() >= 2u);
    }
    // A victim type no criterion names still satisfies the root's
    // condition-less criterion, but not `kill_a_mob`.
    PlayerAdvancements other;
    CHECK(other.handle_player_killed_entity("minecraft:armor_stand") >= 1u);
    if (kill_a_mob != nullptr && adventure_root != nullptr) {
      CHECK(!other.is_done(*kill_a_mob));
      CHECK(other.is_done(*adventure_root));
    }
  }

  {
    // `minecraft:recipe_unlocked`: naming a recipe completes that recipe's own
    // `has_the_recipe` criterion — the recipe advancement tree's OR partner of
    // `unlock_right_away`. A recipe the pack has no advancement for still
    // matches nothing but the condition-less criteria, which there are none of.
    PlayerAdvancements advancements;
    // The count is criteria, and exactly one recipe_unlocked criterion names
    // `crafting_table` (generated table: line 9366 -- the tree's own `has_the_recipe`).
    CHECK_EQ(advancements.handle_recipe_unlocked("minecraft:crafting_table"), 1u);
    const GeneratedAdvancement* table =
        advancement_by_id("minecraft:recipes/decorations/crafting_table");
    CHECK(table != nullptr);
    if (table != nullptr)
      CHECK(advancements.is_done(*table));
    CHECK_EQ(advancements.handle_recipe_unlocked("minecraft:not_a_recipe"), 0u);
  }
  {
    // `minecraft:recipe_crafted`: a smithing trim's craft names that trim's own
    // criteria — one in each of the two trim advancements (`armor_trimmed_*`).
    // The exclusive-pattern one is an AND of eight, so the single craft leaves it
    // open; the any-pattern one is a single OR set of eighteen, so the craft
    // completes it. (`kAdvConditionUnsupported` is not set on either: a trim
    // names a concrete recipe key, which the generated table carries.)
    PlayerAdvancements advancements;
    // Two criteria name this trim recipe -- one in each trim advancement -- and
    // the event must report both: a count that stopped at 1 hid a `bool` where
    // the contract says "how many criteria it granted".
    CHECK_EQ(advancements.handle_recipe_crafted(
                 "minecraft:rib_armor_trim_smithing_template_smithing_trim"),
             2u);
    const GeneratedAdvancement* any_trim =
        advancement_by_id("minecraft:adventure/trim_with_any_armor_pattern");
    const GeneratedAdvancement* all_trims =
        advancement_by_id("minecraft:adventure/trim_with_all_exclusive_armor_patterns");
    CHECK(any_trim != nullptr && all_trims != nullptr);
    if (any_trim != nullptr && all_trims != nullptr) {
      CHECK(advancements.is_done(*any_trim));
      CHECK(!advancements.is_done(*all_trims));
      // Both advancements' own `..._rib_...` criteria moved, whatever the event
      // reports as its count.
      const AdvancementProgress* exclusive = advancements.progress_of(*all_trims);
      CHECK(exclusive != nullptr &&
            exclusive->criterion_done(
                "armor_trimmed_minecraft:rib_armor_trim_smithing_template_smithing_trim"));
    }
    // A recipe no trim criterion names matches nothing.
    PlayerAdvancements other;
    CHECK_EQ(other.handle_recipe_crafted("minecraft:oak_planks"), 0u);
  }
  {
    // `minecraft:bred_animals`: the child's type completes `breed_an_animal`
    // (its one condition-less `bred` criterion) and names one of
    // `bred_all_animals`' twenty-six per-animal criteria, which is an AND and so
    // stays open. The pair's *one* type fills both parent slots — `Animal.canMate`
    // compares classes, so the two parents of a birth share an entity type.
    PlayerAdvancements advancements;
    // Two criteria again: `bred_all_animals`' `minecraft:cow` and
    // `breed_an_animal`'s condition-less `bred`.
    CHECK_EQ(advancements.handle_bred_animals("minecraft:cow", "minecraft:cow", "minecraft:cow"),
             2u);
    const GeneratedAdvancement* breed =
        advancement_by_id("minecraft:husbandry/breed_an_animal");
    const GeneratedAdvancement* all_animals =
        advancement_by_id("minecraft:husbandry/bred_all_animals");
    CHECK(breed != nullptr && all_animals != nullptr);
    if (breed != nullptr && all_animals != nullptr) {
      CHECK(advancements.is_done(*breed));
      CHECK(!advancements.is_done(*all_animals));
      // The per-animal criterion the child matched did move, though.
      const AdvancementProgress* per_animal = advancements.progress_of(*all_animals);
      CHECK(per_animal != nullptr && per_animal->criterion_done("minecraft:cow"));
    }
    // A kind no criterion names still satisfies the condition-less `bred`.
    PlayerAdvancements other;
    // Only the condition-less `bred` names no kind, so a kind none of the 26
    // criteria names grants one criterion, not two.
    CHECK_EQ(other.handle_bred_animals("minecraft:armor_stand", "minecraft:armor_stand",
                                       "minecraft:armor_stand"),
             1u);
    if (breed != nullptr)
      CHECK(other.is_done(*breed));
    if (all_animals != nullptr)
      CHECK(!other.is_done(*all_animals));
  }

  // ---- the selected tab ----------------------------------------------------
  {
    PlayerAdvancements advancements;
    std::string tab = "minecraft:story/root";
    CHECK(advancements.set_selected_tab(&tab));
    CHECK(advancements.selected_tab().has_value());
    CHECK_STR(*advancements.selected_tab(), "minecraft:story/root");
    CHECK(!advancements.set_selected_tab(&tab)); // unchanged
    // A node that is not a displayed root selects nothing.
    std::string inner = "minecraft:story/mine_stone";
    CHECK(advancements.set_selected_tab(&inner));
    CHECK(!advancements.selected_tab().has_value());
    CHECK(!advancements.set_selected_tab(nullptr)); // already closed
    CHECK(advancements.set_selected_tab(&tab));
    CHECK(advancements.set_selected_tab(nullptr));
    CHECK(!advancements.selected_tab().has_value());
  }

  if (failures == 0)
    std::printf("advancement: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
