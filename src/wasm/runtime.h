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
#include <memory>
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
  // Pumpkin's `logging.log(level, message)`. Hosts without severity channels
  // keep working through the default, which drops the level.
  virtual void log_level(std::int32_t /*level*/, std::string_view text) {
    log(text);
  }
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
  // "module" for a core module, "component" when the run went
  // through the component layer.
  std::string kind = "module";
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
  // A lifted string result, in lifecycle call order. A string parameter to a
  // lower is one-way; this is the return direction.
  std::vector<std::string> returns;
  // "name=value" for every numeric host call a component or module made, in
  // call order. A component's lifecycle exports are zero-argument, so this is
  // how a test observes calls whose results it does not return.
  std::vector<std::string> host_calls;
};

// A function to call on a core module held in memory. A component's nested
// core module is not a file, so the component adapter hands its bytes here
// instead of going through `run_module`. `function_index` is absolute in the
// module's function index space (imports first).
struct ExportCall {
  std::string name;
  std::uint32_t function_index = 0;
  // Pumpkin v0.2's lifecycle is an async export taking an owned `context`
  // handle. `async` means the core function returns no value and must call
  // `task.return`; `takes_handle` supplies the one i32 handle argument.
  bool async = false;
  bool takes_handle = false;
  // `init-plugin` is called for its effects and has no result to check.
  bool no_result = false;
  // A lifted UTF-8 string result. The core function returns one i32: a pointer
  // to a (pointer, length) return area in memory 0. The host copies the string
  // out and, when `has_post_return` is set, calls the module's post-return
  // function with that pointer.
  bool string_result = false;
  bool has_post_return = false;
  std::uint32_t post_return = 0;
};

// One core-module import a component's `canon lower` produced. `module` and
// `name` are the core import's module/field pair, `host_function` is the
// `plusmc:host` call it is bound to, and `signature` is the flattened
// canonical-ABI signature the linker checked against the module's declaration.
struct CoreImportBinding {
  std::string module;
  std::string name;
  std::string host_function;
  std::string signature;
};

// Instantiates a core module from bytes and calls `calls` in order. Each call
// must take no parameters and return nothing or one value; a non-zero answer
// refuses the module and stops the walk. The first three calls fill the
// report's load/enable/disable fields, so a caller may pass fewer.
RunReport run_core_in_memory(const std::vector<std::uint8_t>& bytes, const std::string& label,
                             const std::vector<ExportCall>& calls, const Limits& limits, Host& host,
                             const std::vector<CoreImportBinding>& bindings = {});

// Instantiates `path`, then calls `pmc_wasm_load(1)`, `pmc_wasm_enable()` and
// `pmc_wasm_disable()` in that order. A non-zero lifecycle result refuses the
// plugin; a trap or a budget stop ends the run with the reason. Each call gets
// `limits.max_steps` of its own; `report.steps` is the sum across calls.
RunReport run_module(const std::filesystem::path& path, const Limits& limits, Host& host);

// A live instance: parse and instantiate once, then drive the lifecycle exports
// as a server's own lifecycle runs. Memory, globals and the parsed module stay
// alive between calls, so `enable` can act on state `load` created. The server
// owns one of these per plugin; `run_module` is the one-shot form of the same
// machine. `create` hosts a core module; `create_component` hosts the linked
// v0.2 component shape. Both return nullptr with `*error` on a gate, parse or
// instantiation refusal. `start` runs the module's load/enable calls (or the
// component's `init-plugin` then `on-load`); `stop` runs disable/on-unload
// once. Each call gets a fresh `limits.max_millis` window; the step, memory,
// depth and host-byte budgets are cumulative for the instance's life.
class Instance {
public:
  ~Instance();
  Instance(Instance&&) noexcept;
  Instance& operator=(Instance&&) noexcept;
  Instance(const Instance&) = delete;
  Instance& operator=(const Instance&) = delete;

  static std::unique_ptr<Instance> create(const std::filesystem::path& path, const Limits& limits,
                                          Host& host, std::string* error);
  // The component form of `create`: the package must link through the hosted
  // canon-lift shape, including Pumpkin v0.2's async lifecycle when present.
  static std::unique_ptr<Instance> create_component(const std::filesystem::path& path,
                                                    const Limits& limits, Host& host,
                                                    std::string* error);
  bool start(std::string* error);
  bool stop(std::string* error);
  const RunReport& report() const;

private:
  struct Impl;
  explicit Instance(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

std::string run_report_text(const RunReport& report);
std::string run_report_json(const RunReport& report);

} // namespace mc::wasm
