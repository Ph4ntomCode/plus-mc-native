// SPDX-License-Identifier: GPL-3.0-or-later
#include "translation/t1_content.h"

#include <cstddef>
#include <utility>

#include "translation/t1_blocks.generated.h"
#include "translation/t1_item_components.generated.h"
#include "translation/t1_mob_metadata.generated.h"
#include "translation/t1_villager_registries.generated.h"
#include "translation/item_stack_read.h"
#include "translation/t1_wire.h"
#include "translation/particle_ids.h"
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
static_assert(sizeof(kCanonicalDataComponentTo12111) == sizeof(int32_t) *
              kCanonicalDataComponentCount);
static_assert(sizeof(kCanonicalPotionTo12111) == sizeof(int32_t) * kCanonicalPotionCount);
static_assert(sizeof(kCanonicalMobEffectTo12111) == sizeof(int32_t) * kCanonicalMobEffectCount);
static_assert(sizeof(kCanonicalEnchantmentTo12111) == sizeof(int32_t) *
              kCanonicalEnchantmentCount);
static_assert(sizeof(kCanonicalTrimMaterialTo12111) == sizeof(int32_t) *
              kCanonicalTrimMaterialCount);
static_assert(sizeof(kCanonicalTrimPatternTo12111) == sizeof(int32_t) *
              kCanonicalTrimPatternCount);

// A registry map is indexed by the canonical id and stores -1 for an entry
// 1.21.11 does not have; a negative id is dropped, never substituted.
int32_t map_id(int32_t canonical_id, int32_t canonical_count, const int32_t* map) {
  if (canonical_id < 0 || canonical_id >= canonical_count)
    return -1;
  return map[canonical_id];
}

int32_t target_component_id(int32_t id) {
  return map_id(id, kCanonicalDataComponentCount, kCanonicalDataComponentTo12111);
}

// The inverse of one of the maps above: the canonical id whose target id is
// `target`, or -1. The tables are small (122 components, 1,505 items) and this
// runs once per serverbound stack, not per tick.
int32_t reverse_id(int32_t target, int32_t canonical_count, const int32_t* map) {
  if (target < 0)
    return -1;
  for (int32_t canonical = 0; canonical < canonical_count; ++canonical)
    if (map[canonical] == target)
      return canonical;
  return -1;
}

// `ProjectedItemMaps` trampolines: the T1 tables are process-wide, so no
// per-connection context is needed.
int32_t reverse_item(void*, int32_t target) {
  return mc::translation::t1::canonical_item_id(target);
}
int32_t reverse_component(void*, int32_t target) {
  return mc::translation::t1::canonical_component_id(target);
}
int32_t reverse_enchantment(void*, int32_t target) {
  return reverse_id(target, kCanonicalEnchantmentCount, kCanonicalEnchantmentTo12111);
}
int32_t reverse_potion(void*, int32_t target) {
  return reverse_id(target, kCanonicalPotionCount, kCanonicalPotionTo12111);
}
int32_t reverse_mob_effect(void*, int32_t target) {
  return reverse_id(target, kCanonicalMobEffectCount, kCanonicalMobEffectTo12111);
}
int32_t reverse_trim_material(void*, int32_t target) {
  return reverse_id(target, kCanonicalTrimMaterialCount, kCanonicalTrimMaterialTo12111);
}
int32_t reverse_trim_pattern(void*, int32_t target) {
  return reverse_id(target, kCanonicalTrimPatternCount, kCanonicalTrimPatternTo12111);
}
int32_t target_enchantment_id(int32_t id) {
  return map_id(id, kCanonicalEnchantmentCount, kCanonicalEnchantmentTo12111);
}
int32_t target_potion_id(int32_t id) {
  return map_id(id, kCanonicalPotionCount, kCanonicalPotionTo12111);
}
int32_t target_mob_effect_id(int32_t id) {
  return map_id(id, kCanonicalMobEffectCount, kCanonicalMobEffectTo12111);
}
int32_t target_trim_material_id(int32_t id) {
  return map_id(id, kCanonicalTrimMaterialCount, kCanonicalTrimMaterialTo12111);
}
int32_t target_trim_pattern_id(int32_t id) {
  return map_id(id, kCanonicalTrimPatternCount, kCanonicalTrimPatternTo12111);
}

// MobEffectInstance.Details.STREAM_CODEC: amplifier, duration, the three flags
// and the hidden layer. A hidden layer carries no effect id of its own, so only
// the outer instance goes through the effect-id map.
void write_effect_details(mc::net::Writer& w, const mc::world::MobEffectInstance& instance) {
  w.varint(static_cast<uint32_t>(instance.amplifier));
  w.varint(static_cast<uint32_t>(instance.duration));
  w.u8(instance.ambient ? 1 : 0);
  w.u8(instance.visible ? 1 : 0);
  w.u8(instance.show_icon ? 1 : 0);
  const bool has_hidden = !instance.hidden.empty();
  w.u8(has_hidden ? 1 : 0);
  if (has_hidden)
    write_effect_details(w, instance.hidden.front());
}

// PotionContents.STREAM_CODEC, projected: optional potion holder, optional
// custom colour, custom-effect list and optional custom name. Returns false
// when nothing in the component survives the target registry. `custom_effects`
// keeps only effects 1.21.11 has; dropping an unknown effect is safer than
// naming a different one. The colour and name are registry-independent and are
// copied unchanged.
bool write_target_potion_contents(mc::net::Writer& w,
                                  const mc::world::StackPotionContents& contents) {
  const int32_t potion = contents.potion >= 0 ? target_potion_id(contents.potion) : -1;
  std::vector<const mc::world::MobEffectInstance*> effects;
  effects.reserve(contents.custom_effects.size());
  for (const mc::world::MobEffectInstance& instance : contents.custom_effects)
    if (target_mob_effect_id(instance.effect) >= 0)
      effects.push_back(&instance);
  if (potion < 0 && effects.empty() && !contents.custom_color && !contents.custom_name)
    return false;
  w.u8(potion >= 0 ? 1 : 0);
  if (potion >= 0)
    w.varint(static_cast<uint32_t>(potion));
  w.u8(contents.custom_color ? 1 : 0);
  if (contents.custom_color)
    w.u32(static_cast<uint32_t>(*contents.custom_color));
  w.varint(static_cast<uint32_t>(effects.size()));
  for (const mc::world::MobEffectInstance* instance : effects) {
    w.varint(static_cast<uint32_t>(target_mob_effect_id(instance->effect)));
    write_effect_details(w, *instance);
  }
  w.u8(contents.custom_name ? 1 : 0);
  if (contents.custom_name)
    w.string(*contents.custom_name);
  return true;
}

} // namespace

const mc::world::BlockStateTable& block_states() {
  static const RemappedBlockStateTable table(kCanonicalTo12111);
  return table;
}

bool read_item_stack(mc::net::Reader& r, mc::world::ItemStack* out) {
  static const ProjectedItemMaps maps{nullptr,
                                     reverse_item,
                                     reverse_component,
                                     reverse_enchantment,
                                     reverse_potion,
                                     reverse_mob_effect,
                                     reverse_trim_material,
                                     reverse_trim_pattern};
  return mc::translation::read_projected_item_stack(r, maps, out);
}

int32_t canonical_component_id(int32_t target_component_id) {
  return reverse_id(target_component_id, kCanonicalDataComponentCount,
                    kCanonicalDataComponentTo12111);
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

  // The patch is assembled first because its first varint is the number of
  // entries that follow, and an entry is dropped when its component type — or
  // one of the registry ids inside its payload — is absent from 1.21.11. The
  // ids come from the release's own data-generator report
  // (`t1_item_components.generated.h`), so a component is never sent under an
  // id the client would resolve as something else.
  mc::net::Writer patch;
  int32_t added = 0;
  const auto label_type = target_component_id(mc::world::kComponentCustomNameId);
  if (label_type >= 0 && stack.has_variant_label()) {
    patch.varint(static_cast<uint32_t>(label_type));
    patch.component_text(stack.variant_label, "aqua");
    ++added;
  }

  const int32_t damage_component = target_component_id(mc::world::kComponentDamageId);
  if (stack.damage > 0 && damage_component >= 0) {
    patch.varint(static_cast<uint32_t>(damage_component));
    patch.varint(static_cast<uint32_t>(stack.damage)); // DataComponents.DAMAGE: VAR_INT
    ++added;
  }

  const int32_t enchantments_component =
      target_component_id(mc::world::kComponentEnchantmentsId);
  if (stack.has_enchantments() && enchantments_component >= 0) {
    std::vector<mc::world::ItemEnchantment> projected;
    projected.reserve(stack.enchantments.size());
    for (const mc::world::ItemEnchantment& entry : stack.enchantments) {
      const int32_t id = target_enchantment_id(entry.enchantment);
      if (id >= 0)
        projected.push_back({id, entry.level});
    }
    if (!projected.empty()) {
      patch.varint(static_cast<uint32_t>(enchantments_component));
      patch.varint(static_cast<uint32_t>(projected.size()));
      for (const mc::world::ItemEnchantment& entry : projected) {
        patch.varint(static_cast<uint32_t>(entry.enchantment));
        patch.varint(static_cast<uint32_t>(entry.level));
      }
      ++added;
    }
  }

  const int32_t potion_component =
      target_component_id(mc::world::kComponentPotionContentsId);
  if (stack.potion_contents && potion_component >= 0) {
    mc::net::Writer potion;
    if (write_target_potion_contents(potion, *stack.potion_contents)) {
      patch.varint(static_cast<uint32_t>(potion_component));
      patch.bytes(std::move(potion).take());
      ++added;
    }
  }

  const int32_t trim_component = target_component_id(mc::world::kComponentTrimId);
  if (stack.trim && stack.trim->complete() && trim_component >= 0) {
    const int32_t material = target_trim_material_id(stack.trim->material);
    const int32_t pattern = target_trim_pattern_id(stack.trim->pattern);
    if (material >= 0 && pattern >= 0) {
      patch.varint(static_cast<uint32_t>(trim_component));
      patch.varint(static_cast<uint32_t>(material + 1));
      patch.varint(static_cast<uint32_t>(pattern + 1));
      ++added;
    }
  }

  // Components the engine carries opaquely: the type id is remapped and the
  // value bytes are preserved. The four modelled components above never appear
  // in this list (read_item_stack takes them out), so there is no duplicate
  // entry. A component 1.21.11 does not have is dropped rather than sent under
  // a different name. The payload is not transcoded: a component that embeds a
  // canonical registry id can still name the canonical entry.
  for (const mc::world::RawItemComponent& component : stack.raw_components) {
    const int32_t type = target_component_id(component.type);
    if (type < 0)
      continue;
    patch.varint(static_cast<uint32_t>(type));
    patch.bytes(component.value);
    ++added;
  }

  w.varint(static_cast<uint32_t>(stack.count));
  w.varint(static_cast<uint32_t>(item));
  w.varint(static_cast<uint32_t>(added));
  w.varint(0); // removed components
  w.bytes(std::move(patch).take());
}

// 1.21.11 measures health at 13 (26.3 has it at 9) — see the generated header's
// per-class listing. There is deliberately no `static_assert` pinning that here:
// the table is the source of truth, and the scene
// (`translated-entity-sync-774`) is what fails if it is ever regenerated wrong,
// rather than a hand-written duplicate of the number.
void write_entity_data_health(mc::net::Writer& w, float health) {
  w.u8(kHealthIndex);
  w.varint(kSerializerFloatId);
  w.f32(health);
  w.u8(0xFF); // end of synched data
}

void write_entity_data_baby(mc::net::Writer& w, bool baby) {
  w.u8(kBabyIndex);
  w.varint(kSerializerBooleanId);
  w.u8(baby ? 1 : 0);
  w.u8(0xFF); // end of synched data
}

// The two registries `VillagerData` names are static bootstrap ones, so their
// wire ids are registration indices. Both releases' reports agree on the order
// today (the generated header's listing is the proof, and the generator fails
// rather than guess if a name ever moves), but the map is still a map: the
// canonical id is the engine's, and the value written is 1.21.11's.
namespace {

int32_t mapped_villager_id(const int32_t* ids, size_t count, uint8_t canonical_id) {
  if (canonical_id >= count)
    return -1;
  return ids[canonical_id];
}

} // namespace

bool write_entity_data_effect_particles(mc::net::Writer& w,
                                        const std::vector<mc::world::EffectParticle>& particles) {
  std::vector<int32_t> ids;
  ids.reserve(particles.size());
  for (const mc::world::EffectParticle& particle : particles) {
    const int32_t id = target_effect_particle_id(kProtocol, particle.particle_type);
    if (id < 0)
      return false;
    ids.push_back(id);
  }
  w.u8(kEffectParticlesIndex);
  w.varint(kSerializerParticlesId);
  w.varint(static_cast<uint32_t>(particles.size()));
  for (size_t i = 0; i < particles.size(); ++i) {
    w.varint(static_cast<uint32_t>(ids[i]));
    if (particles[i].has_color)
      w.u32(particles[i].color);
  }
  return true;
}

void write_entity_data_effect_ambience(mc::net::Writer& w, bool ambience) {
  w.u8(kEffectAmbienceIndex);
  w.varint(kSerializerBooleanId);
  w.u8(ambience ? 1 : 0);
}

bool write_entity_data_villager(mc::net::Writer& w, uint8_t type, uint8_t profession,
                                int level) {
  const int32_t type_id = mapped_villager_id(kVillagerTypeIds, kVillagerTypeCount, type);
  const int32_t profession_id =
      mapped_villager_id(kVillagerProfessionIds, kVillagerProfessionCount, profession);
  if (type_id < 0 || profession_id < 0)
    return false;
  w.u8(kVillagerDataIndex);
  w.varint(kSerializerVillagerDataId);
  w.varint(static_cast<uint32_t>(type_id));
  w.varint(static_cast<uint32_t>(profession_id));
  w.varint(static_cast<uint32_t>(level));
  w.u8(0xFF); // end of synched data
  return true;
}

} // namespace mc::translation::t1
