// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/plugin_host.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
namespace {
void require(bool value, const std::string& why) {
  if (!value) {
    std::cerr << why << '\n';
    std::exit(1);
  }
}
} // namespace
int main(int argc, char** argv) {
  require(argc == 3, "usage: plugin_stack_test module run-dir");
  const std::filesystem::path root(argv[2]), module(argv[1]);
  std::filesystem::remove_all(root);
  const auto dir = root / "stack-probe";
  std::filesystem::create_directories(dir);
  std::filesystem::copy_file(module, dir / module.filename());
  {
    std::ofstream file(dir / "+mc-plugin.toml");
    file << "name = \"stack-probe\"\nversion = \"1.0.0\"\napi = 1\nlibrary = \""
         << module.filename().string() << "\"\n"
         << "item.blade = ['minecraft:diamond_sword', 'Snow']\n";
  }
  mc::plugins::Host host;
  std::string error;
  require(host.load_directory(root.string(), &error), error);
  host.enable_all();
  auto run = [&](const char* op, const char* expected) {
    std::string result;
    require(host.dispatch_command("StackPlayer", {"stack", op},
                                  [&](const std::string& line) { result = line; }),
            "fixture command");
    require(result == expected, result);
  };
  run("missing", "PASS missing");
  host.set_inventory_stacks(
      [](const std::string&, int, mc::plugins::StackView*) -> int {
        throw std::runtime_error("injected");
      },
      [](const std::string&, int, const mc::plugins::StackView&,
         const std::shared_ptr<mc::plugins::StackReceipt>&) -> int {
        throw std::runtime_error("injected");
      });
  run("throwing", "PASS throwing");
  // A matching declaration is required for the owner to see a custom ID.
  mc::plugins::StackView sample;
  sample.name = "minecraft:diamond_sword";
  sample.variant_id = "stack-probe:blade";
  sample.count = 1;
  sample.revision = 2;
  host.set_inventory_stacks(
      [&](const std::string&, int, mc::plugins::StackView* out) {
        *out = sample;
        return PMC_STACK_APPLIED;
      },
      {});
  run("get", "stack get item=stack-probe:blade count=1 damage=0 rev=2 ench=0 =0 =0");
  sample.variant_id = "frost:blade";
  run("get", "stack get item=minecraft:diamond_sword count=1 damage=0 rev=2 ench=0 =0 =0");
  sample.variant_id = "stack-probe:blade";
  sample.name = "minecraft:stone";
  run("get", "stack get item=minecraft:stone count=1 damage=0 rev=2 ench=0 =0 =0");
  auto alive = std::make_shared<std::atomic<bool>>(true);
  std::vector<std::shared_ptr<mc::plugins::StackReceipt>> pending;
  host.set_inventory_stacks(
      [](const std::string&, int, mc::plugins::StackView* out) {
        out->name = "minecraft:diamond_sword";
        out->count = 1;
        out->damage = 7;
        out->revision = 2;
        out->enchantments = {{"minecraft:sharpness", 10}, {"minecraft:unbreaking", 3}};
        return PMC_STACK_APPLIED;
      },
      [&](const std::string&, int, const mc::plugins::StackView&,
          const std::shared_ptr<mc::plugins::StackReceipt>& receipt) {
        receipt->session = alive;
        pending.push_back(receipt);
        return PMC_STACK_PENDING;
      });
  run("bounds", "PASS bounds");
  run("pair", "stack queued a=1 b=1");
  run("status", "stack status a=1 b=1");
  pending[0]->status.store(PMC_STACK_APPLIED);
  pending[1]->status.store(PMC_STACK_STALE);
  run("consume", "stack status a=0 b=-5");
  run("status", "stack status a=-9 b=-9");
  pending.clear();
  run("pair", "stack queued a=1 b=1");
  alive->store(false);
  run("consume", "stack status a=-1 b=-1");
  alive->store(true);
  pending.clear();
  run("limit", "PASS limit");
  require(pending.size() == 128, "retention capped before provider call");
  host.unload_all();
  for (const auto& receipt : pending)
    require(receipt->status.load() == PMC_STACK_CANCELLED, "unload cancels queued writes");
  std::filesystem::remove_all(root);
  std::cout << "PASS native stack ABI boundaries, provider exception containment, receipts, "
               "bounded retention and unload cancellation\n";
}
