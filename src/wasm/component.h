// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 8, slice 3: the component adapter.
//
// A Pumpkin plugin is a `wasm32-wasip2` component, not a core module. Its
// imports are WIT interfaces (`pumpkin:plugin/logging@0.2.0`, ...) encoded in
// the component layer, where the slice-1 gate only checks a section table.
// This file reads that layer with the same bounded discipline and answers the
// question an operator has before a runtime is asked to host one:
//
//   * which interfaces does this component import, and does each tracked member
//     have a `plusmc:host` call with a compatible shape?
//   * does it export the lifecycle callback the host drives (`on-load`)?
//
// The table transcribes `pumpkin-plugin-wit` v0.2 as it is written, not a
// guessed Pumpkin API: `log(level, message)`, resource methods with an implicit
// `self`, `async` setters and `text-component` arguments are recorded as such.
//
// `mapped` is an interface verdict, not a run. The canonical-ABI shim that
// turns a WIT interface into the host's C calls, and the runtime that executes
// the module, are the other half of slice 3: nothing here executes anything.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace mc::wasm {

// One WIT member the adapter's table knows about. `member` is the instance
// export name (`[method]server.broadcast` for a resource method); `signature`
// is the declaration as `pumpkin-plugin-wit` v0.2 writes it; `host` is the
// function in `plusmc:host` that can back it, or empty when no host call has a
// compatible shape. `method` marks a resource method, which carries an
// implicit `self` handle the host has to resolve.
struct PinnedMemberRef {
  const char* member;
  const char* signature;
  const char* host;
  bool method;
};

// One tracked Pumpkin v0.2 interface. The table is a subset of Pumpkin's WIT:
// only members this host can either back or deliberately record as unbacked are
// listed, and unlisted members are not assessed. `coverage: full` therefore
// means every listed member of every imported interface is backed, not that the
// interface is complete; no interface in the table is complete today.
struct PinnedInterfaceRef {
  const char* name;
  const PinnedMemberRef* members;
  std::size_t member_count;
};

// The tracked Pumpkin v0.2 surface, transcribed from `pumpkin-plugin-wit` v0.2
// (`log.wit`, `server.wit`, `world.wit`, `player.wit`). `signature` is the real
// WIT declaration, not a shape this host invented: a `log` that takes only a
// string is not Pumpkin's `log(level, message)`, and pretending otherwise would
// make the adapter's coverage a fiction. `host` is set only where a
// `plusmc:host` call has a compatible flattening; everything else, including
// every `async` member, every resource method's implicit `self` handle and the
// record/list/text-component arguments, is listed as unbacked.
//
// The table is inline so the adapter and the component linker share one copy:
// the adapter reports what the host can back, and the linker lowers exactly
// those members.
inline constexpr PinnedMemberRef kLoggingMembers[] = {
    {"log", "func(level: level, message: string)", "log_level", false},
    {"log-tracing", "func(event: list<u8>)", "", false},
};

inline constexpr PinnedMemberRef kServerMembers[] = {
    {"[method]server.get-player-count", "func() -> u32", "player_count", true},
    {"[method]server.broadcast", "async func(message: string)", "", true},
};

inline constexpr PinnedMemberRef kWorldMembers[] = {
    {"[method]world.get-block", "func(pos: block-pos) -> block", "", true},
    {"[method]world.set-block",
     "async func(pos: block-pos, block: block, update-flags: block-flags)", "", true},
    {"[method]world.get-time-of-day", "func() -> u64", "world_time", true},
    // `world_weather` reports the mode (0 clear, 1 rain, 2 thunder), so the two
    // predicates are derived from one call: rain is mode != 0, thunder mode == 2.
    {"[method]world.is-raining", "func() -> bool", "world_weather", true},
    {"[method]world.is-thundering", "func() -> bool", "world_weather", true},
};

inline constexpr PinnedMemberRef kPlayerMembers[] = {
    {"[method]player.send-system-message", "func(text: text-component, overlay: bool)", "", true},
    {"[method]player.chat", "async func(message: string)", "", true},
};

inline constexpr PinnedInterfaceRef kPinnedInterfaceTable[] = {
    {"pumpkin:plugin/logging@0.2.0", kLoggingMembers, std::size(kLoggingMembers)},
    {"pumpkin:plugin/server@0.2.0", kServerMembers, std::size(kServerMembers)},
    {"pumpkin:plugin/world@0.2.0", kWorldMembers, std::size(kWorldMembers)},
    {"pumpkin:plugin/player@0.2.0", kPlayerMembers, std::size(kPlayerMembers)},
};

inline const std::vector<PinnedInterfaceRef>& pinned_interfaces() {
  static const std::vector<PinnedInterfaceRef> table(std::begin(kPinnedInterfaceTable),
                                                     std::end(kPinnedInterfaceTable));
  return table;
}

inline const PinnedInterfaceRef* find_pinned_interface(std::string_view name) {
  for (const PinnedInterfaceRef& pinned : pinned_interfaces()) {
    if (name == std::string_view(pinned.name))
      return &pinned;
  }
  return nullptr;
}

struct ComponentImportRef {
  // The full extern name as encoded (an `implements` name is used here, with
  // any version suffix applied, because that is the interface being imported).
  std::string name;
  // "instance", "func", "module", "component", "type" or "value".
  std::string kind;
  bool pinned = false;
  // "member  signature -> plusmc:host/call" for every backed member.
  std::vector<std::string> backed;
  // "member  signature" for every listed member the host cannot back.
  std::vector<std::string> unbacked;
};

struct ComponentExportRef {
  std::string name;
  std::string kind;
  std::uint32_t index = 0;
};

struct ComponentReport {
  // True when a verdict was produced, including `blocked` and
  // `not-component`. False only when the file could not be read or parsed.
  bool ok = false;
  std::string error;
  std::string file;
  std::string sha256;
  std::uint64_t size = 0;
  std::uint32_t version = 0;
  bool component = false;
  std::string package_name;
  std::string package_version;
  unsigned package_api = 0;
  std::vector<ComponentImportRef> imports;
  std::vector<ComponentExportRef> exports;
  std::vector<std::string> notes;
  std::vector<std::string> reasons;
  // "mapped" (every import is a pinned interface and `on-load` is exported),
  // "blocked" (an import has no pin, or the lifecycle export is absent),
  // "not-component" (a core module; use `inspect`), "unreadable" (the gate or
  // the component layer did not parse).
  std::string status;
  // "full" when every listed member of every imported interface is backed,
  // "partial" when one is listed but unbacked, empty when blocked. `full` is
  // about this table's subset, not WIT completeness.
  std::string coverage;
};

// `path` is a `.wasm` file or a `+mc-wasm.toml` package directory. The gate is
// run first, so a manifest, a missing module and a core-module header are
// answered exactly as `inspect` answers them; only a component reaches the
// component-layer reader.
ComponentReport adapt_component(const std::filesystem::path& path);

std::string adapt_text(const ComponentReport& report);
std::string adapt_json(const ComponentReport& report);

} // namespace mc::wasm
