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
//   * which interfaces does this component import, and does the pinned
//     `plusmc:host` surface have a mapping for each of them?
//   * does it export the lifecycle callback the host drives (`on-load`)?
//
// `mapped` is an interface verdict, not a run. The canonical-ABI shim that
// turns a WIT interface into the host's C calls, and the runtime that executes
// the module, are the other half of slice 3: nothing here executes anything.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mc::wasm {

// One WIT member the adapter's pinned table knows about. `member` is the WIT
// name (`resource.member` for a resource method); `host` is the function in
// `plusmc:host` that backs it, or empty when the member is declared but no
// host call provides it.
struct PinnedMemberRef {
  const char* member;
  const char* host;
  bool method;
};

// One pinned Pumpkin v0.2 interface. The table is deliberately a subset of
// Pumpkin's WIT: an interface is pinned only when the +MC host surface has at
// least one mapping for it. A member with an empty `host` is the honest half
// of that statement and is reported as `unbacked`.
struct PinnedInterfaceRef {
  const char* name;
  const PinnedMemberRef* members;
  std::size_t member_count;
};

const std::vector<PinnedInterfaceRef>& pinned_interfaces();
const PinnedInterfaceRef* find_pinned_interface(std::string_view name);

struct ComponentImportRef {
  // The full extern name as encoded (an `implements` name is used here, with
  // any version suffix applied, because that is the interface being imported).
  std::string name;
  // "instance", "func", "module", "component", "type" or "value".
  std::string kind;
  bool pinned = false;
  // "member -> plusmc:host/call" for every mapped member.
  std::vector<std::string> backed;
  // Members the pinned interface declares but this host cannot back.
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
  // "full" when every member of every imported pinned interface is backed,
  // "partial" when one is declared but unbacked, empty when blocked.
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
