// SPDX-License-Identifier: GPL-3.0-or-later
//
// `RandomState`'s seed wiring, minus the registries: one seed turns into the
// root positional factory, that factory turns into the aquifer and ore
// factories and into every `NormalNoise` the data pack defines, and the terrain
// factory turns into the one `BlendedNoise` the overworld's `base_3d_noise`
// resolves to.
//
// The order of `RandomState`'s own forks is load-bearing and is reproduced
// here exactly:
//
//   root   = newXoroshiro(seed).forkPositional()          // consumes 2 longs
//   aquifer = root.fromHashOf("minecraft:aquifer").forkPositional()
//   ore     = root.fromHashOf("minecraft:ore").forkPositional()
//
// Everything after that is *name*-derived and therefore order-independent:
// `Noises.instantiate` builds a noise from `root.fromHashOf(name)`, and
// `BlendedNoise.withNewRandom` builds the terrain noise from
// `root.fromHashOf("minecraft:terrain")`.
//
// One honest gap: vanilla swaps `minecraft:nether/temperature` and
// `minecraft:nether/vegetation` for instances built on a `LegacyRandomSource`
// (`RandomState.NoiseWiringHelper.visitNoise`), and this port has no
// `LegacyRandomSource` yet. Both are marked `legacy_random` in the generated
// table and are built here from their data-pack parameters instead, which is
// exactly what the reference dump does — and neither is reachable from the
// overworld router, so overworld terrain is unaffected.
#pragma once

#include <cstdint>
#include <vector>

#include "world/worldgen_noise.h"
#include "world/worldgen_random.h"
#include "world/worldgen_table.h"

namespace mc::world {

class WgRandomState {
public:
  explicit WgRandomState(int64_t seed);

  const WgNormalNoise& noise(int32_t index) const {
    return noises_[index];
  }
  const WgBlendedNoise& blended(int32_t index) const {
    return blended_[index];
  }

  const WgPositionalFactory& root_random() const {
    return root_;
  }
  const WgPositionalFactory& aquifer_random() const {
    return aquifer_random_;
  }
  const WgPositionalFactory& ore_random() const {
    return ore_random_;
  }

  // `RandomState.getOrCreateRandomFactory(name)`, used by the surface system
  // and by anything else that wants its own named stream.
  WgPositionalFactory named_random(std::string_view name) const {
    return root_.from_hash_of(name).fork_positional();
  }

private:
  WgPositionalFactory root_;
  WgPositionalFactory aquifer_random_;
  WgPositionalFactory ore_random_;
  std::vector<WgNormalNoise> noises_;
  std::vector<WgBlendedNoise> blended_;
};

} // namespace mc::world
