// SPDX-License-Identifier: GPL-3.0-or-later
#include "translation/t1_content.h"

#include "translation/t1_blocks.generated.h"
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

} // namespace

const mc::world::BlockStateTable& block_states() {
  static const RemappedBlockStateTable table(kCanonicalTo12111);
  return table;
}

} // namespace mc::translation::t1
