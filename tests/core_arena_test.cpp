// SPDX-License-Identifier: GPL-3.0-or-later
//
// Contract tests for core/arena.h: alignment, zero-byte requests, growth,
// mark/reset rollback, first-block reuse, release and overflow rejection.
#include "core/arena.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>

namespace {
void check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "arena_test failed: %s\n", message);
    std::exit(1);
  }
}

template <typename T> bool aligned(const void* p) {
  return reinterpret_cast<std::uintptr_t>(p) % alignof(T) == 0;
}

struct alignas(64) OverAligned {
  std::uint64_t a;
  std::uint64_t b;
};
static_assert(alignof(OverAligned) == 64);

void test_alignment_and_zero() {
  mc::core::Arena arena(256);
  for (std::size_t alignment = 1; alignment <= alignof(std::max_align_t); alignment *= 2) {
    void* p = arena.allocate_bytes(17, alignment);
    check(p != nullptr && reinterpret_cast<std::uintptr_t>(p) % alignment == 0,
          "alignment <= max_align_t");
  }
  OverAligned* over = arena.allocate<OverAligned>();
  check(reinterpret_cast<std::uintptr_t>(over) % 64 == 0, "over-aligned allocate<T>");
  over->a = 7;
  over->b = 11;
  check(over->a == 7 && over->b == 11, "over-aligned storage is writable");

  const std::size_t before_bytes = arena.bytes_allocated();
  const std::size_t before_count = arena.allocation_count();
  void* zero = arena.allocate_bytes(0, 32);
  check(zero != nullptr && reinterpret_cast<std::uintptr_t>(zero) % 32 == 0, "zero-byte pointer");
  check(arena.bytes_allocated() == before_bytes, "zero bytes charged");
  check(arena.allocation_count() == before_count + 1, "zero-byte request counted");
  check(arena.try_allocate_bytes(8, 0) == nullptr, "alignment zero refused");
  check(arena.try_allocate_bytes(8, 3) == nullptr, "non-power alignment refused");
  bool threw = false;
  try {
    (void)arena.allocate_bytes(8, 5);
  } catch (const std::bad_alloc&) {
    threw = true;
  }
  check(threw, "invalid alignment throws in throwing form");
}

void test_growth_and_reuse() {
  mc::core::Arena arena(128);
  check(arena.blocks() == 0 && arena.capacity() == 0, "lazy first block");
  void* a = arena.allocate_bytes(64, 8);
  check(arena.blocks() == 1 && arena.capacity() == 128, "first block capacity");
  void* b = arena.allocate_bytes(64, 8);
  check(reinterpret_cast<std::uintptr_t>(b) == reinterpret_cast<std::uintptr_t>(a) + 64,
        "bump layout contiguous");
  check(arena.blocks() == 1, "fits in first block");
  void* c = arena.allocate_bytes(64, 8);
  check(c != nullptr && arena.blocks() == 2, "growth adds block");
  check(arena.capacity() == 128 + 128, "second block uses configured block size");
  const std::size_t peak_blocks = arena.blocks();
  const std::size_t peak_capacity = arena.capacity();
  check(arena.bytes_allocated() == 192 && arena.allocation_count() == 3, "stats after growth");

  arena.reset();
  check(arena.blocks() == 1, "reset frees grown blocks");
  check(arena.capacity() == 128, "reset keeps first block");
  check(arena.bytes_allocated() == 0 && arena.allocation_count() == 0, "reset clears stats");
  // Reusing the first block must give the original addresses back and not grow
  // again for the same small allocation.
  void* again = arena.allocate_bytes(64, 8);
  check(again == a && arena.blocks() == 1, "first block reused after reset");
  check(arena.allocate_bytes(64, 8) != nullptr, "second allocation after reset");
  check(arena.blocks() == 1, "no regrowth inside first block capacity");
  (void)peak_blocks;
  (void)peak_capacity;

  arena.release();
  check(arena.blocks() == 0 && arena.capacity() == 0 && arena.bytes_allocated() == 0,
        "release clears everything");
  void* fresh = arena.allocate_bytes(16, 16);
  check(fresh != nullptr && aligned<std::max_align_t>(fresh) && arena.blocks() == 1,
        "usable after release");
}

void test_mark_rollback() {
  mc::core::Arena arena(128);
  std::uint8_t* first = arena.allocate<std::uint8_t>(32);
  for (std::size_t i = 0; i < 32; ++i)
    first[i] = static_cast<std::uint8_t>(i);
  const mc::core::Arena::Mark mark = arena.mark();
  const std::size_t blocks_before = arena.blocks();
  const std::size_t capacity_before = arena.capacity();
  void* middle = arena.allocate_bytes(48, 16);
  check(middle != nullptr, "allocate after mark");
  void* tail = arena.allocate_bytes(512, 64);
  check(tail != nullptr && arena.blocks() >= blocks_before + 1, "large block after mark");
  check(reinterpret_cast<std::uintptr_t>(middle) % 16 == 0 &&
            reinterpret_cast<std::uintptr_t>(tail) % 64 == 0,
        "post-mark alignments");
  arena.reset(mark);
  check(arena.blocks() == blocks_before && arena.capacity() == capacity_before,
        "rollback frees blocks allocated after mark");
  check(arena.bytes_allocated() == 32, "rollback restores byte counter");
  for (std::size_t i = 0; i < 32; ++i)
    check(first[i] == static_cast<std::uint8_t>(i), "pre-mark bytes survive rollback");
  void* reused = arena.allocate_bytes(48, 16);
  check(reused == middle, "rollback makes the same address reusable");

  // A nested scope rolls back only its own allocations.
  {
    mc::core::ArenaScope scope(arena);
    void* scoped = arena.allocate_bytes(32, 8);
    check(scoped != nullptr, "scope allocation");
  }
  check(arena.bytes_allocated() == 32 + 48, "scope rolled back only its own bytes");
  void* after_scope = arena.allocate_bytes(32, 8);
  check(after_scope != nullptr, "allocation after scope");

  // An unknown mark is ignored and does not corrupt the chain.
  mc::core::Arena::Mark bogus = mark;
  bogus.block = &bogus;
  const std::size_t before_blocks = arena.blocks();
  const std::size_t before_bytes = arena.bytes_allocated();
  arena.reset(bogus);
  check(arena.blocks() == before_blocks && arena.bytes_allocated() == before_bytes,
        "unknown mark ignored");

  // mark() on an empty arena followed by reset(mark) clears the arena.
  mc::core::Arena empty(64);
  const auto empty_mark = empty.mark();
  check(empty.allocate_bytes(32, 8) != nullptr, "empty-mark allocation");
  empty.reset(empty_mark);
  check(empty.blocks() == 0 || empty.bytes_allocated() == 0, "empty mark resets arena");
  check(empty.blocks() == 1 && empty.capacity() == 64, "empty mark keeps reusable first block");
}

void test_overflow_and_bad_alloc() {
  mc::core::Arena arena(64);
  const std::size_t huge = std::numeric_limits<std::size_t>::max();
  check(arena.try_allocate_bytes(huge, 8) == nullptr, "overflow byte request refused");
  check(arena.try_allocate_bytes(huge - 8, 64) == nullptr, "overflow aligned request refused");
  check(arena.try_allocate_bytes(16, std::size_t(1) << 63) == nullptr,
        "absurd alignment refused");
  check(arena.try_allocate_bytes(huge - 100, 16) == nullptr,
        "near-maximum byte request refused without rounding overflow");
  bool threw = false;
  try {
    (void)arena.allocate_bytes(huge, 8);
  } catch (const std::bad_alloc&) {
    threw = true;
  }
  check(threw, "throwing form reports overflow");
  check(arena.bytes_allocated() == 0 && arena.blocks() == 0, "failed request leaves no state");
}

} // namespace

int main() {
  test_alignment_and_zero();
  test_growth_and_reuse();
  test_mark_rollback();
  test_overflow_and_bad_alloc();
  std::printf("PASS arena alignment, growth, reuse, rollback, release and overflow\n");
  return 0;
}
