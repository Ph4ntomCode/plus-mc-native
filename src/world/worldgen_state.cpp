// SPDX-License-Identifier: GPL-3.0-or-later

#include "world/worldgen_state.h"

#include <string_view>

namespace mc::world {

WgRandomState::WgRandomState(int64_t seed) {
  // `RandomState(this.random = settings.getRandomSource().newInstance(seed).forkPositional())`.
  root_ = WgRandom(seed).fork_positional();
  aquifer_random_ = root_.from_hash_of("minecraft:aquifer").fork_positional();
  ore_random_ = root_.from_hash_of("minecraft:ore").fork_positional();

  // `Noises.instantiate` builds every one of these the same way — a positional
  // stream named after the parameter set — so the two `legacy_random` sets are
  // built from their data-pack parameters too, which is also what the reference
  // dump does. (`RandomState` would override those two with instances built on
  // a `LegacyRandomSource`; see the header for why this port does not.)
  noises_.resize(sizeof(kWgNoiseParams) / sizeof(kWgNoiseParams[0]));
  for (size_t i = 0; i < noises_.size(); ++i) {
    const WgNoiseParams& params = kWgNoiseParams[i];
    WgRandom random = root_.from_hash_of(params.name);
    noises_[i].init(random, params.first_octave, kWgNoiseAmplitudes + params.amplitude_offset,
                    static_cast<int>(params.amplitude_count));
  }

  blended_.resize(1);
  WgRandom terrain_random = root_.from_hash_of("minecraft:terrain");
  blended_[0].init(terrain_random, kWgBlendedNoise[0]);
}

}  // namespace mc::world
