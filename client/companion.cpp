// SPDX-License-Identifier: GPL-3.0-or-later
#include "companion.h"
#include "headless_client.h"
#include "json.hpp"
#include "modapi/mod_package.h"
#include "server/mods_advert.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace mc::client {
namespace {
const pj::J& field(const pj::J& object, const char* name) {
  const auto* value = object.is_object() ? object.find(name) : nullptr;
  if (!value)
    throw std::runtime_error("missing companion metadata");
  return *value;
}
std::string env(const char* key) {
  const char* value = std::getenv(key);
  return value ? value : "";
}
} // namespace

void Companion::message(std::string_view text) {
  if (lines_.size() == 4 || text.empty())
    return;
  std::string line = "Pack: ";
  for (unsigned char c : text.substr(0, 64))
    line += c >= 32 && c < 127 ? static_cast<char>(c) : '?';
  lines_.push_back(std::move(line));
}

void Companion::close() {
  std::string error;
  while (!instances_.empty()) {
    instances_.back()->stop(&error);
    instances_.pop_back();
  }
  lines_.clear();
  offered_ = false;
}

std::string Companion::answer(const HeadlessOptions& options, std::string_view channel,
                              const std::vector<uint8_t>& payload) {
  if (channel != server::mods::kChannel || options.safe_mode || offered_ ||
      options.profile.empty() || options.profile != env("PLUSMC_PROFILE") ||
      env("PLUSMC_SERVER") != options.host + ":" + std::to_string(options.port))
    return {};
  offered_ = true;
  const auto revision = env("PLUSMC_PACK_SHA256");
  const std::filesystem::path profile(options.profile);
  if (revision.empty() || profile.filename() != revision || payload.size() > 256 * 1024)
    return {};
  try {
    const auto trust = pj::J::parse(env("PLUSMC_TRUST"));
    modapi::VerifyOptions policy;
    for (const auto& key : field(trust, "keys").array_items())
      policy.trusted_keys.emplace_back(key.as_string());
    policy.catalog = field(trust, "catalog").as_string();
    policy.catalog_key = field(trust, "root").as_string();
    const auto doc = pj::J::parse(std::string(payload.begin(), payload.end()));
    const auto& packs = field(doc, "packs").array_items();
    if (field(doc, "version").as_number() != 1 || field(doc, "channel").as_string() != channel ||
        field(doc, "delivery").as_string() != "client-v1" || packs.empty() || packs.size() > 64)
      return {};
    std::vector<modapi::VerifyReport> reports;
    std::string error;
    if (!modapi::verify_profile(profile, revision, policy, &reports, &error) ||
        reports.size() != packs.size())
      return {};
    std::string answer = "{\"accept\":true,\"sha256\":[";
    for (size_t i = 0; i < reports.size(); ++i) {
      const auto& report = reports[i];
      if (field(packs[i], "id").as_string() != report.id ||
          field(packs[i], "version").as_string() != report.version ||
          field(packs[i], "size").as_number() != report.archive_size ||
          field(packs[i], "sha256").as_string() != report.archive_sha256)
        return {};
      if (i)
        answer += ',';
      answer += '"' + report.archive_sha256 + '"';
    }
    // Only start components after authenticating the entire advertised set.
    for (const auto index : modapi::resolve_package_dependencies(reports).load_order) {
      const auto& report = reports[index];
      if (report.client_module.empty())
        continue;
      if (instances_.size() == 8)
        throw std::runtime_error("too many client components");
      wasm::Limits limits;
      limits.max_memory_pages = 64;
      limits.max_steps = 100000;
      limits.max_millis = 100;
      limits.max_host_bytes = 4096;
      limits.presentation_sha256 = report.client_sha256;
      const auto root = std::filesystem::path(report.package).parent_path();
      auto instance =
          wasm::Instance::create_component(root / report.client_module, limits, *this, &error);
      if (!instance || !instance->start(&error))
        throw std::runtime_error("client component refused");
      instances_.push_back(std::move(instance));
    }
    for (const auto& line : lines_)
      std::cerr << line << '\n';
    return answer + "]}";
  } catch (const std::exception&) {
    close();
    offered_ = true;
    return {};
  }
}
} // namespace mc::client
