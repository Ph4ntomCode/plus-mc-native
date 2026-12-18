// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

void require(bool value, const std::string& why) {
  if (!value) {
    std::cerr << "FAIL: " << why << '\n';
    std::exit(1);
  }
}
int main(int argc, char** argv) {
  require(argc == 3, "module/run directory arguments");
  const std::filesystem::path root(argv[2]);
  std::filesystem::remove_all(root);
  const auto dir = root / "command-tree";
  std::filesystem::create_directories(dir);
  const std::filesystem::path module(argv[1]);
  std::filesystem::copy_file(module, dir / module.filename());
  std::ofstream(dir / "+mc-plugin.toml")
      << "name=\"command-tree\"\nversion=\"1\"\napi=1\nlibrary=\"command-tree\"\n";
  mc::plugins::Host host;
  host.set_op_levels([](const std::string& name) { return name == "Admin" ? 4 : 0; });
  std::string error;
  require(host.load_directory(root.string(), &error), error);
  require(host.plugin_count() == 1 && host.failed_count() == 0, "valid fixture loaded");
  host.enable_all();
  require(!host.dispatch_command("Tester", {"ambiguous", "value"}, {}),
          "rejected ambiguous grammar publishes no root");
  const auto run = [&](const std::vector<std::string>& tokens, std::string_view raw,
                       const std::string& expected, const std::string& player = "Tester") {
    std::string result;
    require(host.dispatch_command(
                player, tokens, [&](const auto& text) { result = text; }, raw),
            "command recognized");
    require(result == expected, std::string(raw) + " => " + result + "; expected " + expected);
  };
  run({"ntree", "int", "5"}, "ntree int 5", "tree:ntree|int|5");
  run({"nt", "long", "9223372036854775807"}, "nt long 9223372036854775807",
      "tree:nt|long|9223372036854775807");
  run({"ntree"}, "ntree quote \"hello world\"", "tree:ntree|quote|hello world");
  run({"ntree"}, "ntree greedy hello   world", "tree:ntree|greedy|hello   world");
  run({"ntree"}, "ntree greedy  hello ", "tree:ntree|greedy| hello ");
  run({"ntroot"}, "ntroot", "tree:ntroot");
  run({"ntroot"}, "ntroot ", "Invalid arguments for /ntroot.");
  run({"ntree"}, "ntree nested \"hello world\" true", "tree:ntree|nested|hello world|true");
  run({"ntree"}, "ntree nested", "tree:ntree|nested");
  run({"ntree"}, "ntree bool \"true\"", "tree:ntree|bool|true");
  run({"ntree"}, "ntree bool 'false'", "tree:ntree|bool|false");
  run({"ntree"}, "ntree ordinary", "tree:ntree|ordinary");
  for (const auto* invalid : {"ntree", "ntree int 6", "ntree int 1.2", "ntree bool True",
                              "ntree long 9223372036854775808", "ntree float nan", "ntree double 3",
                              "ntree quote \"unfinished", "ntree bool true extra", "ntree word a:b",
                              "ntree nested \"hello world\"", "ntree double 1e0", "ntree reserved",
                              "ntree  word value", "ntree word  value", "ntree word value ",
                              "ntree nested ", "ntree greedy ", "ntree quote \"hello world\" "})
    run({"ntree"}, invalid, "Invalid arguments for /ntree.");
  run({"ntsecret"}, "ntsecret int 2",
      "You do not have permission to use /ntsecret (requires tree.secret).");
  run({"ntop"}, "ntop bool true",
      "You do not have permission to use /ntop (requires operator level 3).");
  run({"ntop"}, "ntop bool true", "tree:ntop|bool|true", "Admin");
  mc::plugins::NativeCommandSuggestion suggestion;
  require(host.suggest_command("Tester", "nt bool t", 9, &suggestion) &&
              suggestion.values == std::vector<std::string>{"true"},
          "alias bool suggestions");
  const std::string quoted = "ntree nested \"hello world\" f";
  require(host.suggest_command("Tester", quoted, quoted.size(), &suggestion) &&
              suggestion.values == std::vector<std::string>{"false"},
          "quoted prefix traversal");
  const std::string dynamic = "nt nested \"hello world\" dyn";
  require(host.suggest_command("Tester", dynamic, dynamic.size(), &suggestion) &&
              suggestion.values == std::vector<std::string>{"dyn_quoted"},
          "alias dynamic suggestions receive decoded completed arguments");
  require(host.command_trees().size() == 5, "copied snapshots include aliases");
  const auto generation = host.command_generation();
  require(host.request_reload("command-tree", &error), error);
  host.tick(1);
  require(host.plugin_count() == 1 && host.command_generation() > generation,
          "same-name trees stage and replace atomically");
  run({"nt"}, "nt bool true", "tree:nt|bool|true");
  require(host.suggest_command("Tester", dynamic, dynamic.size(), &suggestion) &&
              suggestion.values == std::vector<std::string>{"dyn_quoted"},
          "dynamic alias suggestions survive reload");
  host.unload_all();
  require(host.command_trees().empty() && host.command_names().empty(), "unload purges trees");
  require(!host.dispatch_command("Tester", {"nt"}, {}), "unloaded handler absent");
  std::filesystem::remove_all(root);
  std::cout << "PASS: native grammar validation, parsing, access, aliases, reload and unload\n";
}
