// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-convert` is the +MC Converter's command-line surface. Slice 1 is
// `analyze`: a static report over a Bukkit/Spigot/Paper plugin JAR. Slice 2 is
// `map`: the same references mapped to the native API, with explicit gaps.
// Neither loads, links or executes plugin code.

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>

#include "converter/api_map.h"
#include "converter/jar_scan.h"

namespace {

void usage() {
  std::cout << "usage:\n"
            << "  plusmc-convert analyze <plugin.jar> [--json]\n"
            << "  plusmc-convert map <plugin.jar> [--json]\n";
}

// `analyze` and `map` take the same arguments: one package and an optional
// `--json`. Returns false after printing why, so the caller exits 2.
bool parse_target(int argc, char** argv, std::string* package, bool* json) {
  for (int i = 2; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--json") {
      *json = true;
    } else if (argument == "--help" || argument == "-h") {
      usage();
      return false;
    } else if (!argument.empty() && argument.front() == '-') {
      std::cerr << "plusmc-convert: unknown option " << argument << "\n";
      return false;
    } else if (package->empty()) {
      *package = argument;
    } else {
      std::cerr << "plusmc-convert: this command takes one package\n";
      return false;
    }
  }
  if (package->empty()) {
    usage();
    return false;
  }
  return true;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  const std::string command = argv[1];
  if (command != "analyze" && command != "map") {
    usage();
    return 2;
  }

  std::string package;
  bool json = false;
  if (!parse_target(argc, argv, &package, &json))
    return 2;

  const mc::converter::Analysis analysis = mc::converter::analyze_jar(package);
  if (command == "analyze") {
    std::cout << (json ? mc::converter::report_json(analysis)
                       : mc::converter::report_text(analysis));
    if (!analysis.ok) {
      std::cerr << "plusmc-convert: " << analysis.error << "\n";
      return 1;
    }
    return 0;
  }

  const mc::converter::MappingReport report = mc::converter::map_analysis(analysis);
  std::cout << (json ? mc::converter::map_report_json(report)
                     : mc::converter::map_report_text(report));
  if (!report.ok) {
    std::cerr << "plusmc-convert: " << report.error << "\n";
    return 1;
  }
  return 0;
}
