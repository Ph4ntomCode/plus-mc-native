// SPDX-License-Identifier: GPL-3.0-or-later
//
// Shared manifest helpers for the mod package verifier and the native plugin
// host: strict SemVer 2.0.0 precedence, range expressions, and the verified
// package marker written into sealed package caches.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace mc::modapi {

inline constexpr const char* kVerifiedMarkerName = ".plusmc-verified";
inline constexpr int kVerifiedMarkerVersion = 2;

struct ManifestVersion {
  uint64_t major = 0;
  uint64_t minor = 0;
  uint64_t patch = 0;
  std::vector<std::string> prerelease;
  std::string build;
};

inline bool manifest_all_digits(std::string_view text) {
  if (text.empty())
    return false;
  return std::all_of(text.begin(), text.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

inline bool manifest_parse_u64(std::string_view text, uint64_t* out) {
  if (!manifest_all_digits(text) || text.size() > 20)
    return false;
  uint64_t value = 0;
  for (const char ch : text) {
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10)
      return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

inline bool manifest_valid_identifiers(std::string_view text, bool prerelease,
                                       std::string* why) {
  if (text.empty()) {
    if (why != nullptr)
      *why = prerelease ? "prerelease is empty" : "build metadata is empty";
    return false;
  }
  std::size_t start = 0;
  while (true) {
    const std::size_t dot = text.find('.', start);
    const std::string_view part =
        text.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
    if (part.empty()) {
      if (why != nullptr)
        *why = prerelease ? "prerelease has an empty identifier"
                          : "build metadata has an empty identifier";
      return false;
    }
    if (prerelease && manifest_all_digits(part) && part.size() > 1 && part.front() == '0') {
      if (why != nullptr)
        *why = "numeric prerelease identifier has a leading zero";
      return false;
    }
    for (const unsigned char c : part) {
      if (!(std::isalnum(c) != 0 || c == '-')) {
        if (why != nullptr)
          *why = prerelease ? "prerelease has an invalid character"
                            : "build metadata has an invalid character";
        return false;
      }
    }
    if (dot == std::string_view::npos)
      break;
    start = dot + 1;
  }
  return true;
}

// Parse a SemVer 2.0.0 version. When `allow_shorthand` is true, "1" and "1.2"
// are accepted for range operands and command line engine/ABI values and are
// padded with zeroes. Package versions and ABI identities are always parsed
// with shorthand disabled and require exactly MAJOR.MINOR.PATCH.
inline bool manifest_parse_version(std::string_view text, ManifestVersion* out,
                                   bool allow_shorthand, std::string* error) {
  auto fail = [&](const std::string& message) {
    if (error != nullptr)
      *error = message;
    return false;
  };
  if (out == nullptr)
    return fail("missing version destination");
  *out = ManifestVersion{};
  if (text.empty())
    return fail("version is empty");
  std::string_view core = text;
  const std::size_t plus = core.find('+');
  if (plus != std::string_view::npos) {
    const std::string_view build = core.substr(plus + 1);
    core = core.substr(0, plus);
    if (build.find('+') != std::string_view::npos)
      return fail("build metadata has an invalid character");
    std::string why;
    if (!manifest_valid_identifiers(build, false, &why))
      return fail(why);
    out->build = std::string(build);
  }
  const std::size_t dash = core.find('-');
  if (dash != std::string_view::npos) {
    const std::string_view prerelease = core.substr(dash + 1);
    core = core.substr(0, dash);
    std::string why;
    if (!manifest_valid_identifiers(prerelease, true, &why))
      return fail(why);
    std::size_t start = 0;
    while (true) {
      const std::size_t dot = prerelease.find('.', start);
      out->prerelease.emplace_back(
          prerelease.substr(start, dot == std::string_view::npos ? std::string_view::npos
                                                                 : dot - start));
      if (dot == std::string_view::npos)
        break;
      start = dot + 1;
    }
  }
  if (core.empty())
    return fail("version core is empty");
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  while (true) {
    const std::size_t dot = core.find('.', start);
    parts.push_back(core.substr(start, dot == std::string_view::npos ? std::string_view::npos
                                                                    : dot - start));
    if (dot == std::string_view::npos)
      break;
    start = dot + 1;
    if (parts.size() > 3)
      return fail("version has too many components");
  }
  if (parts.size() > 3)
    return fail("version has too many components");
  if (!allow_shorthand && parts.size() != 3)
    return fail("version needs MAJOR.MINOR.PATCH");
  if (parts.empty() || parts.size() > 3)
    return fail("version needs MAJOR.MINOR.PATCH");
  uint64_t* fields[] = {&out->major, &out->minor, &out->patch};
  for (std::size_t i = 0; i < parts.size(); ++i) {
    const std::string_view part = parts[i];
    if (!manifest_all_digits(part))
      return fail("version component is not numeric");
    if (part.size() > 1 && part.front() == '0')
      return fail("numeric version component has a leading zero");
    if (!manifest_parse_u64(part, fields[i]))
      return fail("version component is out of range");
  }
  return true;
}

inline int manifest_compare_versions(const ManifestVersion& left, const ManifestVersion& right) {
  if (left.major != right.major)
    return left.major < right.major ? -1 : 1;
  if (left.minor != right.minor)
    return left.minor < right.minor ? -1 : 1;
  if (left.patch != right.patch)
    return left.patch < right.patch ? -1 : 1;
  if (left.prerelease.empty() && right.prerelease.empty())
    return 0;
  if (left.prerelease.empty())
    return 1;
  if (right.prerelease.empty())
    return -1;
  const std::size_t count = std::min(left.prerelease.size(), right.prerelease.size());
  for (std::size_t i = 0; i < count; ++i) {
    const std::string& a = left.prerelease[i];
    const std::string& b = right.prerelease[i];
    if (a == b)
      continue;
    const bool a_numeric = manifest_all_digits(a);
    const bool b_numeric = manifest_all_digits(b);
    if (a_numeric && b_numeric) {
      if (a.size() != b.size())
        return a.size() < b.size() ? -1 : 1;
      return a < b ? -1 : 1;
    }
    if (a_numeric != b_numeric)
      return a_numeric ? -1 : 1;
    return a < b ? -1 : 1;
  }
  if (left.prerelease.size() == right.prerelease.size())
    return 0;
  return left.prerelease.size() < right.prerelease.size() ? -1 : 1;
}

inline std::string manifest_trim(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])))
    ++begin;
  std::size_t end = text.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
    --end;
  return std::string(text.substr(begin, end - begin));
}

// Check a version against AND-combined comparator expressions such as
// ">=1.2.0 <2.0.0" or ">=1.2 <2, !=1.5.0". Commas separate comparison
// chunks: empty, leading, trailing and repeated commas are refused rather than
// silently collapsed into whitespace. Comparators use strict SemVer 2.0.0
// precedence; shorthand operands ("1", "1.2") are padded for compatibility.
inline bool manifest_version_in_range(const std::string& expression, const std::string& version,
                                      bool strict_actual, std::string* error) {
  auto fail = [&](const std::string& message) {
    if (error != nullptr)
      *error = message;
    return false;
  };
  ManifestVersion actual;
  std::string why;
  if (!manifest_parse_version(version, &actual, !strict_actual, &why))
    return fail(why);
  if (expression.empty())
    return fail("version range is empty");
  // Comma chunks must be non-empty. Whitespace inside a chunk is allowed so
  // both ">=1 <2" and ">=1, <2" work, but ",,", "1,", ",1" never do.
  std::size_t chunk_start = 0;
  for (std::size_t i = 0; i <= expression.size(); ++i) {
    if (i != expression.size() && expression[i] != ',')
      continue;
    const std::string chunk = manifest_trim(std::string_view(expression).substr(chunk_start, i - chunk_start));
    if (chunk.empty())
      return fail("version range has an empty comparison");
    chunk_start = i + 1;
  }
  std::size_t start = 0;
  bool any = false;
  while (start < expression.size()) {
    while (start < expression.size() &&
           (std::isspace(static_cast<unsigned char>(expression[start])) || expression[start] == ','))
      ++start;
    if (start >= expression.size())
      break;
    std::size_t end = start;
    while (end < expression.size() &&
           !std::isspace(static_cast<unsigned char>(expression[end])) && expression[end] != ',')
      ++end;
    const std::string token = expression.substr(start, end - start);
    start = end;
    any = true;
    std::string op = "=";
    std::string number = token;
    if (token.rfind(">=", 0) == 0 || token.rfind("<=", 0) == 0 || token.rfind("==", 0) == 0 ||
        token.rfind("!=", 0) == 0) {
      op = token.substr(0, 2);
      number = token.substr(2);
    } else if (!token.empty() && (token.front() == '>' || token.front() == '<' || token.front() == '=')) {
      op = token.substr(0, 1);
      number = token.substr(1);
    }
    if (number.empty())
      return fail("bad range '" + expression + "': missing version after operator");
    ManifestVersion expected;
    if (!manifest_parse_version(number, &expected, true, &why))
      return fail("bad range '" + expression + "': " + why);
    const int cmp = manifest_compare_versions(actual, expected);
    const bool matches = op == ">=" ? cmp >= 0 :
                         op == ">" ? cmp > 0 :
                         op == "<=" ? cmp <= 0 :
                         op == "<" ? cmp < 0 :
                         op == "!=" ? cmp != 0 :
                         (op == "=" || op == "==") ? cmp == 0 : false;
    if (!matches)
      return fail("version/API " + version + " is outside '" + expression + "'");
  }
  if (!any)
    return fail("version range is empty");
  return true;
}

// Validate range syntax without requiring a particular actual version.
inline bool manifest_valid_version_range(const std::string& expression, std::string* error) {
  auto fail = [&](const std::string& message) {
    if (error != nullptr)
      *error = message;
    return false;
  };
  if (expression.empty())
    return fail("version range is empty");
  std::size_t chunk_start = 0;
  for (std::size_t i = 0; i <= expression.size(); ++i) {
    if (i != expression.size() && expression[i] != ',')
      continue;
    const std::string chunk =
        manifest_trim(std::string_view(expression).substr(chunk_start, i - chunk_start));
    if (chunk.empty())
      return fail("version range has an empty comparison");
    chunk_start = i + 1;
  }
  std::size_t start = 0;
  bool any = false;
  while (start < expression.size()) {
    while (start < expression.size() &&
           (std::isspace(static_cast<unsigned char>(expression[start])) || expression[start] == ','))
      ++start;
    if (start >= expression.size())
      break;
    std::size_t end = start;
    while (end < expression.size() &&
           !std::isspace(static_cast<unsigned char>(expression[end])) && expression[end] != ',')
      ++end;
    const std::string token = expression.substr(start, end - start);
    start = end;
    any = true;
    std::string number = token;
    if (token.rfind(">=", 0) == 0 || token.rfind("<=", 0) == 0 || token.rfind("==", 0) == 0 ||
        token.rfind("!=", 0) == 0)
      number = token.substr(2);
    else if (!token.empty() &&
             (token.front() == '>' || token.front() == '<' || token.front() == '='))
      number = token.substr(1);
    if (number.empty())
      return fail("bad range '" + expression + "': missing version after operator");
    ManifestVersion ignored;
    std::string why;
    if (!manifest_parse_version(number, &ignored, true, &why))
      return fail("bad range '" + expression + "': " + why);
  }
  if (!any)
    return fail("version range is empty");
  return true;
}

inline bool manifest_abi_version_normalize(const std::string& text, std::string* out,
                                           std::string* error) {
  ManifestVersion parsed;
  if (!manifest_parse_version(text, &parsed, true, error)) {
    // The ABI shorthand is strictly numeric major[.minor[.patch]].
    return false;
  }
  if (!parsed.prerelease.empty() || !parsed.build.empty()) {
    if (error != nullptr)
      *error = "ABI version must be numeric";
    return false;
  }
  *out = std::to_string(parsed.major) + "." + std::to_string(parsed.minor) + "." +
         std::to_string(parsed.patch);
  return true;
}

inline bool manifest_abi_version_in_range(const std::string& expression, const std::string& abi,
                                          std::string* error) {
  std::string normalized;
  std::string why;
  if (!manifest_abi_version_normalize(abi, &normalized, &why))
    return false;
  return manifest_version_in_range(expression, normalized, true, error);
}

struct VerifiedPackageMarker {
  int version = kVerifiedMarkerVersion;
  std::string id;
  std::string package_version;
  std::string archive_sha256;
  std::string engine_range;
  std::string signature;
};

inline bool manifest_valid_digest(const std::string& value) {
  return value.size() == 64 &&
         value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

inline std::string manifest_json_escape(const std::string& value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out = "\"";
  for (const unsigned char c : value) {
    switch (c) {
    case '"': out += "\\\""; break;
    case '\\': out += "\\\\"; break;
    case '\b': out += "\\b"; break;
    case '\f': out += "\\f"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default:
      if (c < 0x20) {
        out += "\\u00";
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0f]);
      } else {
        out.push_back(static_cast<char>(c));
      }
      break;
    }
  }
  out.push_back('"');
  return out;
}

inline bool manifest_format_marker(const VerifiedPackageMarker& marker, std::string* out) {
  if (marker.version != kVerifiedMarkerVersion || marker.id.empty() || marker.id.size() > 256 ||
      marker.package_version.empty() || !manifest_valid_digest(marker.archive_sha256) ||
      marker.engine_range.empty() || marker.engine_range.size() > 256 ||
      (marker.signature != "signed" && marker.signature != "unsigned"))
    return false;
  *out = "{";
  *out += "\"version\":" + std::to_string(marker.version) + ",";
  *out += "\"id\":" + manifest_json_escape(marker.id) + ",";
  *out += "\"package_version\":" + manifest_json_escape(marker.package_version) + ",";
  *out += "\"archive_sha256\":" + manifest_json_escape(marker.archive_sha256) + ",";
  *out += "\"engine_range\":" + manifest_json_escape(marker.engine_range) + ",";
  *out += "\"signature\":" + manifest_json_escape(marker.signature);
  *out += "}\n";
  return true;
}

namespace manifest_marker_detail {

inline void skip_space(std::string_view text, std::size_t* at) {
  while (*at < text.size() && std::isspace(static_cast<unsigned char>(text[*at])))
    ++*at;
}

inline bool parse_json_string(std::string_view text, std::size_t* at, std::string* out) {
  if (*at >= text.size() || text[*at] != '"')
    return false;
  ++*at;
  out->clear();
  while (*at < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[*at]);
    if (c == '"') {
      ++*at;
      return true;
    }
    if (c < 0x20)
      return false;
    if (c != '\\') {
      out->push_back(static_cast<char>(c));
      ++*at;
      continue;
    }
    ++*at;
    if (*at >= text.size())
      return false;
    const char escape = text[*at++];
    switch (escape) {
    case '"': out->push_back('"'); break;
    case '\\': out->push_back('\\'); break;
    case '/': out->push_back('/'); break;
    case 'b': out->push_back('\b'); break;
    case 'f': out->push_back('\f'); break;
    case 'n': out->push_back('\n'); break;
    case 'r': out->push_back('\r'); break;
    case 't': out->push_back('\t'); break;
    case 'u': {
      if (*at + 4 > text.size())
        return false;
      unsigned int value = 0;
      for (int i = 0; i < 4; ++i) {
        const char h = text[*at++];
        value <<= 4;
        if (h >= '0' && h <= '9')
          value |= static_cast<unsigned int>(h - '0');
        else if (h >= 'a' && h <= 'f')
          value |= static_cast<unsigned int>(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F')
          value |= static_cast<unsigned int>(h - 'A' + 10);
        else
          return false;
      }
      if (value < 0x20 || value >= 0x80)
        return false;
      out->push_back(static_cast<char>(value));
      break;
    }
    default:
      return false;
    }
  }
  return false;
}

} // namespace manifest_marker_detail

inline bool manifest_parse_marker(std::string_view text, VerifiedPackageMarker* out,
                                  std::string* error) {
  using namespace manifest_marker_detail;
  auto fail = [&](const std::string& message) {
    if (error != nullptr)
      *error = message;
    return false;
  };
  if (out == nullptr)
    return fail("missing marker destination");
  *out = VerifiedPackageMarker{};
  std::size_t at = 0;
  skip_space(text, &at);
  if (at >= text.size() || text[at] != '{')
    return fail("marker is not a JSON object");
  ++at;
  bool have_version = false, have_sig = false;
  std::vector<std::string> seen;
  while (true) {
    skip_space(text, &at);
    if (at < text.size() && text[at] == '}') {
      ++at;
      break;
    }
    std::string key;
    if (!parse_json_string(text, &at, &key))
      return fail("marker has an invalid key");
    if (std::find(seen.begin(), seen.end(), key) != seen.end())
      return fail("marker has a duplicate key");
    seen.push_back(key);
    skip_space(text, &at);
    if (at >= text.size() || text[at] != ':')
      return fail("marker is missing ':'");
    ++at;
    skip_space(text, &at);
    if (key == "version") {
      const std::size_t begin = at;
      while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])))
        ++at;
      if (begin == at)
        return fail("marker version must be an integer");
      uint64_t number = 0;
      if (!manifest_parse_u64(text.substr(begin, at - begin), &number) ||
          number != static_cast<uint64_t>(kVerifiedMarkerVersion))
        return fail("unsupported marker version");
      out->version = kVerifiedMarkerVersion;
      have_version = true;
    } else {
      std::string value;
      if (!parse_json_string(text, &at, &value))
        return fail("marker field '" + key + "' must be a string");
      if (key == "id")
        out->id = std::move(value);
      else if (key == "package_version")
        out->package_version = std::move(value);
      else if (key == "archive_sha256")
        out->archive_sha256 = std::move(value);
      else if (key == "engine_range")
        out->engine_range = std::move(value);
      else if (key == "signature") {
        out->signature = std::move(value);
        have_sig = true;
      } else {
        return fail("marker has an unknown field '" + key + "'");
      }
    }
    skip_space(text, &at);
    if (at < text.size() && text[at] == ',') {
      ++at;
      continue;
    }
    if (at < text.size() && text[at] == '}') {
      ++at;
      break;
    }
    return fail("marker has a malformed object");
  }
  skip_space(text, &at);
  if (at != text.size())
    return fail("marker has trailing data");
  if (!have_version || !have_sig || seen.size() != 6)
    return fail("marker is missing required fields");
  ManifestVersion parsed;
  std::string why;
  if (out->id.empty() || out->id.size() > 256 ||
      out->id.find_first_of("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10\x11"
                            "\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d\x1e\x1f") !=
          std::string::npos)
    return fail("marker has an invalid package id");
  if (!manifest_parse_version(out->package_version, &parsed, false, &why))
    return fail("marker has an invalid package version: " + why);
  if (!manifest_valid_digest(out->archive_sha256))
    return fail("marker has an invalid archive digest");
  if (out->engine_range.empty() || out->engine_range.size() > 256)
    return fail("marker has an invalid engine range");
  if (!manifest_valid_version_range(out->engine_range, &why))
    return fail("marker has an invalid engine range: " + why);
  if (out->signature != "signed" && out->signature != "unsigned")
    return fail("marker has an invalid signature state");
  return true;
}

} // namespace mc::modapi
