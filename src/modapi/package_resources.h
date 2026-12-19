// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

namespace mc::modapi::detail {

inline char package_ascii_lower(char c) {
  const unsigned char u = static_cast<unsigned char>(c);
  return static_cast<char>(u >= 'A' && u <= 'Z' ? u - 'A' + 'a' : u);
}

inline std::string package_ascii_lower_string(std::string value) {
  for (char& c : value)
    c = package_ascii_lower(c);
  return value;
}

// Decode UTF-8 into code points. Callers have already validated the path, so a
// malformed sequence only ends normalization and leaves the original bytes as
// part of the key (still deterministic and collision-safe).
inline bool package_decode_utf8(const std::string& text, std::size_t* at, uint32_t* out) {
  if (*at >= text.size())
    return false;
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  const unsigned char c = bytes[*at];
  if (c < 0x80) {
    *out = c;
    ++*at;
    return true;
  }
  std::size_t need = 0;
  uint32_t cp = 0;
  if ((c & 0xe0) == 0xc0) {
    need = 1;
    cp = c & 0x1f;
  } else if ((c & 0xf0) == 0xe0) {
    need = 2;
    cp = c & 0x0f;
  } else if ((c & 0xf8) == 0xf0) {
    need = 3;
    cp = c & 0x07;
  } else {
    return false;
  }
  if (*at + need >= text.size())
    return false;
  for (std::size_t k = 1; k <= need; ++k) {
    if ((bytes[*at + k] & 0xc0) != 0x80)
      return false;
    cp = (cp << 6) | (bytes[*at + k] & 0x3f);
  }
  *out = cp;
  *at += need + 1;
  return true;
}

inline void package_append_utf8(uint32_t cp, std::string* out) {
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xc0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xe0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
  } else {
    out->push_back(static_cast<char>(0xf0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
  }
}

// A conservative portability key: ASCII case folded, compatibility accents
// reduced to their base letter, and combining marks dropped. Two entries whose
// keys are equal collide on at least one supported filesystem (macOS/Windows
// case folding and NFC/NFD normalization).
inline std::string portable_path_key(const std::string& path) {
  std::string input = path;
  while (input.size() > 1 && input.back() == '/')
    input.pop_back();
  std::string out;
  std::size_t at = 0;
  while (at < input.size()) {
    const std::size_t next = input.find('/', at);
    const std::size_t end = next == std::string::npos ? input.size() : next;
    while (at < end) {
      const std::size_t before = at;
      uint32_t cp = 0;
      if (!package_decode_utf8(input, &at, &cp)) {
        out.push_back(package_ascii_lower(input[at++]));
        continue;
      }
      if (at > end) {
        at = before;
        out.push_back(package_ascii_lower(input[at++]));
        continue;
      }
      if ((cp >= 0x0300 && cp <= 0x036f) || (cp >= 0x1ab0 && cp <= 0x1aff) ||
          (cp >= 0x1dc0 && cp <= 0x1dff) || (cp >= 0x20d0 && cp <= 0x20ff) ||
          (cp >= 0xfe20 && cp <= 0xfe2f)) {
        continue;
      }
      uint32_t base = 0;
      if (cp >= 0x00c0 && cp <= 0x00c5) base = 'a';
      else if (cp == 0x00c7) base = 'c';
      else if (cp >= 0x00c8 && cp <= 0x00cb) base = 'e';
      else if (cp >= 0x00cc && cp <= 0x00cf) base = 'i';
      else if (cp == 0x00d1) base = 'n';
      else if (cp >= 0x00d2 && cp <= 0x00d6) base = 'o';
      else if (cp == 0x00d8) base = 'o';
      else if (cp >= 0x00d9 && cp <= 0x00dc) base = 'u';
      else if (cp == 0x00dd) base = 'y';
      else if (cp >= 0x00e0 && cp <= 0x00e5) base = 'a';
      else if (cp == 0x00e7) base = 'c';
      else if (cp >= 0x00e8 && cp <= 0x00eb) base = 'e';
      else if (cp >= 0x00ec && cp <= 0x00ef) base = 'i';
      else if (cp == 0x00f1) base = 'n';
      else if (cp >= 0x00f2 && cp <= 0x00f6) base = 'o';
      else if (cp == 0x00f8) base = 'o';
      else if (cp >= 0x00f9 && cp <= 0x00fc) base = 'u';
      else if (cp == 0x00fd || cp == 0x00ff) base = 'y';
      if (base != 0) {
        out.push_back(static_cast<char>(base));
        continue;
      }
      if (cp >= 'A' && cp <= 'Z')
        cp = cp - 'A' + 'a';
      package_append_utf8(cp, &out);
    }
    if (next != std::string::npos) {
      out.push_back('/');
      at = next + 1;
    }
  }
  return out;
}

// Mods supply their own resources. Reserve the installed game's namespaces
// even inside nested resource packs. The generic ZIP reader also serves
// unrelated Java plugins, so keep this rule specific to PlusMC packages.
inline bool allowed_package_resource(const std::string& path, std::string* error) {
  const std::string key = "/" + portable_path_key(path);
  std::string name = key;
  name.erase(std::unique(name.begin(), name.end(),
                         [](char a, char b) { return a == '/' && b == '/'; }),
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
