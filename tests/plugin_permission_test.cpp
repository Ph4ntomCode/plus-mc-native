// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"
#include "server/hosting.h"

#include <cassert>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}
} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: plugin_permission_test <fixture-dir> <plugin-module>\n";
    return 2;
  }
  const std::filesystem::path module(argv[2]);
  const std::filesystem::path plugin_dir(argv[1]);
  std::filesystem::create_directories(plugin_dir);
  std::filesystem::copy_file(module, plugin_dir / module.filename(),
                             std::filesystem::copy_options::overwrite_existing);
  {
    std::ofstream manifest(plugin_dir / "+mc-plugin.toml");
    manifest << "name = \"permission-fixture\"\nversion = \"1.0.0\"\n"
                "api = 1\nlibrary = \"permission-fixture\"\nentry = \"pmc_plugin_entry\"\n";
  }
  const auto permissions_file = plugin_dir / "plugin-permissions.json";
  {
    std::ofstream permissions(permissions_file);
    permissions << R"({"players":{"Builder":{"test.deny":"allow"},"Blocked":{"test.allow":"deny"},"ABCDEF01-2345-6789-ABCD-EF0123456789":{"test.deny":"allow"}}})";
  }
  mc::server::PluginPermissionOverrides permission_overrides;
  std::string permission_error;
  require(mc::server::load_plugin_permission_overrides(permissions_file,
                                                       &permission_overrides,
                                                       &permission_error),
          permission_error.c_str());
  require(permission_overrides.at("builder").at("test.deny") == PMC_PERMISSION_ALLOW,
          "permission file did not load case-insensitive player grants");
  require(permission_overrides.at("blocked").at("test.allow") == PMC_PERMISSION_DENY,
          "permission file did not load explicit denies");
  require(permission_overrides.at("abcdef01-2345-6789-abcd-ef0123456789").at("test.deny") ==
              PMC_PERMISSION_ALLOW,
          "permission file did not normalize dashed UUID grants");
  {
    std::ofstream invalid(plugin_dir / "invalid-permissions.json");
    invalid << R"({"players":{"Builder":{"test.deny":"sometimes"}}})";
  }
  const auto prior_overrides = permission_overrides;
  require(!mc::server::load_plugin_permission_overrides(
              plugin_dir / "invalid-permissions.json", &permission_overrides,
              &permission_error),
          "invalid permission decisions were accepted");
  require(permission_overrides == prior_overrides,
          "invalid permission file partially changed loaded overrides");

  const auto rejected_file = plugin_dir / "rejected-permissions.json";
  for (const std::string& rejected : {
           std::string(R"({"players":{"Builder":{},"builder":{}}})"),
           std::string(R"({"players":{"ABCDEF01-2345-6789-ABCD-EF0123456789":{},"abcdef01-2345-6789-abcd-ef0123456789":{}}})"),
           std::string(R"({"players":{"gbcdef01-2345-6789-abcd-ef0123456789":{}}})"),
           std::string(R"({"players":{"abcdef012345-6789-abcd-ef0123456789":{}}})"),
           std::string(R"({"players":{"abcdef0123456789abcdef0123456789":{}}})"),
           std::string(R"({"players":{"invalid name":{}}})"),
           std::string(R"({"players":{"Builder":{"Upper.Case":"allow"}}})"),
           std::string(R"({"players":{"Builder":{"test.allow":true}}})"),
           std::string(R"({"players":{},"extra":true})"),
           std::string("{broken json"),
           std::string(1024 * 1024 + 1, ' ')}) {
    {
      std::ofstream invalid(rejected_file, std::ios::binary);
      invalid << rejected;
    }
    require(!mc::server::load_plugin_permission_overrides(
                rejected_file, &permission_overrides, &permission_error),
            "invalid or oversized permission file was accepted");
    require(permission_overrides == prior_overrides,
            "rejected permission file changed existing overrides");
  }
  mc::server::PluginPermissionOverrides missing_overrides = permission_overrides;
  require(mc::server::load_plugin_permission_overrides(
              plugin_dir / "missing-permissions.json", &missing_overrides,
              &permission_error) && missing_overrides.empty(),
          "missing permission file did not clear overrides");

  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(plugin_dir.string(), &error), error.c_str());
  require(host.failed_count() == 0, "permission fixture failed to load");
  host.enable_all();

  std::vector<std::string> replies;
  auto invoke = [&](const std::string& player, const std::string& command) {
    replies.clear();
    const bool handled = host.dispatch_command(player, {command},
                                               [&](const std::string& line) {
                                                 replies.push_back(line);
                                               });
    require(handled, "permission command was not handled");
    return replies;
  };

  auto lines = invoke("Guest", "permdeny");
  require(lines.size() == 1 && lines[0].find("test.deny") != std::string::npos,
          "deny default did not refuse");
  lines = invoke("Guest", "permallow");
  require(lines.size() == 1 && lines[0] == "permission-allow ran", "allow default did not run");
  lines = invoke("Guest", "permop");
  require(lines.size() == 1 && lines[0].find("test.operator") != std::string::npos,
          "operator default did not refuse");
  mc::plugins::NativeCommandSuggestion suggestion;
  require(host.suggest_command("Guest", "permsecret ", 11, &suggestion) &&
              suggestion.values.empty(),
          "named-permission command leaked suggestions to a denied player");
  require(host.command_names_for_player("Guest") ==
              std::vector<std::string>{"permallow", "permquery"},
          "guest command roots did not apply registered permission defaults");
  host.set_permission_provider(
      [permission_overrides](const std::string& player_name, const std::string& node) -> int {
        std::string player = player_name;
        for (char& c : player)
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const auto by_player = permission_overrides.find(player);
        if (by_player == permission_overrides.end())
          return PMC_PERMISSION_DEFER;
        const auto decision = by_player->second.find(node);
        return decision == by_player->second.end() ? PMC_PERMISSION_DEFER : decision->second;
      });
  lines = invoke("Builder", "permdeny");
  require(lines.size() == 1 && lines[0] == "permission-deny ran", "provider grant did not run");
  lines = invoke("bUiLdEr", "permdeny");
  require(lines.size() == 1 && lines[0] == "permission-deny ran",
          "provider did not match mixed-case player names");
  lines = invoke("Blocked", "permallow");
  require(lines.size() == 1 && lines[0].find("test.allow") != std::string::npos,
          "provider deny did not refuse");
  lines = invoke("Guest", "permallow");
  require(lines.size() == 1 && lines[0] == "permission-allow ran", "defer did not use allow default");
  require(host.suggest_command("Builder", "permsecret ", 11, &suggestion) &&
              suggestion.values == std::vector<std::string>{"vault"},
          "named-permission command did not suggest for an allowed player");
  require(host.command_names_for_player("Builder") ==
              std::vector<std::string>{"permallow", "permdeny", "permquery", "permsecret"},
          "builder command roots did not apply the permission provider grant");
  require(host.command_names_for_player("Blocked") ==
              std::vector<std::string>{"permquery"},
          "blocked command roots ignored the permission provider denial");
  host.set_op_levels([](const std::string& player) { return player == "Op" ? 2 : 0; });
  lines = invoke("Op", "permop");
  require(lines.size() == 1 && lines[0] == "permission-operator ran", "operator grant did not run");
  lines = invoke("Guest", "permop");
  require(lines.size() == 1 && lines[0].find("test.operator") != std::string::npos,
          "operator default did not refuse non-operator");
  require(host.suggest_command("Guest", "opsecret ", 9, &suggestion) &&
              suggestion.values.empty(),
          "operator-level command leaked suggestions to a non-operator");
  require(host.suggest_command("Op", "opsecret ", 9, &suggestion) &&
              suggestion.values == std::vector<std::string>{"vault"},
          "operator-level command did not suggest for an authorized operator");
  require(host.command_names_for_player("Op") ==
              std::vector<std::string>{"opsecret", "permallow", "permop", "permquery"},
          "operator command roots did not apply level and named-permission policy");
  require(host.command_names_for_player("Guest") ==
              std::vector<std::string>{"permallow", "permquery"},
          "guest command roots changed after querying operator command roots");

  // Hold permission resolution after command lookup has copied the plugin
  // owner but before dispatch reaches CallGuard. Shutdown must wait for this
  // host operation before closing the module and freeing owner records.
  std::mutex race_mutex;
  std::condition_variable race_cv;
  bool permission_entered = false;
  bool release_permission = false;
  bool unload_finished = false;
  bool race_command_handled = false;
  std::vector<std::string> race_replies;
  host.set_permission_provider([&](const std::string& player, const std::string&) {
    if (player == "Race") {
      std::unique_lock<std::mutex> lock(race_mutex);
      permission_entered = true;
      race_cv.notify_all();
      race_cv.wait(lock, [&] { return release_permission; });
    }
    return PMC_PERMISSION_ALLOW;
  });
  std::string lifecycle_error;
  require(host.request_unload("permission-fixture", &lifecycle_error),
          lifecycle_error.c_str());
  std::thread dispatch_thread([&] {
    race_command_handled = host.dispatch_command(
        "Race", {"permdeny"}, [&](const std::string& line) { race_replies.push_back(line); });
  });
  {
    std::unique_lock<std::mutex> lock(race_mutex);
    require(race_cv.wait_for(lock, std::chrono::seconds(5), [&] { return permission_entered; }),
            "permission provider did not reach the dispatch barrier");
  }
  std::thread unload_thread([&] {
    host.unload_all();
    std::lock_guard<std::mutex> lock(race_mutex);
    unload_finished = true;
    race_cv.notify_all();
  });
  bool unloaded_while_dispatch_blocked = false;
  {
    std::unique_lock<std::mutex> lock(race_mutex);
    unloaded_while_dispatch_blocked =
        race_cv.wait_for(lock, std::chrono::milliseconds(250), [&] { return unload_finished; });
  }
  bool lifecycle_rejected_during_shutdown = false;
  const auto lifecycle_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < lifecycle_deadline) {
    if (!host.request_unload("permission-fixture", &lifecycle_error)) {
      lifecycle_rejected_during_shutdown = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  {
    std::lock_guard<std::mutex> lock(race_mutex);
    release_permission = true;
    race_cv.notify_all();
  }
  dispatch_thread.join();
  unload_thread.join();
  require(!unloaded_while_dispatch_blocked,
          "unload completed while dispatch was between lookup and CallGuard");
  require(race_command_handled && race_replies.size() == 1 &&
              race_replies[0] == "permission-deny ran",
          "command dispatch did not finish safely across concurrent unload");
  require(lifecycle_rejected_during_shutdown,
          "lifecycle requests were accepted while host shutdown was waiting");
  require(host.load_directory(plugin_dir.string(), &error), error.c_str());
  host.enable_all();
  host.tick(1);
  require(host.plugin_count() == 1,
          "a lifecycle request queued before shutdown affected a later plugin load");
  require(host.dispatch_command("Builder", {"permdeny"}, [](const std::string&) {}),
          "reloaded permission command did not remain available after a shutdown race");
  host.unload_all();
  require(!host.dispatch_command("Builder", {"permdeny"}, [](const std::string&) {}),
          "unloaded permission command remained registered");
  std::filesystem::remove_all(plugin_dir);
  std::cout << "PASS: null-host native ABI calls, permission defaults, provider overrides, denial, and unload cleanup\n";
  return 0;
}
