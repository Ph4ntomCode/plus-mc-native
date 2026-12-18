// SPDX-License-Identifier: GPL-3.0-or-later
//
// docs/PAPER_100_PLAN.md §2.4: never pass `World`/`Entity`/`ItemStack`
// objects across the FFI. The Java projection and the native engine both hold
// a `uint64` handle, resolved on the owning side in one table lookup. A
// generation counter in the handle makes a stale handle fail closed instead of
// aliasing a new object that reused the same slot.
//
// Handle layout (64 bits):
//
//   bits 56..63   kind tag (HandleKind; 0 is invalid)
//   bits 32..55   generation, 1..kGenerationLimit (24 bits)
//   bits  0..31   slot index
//
// The kind is part of the value the caller keeps, so `resolve` can refuse an
// entity handle used where a player handle is expected before it touches the
// slot. The generation starts at 1 and increments on every release. A slot
// whose generation would pass `kGenerationLimit` is retired instead of
// wrapping, so an old handle can never match a live object again; `allocate`
// then returns 0 if no slot is left.
//
// Rules:
//
//   * **Fixed capacity, no map.** Slots are one vector allocated in the
//     constructor; free slots are a linked list threaded through them. A
//     resolve or an allocate touches no allocator and no lock.
//   * **Single-threaded.** The table is owned by the bridge worker thread (the
//     thread that owns the JVM and the projection). It has no mutex, by design;
//     the plan's handle table is resolved on that one thread.
//   * **Fails closed.** Handle 0, an unknown kind, an index past capacity, a
//     generation mismatch, a freed slot and a retired slot all return false.
//     The output payload is written only on success.
//   * **No silent wrap.** Generation exhaustion retires the slot, is counted
//     by `retired_slots()`, and free-list exhaustion makes `allocate` return 0.
//     Existing handles keep resolving.
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace mc::bridge {

enum class HandleKind : std::uint8_t {
  World = 1,
  Entity = 2,
  Player = 3,
  Inventory = 4,
  ItemStack = 5,
};

inline constexpr std::uint64_t kInvalidHandle = 0;

class HandleTable {
 public:
  // Generations carried in a handle. A slot retires when its next generation
  // would exceed this value; handles therefore cannot wrap into a live slot.
  static constexpr std::uint32_t kGenerationLimit = 0xFFFFFFu;

  explicit HandleTable(std::size_t capacity) : capacity_(normalize(capacity)) {
    slots_.resize(capacity_);
    free_head_ = 0;
    for (std::size_t i = 0; i < capacity_; ++i) {
      slots_[i].next_free =
          i + 1 < capacity_ ? static_cast<std::uint32_t>(i + 1) : kNoIndex;
      slots_[i].generation = 1;
    }
  }

  HandleTable(const HandleTable&) = delete;
  HandleTable& operator=(const HandleTable&) = delete;

  // Returns a new handle, or 0 when every slot is live or retired. A payload
  // of 0 is a valid value; the handle, not the payload, marks liveness.
  std::uint64_t allocate(HandleKind kind, std::uintptr_t payload) {
    if (free_head_ == kNoIndex) return kInvalidHandle;
    const std::uint32_t index = free_head_;
    Slot& slot = slots_[index];
    free_head_ = slot.next_free;
    slot.next_free = kNoIndex;
    slot.kind = kind;
    slot.payload = payload;
    slot.live = true;
    ++live_;
    return encode(kind, slot.generation, index);
  }

  // Resolves `handle` as `kind`. On success writes the payload to `out` when
  // `out` is non-null and returns true. Every other case returns false and
  // writes nothing.
  bool resolve(std::uint64_t handle, HandleKind kind,
               std::uintptr_t* out = nullptr) const {
    const std::uint32_t index = static_cast<std::uint32_t>(handle);
    const std::uint32_t generation =
        static_cast<std::uint32_t>((handle >> kGenerationShift) &
                                   kGenerationLimit);
    const std::uint8_t kind_byte =
        static_cast<std::uint8_t>(handle >> kKindShift);
    if (handle == kInvalidHandle || index >= capacity_ ||
        kind_byte != static_cast<std::uint8_t>(kind))
      return false;
    const Slot& slot = slots_[index];
    if (slot.generation != generation) {
      ++stale_rejections_;
      return false;
    }
    if (!slot.live || slot.kind != kind) return false;
    if (out) *out = slot.payload;
    return true;
  }

  // Frees a live handle after checking its kind and generation. A stale,
  // wrong-kind or malformed handle returns false and changes nothing.
  bool release(std::uint64_t handle) {
    const std::uint32_t index = static_cast<std::uint32_t>(handle);
    const std::uint32_t generation =
        static_cast<std::uint32_t>((handle >> kGenerationShift) &
                                   kGenerationLimit);
    const std::uint8_t kind_byte =
        static_cast<std::uint8_t>(handle >> kKindShift);
    if (handle == kInvalidHandle || index >= capacity_ ||
        kind_byte < static_cast<std::uint8_t>(HandleKind::World) ||
        kind_byte > static_cast<std::uint8_t>(HandleKind::ItemStack))
      return false;
    Slot& slot = slots_[index];
    if (slot.generation != generation) {
      ++stale_rejections_;
      return false;
    }
    if (!slot.live || slot.kind != static_cast<HandleKind>(kind_byte))
      return false;
    slot.live = false;
    slot.payload = 0;
    if (slot.generation == kGenerationLimit) {
      // Never reuse this slot with a wrapped generation. The slot stays dead.
      slot.next_free = kNoIndex;
      ++retired_;
    } else {
      ++slot.generation;
      slot.next_free = free_head_;
      free_head_ = index;
    }
    --live_;
    return true;
  }

  std::size_t live() const { return live_; }
  std::size_t capacity() const { return capacity_; }

  // Well-formed handles whose generation no longer matches the slot. This
  // counts a freed handle used again, which is the aliasing case the plan
  // says must fail closed. Malformed handles are refused too, but this
  // counter is about staleness, not fuzzing.
  std::uint64_t stale_rejections() const { return stale_rejections_; }

  // Slots removed by generation exhaustion. Their old handles stay refused
  // forever and `allocate` never returns a handle for them.
  std::size_t retired_slots() const { return retired_; }

  static constexpr std::uint32_t kGenerationShift = 32;
  static constexpr std::uint32_t kKindShift = 56;

 private:
  static constexpr std::uint32_t kNoIndex =
      std::numeric_limits<std::uint32_t>::max();
  static constexpr std::size_t kMaxCapacity =
      std::numeric_limits<std::uint32_t>::max();

  struct Slot {
    std::uintptr_t payload = 0;
    // Generation the next allocation of this slot will carry. A live slot's
    // generation is the generation inside its handle.
    std::uint32_t generation = 1;
    std::uint32_t next_free = kNoIndex;
    HandleKind kind = HandleKind::World;
    bool live = false;
  };

  static std::size_t normalize(std::size_t capacity) {
    if (capacity == 0)
      throw std::invalid_argument("HandleTable capacity must be at least 1");
    if (capacity > kMaxCapacity)
      throw std::invalid_argument("HandleTable capacity exceeds 32-bit index");
    return capacity;
  }

  static std::uint64_t encode(HandleKind kind, std::uint32_t generation,
                              std::uint32_t index) {
    return (static_cast<std::uint64_t>(kind) << kKindShift) |
           (static_cast<std::uint64_t>(generation) << kGenerationShift) |
           static_cast<std::uint64_t>(index);
  }

  std::size_t capacity_ = 0;
  std::vector<Slot> slots_;
  std::uint32_t free_head_ = kNoIndex;
  std::size_t live_ = 0;
  std::size_t retired_ = 0;
  mutable std::uint64_t stale_rejections_ = 0;
};

}  // namespace mc::bridge
