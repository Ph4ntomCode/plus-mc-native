// SPDX-License-Identifier: GPL-3.0-or-later
//
// Automated native mod build orchestration for `plusmc-mod build`.
//
// A mod project is either pure Rust (`Cargo.toml`) or pure C++
// (`CMakeLists.txt`). Hybrid projects are refused before any compiler runs.
// The build synchronizes the generated C++ client ABI header from the Rust ABI
// definition, builds every requested target with a real toolchain, validates
// the produced binary format, and stages each installed mod directory before
// publishing it under `<out>/<target>/<mod>/`.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mc::modapi {

struct BuildOptions {
  std::filesystem::path project_dir;
  std::filesystem::path output_dir;
  // "all" (host plus the other two operating systems), "host", or a
  // comma-separated list of `<os>-<arch>` targets.
  std::string targets = "all";
  std::filesystem::path source_root;
  std::filesystem::path zig_executable;
  std::filesystem::path cargo_executable;
  std::filesystem::path cmake_executable;
  int jobs = 4;
  // Maximum duration for one child command in milliseconds; 0 disables the
  // timeout. Cancellation (SIGINT/SIGTERM) is delivered to the whole process
  // group / Windows job object even when no timeout is configured.
  int command_timeout_ms = 0;
};

// Request cancellation of any active build child process tree. Safe to call
// from a process signal handler: it only sets a sig_atomic_t flag.
void request_build_cancel();

// True once request_build_cancel has been called in this process.
bool build_cancel_requested();

struct BuildArtifact {
  std::string target;
  std::filesystem::path path;
  std::uint64_t size = 0;
  std::string format;
};

struct BuildResult {
  bool ok = false;
  std::string error;
  std::string language; // "rust" or "cpp"
  std::string kind;     // "client" or "server"
  std::string name;
  std::string version;
  std::string library;
  std::vector<BuildArtifact> artifacts;
};

// Host target in `<os>-<arch>` form, e.g. `macos-x86_64`.
std::string build_host_target();

// Expand a `--targets` specification. Returns false with an actionable error
// for an unknown or empty target.
bool resolve_build_targets(const std::string& specification,
                           std::vector<std::string>* targets, std::string* error);

// Detect, validate and build one mod project. `result` is always populated.
bool build_mod_project(const BuildOptions& options, BuildResult* result);

// RFC 8259 string escaping for CLI JSON output. The result is always valid
// UTF-8: valid UTF-8 sequences pass through, while each malformed byte is
// replaced with U+FFFD (escaped as `\ufffd`) so compiler or hook output cannot
// corrupt the machine-readable protocol.
std::string json_escape(const std::string& text);

// One-line JSON summary of a build result for `plusmc-mod build --json`.
std::string build_result_json(const BuildResult& result);

} // namespace mc::modapi
