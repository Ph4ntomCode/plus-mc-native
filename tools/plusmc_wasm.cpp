// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-wasm` is the Phase 8 tool: `inspect` is the package gate (slice 1),
// `run` is the pinned runtime (slice 2). `inspect` reads a `.wasm` module (or a
// directory holding `+mc-wasm.toml` and the module it names) and reports
// whether the pinned host surface can satisfy every import; `run` goes on to
// instantiate a hostable module and call its lifecycle exports under the
// budgets the flags set. Neither command ever links a module against anything
// but `plusmc:host`.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "wasm/component_run.h"
#include "wasm/module.h"
#include "wasm/runtime.h"

namespace {

// The CLI's ceilings for a run. They are not the sandbox's limits (the runtime
// holds the module to whatever Limits says); they are the range a host should
// be able to ask for by hand, so a typo cannot turn one command into an
// unbounded run.
constexpr std::uint64_t kMaxStepsCeiling = 1000000000ull;
constexpr std::uint64_t kMaxMillisCeiling = 3600000ull;
constexpr std::uint64_t kMaxDepthCeiling = 100000ull;
constexpr std::uint64_t kMaxPagesCeiling = 65536ull;

void usage() {
  std::cout << "usage:\n"
            << "  plusmc-wasm inspect <module.wasm | package-dir> [--json]\n"
            << "                      [--require-hostable]\n"
            << "  plusmc-wasm run <module.wasm | package-dir> [--json]\n"
            << "                 [--max-steps N] [--max-millis N] [--max-call-depth N]\n"
            << "                 [--max-memory-pages N] [--host-bytes N]\n";
}

// The CLI host keeps the smallest state a run needs to be observable: the
// config map a plugin writes and reads back, and the blocks it writes. Reads
// the CLI cannot know (the world clock, the weather, a player count) answer
// zero, and `entity_find` answers -1 (no such entity), which is what the
// report documents so a plugin test is not asserting a server's state.
class CliHost final : public mc::wasm::Host {
public:
  void log(std::string_view) override {}
  void message(std::string_view) override {}

  std::int32_t player_count() override {
    return 0;
  }

  std::int32_t world_get_block(std::int32_t x, std::int32_t y, std::int32_t z) override {
    const auto it =
        blocks_.find(std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z));
    return it == blocks_.end() ? 0 : it->second;
  }

  std::int32_t world_set_block(std::int32_t x, std::int32_t y, std::int32_t z,
                               std::int32_t state) override {
    blocks_[std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z)] = state;
    return 1;
  }

  std::int64_t world_time() override {
    return 0;
  }
  std::int32_t world_weather() override {
    return 0;
  }
  std::int32_t entity_find(std::string_view) override {
    return -1;
  }

  std::int32_t config_get(std::string_view key, std::string* value) override {
    const auto it = config_.find(std::string(key));
    if (it == config_.end())
      return -1;
    *value = it->second;
    return static_cast<std::int32_t>(value->size());
  }

  std::int32_t config_set(std::string_view key, std::string_view value) override {
    config_[std::string(key)] = std::string(value);
    return 1;
  }

private:
  std::map<std::string, std::string> config_;
  std::map<std::string, std::int32_t> blocks_;
};

bool parse_number(const std::string& text, std::uint64_t* out) {
  if (text.empty())
    return false;
  for (const char c : text) {
    if (c < '0' || c > '9')
      return false;
  }
  char* end = nullptr;
  const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
  if (end == nullptr || *end != '\0')
    return false;
  *out = value;
  return true;
}

bool parse_budget(const std::string& flag, const std::string& text, std::uint64_t ceiling,
                  std::uint64_t* out) {
  if (!parse_number(text, out)) {
    std::cerr << "plusmc-wasm: " << flag << " needs a number\n";
    return false;
  }
  if (*out > ceiling) {
    std::cerr << "plusmc-wasm: " << flag << " " << text << " is out of range (at most " << ceiling
              << ")\n";
    return false;
  }
  return true;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    usage();
    return 2;
  }
  const std::string command = argv[1];
  if (command != "inspect" && command != "run") {
    usage();
    return 2;
  }

  std::string target;
  bool json = false;
  bool require_hostable = false;
  mc::wasm::Limits limits;
  for (int i = 2; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--json") {
      json = true;
    } else if (argument == "--require-hostable") {
      require_hostable = true;
    } else if (argument == "--help" || argument == "-h") {
      usage();
      return 0;
    } else if (!argument.empty() && argument.front() == '-') {
      const bool known = argument == "--max-steps" || argument == "--max-millis" ||
                         argument == "--max-call-depth" || argument == "--max-memory-pages" ||
                         argument == "--host-bytes";
      if (!known) {
        std::cerr << "plusmc-wasm: unknown option " << argument << "\n";
        return 2;
      }
      if (i + 1 >= argc) {
        std::cerr << "plusmc-wasm: " << argument << " needs a number\n";
        return 2;
      }
      const std::string value = argv[++i];
      std::uint64_t parsed = 0;
      std::uint64_t ceiling = kMaxStepsCeiling;
      if (argument == "--max-millis") {
        ceiling = kMaxMillisCeiling;
      } else if (argument == "--max-call-depth") {
        ceiling = kMaxDepthCeiling;
      } else if (argument == "--max-memory-pages") {
        ceiling = kMaxPagesCeiling;
      } else if (argument == "--host-bytes") {
        ceiling = 0xffffffffull;
      }
      if (!parse_budget(argument, value, ceiling, &parsed))
        return 2;
      if (argument == "--max-steps") {
        limits.max_steps = parsed;
      } else if (argument == "--max-millis") {
        limits.max_millis = parsed;
      } else if (argument == "--max-call-depth") {
        limits.max_call_depth = static_cast<std::uint32_t>(parsed);
      } else if (argument == "--max-memory-pages") {
        limits.max_memory_pages = static_cast<std::uint32_t>(parsed);
      } else {
        limits.max_host_bytes = parsed;
      }
    } else if (target.empty()) {
      target = argument;
    } else {
      std::cerr << "plusmc-wasm: this command takes one module or package\n";
      return 2;
    }
  }
  if (target.empty()) {
    usage();
    return 2;
  }

  if (command == "inspect") {
    const mc::wasm::PackageReport report = mc::wasm::inspect_wasm(target);
    std::cout << (json ? mc::wasm::package_json(report) : mc::wasm::package_text(report));
    if (!report.ok) {
      std::cerr << "plusmc-wasm: " << report.error << "\n";
      return 1;
    }
    if (require_hostable && report.status != "hostable") {
      std::cerr << "plusmc-wasm: " << target << " is " << report.status << ", not hostable\n";
      return 1;
    }
    return 0;
  }

  CliHost host;
  // A component in the hosted shape is driven through its canon lifts; a
  // core module (or a package around one) goes through `run_module`.
  const mc::wasm::PackageReport gate = mc::wasm::inspect_wasm(target);
  const mc::wasm::RunReport report = gate.ok && gate.status == "component"
                                         ? mc::wasm::run_component(target, limits, host)
                                         : mc::wasm::run_module(target, limits, host);
  std::cout << (json ? mc::wasm::run_report_json(report) : mc::wasm::run_report_text(report));
  if (!report.ok) {
    std::cerr << "plusmc-wasm: " << target << " " << (report.error.empty() ? "trapped" : "refused")
              << ": " << (report.error.empty() ? report.trap : report.error) << "\n";
    // A JSON report is the result: the caller reads `ok`/`status` from the
    // document, so the process exits 0. Text mode keeps the exit code for
    // shells and CI.
    return json ? 0 : 1;
  }
  return 0;
}
