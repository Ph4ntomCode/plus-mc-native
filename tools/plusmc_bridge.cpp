// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-bridge-plan` is the JVM bridge's loader front end (Phase 10, slice 1).
// It answers the two questions the embedded JVM's loader asks before any Java
// class exists: which jars are in the plugins directory, and in what order may
// they be enabled so every hard dependency is up and `loadbefore` is honoured?
//
//   plusmc-bridge-plan plan <plugins-dir>
//
// It prints the resolved order, every plugin it will not load with the reason,
// the Maven coordinates the host must resolve, and any ordering warning. Exit
// status is 0 when every discovered plugin is loadable, 1 when at least one is
// refused, and 2 for a usage error. It never starts a JVM, links or executes
// plugin code, or touches the network.

#include <iostream>
#include <string>
#include <vector>

#include "bridge/plugin_loader.h"

namespace {

void usage() {
  std::cout << "usage:\n"
            << "  plusmc-bridge-plan plan <plugins-dir>\n"
            << "\n"
            << "Reads every *.jar directly inside <plugins-dir>, prints the\n"
            << "dependency-resolved enable order, every refusal with its reason and\n"
            << "the Maven coordinates a host would resolve. Exit 1 when a plugin is\n"
            << "refused.\n";
}

} // namespace

int main(int argc, char** argv) {
  if (argc == 2 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) {
    usage();
    return 0;
  }
  if (argc != 3 || std::string(argv[1]) != "plan") {
    usage();
    return 2;
  }

  const std::filesystem::path dir(argv[2]);
  std::vector<mc::bridge::Refusal> refused;
  std::vector<std::string> warnings;
  std::vector<mc::bridge::PluginManifest> plugins =
      mc::bridge::discover(dir, &refused, &warnings);
  if (plugins.empty() && refused.empty())
    warnings.push_back("no plugin jars in " + dir.string());

  mc::bridge::LoadPlan plan = mc::bridge::plan(plugins);
  // Discovery refusals come first: they are the jars the loader never got to
  // read, and an operator fixes those before ordering matters.
  plan.refused.insert(plan.refused.begin(), refused.begin(), refused.end());
  plan.warnings.insert(plan.warnings.begin(), warnings.begin(), warnings.end());

  std::cout << mc::bridge::report_text(plan);
  return plan.refused.empty() ? 0 : 1;
}
