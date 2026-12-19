// SPDX-License-Identifier: GPL-3.0-or-later
//
// Entity-population slicing for the region scheduler (docs/PLAN.md §6.2,
// docs/PHASE5.md ordered item 3). The scheduler owns *policy* — regions, lanes,
// seeds — and the mob pass in server/session.cpp showed the shape an entity
// population needs on top of it:
//
//   1. decide which entities must stay together (a mob with its mate or parent),
//   2. place each cluster in the region of its lowest-indexed member,
//   3. move each region's slice out of the registry and hand it to one lane,
//   4. put the survivors back at their original slots, so the registry's order
//      after the tick is the order it had before it.
//
// This header is steps 2-4 for any population, so the orb, item, potion,
// projectile and TNT passes do not each re-derive the grouping and the restore.
// Steps 1 and 3's body stay with the caller: only it knows what a slice reads.
//
// The slice is *closed* under its coupling by construction: a cluster is never
// split by a region edge, so a tick that reads another member of its own slice
// (an orb merging into a neighbour, an item absorbing a stack) sees the same
// entities whichever lane runs it, and no lane ever looks at another lane's
// live entity.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "core/arena.h"
#include "sim/region_scheduler.h"

namespace mc::sim {

// The union-find the caller fills with the pairs its tick reads across. The
// representative is always the cluster's lowest index, so the region a cluster
// lands in does not depend on the order the links were seen in.
class EntityClusters {
public:
  explicit EntityClusters(size_t count) : parent_(count) {
    for (size_t i = 0; i < count; ++i)
      parent_[i] = i;
  }

  size_t count() const {
    return parent_.size();
  }

  // Path halving. The tree is a link deep at most, because `join` always hangs
  // the higher root under the lower one.
  size_t root(size_t index) {
    while (parent_[index] != index) {
      parent_[index] = parent_[parent_[index]];
      index = parent_[index];
    }
    return index;
  }

  void join(size_t a, size_t b) {
    const size_t ra = root(a), rb = root(b);
    if (ra == rb)
      return;
    if (ra < rb)
      parent_[rb] = ra;
    else
      parent_[ra] = rb;
  }

private:
  std::vector<size_t> parent_;
};

// One region's slice: the entities it owns for the tick, the slots they came
// from (ascending) and their entity ids at tick start.
template <typename Entity> struct EntitySlice {
  RegionPos region;
  std::vector<size_t> slots;
  std::vector<int32_t> ids;
  std::vector<Entity> entities;
};

// The whole partition: `regions` is the scheduler's canonical order and
// `slices[i]` is `regions[i]`'s slice.
template <typename Entity> struct EntitySlicePlan {
  size_t population = 0;
  std::vector<RegionPos> regions;
  std::vector<EntitySlice<Entity>> slices;

  const EntitySlice<Entity>* find(RegionPos region) const {
    const auto it = std::lower_bound(regions.begin(), regions.end(), region);
    if (it == regions.end() || !(*it == region))
      return nullptr;
    return &slices[static_cast<size_t>(it - regions.begin())];
  }

  EntitySlice<Entity>* find(RegionPos region) {
    const auto it = std::lower_bound(regions.begin(), regions.end(), region);
    if (it == regions.end() || !(*it == region))
      return nullptr;
    return &slices[static_cast<size_t>(it - regions.begin())];
  }
};

// One scratch arena per thread shared by every entity population; each plan
// resets it with ArenaScope, so six populations no longer retain six blocks.
inline mc::core::Arena& entity_slice_scratch() {
  static thread_local mc::core::Arena scratch(64 * 1024);
  return scratch;
}

// Partitions `entities` (which is left empty) into one slice per tick region.
// `clusters` must have been filled by the caller over the same indices, and
// `chunk_of` answers the chunk an entity occupies *at tick start* — the slice a
// cluster lands in is the region of that chunk for its lowest-indexed member.
template <typename Entity, typename IdOf, typename ChunkOf>
EntitySlicePlan<Entity> make_entity_slice_plan(std::vector<Entity>& entities,
                                               const RegionGrid& grid, EntityClusters& clusters,
                                               IdOf id_of, ChunkOf chunk_of) {
  EntitySlicePlan<Entity> plan;
  plan.population = entities.size();
  if (entities.empty())
    return plan;

  // A cluster's region is decided by its first member in index order, which is
  // its root (the root is the lowest index).
  //
  // Grouping is a flat, region-then-slot sort over arena scratch instead of a
  // `std::map<RegionPos, std::vector<size_t>>`: the map allocated a node and a
  // growing vector per region on every tick. The arena is thread-local and
  // reset by `ArenaScope` when the plan is built, so the steady state reuses one
  // block with no heap traffic; only the returned plan's own vectors allocate.
  struct Entry {
    RegionPos region;
    size_t slot;
  };
  mc::core::Arena& scratch = entity_slice_scratch();
  mc::core::ArenaScope scope(scratch);
  const size_t cluster_count = clusters.count();
  RegionPos* cluster_region =
      cluster_count != 0 ? scratch.allocate<RegionPos>(cluster_count) : nullptr;
  std::uint8_t* has_region =
      cluster_count != 0 ? scratch.allocate<std::uint8_t>(cluster_count) : nullptr;
  if (has_region != nullptr)
    std::memset(has_region, 0, cluster_count * sizeof(std::uint8_t));
  Entry* entries = scratch.allocate<Entry>(entities.size());
  for (size_t i = 0; i < entities.size(); ++i) {
    const size_t root = clusters.root(i);
    if (!has_region[root]) {
      const std::pair<int, int> chunk = chunk_of(entities[i]);
      cluster_region[root] = grid.region_of(chunk.first, chunk.second);
      has_region[root] = 1;
    }
    entries[i] = Entry{cluster_region[root], i};
  }
  // Slots are unique, so sorting by (region, slot) is deterministic and gives
  // the same canonical region order and ascending slot order the map produced.
  std::sort(entries, entries + entities.size(), [](const Entry& a, const Entry& b) {
    if (a.region != b.region)
      return a.region < b.region;
    return a.slot < b.slot;
  });

  size_t group_count = 0;
  for (size_t i = 0; i < entities.size(); ++i)
    if (i == 0 || entries[i].region != entries[i - 1].region)
      ++group_count;
  plan.regions.reserve(group_count);
  plan.slices.reserve(group_count);
  size_t begin = 0;
  while (begin < entities.size()) {
    size_t end = begin + 1;
    while (end < entities.size() && entries[end].region == entries[begin].region)
      ++end;
    EntitySlice<Entity> slice;
    slice.region = entries[begin].region;
    slice.slots.resize(end - begin);
    slice.ids.resize(end - begin);
    slice.entities.reserve(end - begin);
    for (size_t k = begin; k < end; ++k) {
      const size_t slot = entries[k].slot;
      slice.slots[k - begin] = slot;
      slice.ids[k - begin] = id_of(entities[slot]);
      slice.entities.push_back(std::move(entities[slot]));
    }
    plan.regions.push_back(slice.region);
    plan.slices.push_back(std::move(slice));
    begin = end;
  }
  entities.clear();
  return plan;
}

// Puts the survivors back at their original slots, in the population's original
// order; whatever a slice's tick erased simply disappears. The walk assumes the
// tick preserved the order of the survivors and never reordered them — true of
// every `ticks_*` module, which erases and reports rather than sorting. A slice
// that somehow lost an id the module did not report as removed is skipped
// rather than mis-assigned: the ids are matched, not counted.
template <typename Entity, typename IdOf>
void restore_entity_slices(std::vector<Entity>& entities, EntitySlicePlan<Entity>& plan,
                           IdOf id_of) {
  std::vector<std::optional<Entity>> placed(plan.population);
  for (EntitySlice<Entity>& slice : plan.slices) {
    size_t survivor = 0;
    for (size_t k = 0; k < slice.ids.size() && survivor < slice.entities.size(); ++k) {
      if (id_of(slice.entities[survivor]) != slice.ids[k])
        continue;
      placed[slice.slots[k]] = std::move(slice.entities[survivor]);
      ++survivor;
    }
  }
  entities.clear();
  entities.reserve(plan.population);
  for (std::optional<Entity>& entity : placed)
    if (entity)
      entities.push_back(std::move(*entity));
}

} // namespace mc::sim
