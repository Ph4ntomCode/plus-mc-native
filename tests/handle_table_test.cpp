// SPDX-License-Identifier: GPL-3.0-or-later
//
// Gate for docs/PAPER_100_PLAN.md §2.4: the uint64 handle table must fail
// closed on stale, wrong-kind, malformed and exhausted handles, must never
// alias a new object after a slot is reused, and must stay fast enough to sit
// on the projection's hot path. Compile and run by CMake as
// `bridge-handle-table`; standalone:
//
//   c++ -std=c++20 -Wall -Wextra -I src tests/handle_table_test.cpp \
//       -o /tmp/handle_table_test && /tmp/handle_table_test

#include "bridge/handle_table.h"

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <limits>
#include <vector>

namespace {

using mc::bridge::HandleKind;
using mc::bridge::HandleTable;

int failures = 0;

void check(bool condition, const char* name, const char* why) {
  if (condition) {
    std::printf("PASS %s\n", name);
  } else {
    std::printf("FAIL %s: %s\n", name, why);
    ++failures;
  }
}

void allocate_and_resolve_each_kind() {
  HandleTable table(64);
  const HandleKind kinds[] = {HandleKind::World, HandleKind::Entity, HandleKind::Player,
                              HandleKind::Inventory, HandleKind::ItemStack};
  bool ok = true;
  for (std::size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
    const std::uintptr_t payload = 0x1000u + i;
    const std::uint64_t handle = table.allocate(kinds[i], payload);
    std::uintptr_t out = 0;
    ok = ok && handle != mc::bridge::kInvalidHandle && table.resolve(handle, kinds[i], &out) &&
         out == payload;
  }
  check(ok, "allocate/resolve per kind", "payload or handle mismatch");
  check(table.live() == 5 && table.capacity() == 64, "live/capacity counters",
        "counter mismatch after five allocations");
}

void wrong_kind_is_refused() {
  HandleTable table(4);
  const std::uint64_t world = table.allocate(HandleKind::World, 7);
  std::uintptr_t out = 99;
  const bool refused = !table.resolve(world, HandleKind::Entity, &out);
  check(refused && out == 99 && table.live() == 1, "wrong kind refused",
        "an entity lookup accepted a world handle or touched the output");
  check(table.stale_rejections() == 0, "wrong kind is not staleness telemetry",
        "a kind mismatch was counted as a stale generation");
}

void released_handle_fails() {
  HandleTable table(4);
  const std::uint64_t handle = table.allocate(HandleKind::Player, 42);
  const bool released = table.release(handle);
  std::uintptr_t out = 99;
  const bool refused = !table.resolve(handle, HandleKind::Player, &out);
  check(released && refused && out == 99 && table.live() == 0, "release then resolve fails",
        "a freed handle still resolved");
  check(table.stale_rejections() == 1, "stale telemetry counts the freed handle",
        "stale_rejections did not count the freed handle");
  check(!table.release(handle), "second release fails", "double release accepted");
}

void reuse_does_not_alias() {
  HandleTable table(1);
  const std::uint64_t first = table.allocate(HandleKind::Entity, 100);
  check(table.release(first), "churn release", "first release failed");
  const std::uint64_t second = table.allocate(HandleKind::Entity, 200);
  std::uintptr_t out = 0;
  const bool second_ok = table.resolve(second, HandleKind::Entity, &out);
  const bool first_refused = !table.resolve(first, HandleKind::Entity, &out);
  check(first != second && second_ok && out == 200 && first_refused, "slot reuse bumps generation",
        "a stale handle aliased the new object");
}

void malformed_handles_are_refused() {
  HandleTable table(8);
  const std::uint64_t live = table.allocate(HandleKind::World, 3);
  std::uintptr_t out = 0;
  const std::uint64_t huge = std::numeric_limits<std::uint64_t>::max();
  // Kind World, generation 1, index far past capacity.
  const std::uint64_t out_of_range = (static_cast<std::uint64_t>(HandleKind::World) << 56) |
                                     (std::uint64_t{1} << 32) | std::uint64_t{0x00FFFFFF};
  const std::uint64_t unknown_kind = (std::uint64_t{9} << 56) | (std::uint64_t{1} << 32);
  const bool refused = !table.resolve(mc::bridge::kInvalidHandle, HandleKind::World, &out) &&
                       !table.resolve(huge, HandleKind::World, &out) &&
                       !table.resolve(out_of_range, HandleKind::World, &out) &&
                       !table.resolve(unknown_kind, HandleKind::World, &out) &&
                       table.resolve(live, HandleKind::World, nullptr) && out == 0;
  check(refused, "malformed handles refused", "a bad handle was accepted");
  check(table.live() == 1 && !table.release(huge) && !table.release(0),
        "bad releases change nothing", "a bad release freed or corrupted a slot");
}

void capacity_exhaustion() {
  HandleTable table(2);
  const std::uint64_t a = table.allocate(HandleKind::Entity, 10);
  const std::uint64_t b = table.allocate(HandleKind::Entity, 20);
  const std::uint64_t c = table.allocate(HandleKind::Entity, 30);
  std::uintptr_t out = 0;
  check(a != 0 && b != 0 && c == 0 && table.live() == 2, "capacity exhaustion returns 0",
        "allocation past capacity succeeded");
  check(table.resolve(a, HandleKind::Entity, &out) && out == 10 &&
            table.resolve(b, HandleKind::Entity, &out) && out == 20,
        "live handles survive exhaustion", "an existing handle broke");
}

void churn_does_not_alias() {
  HandleTable table(8);
  std::vector<std::uint64_t> recent;
  bool ok = true;
  for (std::uintptr_t i = 0; i < 10000; ++i) {
    const std::uint64_t handle = table.allocate(HandleKind::Inventory, i + 1);
    std::uintptr_t out = 0;
    ok = ok && handle != 0 && table.resolve(handle, HandleKind::Inventory, &out) && out == i + 1;
    // Every handle released in the last few rounds must stay dead even after
    // its slot is handed out again.
    for (std::uint64_t old : recent) {
      std::uintptr_t stale = 0;
      ok = ok && !table.resolve(old, HandleKind::Inventory, &stale);
    }
    ok = ok && table.release(handle);
    recent.push_back(handle);
    if (recent.size() > 4)
      recent.erase(recent.begin());
  }
  check(ok && table.live() == 0, "10k allocate/free churn does not alias",
        "a reused slot served a released handle");
}

void million_resolves_budget() {
  HandleTable table(8);
  const std::uint64_t handle = table.allocate(HandleKind::World, 0xABCDEF);
  constexpr int kCount = 1000000;
  std::uintptr_t checksum = 0;
  const std::clock_t start = std::clock();
  bool ok = true;
  for (int i = 0; i < kCount; ++i) {
    std::uintptr_t out = 0;
    ok = ok && table.resolve(handle, HandleKind::World, &out) && out == 0xABCDEFu;
    checksum += out;
  }
  const double ms = 1000.0 * static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
  std::printf("MEASURE 1M resolve: %.3f ms (checksum %zu)\n", ms,
              static_cast<std::size_t>(checksum));
  check(ok && ms < 200.0, "1M resolves under 200 ms CPU",
        "resolve loop failed or exceeded the CPU budget");
}

void generation_exhaustion_retires() {
  HandleTable table(1);
  std::uint64_t handle = table.allocate(HandleKind::World, 5);
  std::size_t allocations = 1;
  const std::clock_t start = std::clock();
  while (table.release(handle)) {
    handle = table.allocate(HandleKind::World, 5);
    if (handle == 0)
      break;
    ++allocations;
  }
  const double ms = 1000.0 * static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
  std::printf("MEASURE generation retirement: %zu allocations in %.1f ms\n", allocations, ms);
  check(allocations == HandleTable::kGenerationLimit && handle == 0 && table.retired_slots() == 1 &&
            table.live() == 0,
        "generation exhaustion retires the slot",
        "generation wrapped or the table kept handing out handles");
  check(!table.resolve(handle, HandleKind::World, nullptr), "retired slot stays dead",
        "a retired slot resolved");
}

} // namespace

int main() {
  try {
    allocate_and_resolve_each_kind();
    wrong_kind_is_refused();
    released_handle_fails();
    reuse_does_not_alias();
    malformed_handles_are_refused();
    capacity_exhaustion();
    churn_does_not_alias();
    million_resolves_budget();
    generation_exhaustion_retires();
  } catch (const std::exception& failure) {
    std::printf("FAIL unexpected exception: %s\n", failure.what());
    return 1;
  }
  if (failures != 0) {
    std::printf("FAIL %d case(s)\n", failures);
    return 1;
  }
  std::printf("PASS all handle table cases\n");
  return 0;
}
