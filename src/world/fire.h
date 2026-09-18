// SPDX-License-Identifier: GPL-3.0-or-later
//
// Fire: the `minecraft:fire` block as a hazard, and the burning state of a
// living entity (Phase 3 milestone G follow-up).
//
// Before this, fire existed only as a *predicate* in the potion module: a water
// bottle knew a target could be "on fire" and that a block could be doused, but
// nothing could be on fire and nothing could burn. Both halves are real now,
// which is what makes `AbstractThrownPotion.onHitBlock` and `onHitAsWater`
// observable instead of unfalsifiable.
//
// Modelled, and from where:
//   * `FlintAndSteelItem.useOn` — light a campfire or a candle (setting `lit`),
//     or place fire in the cell past the clicked face when it is air and
//     `BaseFireBlock.canBePlacedAt` allows it; the item is *damaged*, not
//     consumed;
//   * `BaseFireBlock.getState` / `FireBlock.getStateForPlacement` — soul fire
//     over a soul-fire base block, else fire at age 0 whose five connection
//     properties say which neighbours burn;
//   * `FireBlock.canSurvive` — the block below is sturdy, or a neighbour burns.
//     `FireBlock.canBurn` reads the generated flammability table
//     (src/world/fire_table.h);
//   * `BaseFireBlock.entityInside` — a living entity whose box overlaps a fire
//     block is ignited for 8 seconds (`fireIgnite`) and takes that block's own
//     damage (1.0 for fire, 2.0 for soul fire) on every tick it is inside;
//   * `Entity.baseTick` — the 1.0 `on_fire` damage every 20 ticks while
//     `remainingFireTicks` counts down, and the shared on-fire flag the client
//     draws the flames from; `Entity.extinguishFire`'s clear;
//   * `AbstractThrownPotion.dowseFire` and its caller — the six positions a
//     water bottle douses: the cell the bottle was in, the block it hit, and
//     that cell's four horizontal neighbours.
//
// What is NOT modelled, and why:
//   * **fire does not spread, age out or burn blocks down.** `FireBlock.tick` is
//     a random *block* tick: it needs a per-chunk block-tick loop this server
//     does not have (the same reason a furnace only ticks while it is open) and
//     the burn-odds half of the same table. The ignite odds are generated and
//     used — they decide where fire may exist at all — while the burn odds are
//     carried unused. A fire that is lit therefore stays lit, on whatever it was
//     lit on, until something douses or breaks it;
//   * **nothing is fire-immune.** `Entity.fireImmune()` is a property of the
//     entity *type*, and neither a player nor any of the six mobs here sets it,
//     so the parameter is threaded through for correctness and is always false
//     in play;
//   * **the `burning_time` attribute** (`LivingEntity.igniteForTicks` scales the
//     ticks by it) is not applied: it is only ever modified by equipment this
//     server does not model, so it stays 1.0;
//   * **fire's portal branch.** `BaseFireBlock.getState` and `onPlace` look for
//     a portal shape in an obsidian frame; nothing here can build one, so an
//     obsidian frame lights no portal. `canBePlacedAt`'s own answer is
//     unaffected — `isPortal` only ever *widens* what is allowed, and a cell
//     beside obsidian with a sturdy or burning neighbour passes either way;
//   * **sounds and particles.** This server sends no sound packets at all, so
//     flint-and-steel's strike, a candle's extinguish and a player's own fire
//     break (`levelEvent 1009` from `playerWillDestroy`) are silent. The water
//     douse's 1009 for a campfire *is* sent, because that one is the potion's
//     own packet. Candle smoke particles are not spawned.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "world/chunk.h"

namespace mc::world {

// ---- vanilla constants ------------------------------------------------------

// `FireBlock`'s and `SoulFireBlock`'s own `fireDamage` constructor arguments.
constexpr float kFireBlockDamage = 1.0f;
constexpr float kSoulFireBlockDamage = 2.0f;
// `BaseFireBlock.SECONDS_ON_FIRE`, the length of `fireIgnite`.
constexpr float kFireSecondsOnFire = 8.0f;
// `BaseFireBlock.MIN_FIRE_TICKS_TO_ADD` / `MAX_FIRE_TICKS_TO_ADD`: the
// `nextInt(min, max)` a *player* walking into fire has added, where a mob's
// burntime is only ever bumped by one.
constexpr int kFireMinTicksToAdd = 1;
constexpr int kFireMaxTicksToAdd = 3;
// `Player.getFireImmuneTicks`: 20 ticks, where every other entity here answers
// 0. It is the depth of the negative countdown a player idles at, and therefore
// the second of standing in fire they get before the flames catch.
constexpr int kPlayerFireImmuneTicks = 20;

// ---- names ------------------------------------------------------------------

constexpr std::string_view kFireBlock = "minecraft:fire";
constexpr std::string_view kSoulFireBlock = "minecraft:soul_fire";

// `#minecraft:soul_fire_base_blocks` (soul sand and soul soil): the block below
// that makes the fire above it *soul* fire.
bool fire_is_soul_base(const BlockStateKey& state);
// `BlockTags.FIRE`, i.e. `minecraft:fire` and `minecraft:soul_fire`.
bool fire_is_fire(const BlockStateKey& state);
// `Level.isEmptyBlock`: air, cave air or void air.
bool fire_is_air(const BlockStateKey& state);

// `FireBlock.getIgniteOdds` for a block *name*, 0 when the block is not in the
// table. `FireBlock.canBurn(state)` is this being non-zero, with a waterlogged
// state answering 0 whatever its block would say.
int fire_ignite_odds(std::string_view block_name);
bool fire_block_can_burn(const BlockStateKey& state);

// ---- the world the rules read -----------------------------------------------

// `is_sturdy` answers `BlockState.isFaceSturdy(level, pos, Direction.UP)`. This
// server has no collision shapes, so callers pass the same "not air and not a
// fluid" predicate the mobs and orbs collide with; an empty one means nothing is
// sturdy (which is what a bare unit test wants).
struct FireWorld {
  std::function<BlockStateKey(int, int, int)> get_block;
  std::function<bool(int, int, int)> is_sturdy;
};

// `FireBlock.getStateForPlacement` (via `BaseFireBlock.getState`): the state
// fire takes when it is placed at this cell. A name/properties key, so the
// caller looks its network id up in the block-state table like any placement.
BlockStateKey fire_placement_state(const FireWorld& world, int x, int y, int z);

// `FireBlock.canSurvive`: the block below is sturdy, or one of the six
// neighbours burns (`isValidFireLocation`).
bool fire_can_survive(const FireWorld& world, int x, int y, int z);

// `BaseFireBlock.canBePlacedAt`: the cell is empty and the state fire would take
// there can survive. The portal branch is the one documented omission.
bool fire_can_be_placed_at(const FireWorld& world, int x, int y, int z);

// ---- the water bottle's douse ----------------------------------------------

struct FireBlockPos {
  int x = 0, y = 0, z = 0;
};

// The step of one `Direction` ordinal as the wire numbers them: 0 down, 1 up,
// 2 north, 3 south, 4 west, 5 east.
void block_face_step(int face, int* dx, int* dy, int* dz);

// `AbstractThrownPotion.onHitBlock`'s four-way douse, for a bottle that broke on
// the `face` of the block at (hit_x, hit_y, hit_z): the cell the bottle was in
// (`blockEffectPos = blockHitPos.relative(hitDirection)`), the block it hit
// (that cell's opposite neighbour), and that cell's four horizontal neighbours —
// six positions, in vanilla's own order.
std::vector<FireBlockPos> fire_douse_positions(int hit_x, int hit_y, int hit_z, int face);

// What a douse does to one position.
enum class DouseKind : uint8_t {
  kNone = 0,     // nothing here burns
  kFire,         // a fire block: `destroyBlock(pos, false)`
  kCampfire,     // a lit campfire: level event 1009, then `lit=false`
  kCandle,       // a lit candle or candle cake: `lit=false`
};

// `blockState.is(BlockTags.FIRE)`, `CampfireBlock.isLitCampfire` and
// `AbstractCandleBlock.isLit`, in that order (which is vanilla's own order of
// tests). The `#minecraft:campfires`, `#minecraft:candles` and
// `#minecraft:candle_cakes` memberships are the two campfire names and the
// `_candle` / `_candle_cake` suffixes, which is exactly what those tags hold in
// 26.2.
DouseKind fire_douse_kind(const BlockStateKey& state);

// The state of a doused campfire or candle: `lit=false`, every other property
// kept (`state.setValue(LIT, false)`).
BlockStateKey fire_doused_state(const BlockStateKey& state);

// `CampfireBlock.canLight` / `CandleBlock.canLight` / `CandleCakeBlock.canLight`:
// whether flint and steel can light this block (so `useOn` applies
// `state.setValue(LIT, true)` instead of placing fire).
bool fire_can_light(const BlockStateKey& state);
// That state: `lit=true`, every other property kept.
BlockStateKey fire_lit_state(const BlockStateKey& state);

// ---- the burning entity -----------------------------------------------------

// `Entity.remainingFireTicks` and the four things vanilla reads it for. Shared
// by the player's SurvivalState and by a mob, because `baseTick`, the block pass
// and `fireIgnite` are the same code for both.
//
// The countdown is *signed* and that is the whole trick: `applyEffectsFromBlocks`
// leaves it at `-getFireImmuneTicks()` whenever the entity is not burning, and
// `fireIgnite` walks it back up by one a tick, so a player (whose immunity is 20
// ticks, unlike every mob's 0) takes a full second of standing in a fire before
// they catch. The caller drives the three steps in vanilla's order:
//
//     if (burning.tick(immune, in_lava))                     // baseTick
//       hurt("on_fire", 1.0f);
//     float fire_damage = 0.0f;
//     bool ignited = false;
//     if (fire_entity_inside(world, box, &fire_damage)) {     // applyEffectsFromBlocks
//       ignited = fire_ignite(burning, immune, is_player, roll);
//       hurt("in_fire", fire_damage);
//     }
//     burning.reset_if_not_burning(ignited);
struct Burning {
  int remaining_ticks = 0;
  // `Entity.getFireImmuneTicks`: 20 for a player, 0 for everything else this
  // server can spawn. The idle countdown is the negative of this.
  int immune_ticks = 0;

  // `Entity.isOnFire`: `!fireImmune() && remainingFireTicks > 0`. The client
  // draws the flames from the shared flag, which is this value.
  bool on_fire() const {
    return remaining_ticks > 0;
  }

  // `Entity.igniteForTicks`: only ever *raises* the countdown.
  void ignite_ticks(int ticks) {
    if (remaining_ticks < ticks)
      remaining_ticks = ticks;
  }
  // `Entity.igniteForSeconds`: `floor(seconds * 20)`, which for the 8 seconds
  // fire ignites for is 160 ticks.
  void ignite_seconds(float seconds) {
    ignite_ticks(static_cast<int>(seconds * 20.0f));
  }
  // `Entity.clearFire`: `setRemainingFireTicks(min(0, getRemainingFireTicks()))`
  // — a negative countdown (which is what gates `fireIgnite`'s bump) is kept.
  void clear() {
    if (remaining_ticks > 0)
      remaining_ticks = 0;
  }
  // `Entity.extinguishFire`: the clear, plus a sound the caller would send.
  void extinguish() {
    clear();
  }

  // `Entity.baseTick`'s fire block. Returns true when this tick's 1.0
  // `minecraft:on_fire` damage is due; a fire-immune entity clears instead and
  // never counts down. `in_lava` suppresses the damage but not the countdown,
  // exactly as vanilla's `remainingFireTicks % 20 == 0 && !this.isInLava()`.
  bool tick(bool fire_immune, bool in_lava = false) {
    if (remaining_ticks <= 0)
      return false;
    if (fire_immune) {
      clear();
      return false;
    }
    const bool hurt = remaining_ticks % 20 == 0 && !in_lava;
    --remaining_ticks;
    return hurt;
  }

  // `applyEffectsFromBlocks`'s tail: an entity that is not on fire and was not
  // ignited by this tick's block pass has its countdown reset to
  // `-getFireImmuneTicks()`. (Vanilla also clears fire in rain here; this server
  // has no weather.)
  void reset_if_not_burning(bool ignited_this_tick) {
    if (!on_fire() && !ignited_this_tick)
      remaining_ticks = -immune_ticks;
  }
};

// A fresh countdown at the right idle depth for its owner: 20 ticks of immunity
// for a player, none for a mob.
inline Burning player_burning() {
  Burning burning;
  burning.immune_ticks = kPlayerFireImmuneTicks;
  return burning;
}

// `BaseFireBlock.fireIgnite`: walking into fire. A countdown below zero is
// nudged up by one; a *player* at or above zero has `nextInt(1, 3)` added (1 or
// 2), which is what `added_ticks` carries — pass a draw in [1, 3). Once the
// countdown is at or above zero the entity ignites for 8 seconds. Fire-immune
// entities are untouched. Returns whether the countdown grew, which is vanilla's
// `wasIgnitedThisTick` and what suppresses the reset above.
bool fire_ignite(Burning& burning, bool fire_immune, bool is_player, int added_ticks);

// `BaseFireBlock.entityInside`'s half this server can see: is any cell the box
// overlaps a fire block, and what damage does it deal? `*out_damage` receives
// the *last* fire block found (vanilla applies the effect once per overlapping
// block, so soul fire inside a fire cluster wins only if it is the one the box
// was checked through last — in practice an entity stands in one block).
bool fire_entity_inside(const FireWorld& world, double min_x, double min_y, double min_z,
                        double max_x, double max_y, double max_z, float* out_damage);

} // namespace mc::world
