// SPDX-License-Identifier: GPL-3.0-only
#include "../../src/converter/report_json.h"
#include "account.h"
#include "json.hpp"
#include "servers.h"
#include "settings.h"
#include "woodland.h"
#include <algorithm>
#include <cstring>
#include <memory>

using namespace mc::launcher;
// The Rust side owns the fixed-size buffers. No allocator or exception crosses the ABI.
extern "C" void woodland_pixels(unsigned char* out, bool night) {
  for (auto pixel : Woodland(night, true).pixels) {
    *out++ = pixel.r;
    *out++ = pixel.g;
    *out++ = pixel.b;
    *out++ = 255;
  }
}
extern "C" bool set_preferences(const char* path, const char* name, bool night,
                                const char* client_id) noexcept {
  try {
    Settings settings;
    std::string error;
    if (!load_settings(path, &settings, &error))
      return false;
    if (client_id) {
      settings.microsoft_client_id = client_id;
    } else {
      settings.theme = night ? Theme::ShallowBlue : Theme::Default;
      settings.offline_name = name;
    }
    return save_settings(path, settings, &error);
  } catch (...) {
    return false;
  }
}
using mc::account::Login;
extern "C" Login* begin_login(const char* app) noexcept {
  try {
    auto login = std::make_unique<Login>();
    login->client = app;
    return login.release();
  } catch (...) {
    return nullptr;
  }
}
extern "C" void end_login(Login* login) {
  delete login;
}
extern "C" int login_step(Login* login, char* out, const char* code, const char* verifier,
                          const char* redirect) noexcept {
  try {
    if (code) {
      const mc::account::BrowserGrant grant{code, verifier, redirect};
      login->step({}, &grant);
    } else {
      login->step();
    }
    std::string result;
    int delay = 0;
    if (!login->error.empty()) {
      result = login->error;
      delay = -1;
    } else if (login->profile.valid()) {
      result = login->profile.record();
    } else {
      result = login->code + " " + login->verification_uri;
      delay = login->interval;
    }
    if (result.size() >= 16384)
      return -1;
    std::memcpy(out, result.c_str(), result.size() + 1);
    return delay;
  } catch (...) {
    return -1;
  }
}
extern "C" void fox_pixels(unsigned char* out) {
  for (auto& row : kFox)
    for (int x = 0; x < 16; ++x) {
      const int index = row[x] - '0';
      auto pixel = kFoxColours[index ? index - 1 : 0];
      *out++ = pixel.r;
      *out++ = pixel.g;
      *out++ = pixel.b;
      *out++ = index ? 255 : 0;
    }
}

// Read the same server store and verified revision markers as the game. Reload
// before each edit so an unrelated server's metadata is never overwritten.
extern "C" bool server_store(const char* root, const char* edit, char* out, size_t size) noexcept {
  using mc::converter::detail::json_quote;
  try {
    const std::filesystem::path dir(root);
    const auto path = dir / "servers.toml";
    ServerStore store;
    Settings settings;
    std::string error;
    if (!load_servers(path, &store, &error) ||
        !load_settings(dir / "launcher.toml", &settings, &error))
      return false;
    if (edit) {
      const auto change = pj::J::parse(edit);
      auto* server = find_server(store, change.at("server").as_string());
      if (!server)
        return false;
      store.selected = server_key(*server);
      if (change.has("keys")) {
        const auto& keys = change.at("keys");
        if (!keys.is_array() || keys.array_items().size() > 64)
          return false;
        std::vector<std::string> parsed;
        for (const auto& item : keys.array_items()) {
          if (!item.is_string())
            return false;
          const std::string key = item.as_string();
          if (key.empty() || std::find(parsed.begin(), parsed.end(), key) != parsed.end())
            return false;
          parsed.push_back(key);
        }
        server->author_keys = std::move(parsed);
      } else if (change.has("key")) {
        server->author_keys.clear();
        const std::string key = change.at("key").as_string();
        if (!key.empty() && !add_author_key(server, key))
          return false;
      }
      if (change.has("catalog"))
        server->catalog = change.at("catalog").as_string();
      if (change.has("catalog_key"))
        server->catalog_key = change.at("catalog_key").as_string();
      if (change.has("signer"))
        server->pack_signer = change.at("signer").as_string();
      if (change.has("revision")) {
        server->pack_sha256 = change.at("revision").as_string();
        server->pack_id = change.at("id").as_string();
        server->pack_version = change.at("version").as_string();
        server->pack_required = change.at("required").as_bool();
        server->last_status = server->pack_sha256.empty() ? "no-content" : "online";
        server->last_error.clear();
      }
      if (!save_servers(path, store, &error))
        return false;
    }
    const auto cache =
        settings.cache_path.empty() ? default_cache_path().string() : settings.cache_path;
    std::string result = "{\"cache\":" + json_quote(cache) +
                         ",\"selected\":" + json_quote(store.selected) + ",\"servers\":[";
    for (const auto& server : store.servers) {
      if (&server != &store.servers.front())
        result += ',';
      result +=
          "{\"name\":" + json_quote(server.name) + ",\"host\":" + json_quote(server.host) +
          ",\"port\":" + std::to_string(server.port) + ",\"key\":" +
          json_quote(server.author_keys.empty() ? std::string() : server.author_keys.front()) +
          ",\"keys\":[";
      for (std::size_t i = 0; i < server.author_keys.size(); ++i) {
        if (i != 0)
          result += ',';
        result += json_quote(server.author_keys[i]);
      }
      result += "],\"catalog\":" + json_quote(server.catalog) +
                ",\"catalog_key\":" + json_quote(server.catalog_key) +
                ",\"signer\":" + json_quote(server.pack_signer) +
                ",\"status\":" + json_quote(server.last_status) +
                ",\"id\":" + json_quote(server.pack_id) +
                ",\"version\":" + json_quote(server.pack_version) +
                ",\"revision\":" + json_quote(server.pack_sha256) +
                ",\"required\":" + (server.pack_required ? "true" : "false") + "}";
    }
    result += "],\"revisions\":[";
    std::string active;
    if (auto* server = selected_server(store)) {
      const auto revisions = installed_revisions(server_profile_path(cache, *server));
      for (const auto& revision : revisions) {
        if (&revision != &revisions.front())
          result += ',';
        result += json_quote(revision.sha256);
        if (revision.active)
          active = revision.sha256;
      }
    }
    result += "],\"active\":" + json_quote(active) + "}";
    if (result.size() >= size)
      return false;
    std::memcpy(out, result.c_str(), result.size() + 1);
    return true;
  } catch (...) {
    return false;
  }
}
