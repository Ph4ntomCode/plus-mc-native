// SPDX-License-Identifier: GPL-3.0-or-later
//
// The join-time mod advertisement (docs/MOD_DISTRIBUTION.md, 13B server half).
//
// A server that has verified `.pmcmod` packages and a download URL to publish
// answers the login-plugin channel `plusmc:mods/v1` with a small session
// manifest: what the pack is, its archive SHA-256 and size, the host target it
// was verified for, and where to download it. The launcher verifies the
// download against that hash and the archive's own signature — the manifest
// never carries code, and nothing in it is trust-bearing on its own.
//
// A stock client answers the channel unsuccessfully (vanilla replies
// `success=false` to a channel it does not know), which is exactly the
// "no launcher here" signal: an optional pack lets that client join in vanilla
// fallback, a required one gets a clear disconnect message.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mc::server::mods {

inline constexpr const char* kChannel = "plusmc:mods/v1";
// A manifest larger than this is not "small": it would mean hundreds of packs
// were published from one directory, and the login packet is not the place.
inline constexpr std::size_t kMaxManifestBytes = 16 * 1024;
// The launcher's answer is a bool and a list of hashes; anything this big is a
// client bug or an attack, and is refused instead of parsed.
inline constexpr std::size_t kMaxAnswerBytes = 4 * 1024;

// One verified package, as advertised. Everything here came out of
// `mc::modapi::verify_package` on this machine, so the host/engine/api fields
// describe what is actually loaded, not what the author hoped for.
struct Pack {
  std::string id;
  std::string version;
  // Digest and size of the canonical .pmcpack client export.
  std::string archive_sha256;
  std::uint64_t archive_bytes = 0;
  std::string host;
  std::string engine;
  std::string api;
  std::string signature;
};

struct Advert {
  // Where the launcher fetches the archive. Absolute http(s); the server never
  // serves it itself, so there is no path here for a client to influence.
  std::string url;
  // A required pack makes a client without a launcher unwelcome.
  bool required = false;
  std::vector<Pack> packs;
};

// The canonical JSON the channel carries. Deterministic for a given pack set
// (sorted by id), so two boots with the same packages produce the same bytes.
std::string manifest_json(const Advert& advert);

// The launcher's answer: `{"accept":true,"sha256":["<hash>", ...]}`.
//
// Returns false when the answer cannot be trusted as an acknowledgement at all
// (it does not parse, is not an object, or has no boolean `accept`); `reason`
// says why. `accepted` is then false as well. An answer that parses but names
// a different archive than the manifest advertised is a refusal, not an accept.
// `expected_sha256` is the archive hash of every advertised pack.
bool parse_answer(std::string_view data, const std::vector<std::string>& expected_sha256,
                  bool* accepted, std::string* reason);

// True when `url` is an absolute http:// or https:// URL with no userinfo, no
// control character, no space, quote or backslash — the only thing that keeps
// the manifest's one operator-supplied string safe to embed and safe to fetch.
bool is_publishable_url(std::string_view url);

} // namespace mc::server::mods
