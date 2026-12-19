// SPDX-License-Identifier: GPL-3.0-or-later
//
// A session content pack (docs/PHASE12.md): a manifest plus a content-addressed
// asset store. The manifest names assets by id and SHA-256 only, so nothing the
// manifest says ever becomes a filesystem path: the file an id resolves to is
// always `<root>/assets/<sha256>`, and the hash has to be 64 hex characters
// before it is opened.
//
// Loading verifies every asset against its declared hash and size. A pack that
// does not verify is refused whole; the server then serves no content rather
// than serving bytes it cannot vouch for.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mc::content {

inline constexpr int kContentManifestVersion = 1;
inline constexpr std::size_t kMaxContentAssets = 1024;
inline constexpr std::uint64_t kMaxContentAssetBytes = 64ull * 1024 * 1024;
inline constexpr std::uint64_t kMaxContentPackBytes = 512ull * 1024 * 1024;

struct ContentAsset {
  std::string id;     // content name, e.g. "models/stone.json"
  std::string sha256; // lowercase hex; also the file name in the store
  std::uint64_t size = 0;
};

struct ContentPackReport {
  bool ready = false;
  std::string status; // "ready" or "refused"
  std::string reason; // why it was refused (empty when ready)
  std::string name;
  int version = 0;
  std::size_t asset_count = 0;
  std::uint64_t total_bytes = 0;
};

class ContentPack {
public:
  // Reads `<dir>/content.json`, then verifies every referenced file.
  bool load(const std::filesystem::path& dir, ContentPackReport* report);

  bool ready() const {
    return ready_;
  }
  const std::string& name() const {
    return name_;
  }
  int version() const {
    return version_;
  }
  std::size_t asset_count() const {
    return assets_.size();
  }
  std::uint64_t total_bytes() const {
    return total_bytes_;
  }
  const std::vector<ContentAsset>& assets() const {
    return assets_;
  }

  // Lookup by the hash a client asked for. Only hashes in the verified manifest
  // resolve: the store is not a general file server.
  const ContentAsset* asset_by_hash(std::string_view hash) const;

  // The manifest as the client receives it: ids, hashes and sizes, sorted by
  // id, with no filesystem path and no server-local detail in it.
  const std::string& manifest_json() const {
    return manifest_json_;
  }

  // Reads a verified asset's bytes. The hash is re-checked on every read, so a
  // file swapped under a running server is refused rather than served.
  bool read_asset(const ContentAsset& asset, std::vector<std::uint8_t>* out,
                  std::string* error) const;

private:
  bool ready_ = false;
  std::string name_;
  int version_ = 0;
  std::uint64_t total_bytes_ = 0;
  std::filesystem::path root_;
  std::vector<ContentAsset> assets_;
  std::string manifest_json_;
};

} // namespace mc::content
