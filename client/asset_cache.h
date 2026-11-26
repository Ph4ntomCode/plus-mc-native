// SPDX-License-Identifier: GPL-3.0-or-later
//
// The prepared asset cache (Phase 14B, `docs/NATIVE-CLIENT.md` §3, §14B).
//
// The client never parses the vanilla jar at startup. A preparation step reads
// the player's own Minecraft copy **once** and writes a versioned, hash-indexed
// cache under the user's own directory; the renderer then reads only that cache.
// Nothing from Mojang is copied into this repository or shipped with it: the
// cache is derived, local, and git-ignored.
//
// Layout:
//
//   <root>/<version>/cache.json                     the manifest
//   <root>/<version>/assets/minecraft/textures/...  the jar's own assets/**
//   <root>/<version>/assets/minecraft/texts/...     language, splashes, credits
//   <root>/<version>/assets/minecraft/models/...    block/item models
//
// `cache.json` names every file with its size and its SHA-1, the same digest
// the game's asset index uses, so a half-written or edited cache is detected
// rather than drawn (`docs/VANILLA_CLIENT_UI.md` §6: the menu draws the player's
// own textures when the prepared cache exists and refuses to draw otherwise).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mc::client {

struct AssetCacheFile {
  // Cache-relative, always under `assets/`: "assets/minecraft/textures/...".
  std::string path;
  std::uint64_t size = 0;
  // Lower-case hex, 40 characters.
  std::string sha1;
};

struct AssetCacheManifest {
  int format = 0;
  std::string version;
  std::string asset_index;
  std::string source_jar;
  std::string source_store;
  std::string generated_at;
  std::vector<AssetCacheFile> files;
};

struct PrepareAssetsOptions {
  // A Minecraft game directory or client jar. Empty looks in the usual places
  // (PLUSMC_MINECRAFT_DIR, Dawn's cache, the official launcher).
  std::string minecraft_dir;
  // The cache root to write under; the version gets its own directory below it
  // (`<root>/<version>`). Empty means `default_asset_cache_root()`.
  std::string cache_dir;
  // Only needed when a jar carries no version.json of its own.
  std::string version;
};

struct PrepareAssetsSummary {
  bool ok = false;
  std::string error;
  std::string cache_dir;
  std::string version;
  std::string asset_index;
  std::string source_jar;
  // The game's `assets/` directory the panorama faces came from.
  std::string source_store;
  std::int64_t files = 0;
  std::uint64_t bytes = 0;
  // What was skipped or missing without stopping the cache: a jar entry naming a
  // path outside the tree, a store object the index lists but the store lacks.
  std::vector<std::string> warnings;
};

// `<user data>/plusMC/assets`, or `PLUSMC_ASSET_CACHE` when set.
std::string default_asset_cache_root();

// One cache per client version: `<root>/<version>`.
std::string asset_cache_dir_for(const std::string& root, const std::string& version);

// A directory under `root` that holds a readable `cache.json`; `version` wins
// when it is present, otherwise the newest cache is used. Empty when there is
// none.
std::string find_asset_cache(const std::string& root, const std::string& version);

// Builds the cache from the player's client jar and, for the title screen's
// panorama faces (which 26.3 does not ship inside the jar), the game's asset
// store. Writes into `<dir>.new` and renames it into place, so an interrupted
// run never leaves a half-built cache that looks complete.
bool prepare_asset_cache(const PrepareAssetsOptions& options, PrepareAssetsSummary* summary);

bool read_asset_cache(const std::string& cache_dir, AssetCacheManifest* manifest,
                      std::string* error);

const AssetCacheFile* find_asset_cache_file(const AssetCacheManifest& manifest,
                                            const std::string& path);

// True when `<cache_dir>/<entry.path>` is still that entry's bytes: same size,
// same SHA-1. `error` names the file and both digests when it is not.
bool verify_asset_cache_file(const std::string& cache_dir, const AssetCacheFile& entry,
                             std::string* error);

// The game directory `where` names, resolved the way preparation resolves it.
std::string resolve_install_root(const std::string& where);

// The player's own "Panorama Scroll Speed" from `<install>/options.txt`, 0..1.
// Settings are not cache content — they are the player's file and are read where
// they live — so this is 1.0 when there is no install.
float install_panorama_speed(const std::string& install_root);

} // namespace mc::client
