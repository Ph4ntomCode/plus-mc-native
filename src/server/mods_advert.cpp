// SPDX-License-Identifier: GPL-3.0-or-later

#include "server/mods_advert.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <set>

#include "json.hpp"

namespace mc::server::mods {
namespace {

using pj::J;

// Ids, versions and the URL are operator/author strings, so they are escaped
// rather than trusted: a pack named with a quote must still produce valid JSON.
std::string quoted(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(c) < 0x20) {
        static const char* kHex = "0123456789abcdef";
        const unsigned char u = static_cast<unsigned char>(c);
        out += "\\u00";
        out += kHex[u >> 4];
        out += kHex[u & 0x0F];
      } else {
        out += c;
      }
    }
  }
  out += '"';
  return out;
}

const J* member(const J& object, const char* key) {
  for (const auto& [name, value] : object.object_items())
    if (name == key)
      return &value;
  return nullptr;
}

} // namespace

bool is_publishable_url(std::string_view url) {
  if (url.empty() || url.size() > 2048)
    return false;
  if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0)
    return false;
  const std::size_t after_scheme = url.compare(0, 7, "http://") == 0 ? 7 : 8;
  if (url.size() <= after_scheme)
    return false;
  for (const char c : url) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u <= 0x20 || u == 0x7F || c == '"' || c == '\\' || c == '\'' || c == '<' || c == '>')
      return false;
  }
  // No userinfo: `https://user:pass@host/…` in a manifest would leak a
  // credential to every client that reads it.
  const std::size_t authority_end = url.find_first_of("/?#", after_scheme);
  const std::string_view authority = url.substr(
      after_scheme, authority_end == std::string_view::npos ? std::string_view::npos
                                                            : authority_end - after_scheme);
  if (authority.find('@') != std::string_view::npos)
    return false;
  return !authority.empty();
}

std::string manifest_json(const Advert& advert) {
  std::vector<const Pack*> packs;
  packs.reserve(advert.packs.size());
  for (const auto& pack : advert.packs)
    packs.push_back(&pack);
  std::sort(packs.begin(), packs.end(), [](const Pack* a, const Pack* b) { return a->id < b->id; });

  std::string json = "{\"version\":1,\"delivery\":\"client-v1\",\"channel\":";
  json += quoted(kChannel);
  json += ",\"url\":";
  json += quoted(advert.url);
  json += ",\"required\":";
  json += advert.required ? "true" : "false";
  json += ",\"packs\":[";
  for (std::size_t i = 0; i < packs.size(); ++i) {
    const Pack& pack = *packs[i];
    if (i != 0)
      json += ',';
    json += "{\"id\":";
    json += quoted(pack.id);
    json += ",\"version\":";
    json += quoted(pack.version);
    json += ",\"sha256\":";
    json += quoted(pack.archive_sha256);
    json += ",\"size\":" + std::to_string(pack.archive_bytes);
    json += ",\"host\":";
    json += quoted(pack.host);
    json += ",\"engine\":";
    json += quoted(pack.engine);
    json += ",\"api\":";
    json += quoted(pack.api);
    json += ",\"signature\":";
    json += quoted(pack.signature);
    json += '}';
  }
  json += "]}";
  return json;
}

bool parse_answer(std::string_view data, const std::vector<std::string>& expected_sha256,
                  bool* accepted, std::string* reason) {
  *accepted = false;
  reason->clear();
  if (data.size() > kMaxAnswerBytes) {
    *reason = "the launcher's answer is oversized";
    return false;
  }
  J doc;
  try {
    doc = J::parse(std::string(data));
  } catch (const std::exception&) {
    *reason = "the launcher's answer is not JSON";
    return false;
  }
  if (!doc.is_object()) {
    *reason = "the launcher's answer is not a JSON object";
    return false;
  }
  const J* accept = member(doc, "accept");
  if (accept == nullptr || accept->type() != J::Type::Bool) {
    *reason = "the launcher's answer has no boolean 'accept'";
    return false;
  }
  if (!accept->as_bool()) {
    *reason = "the launcher declined the pack";
    return true; // understood: a refusal
  }

  // An accept must name every advertised archive by hash. A launcher that says
  // yes to a different pack has been confused (or tampered with), and the
  // server will not treat that as consent to the one it is actually running.
  std::set<std::string> acknowledged;
  const J* hashes = member(doc, "sha256");
  if (hashes == nullptr || !hashes->is_array()) {
    *reason = "the launcher acknowledged a different pack";
    return true;
  }
  // Require an exact acknowledgement: accepting a superset would let a
  // launcher claim it installed an unrelated archive alongside the one the
  // server actually verified. Reject non-string and duplicate entries too,
  // rather than silently normalizing a malformed answer.
  for (const J& hash : hashes->array_items()) {
    if (hash.type() != J::Type::String || !acknowledged.insert(hash.as_string()).second) {
      *reason = "the launcher acknowledged a different pack";
      return true;
    }
  }
  const std::set<std::string> expected(expected_sha256.begin(), expected_sha256.end());
  if (acknowledged != expected) {
    *reason = "the launcher acknowledged a different pack";
    return true;
  }
  *accepted = true;
  return true;
}

} // namespace mc::server::mods
