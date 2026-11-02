// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-convert` is the +MC Converter's command-line surface. Slice 1 is
// `analyze`: a static report over a Bukkit/Spigot/Paper plugin JAR, with no
// JVM, no class loading and no decompilation.

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>

#include "converter/jar_scan.h"

namespace {

void usage() {
  std::cout << "usage:\n"
            << "  plusmc-convert analyze <plugin.jar> [--json]\n";
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  const std::string command = argv[1];
  if (command == "analyze") {
    std::string package;
    bool json = false;
    for (int i = 2; i < argc; ++i) {
      const std::string argument = argv[i];
      if (argument == "--json") {
        json = true;
      } else if (argument == "--help" || argument == "-h") {
        usage();
        return 0;
      } else if (!argument.empty() && argument.front() == '-') {
        std::cerr << "plusmc-convert: unknown option " << argument << "\n";
        return 2;
      } else if (package.empty()) {
        package = argument;
      } else {
        std::cerr << "plusmc-convert: analyze takes one package\n";
        return 2;
      }
    }
    if (package.empty()) {
      usage();
      return 2;
    }
    const mc::converter::Analysis analysis = mc::converter::analyze_jar(package);
    std::cout << (json ? mc::converter::report_json(analysis)
                       : mc::converter::report_text(analysis));
    if (!analysis.ok) {
      std::cerr << "plusmc-convert: " << analysis.error << "\n";
      return 1;
    }
    return 0;
  }
  usage();
  return 2;
}
