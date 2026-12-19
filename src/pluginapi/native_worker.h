// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "pluginapi/plugin.h"
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
namespace mc::plugins::worker {
struct Worker {
  std::function<void()> on_failure;
  virtual ~Worker() = default;
  virtual const pmc_plugin* open(const std::filesystem::path&, const std::string&) = 0;
};
void enable();
std::unique_ptr<Worker> create(const pmc_host_api&);
int run(int argc, char** argv);
} // namespace mc::plugins::worker
