// SPDX-License-Identifier: GPL-3.0-or-later
#include "translation/t1_content.h"

#include <cstddef>

#include "translation/t1_blocks.generated.h"
#include "translation/t1_registries.generated.h"
#include "world/block_states.h"

namespace mc::translation::t1 {

namespace {

class RemappedBlockStateTable final : public mc::world::BlockStateTable {
public:
  explicit RemappedBlockStateTable(const int32_t* map) : map_(map) {}

  std::optional<int32_t> lookup(const mc::world::BlockStateKey& key) const override {
    const auto canonical = mc::world::full_block_states().lookup(key);
    if (!canonical || *canonical < 0 || *canonical >= kCanonicalBlockStateCount)
      return 0; // a state outside the generated registry is safer as air
    const int32_t target = map_[*canonical];
    return target < 0 ? 0 : target;
  }

private:
  const int32_t* map_;
};

static_assert(sizeof(kCanonicalTo12111) / sizeof(kCanonicalTo12111[0]) ==
              kCanonicalBlockStateCount);
static_assert(kCanonicalBlockStateCount == mc::world::kBlockStateCount);
static_assert(sizeof(kCanonicalItemTo12111) / sizeof(kCanonicalItemTo12111[0]) ==
              kCanonicalItemCount);
static_assert(sizeof(kCanonicalEntityTypeTo12111) /
                  sizeof(kCanonicalEntityTypeTo12111[0]) ==
              kCanonicalEntityTypeCount);
static_assert(sizeof(kCanonicalMenuTo12111) / sizeof(kCanonicalMenuTo12111[0]) ==
              kCanonicalMenuCount);

} // namespace

const mc::world::BlockStateTable& block_states() {
  static const RemappedBlockStateTable table(kCanonicalTo12111);
  return table;
}

int32_t target_item_id(int32_t canonical_item_id) {
  if (canonical_item_id < 0 || canonical_item_id >= kCanonicalItemCount)
    return -1;
  return kCanonicalItemTo12111[canonical_item_id];
}

int32_t canonical_item_id(int32_t target_item_id) {
  if (target_item_id < 0)
    return -1;
  for (int32_t canonical = 0; canonical < kCanonicalItemCount; ++canonical)
    if (kCanonicalItemTo12111[canonical] == target_item_id)
      return canonical;
  return -1;
}

int32_t target_entity_type_id(int32_t canonical_entity_type_id) {
  if (canonical_entity_type_id < 0 || canonical_entity_type_id >= kCanonicalEntityTypeCount)
    return -1;
  return kCanonicalEntityTypeTo12111[canonical_entity_type_id];
}

int32_t target_menu_id(int32_t canonical_menu_id) {
  if (canonical_menu_id < 0 || canonical_menu_id >= kCanonicalMenuCount)
    return -1;
  return kCanonicalMenuTo12111[canonical_menu_id];
}

void write_item_stack(mc::net::Writer& w, const mc::world::ItemStack& stack) {
  const int32_t item = target_item_id(stack.item);
  if (stack.empty() || item < 0) {
    w.varint(0);
    return;
  }
  // Count, item, added components, removed components. Sending an empty patch
  // keeps the stack renderable without guessing at a newer component payload.
  w.varint(static_cast<uint32_t>(stack.count));
  w.varint(static_cast<uint32_t>(item));
  w.varint(0);
  w.varint(0);
}

} // namespace mc::translation::t1
