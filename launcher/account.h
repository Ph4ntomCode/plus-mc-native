// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <string>

namespace mc::account {
struct Profile {
  std::string name, id, token;
  std::time_t expires = 0;
  bool valid() const;
  std::array<uint8_t, 16> uuid() const;
  std::string record() const;
};
// Process-local only. The parent supplies an online session over a private pipe.
Profile& current();
std::string application_id();
bool read_profile(const std::string& name);
struct Reply {
  long status;
  std::string body;
};
using Request = std::function<Reply(const std::string&, const std::string&, const std::string&)>;
Reply https(const std::string& url, const std::string& body, const std::string& bearer);
struct BrowserGrant {
  std::string code, verifier, redirect;
};
struct Login {
  std::string client, code, device, verification_uri, error;
  std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
  int interval = 5;
  std::time_t deadline = 0;
  Profile profile;
  // One device request or poll. Run off the UI thread and discard cancelled results.
  void step(const Request& request = {}, const BrowserGrant* grant = nullptr);
};
bool join(const Profile&, const std::string& digest, const Request& request = https);
} // namespace mc::account
