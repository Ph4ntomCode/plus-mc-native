// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "wasm/runtime.h"
#include <memory>

namespace mc::client {
struct HeadlessOptions;

// Per-connection presentation state. No world, network, filesystem or player bindings.
class Companion final : private wasm::Host {
public:
  ~Companion() override {
    close();
  }
  std::string answer(const HeadlessOptions& options, std::string_view channel,
                     const std::vector<uint8_t>& payload);
  const std::vector<std::string>& lines() const {
    return lines_;
  }
  void close();

private:
  void log(std::string_view text) override {
    message(text);
  }
  void message(std::string_view text) override;
  std::vector<std::unique_ptr<wasm::Instance>> instances_;
  std::vector<std::string> lines_;
  bool offered_ = false;
};
} // namespace mc::client
