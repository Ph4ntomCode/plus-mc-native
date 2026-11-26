// SPDX-License-Identifier: GPL-3.0-or-later
//
// The translated effect-particle ids: `DATA_EFFECT_PARTICLES` carries
// `minecraft:particle_type` registry ids, and that built-in registry's order is
// not the same in the canonical 26.3 and in the releases a translated
// connection speaks — 1.21.11 puts entity_effect at 21 and the omens at
// 111/112, 26.1 at 21/113/114, 26.2 at 28/120/121, while 26.3 itself has
// 28/123/124. So a translated peer gets the tier's own ids, exactly as it gets
// the tier's own synched-data indexes.
#pragma once

#include <cstdint>

#include "translation/particle_ids.generated.h"
#include "world/effect.h"

namespace mc::translation {

// The generated canonical triple and the one `world/effect.cpp` names have to
// be the same numbers: the map below is keyed by the world constants, and a
// report changing either side has to fail here rather than silently send an id
// the client resolves as another particle.
static_assert(kCanonicalEntityEffectParticleId == mc::world::kEntityEffectParticleType,
              "26.3's entity_effect id moved; regenerate with tools/gen_particle_ids.py");
static_assert(kCanonicalRaidOmenParticleId == mc::world::kRaidOmenParticleType,
              "26.3's raid_omen id moved; regenerate with tools/gen_particle_ids.py");
static_assert(kCanonicalTrialOmenParticleId == mc::world::kTrialOmenParticleType,
              "26.3's trial_omen id moved; regenerate with tools/gen_particle_ids.py");

namespace detail {

// One release's ids, or nullptr for a protocol this tree does not translate.
constexpr const EffectParticleIds* ids_for(int protocol) {
  if (protocol == 774)
    return &kEffectParticleIds774;
  if (protocol == 775)
    return &kEffectParticleIds775;
  if (protocol == 776)
    return &kEffectParticleIds776;
  return nullptr;
}

} // namespace detail

// The tier's id for one canonical particle id, or -1 when the release has no
// such particle (the caller then drops the whole list rather than send a wrong
// id) and for any canonical id this header does not know.
constexpr int32_t target_effect_particle_id(int protocol, uint32_t canonical) {
  const EffectParticleIds* ids = detail::ids_for(protocol);
  if (ids == nullptr)
    return -1;
  if (canonical == kCanonicalEntityEffectParticleId)
    return ids->entity_effect;
  if (canonical == kCanonicalRaidOmenParticleId)
    return ids->raid_omen;
  if (canonical == kCanonicalTrialOmenParticleId)
    return ids->trial_omen;
  return -1;
}

} // namespace mc::translation
