// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 8, slice 2: the pinned WASM runtime behind the package gate.
//
// The runtime executes a `hostable` core module's lifecycle exports with four
// hard budgets — instructions, memory pages, call depth and wall-clock time —
// and a host interface that owns every effect a plugin can have. It is the
// engine's own MVP interpreter, pinned at ABI 1: no external runtime is
// fetched, so a build is reproducible and a module cannot reach a JIT that
// this repository does not control. `Host` is the seam a wasmtime backend can
// replace later without changing the plugin-facing ABI.
//
// The interpreter implements the WebAssembly MVP numeric/control/memory
// subset. A module that uses reference types, tables, SIMD, threads, GC or
// multi-value results is refused at load with the feature named, never
// half-executed. Full static type validation is not performed; the loader
// checks structure, indices and opcodes, and the machine traps on an invalid
// stack use instead of reading out of bounds.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mc::wasm {

// Every effect a plugin can have goes through this interface. The CLI records
// the strings and keeps a small block/config map; a server implementation can
// map them onto its own world later without changing the runtime.
class Host {
public:
  virtual ~Host() = default;
  virtual void log(std::string_view text) = 0;
  // `reply`, `player_message` and `broadcast` all arrive here; a server host
  // routes them, the CLI prints them.
  virtual void message(std::string_view text) = 0;
  virtual std::int32_t player_count() {
    return 0;
  }
  virtual std::int32_t world_get_block(std::int32_t /*x*/, std::int32_t /*y*/, std::int32_t /*z*/) {
    return 0;
  }
  virtual std::int32_t world_set_block(std::int32_t /*x*/, std::int32_t /*y*/, std::int32_t /*z*/,
                                       std::int32_t /*state*/) {
    return 0;
  }
  virtual std::int64_t world_time() {
    return 0;
  }
  virtual std::int32_t world_weather() {
    return 0;
  }
  virtual std::int32_t entity_find(std::string_view /*name*/) {
    return -1;
  }
  virtual std::int32_t config_get(std::string_view /*key*/, std::string* /*value*/) {
    return -1;
  }
  virtual std::int32_t config_set(std::string_view /*key*/, std::string_view /*value*/) {
    return 0;
  }
};

struct Limits {
  std::uint64_t max_steps = 1000000;
  std::uint32_t max_memory_pages = 256; // 16 MiB
  std::uint32_t max_call_depth = 64;
  std::uint64_t max_millis = 1000;
  // Bytes a plugin may hand the host through `log`, `reply`, `player_message`,
  // `broadcast` and `config_set`. Without it a module inside its step budget
  // could queue a gigabyte of text for the host to hold.
  std::uint64_t max_host_bytes = 1u << 20;
};

struct RunReport {
  bool ok = false;
  // The limits the run was held to, echoed so a report is self-contained.
  Limits limits;
  std::string error;
  std::string trap;
  bool budget_exhausted = false;
  std::string file;
  std::string sha256;
  std::uint64_t size = 0;
  std::uint64_t steps = 0;
  std::uint64_t millis = 0;
  std::uint32_t peak_pages = 0;
  std::size_t peak_depth = 0;
  bool ran_load = false;
  bool ran_enable = false;
  bool ran_disable = false;
  std::int32_t load_result = 0;
  std::int32_t enable_result = 0;
  std::int32_t disable_result = 0;
  std::vector<std::string> log;
  std::vector<std::string> messages;
};

// Instantiates `path`, then calls `pmc_wasm_load(1)`, `pmc_wasm_enable()` and
// `pmc_wasm_disable()` in that order. A non-zero lifecycle result refuses the
// plugin; a trap or a budget stop ends the run with the reason. Each call gets
// `limits.max_steps` of its own; `report.steps` is the sum across calls.
RunReport run_module(const std::filesystem::path& path, const Limits& limits, Host& host);

std::string run_report_text(const RunReport& report);
std::string run_report_json(const RunReport& report);

} // namespace mc::wasm
