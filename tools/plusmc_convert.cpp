// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-convert` is the +MC Converter's command-line surface. Slice 1 is
// `analyze`: a static report over a Bukkit/Spigot/Paper plugin JAR. Slice 2 is
// `map`: the same references mapped to the native API, with explicit gaps.
// Slice 3 is `port`: a native project scaffold plus the work a human must
// finish. None of them loads, links or executes plugin code.

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>

#include "converter/api_map.h"
#include "converter/jar_scan.h"
#include "converter/porter.h"

namespace {

void usage() {
  std::cout << "usage:\n"
            << "  plusmc-convert analyze <plugin.jar> [--json]\n"
            << "  plusmc-convert map <plugin.jar> [--json]\n"
            << "  plusmc-convert port <plugin.jar> --out <directory> [--json]\n";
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

// `port` adds the required output directory. It accepts both `--out dir` and
// `--out=dir`, and refuses a missing or repeated option rather than guessing a
// destination for generated files.
bool parse_port(int argc, char** argv, std::string* package, std::filesystem::path* out,
                bool* json) {
  for (int i = 2; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--json") {
      *json = true;
    } else if (argument == "--help" || argument == "-h") {
      usage();
      return false;
    } else if (argument == "--out") {
      if (i + 1 >= argc) {
        std::cerr << "plusmc-convert: --out needs a directory\n";
        return false;
      }
      if (!out->empty()) {
        std::cerr << "plusmc-convert: --out given more than once\n";
        return false;
      }
      *out = argv[++i];
    } else if (argument.rfind("--out=", 0) == 0) {
      if (!out->empty()) {
        std::cerr << "plusmc-convert: --out given more than once\n";
        return false;
      }
      *out = argument.substr(6);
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
  if (package->empty() || out->empty()) {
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
  if (command != "analyze" && command != "map" && command != "port") {
    usage();
    return 2;
  }

  if (command == "port") {
    std::string package;
    std::filesystem::path out;
    bool json = false;
    if (!parse_port(argc, argv, &package, &out, &json))
      return 2;
    mc::converter::PortOptions options;
    options.package = package;
    options.out_dir = out;
    const mc::converter::PortReport report = mc::converter::port_jar(options);
    std::cout << (json ? mc::converter::port_report_json(report)
                       : mc::converter::port_report_text(report));
    if (!report.ok) {
      std::cerr << "plusmc-convert: " << report.error << "\n";
      return 1;
    }
    return 0;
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
