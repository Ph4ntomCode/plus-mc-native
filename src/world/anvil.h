// SPDX-License-Identifier: GPL-3.0-or-later
//
// Anvil region reader for 26.2 worlds (src/world/anvil.h is the loader the
// server uses to serve real chunks; see docs/PHASE2.md milestone A).
//
// Layout ground truth (verified against a live 26.2 world and the committed
// fixture, docs/PHASE2.md):
//   world layout: 26.2 stores each dimension under
//     <world>/dimensions/<namespace>/<path>/  with region/ (and poi/,
//     entities/) subfolders; level.dat (gzip NBT) sits at the world root.
//   region file (.mca): 4 KiB header = 1024 x u32 location
//     (sector_offset << 8 | sector_count; 0 = absent) + 1024 x u32 timestamps,
//     then 4 KiB sectors. A chunk record is [u32 length][u8 compression][NBT]
//     where compression is 1 = gzip, 2 = zlib, 3 = none (26.2 writes zlib).
//   chunk NBT: root { DataVersion, xPos/zPos, sections[24], Heightmaps,
//     ... } parsed by world/chunk.h parse_chunk_nbt().
//
// Loads are thread-safe: region files and parsed chunks are cached behind one
// mutex (interim single-machine design; the async phase owns the world store).
// Each load returns a copy of the parsed Chunk so callers never share mutable
// state — milestone A is read-only streaming; place/break (milestone C) makes
// the store the owner of chunk state.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "world/chunk.h"
#include "world/world_interface.h"

namespace mc::world {

// Overworld dimension geometry (26.2 ground truth, docs/PHASE2.md).
constexpr int kOverworldMinSectionY = -4;  // min_y -64
constexpr int kOverworldSectionCount = 24; // 384 blocks

// Reads one dimension's region folder. Region files are opened lazily (by
// region coordinate) and parsed chunks are cached; absent files or chunks
// yield std::nullopt from load_chunk, which callers treat as "not generated"
// (the server sends its void fallback for those).
class AnvilWorld : public WorldInterface {
public:
  // Resolves the overworld region folder of a world directory: prefers the
  // modern 26.2 layout <world>/dimensions/minecraft/overworld/region, and
  // falls back to <world>/region for legacy flat-layout worlds. Returns
  // nullptr when `world_dir` itself does not exist (a missing region folder
  // is fine — the world may simply have no generated chunks yet).
  static std::shared_ptr<AnvilWorld> open_world(const std::filesystem::path& world_dir,
                                                int min_section_y = kOverworldMinSectionY,
                                                int section_count = kOverworldSectionCount);

  // Opens an explicit region folder (fixture tests point at
  // tests/fixtures/ directly). Returns nullptr when `region_dir` is missing.
  static std::shared_ptr<AnvilWorld> open_region_dir(const std::filesystem::path& region_dir,
                                                     int min_section_y = kOverworldMinSectionY,
                                                     int section_count = kOverworldSectionCount);

  // Loads chunk (cx, cz), parsing it from its region file on a miss. Returns
  // nullopt when the chunk does not exist on disk or its NBT is malformed.
  // Thread-safe; cached state lives behind the shared Impl so const worlds
  // (shared across connections) still load.
  std::optional<Chunk> load_chunk(int cx, int cz) const override;

  // Mutable access to a loaded chunk (for block mutation).  Returns nullopt
  // when the chunk is absent.  The returned reference is valid until the
  // next load/modify on any thread (callers must serialize mutation +
  // re-encode). Prefer set_block_state for cross-thread safety.
  std::optional<std::reference_wrapper<Chunk>> modify_chunk(int cx, int cz) override;
  bool set_block_state(int cx, int cz, int x, int y, int z,
                       const BlockStateKey& key) override;

  // Reads the world's spawn point from <world>/level.dat (gzip NBT root
  // SpawnX/SpawnY/SpawnZ) when this world was opened via open_world and the
  // file exists; returns nullopt otherwise.
  std::optional<std::tuple<double, double, double>> world_spawn() const;

  bool valid() const { return valid_; }
  const std::filesystem::path& region_dir() const { return region_dir_; }
  int min_section_y() const override { return min_section_y_; }
  int section_count() const override { return section_count_; }



  // Parses one region record payload (raw NBT bytes) into a Chunk. Exposed
  // for tests. Returns nullopt on any shape error.
  static std::optional<Chunk> parse_chunk_record(const uint8_t* nbt, size_t len,
                                                 int min_section_y, int section_count);

private:
  AnvilWorld(std::filesystem::path region_dir, int min_section_y, int section_count);
  struct Impl;
  std::shared_ptr<Impl> impl_;
  bool valid_ = false;
  std::filesystem::path region_dir_;
  int min_section_y_ = 0;
  int section_count_ = 0;
};

} // namespace mc::world
