// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the reverse item-stack projection a translated client's
// creative slot write goes through:
//   * an opaque component keeps its bytes under the canonical type id, so a
//     display component the engine does not model survives the round trip;
//   * count 0 is a successful read of an empty stack (the slot is cleared),
//     not a truncated body;
//   * an item the canonical registry cannot name refuses the write instead of
//     storing a stack under a guessed id;
//   * a body that ends mid-stack refuses, and the T0 reader picks its tables
//     from the protocol it is given.
#include <cstdio>
#include <utility>
#include <vector>

#include "net/byte_buffer.h"
#include "translation/t0_content.h"
#include "translation/t1_content.h"
#include "world/item.h"
#include "world/item_registry.h"

using namespace mc::world;

static int failures = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

namespace {

// The target id of a canonical component, or -1. The reverse lookup is the
// public API, so the test does not depend on the generated tables' layout.
int32_t target_component(int32_t canonical_component, int protocol = 0) {
  for (int32_t target = 0; target < 256; ++target)
    if ((protocol ? mc::translation::t0::canonical_component_id(protocol, target)
                  : mc::translation::t1::canonical_component_id(target)) == canonical_component)
      return target;
  return -1;
}

std::vector<uint8_t> stack_body(uint32_t count, uint32_t item, uint32_t component_type,
                                const std::vector<uint8_t>& component_value) {
  mc::net::Writer w;
  w.varint(count);
  if (count == 0)
    return std::move(w).take();
  w.varint(item);
  w.varint(1); // added
  w.varint(0); // removed
  w.varint(component_type);
  w.varint(static_cast<uint32_t>(component_value.size()));
  w.bytes(component_value);
  return std::move(w).take();
}

} // namespace

int main() {
  // The canonical registry's stone; the target id comes from its own table.
  constexpr int32_t kStone = 1;
  const int32_t t1_stone = mc::translation::t1::target_item_id(kStone);
  CHECK(t1_stone >= 0);

  // --- an opaque component keeps its type and bytes ------------------------
  {
    const int32_t glint = target_component(kComponentEnchantmentGlintOverrideId);
    CHECK(glint >= 0);
    const std::vector<uint8_t> payload{1};
    const std::vector<uint8_t> body = stack_body(3, t1_stone, glint, payload);
    mc::net::Reader r(body);
    ItemStack stack;
    stack.variant_id = "frost:stone";
    stack.variant_label = "Ice";
    CHECK(mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.variant_id.empty() && stack.variant_label.empty());
    CHECK(stack.item == kStone);
    CHECK(stack.count == 3);
    CHECK(stack.damage == 0);
    CHECK(stack.enchantments.empty());
    CHECK(!stack.potion_contents.has_value());
    CHECK(!stack.trim.has_value());
    CHECK(stack.raw_components.size() == 1);
    if (stack.raw_components.size() == 1) {
      CHECK(stack.raw_components[0].type == kComponentEnchantmentGlintOverrideId);
      CHECK(stack.raw_components[0].value == payload);
    }
  }

  // Translated clients receive a display name, never the server identity.
  for (int protocol : {0, 775, 776}) {
    ItemStack stack;
    stack.item = kStone;
    stack.count = 1;
    stack.variant_id = "frost:stone";
    stack.variant_label = "Ice";
    mc::net::Writer w;
    if (protocol)
      mc::translation::t0::write_item_stack(w, stack, protocol);
    else
      mc::translation::t1::write_item_stack(w, stack);
    const auto body = std::move(w).take();
    mc::net::Writer expected;
    expected.varint(1);
    expected.varint(protocol ? mc::translation::t0::target_item_id(protocol, kStone) : t1_stone);
    expected.varint(1);
    expected.varint(0);
    expected.varint(target_component(kComponentCustomNameId, protocol));
    expected.component_text("Ice", "aqua");
    CHECK(body == std::move(expected).take());
  }

  // --- count 0 is an empty stack, and it consumes only its own varint ------
  {
    const std::vector<uint8_t> body = stack_body(0, 0, 0, {});
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.empty());
    CHECK(stack.item == kAirItemId);
    CHECK(stack.raw_components.empty());
  }

  // --- an item the canonical registry does not know refuses the write ------
  {
    const std::vector<uint8_t> body = stack_body(1, 99999, 0, {});
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(!mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.item == kAirItemId);
  }

  // --- the count is the stack's invariant, from both sides ------------------
  // Stone stacks to 64, so the boundary is the interesting input: 64 is a
  // stack, 65 is not, and 2^32-1 narrows to -1, which `empty()` reports as
  // empty and every `count > max_stack_size()` test downstream accepts.
  {
    const std::vector<uint8_t> at_limit = stack_body(64, t1_stone, 0, {});
    mc::net::Reader r(at_limit);
    ItemStack stack;
    CHECK(mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.count == 64);
  }
  for (const uint32_t bad_count : {65u, 0xffffffffu}) {
    const std::vector<uint8_t> body = stack_body(bad_count, t1_stone, 0, {});
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(!mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.item == kAirItemId);
  }

  // --- a modelled component whose payload ends early is dropped ------------
  // The length is honest but the value is empty: there is no damage varint to
  // read, so the component goes and the stack is still the client's write.
  {
    const int32_t damage = target_component(kComponentDamageId);
    CHECK(damage >= 0);
    const std::vector<uint8_t> body = stack_body(1, t1_stone, damage, {});
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.item == kStone);
    CHECK(stack.count == 1);
    CHECK(stack.damage == 0);
    CHECK(stack.raw_components.empty());
  }

  // --- an enchantment the canonical registry cannot name is skipped --------
  {
    const int32_t enchantments = target_component(kComponentEnchantmentsId);
    CHECK(enchantments >= 0);
    mc::net::Writer value;
    value.varint(1);    // one entry
    value.varint(9999); // a target id no canonical enchantment has
    value.varint(3);    // level
    const std::vector<uint8_t> body =
        stack_body(1, t1_stone, enchantments, std::move(value).take());
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.item == kStone);
    CHECK(stack.enchantments.empty());
  }

  // --- an enchantment list that ends mid-entry is dropped ------------------
  {
    const int32_t enchantments = target_component(kComponentEnchantmentsId);
    mc::net::Writer value;
    value.varint(1);
    value.varint(0); // the entry's enchantment id, with no level after it
    const std::vector<uint8_t> body =
        stack_body(1, t1_stone, enchantments, std::move(value).take());
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(mc::translation::t1::read_item_stack(r, &stack));
    CHECK(stack.item == kStone);
    CHECK(stack.enchantments.empty());
  }

  // --- a body that ends before the patch refuses ---------------------------
  {
    mc::net::Writer w;
    w.varint(1);
    w.varint(t1_stone);
    const std::vector<uint8_t> body = std::move(w).take();
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(!mc::translation::t1::read_item_stack(r, &stack));
  }

  // --- the T0 reader selects its tables by protocol ------------------------
  {
    const int32_t t0_stone = mc::translation::t0::target_item_id(776, kStone);
    CHECK(t0_stone >= 0);
    const std::vector<uint8_t> body = stack_body(5, t0_stone, 0, {});
    mc::net::Reader r(body);
    ItemStack stack;
    CHECK(mc::translation::t0::read_item_stack(776, r, &stack));
    CHECK(stack.item == kStone);
    CHECK(stack.count == 5);

    const std::vector<uint8_t> unknown_body = stack_body(1, 99999, 0, {});
    mc::net::Reader unknown(unknown_body);
    CHECK(!mc::translation::t0::read_item_stack(776, unknown, &stack));

    const std::vector<uint8_t> empty_body = stack_body(0, 0, 0, {});
    mc::net::Reader empty(empty_body);
    CHECK(mc::translation::t0::read_item_stack(775, empty, &stack));
    CHECK(stack.empty());
  }

  if (failures != 0) {
    std::fprintf(stderr, "%d item-stack-read check(s) failed\n", failures);
    return 1;
  }
  std::printf("item-stack-read: opaque components, dropped payloads, count 0 and "
              "unknown-item refusal OK\n");
  return 0;
}
