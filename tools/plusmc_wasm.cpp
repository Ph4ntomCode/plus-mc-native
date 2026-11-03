// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-wasm` is the Phase 8 package gate: it reads a `.wasm` module (or a
// directory holding `+mc-wasm.toml` and the module it names) and reports
// whether the pinned host surface can satisfy every import. It never executes
// the module; the runtime that calls it is the next slice, and this is what
// decides whether a module is allowed to reach that runtime at all.

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>

#include "wasm/module.h"

namespace {

void usage() {
  std::cout << "usage:\n"
            << "  plusmc-wasm inspect <module.wasm | package-dir> [--json]\n"
            << "                      [--require-hostable]\n";
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    usage();
    return 2;
  }
  const std::string command = argv[1];
  if (command != "inspect") {
    usage();
    return 2;
  }

  std::string target;
  bool json = false;
  bool require_hostable = false;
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
      std::cerr << "plusmc-wasm: unknown option " << argument << "\n";
      return 2;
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
