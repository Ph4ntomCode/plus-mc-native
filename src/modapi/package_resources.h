// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cctype>
#include <string>

namespace mc::modapi::detail {

// Mods supply their own resources. Reserve the installed game's namespaces
// even inside nested resource packs. The generic ZIP reader also serves
// unrelated Java plugins, so keep this rule specific to PlusMC packages.
inline bool allowed_package_resource(const std::string& path, std::string* error) {
  std::string name = "/" + path;
  std::transform(name.begin(), name.end(), name.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  name.erase(
      std::unique(name.begin(), name.end(), [](char a, char b) { return a == '/' && b == '/'; }),
      name.end());
  if (name.ends_with(".jar") || name.ends_with(".class") ||
      name.find("/assets/minecraft/") != std::string::npos ||
      name.find("/data/minecraft/") != std::string::npos ||
      name.find("/assets/objects/") != std::string::npos ||
      name.find("/assets/indexes/") != std::string::npos) {
    *error = "game resources and Java binaries must stay outside mod packages: " + path;
    return false;
  }
  return true;
}

} // namespace mc::modapi::detail
