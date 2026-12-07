// SPDX-License-Identifier: GPL-3.0-or-later

#include "window.h"

#include "assets.h"
#include "atlas.h"
#include "chunk_data.h"
#include "chunk_mesh.h"
#include "chunk_store.h"
#include "headless_client.h"
#include "container_screen.h"
#include "hotbar.h"
#include "inventory.h"
#include "menu.h"
#include "picking.h"
#include "player.h"
#include "raster.h"
#include "world/item.h"
#include "world/registry.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#if defined(PLUSMC_HAVE_SDL3)
#include <SDL3/SDL.h>
#endif

namespace mc::client {
namespace {

#if defined(PLUSMC_HAVE_SDL3)

struct Rgb {
  std::uint8_t r = 0, g = 0, b = 0;
};

Rgb lerp(Rgb a, Rgb b, float t) {
  const auto mix = [t](std::uint8_t x, std::uint8_t y) {
    return static_cast<std::uint8_t>(std::lround(x + (y - x) * t));
  };
  return Rgb{mix(a.r, b.r), mix(a.g, b.g), mix(a.b, b.b)};
}

// The atlas's mip chain as textures, plus the tiles the ground plane uses. One
// texture per level, so a row of the ground can sample the level its size needs
// instead of minifying the full-resolution atlas in the sampler.
struct SceneTextures {
  SDL_Texture* mips[5] = {};
  int levels = 0;
  int ground[5] = {};
  int ground_count = 0;
  // The atlas grid and each level's own size (the grid grows with the cache).
  int columns = BlockAtlas::kColumns;
  int width[5] = {};
  int height[5] = {};
};

// A block state id as its registry name, or an empty string when the id is out
// of the table (a state a newer server sent that this build does not know).
std::string block_name_of(int state_id) {
  const auto state = mc::world::block_state_by_id(state_id);
  return state ? std::string(state->name) : std::string();
}

// Vanilla's crosshair: a nine-pixel plus, drawn in the inverse of the pixel it
// covers so it stays readable against any block. Only a window draws it — a
// smoke run's PPM is the world exactly as the rasteriser made it, which is what
// the tests compare.
// A billboard's colour by entity type: a placeholder palette, deliberately not a
// mob skin. Distinct per type so two kinds in one frame stay apart, and stable so
// a test can count the pixels a given entity owns.
std::uint32_t billboard_colour(int type) {
  static constexpr std::uint32_t kColours[] = {
      0xE0B189, 0xC8554B, 0x6FA85A, 0x7F9ED6, 0xD9C15A, 0xA97FC4, 0x5FC0C4, 0xB0B0B0,
  };
  const std::size_t count = sizeof(kColours) / sizeof(kColours[0]);
  const std::size_t index = static_cast<std::size_t>(type < 0 ? 0 : type) % count;
  return kColours[index];
}

void draw_crosshair(std::uint32_t* pixels, int width, int height) {
  if (pixels == nullptr || width < 9 || height < 9)
    return;
  const int cx = width / 2;
  const int cy = height / 2;
  const auto invert = [&](int x, int y) {
    pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
           static_cast<std::size_t>(x)] ^= 0x00FFFFFFu;
  };
  for (int d = -4; d <= 4; ++d) {
    invert(cx + d, cy);
    invert(cx, cy + d);
  }
}

SDL_Texture* make_block_texture(SDL_Renderer* renderer, const Image& image) {
  if (!image.valid())
    return nullptr;
  SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                           SDL_TEXTUREACCESS_STATIC, image.width, image.height);
  if (texture == nullptr)
    return nullptr;
  SDL_UpdateTexture(texture, nullptr, image.rgba.data(), image.width * 4);
  // Block textures are tiles in a grid: nearest at 1:1, nearest when minified to
  // a mip, and no blending (an opaque ground over the sky).
  SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
  return texture;
}

bool create_scene_textures(SDL_Renderer* renderer, const BlockAtlas& atlas,
                           SceneTextures* out) {
  out->mips[0] = make_block_texture(renderer, atlas.image);
  if (out->mips[0] == nullptr)
    return false;
  out->levels = 1;
  out->columns = atlas.columns;
  out->width[0] = atlas.image.width;
  out->height[0] = atlas.image.height;
  for (std::size_t i = 0; i < atlas.mips.size() && out->levels < 5; ++i) {
    out->width[out->levels] = atlas.mips[i].width;
    out->height[out->levels] = atlas.mips[i].height;
    out->mips[out->levels++] = make_block_texture(renderer, atlas.mips[i]);
  }
  // The ground is grass over dirt with stone and sand showing through, the four
  // faces a flat plane of the game's blocks would show; when the cache does not
  // have one of them the grid's first tiles stand in.
  for (const char* name : {"grass_block_top", "dirt", "stone", "sand", "gravel"}) {
    const int index = atlas.index_of(std::string("block/") + name);
    if (index >= 0 && out->ground_count < 5)
      out->ground[out->ground_count++] = index;
  }
  for (std::size_t i = 0; i < atlas.tiles.size() && out->ground_count < 5; ++i) {
    bool already = false;
    for (int j = 0; j < out->ground_count; ++j)
      already = already || out->ground[j] == static_cast<int>(i);
    if (!already)
      out->ground[out->ground_count++] = static_cast<int>(i);
  }
  return out->levels > 0 && out->ground_count > 0;
}

void destroy_scene_textures(SceneTextures* textures) {
  for (SDL_Texture*& texture : textures->mips) {
    if (texture != nullptr)
      SDL_DestroyTexture(texture);
    texture = nullptr;
  }
  textures->levels = 0;
  textures->ground_count = 0;
}

// One deterministic placeholder frame: a sky gradient from zenith to horizon,
// a sun, and a ground plane of the game's own block textures, drawn from the
// prepared cache. Rows get taller toward the viewer, and each row samples the
// mip whose tile is closest to the size it is drawn at, so the far ground does
// not shimmer. Nothing here reads the clock, so two runs produce identical
// pixels.
void draw_scene(SDL_Renderer* renderer, int width, int height, const SceneTextures* textures) {
  const Rgb zenith{0x38, 0x62, 0xC4};
  const Rgb horizon{0xC6, 0xDC, 0xF2};
  const int horizon_y = static_cast<int>(height * 0.62);
  for (int y = 0; y < horizon_y; ++y) {
    const float t = horizon_y <= 1 ? 0.0f : static_cast<float>(y) / (horizon_y - 1);
    const Rgb colour = lerp(zenith, horizon, t);
    SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
    SDL_RenderLine(renderer, 0.0f, static_cast<float>(y), static_cast<float>(width),
                   static_cast<float>(y));
  }

  // Sun: a filled circle in the upper left third.
  const float sun_x = width * 0.24f;
  const float sun_y = height * 0.2f;
  const float sun_r = height * 0.075f;
  SDL_SetRenderDrawColor(renderer, 0xFF, 0xF3, 0xC4, 0xFF);
  for (int y = static_cast<int>(sun_y - sun_r); y <= static_cast<int>(sun_y + sun_r); ++y) {
    const float dy = y - sun_y;
    const float span = std::sqrt(std::max(0.0f, sun_r * sun_r - dy * dy));
    if (span <= 0.0f)
      continue;
    SDL_RenderLine(renderer, sun_x - span, static_cast<float>(y), sun_x + span,
                   static_cast<float>(y));
  }

  if (textures != nullptr && textures->levels > 0 && textures->ground_count > 0) {
    // Ground: rows of the game's block textures. The row height grows toward the
    // viewer, which gives the plane its perspective; the mip is chosen so a tile
    // is drawn at roughly one texel per pixel or less in either direction.
    int row = 0;
    for (int y = horizon_y; y < height; ++row) {
      // 4 px at the horizon, growing toward the viewer; three mip levels are
      // sampled across that range, the fourth is there for the chunk mesher.
      const int cell = std::clamp(4 + 4 * row, 4, 96);
      const float depth = static_cast<float>(y - horizon_y) / std::max(1, height - horizon_y);
      const std::uint8_t shade =
          static_cast<std::uint8_t>(std::lround(255.0f - 96.0f * std::min(1.0f, depth * 1.6f)));
      // Only at the finest levels does a 16-texel tile cover the cell; beyond
      // that the tile is minified into the mip whose texels are the right size.
      int level = 0;
      while (level + 1 < textures->levels && (BlockAtlas::kTileSize >> (level + 1)) >= cell)
        ++level;
      const int tile_px = std::max(1, BlockAtlas::kTileSize >> level);
      SDL_Texture* texture = textures->mips[level];
      SDL_SetTextureColorMod(texture, shade, shade, shade);
      for (int x = 0; x < width; x += cell) {
        const int index = textures->ground[((x / cell) + row) % textures->ground_count];
        const SDL_FRect source{
            static_cast<float>((index % textures->columns) * tile_px),
            static_cast<float>((index / textures->columns) * tile_px),
            static_cast<float>(tile_px), static_cast<float>(tile_px)};
        const SDL_FRect destination{static_cast<float>(x), static_cast<float>(y),
                                    static_cast<float>(cell), static_cast<float>(cell)};
        SDL_RenderTexture(renderer, texture, &source, &destination);
      }
      SDL_SetTextureColorMod(texture, 0xFF, 0xFF, 0xFF);
      y += cell;
    }
  } else {
    // No cache: the flat checker this scene has always drawn.
    const int cell = std::max(8, height / 24);
    const Rgb near_light{0x6A, 0xA8, 0x4F};
    const Rgb near_dark{0x57, 0x8C, 0x40};
    for (int y = horizon_y; y < height; y += cell) {
      const float depth = static_cast<float>(y - horizon_y) / std::max(1, height - horizon_y);
      for (int x = 0; x < width; x += cell) {
        const bool light = ((x / cell) + (y / cell)) % 2 == 0;
        const Rgb base = light ? near_light : near_dark;
        const Rgb faded = lerp(Rgb{0x8F, 0xB0, 0xA6}, base, std::min(1.0f, depth * 1.6f));
        SDL_SetRenderDrawColor(renderer, faded.r, faded.g, faded.b, 0xFF);
        const SDL_FRect rect{static_cast<float>(x), static_cast<float>(y),
                             static_cast<float>(cell), static_cast<float>(cell)};
        SDL_RenderFillRect(renderer, &rect);
      }
    }
  }

  // A HUD bar, so the frame has a second flat region a test can identify.
  SDL_SetRenderDrawColor(renderer, 0x1E, 0x1E, 0x24, 0xFF);
  const SDL_FRect bar{0.0f, static_cast<float>(height) - height / 12.0f,
                      static_cast<float>(width), height / 12.0f};
  SDL_RenderFillRect(renderer, &bar);
}

// The atlas on its own, one texel per pixel, so its pixels can be compared with
// the cache's textures exactly. A frame larger than the atlas is black around it.
void draw_atlas_smoke(SDL_Renderer* renderer, int width, int height,
                      const SceneTextures* textures, int mip) {
  SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0xFF);
  const SDL_FRect all{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)};
  SDL_RenderFillRect(renderer, &all);
  if (textures == nullptr || textures->levels == 0)
    return;
  const int level = std::min(mip, textures->levels - 1);
  SDL_Texture* texture = textures->mips[level];
  SDL_SetTextureColorMod(texture, 0xFF, 0xFF, 0xFF);
  const SDL_FRect destination{0.0f, 0.0f,
                              static_cast<float>(std::min(width, textures->width[level])),
                              static_cast<float>(std::min(height, textures->height[level]))};
  SDL_RenderTexture(renderer, texture, nullptr, &destination);
}

// The one P6 writer: the ARGB8888 surface and the frame buffers a smoke run
// keeps are the same pixels, so only the row pitch differs between them.
bool write_ppm(const std::uint32_t* pixels, std::size_t pitch_bytes, int width,
               int height, const std::string& path, int* distinct, std::string* error) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    *error = "cannot write " + path;
    return false;
  }
  out << "P6\n" << width << " " << height << "\n255\n";
  std::set<std::uint32_t> colours;
  for (int y = 0; y < height; ++y) {
    const auto* row = reinterpret_cast<const std::uint32_t*>(
        reinterpret_cast<const std::uint8_t*>(pixels) + static_cast<std::size_t>(y) * pitch_bytes);
    for (int x = 0; x < width; ++x) {
      const std::uint32_t argb = row[x];
      const char rgb[3] = {static_cast<char>((argb >> 16) & 0xFF),
                           static_cast<char>((argb >> 8) & 0xFF),
                           static_cast<char>(argb & 0xFF)};
      out.write(rgb, 3);
      colours.insert(argb & 0xFFFFFF);
    }
  }
  if (!out) {
    *error = "write failed for " + path;
    return false;
  }
  *distinct = static_cast<int>(colours.size());
  return true;
}

#endif // PLUSMC_HAVE_SDL3

// The player's speed. The reconcile smoke records it around a snap, which must
// leave none of the velocity the client carried into the correction.
double speed_of(const PlayerState& player) {
  return std::sqrt(player.vx * player.vx + player.vy * player.vy +
                   player.vz * player.vz);
}

// Snapshot the held set into a summary count and its type ids: one pass, one
// order (the store's, by id), so the two fields can never disagree.
void record_held(const EntityStore& store, int* held, std::vector<int>* types) {
  const std::vector<Entity> entities = store.ordered();
  *held = static_cast<int>(entities.size());
  types->clear();
  for (const Entity& entity : entities)
    types->push_back(entity.type);
}

} // namespace

int run_window(const WindowOptions& options, WindowSummary* summary) {
  WindowSummary out;
  out.width = options.width;
  out.height = options.height;
  out.screenshot = options.screenshot;
  const auto fail = [&](std::string text) {
    out.ok = false;
    out.error = std::move(text);
    *summary = std::move(out);
    return 1;
  };

  if (options.width < 64 || options.height < 64 || options.width > 7680 ||
      options.height > 4320)
    return fail("window size must be 64..7680 by 64..4320");
#if !defined(PLUSMC_HAVE_SDL3)
  return fail(
      "this build has no SDL3 (configure with -DPLUSMC_CLIENT_WINDOW=ON and the vendored "
      "third_party/SDL3)");
#else
  if (!SDL_Init(SDL_INIT_VIDEO))
    return fail(std::string("SDL_Init failed: ") + SDL_GetError());
  const char* driver = SDL_GetCurrentVideoDriver();
  out.video_driver = driver != nullptr ? driver : "unknown";

  SDL_Surface* surface =
      SDL_CreateSurface(options.width, options.height, SDL_PIXELFORMAT_ARGB8888);
  if (surface == nullptr) {
    SDL_Quit();
    return fail(std::string("cannot create the frame surface: ") + SDL_GetError());
  }
  SDL_Renderer* renderer = SDL_CreateSoftwareRenderer(surface);
  if (renderer == nullptr) {
    SDL_DestroySurface(surface);
    SDL_Quit();
    return fail(std::string("cannot create the software renderer: ") + SDL_GetError());
  }

  // The title screen's art comes from the prepared asset cache, which the loader
  // builds from the player's own install on first use. There is no generated
  // stand-in: a menu run without those textures fails instead of drawing art
  // that is not the player's.
  const bool draws_menu = !options.scene && !options.atlas_smoke && !options.world;
  MenuAssets assets;
  load_menu_assets(options.minecraft_dir, options.cache_root, &assets);
  out.vanilla_assets = assets.vanilla;
  out.panorama_speed = assets.panorama_speed;
  out.assets = assets.vanilla ? assets.source : assets.error;
  if (out.assets.empty())
    out.assets = "no vanilla textures found";
  MenuResources resources;
  if (draws_menu) {
    if (!assets.vanilla) {
      const std::string reason = assets.error.empty() ? out.assets : assets.error;
      SDL_DestroyRenderer(renderer);
      SDL_DestroySurface(surface);
      SDL_Quit();
      return fail(reason);
    }
    std::string resource_error;
    if (!create_menu_resources(renderer, assets, options.width, options.height, &resources,
                               &resource_error)) {
      SDL_DestroyRenderer(renderer);
      SDL_DestroySurface(surface);
      SDL_Quit();
      return fail(resource_error);
    }
  }

  // The block atlas comes from the same prepared cache — the jar is never read
  // here. Without a cache (or with one that no longer matches its digests) the
  // scene keeps its flat checker ground.
  //
  // It is built only when a frame draws blocks: decoding 256 textures and
  // uploading five levels costs ~0.15 s, which the title screen (which draws no
  // block) should not pay. Measured this pass: `--menu-smoke` 0.64 s with an
  // unconditional atlas, 0.49 s with this guard.
  const bool draws_blocks = options.scene || options.atlas_smoke || options.world;
  BlockAtlas atlas;
  SceneTextures scene_textures;
  std::string atlas_error;
  if (!draws_blocks) {
    out.atlas = "not built: this run draws no blocks";
  } else if (build_block_atlas(assets.cache_dir, &atlas, &atlas_error) &&
             create_scene_textures(renderer, atlas, &scene_textures)) {
    out.atlas_tiles = static_cast<int>(atlas.tiles.size());
    out.atlas_mips = static_cast<int>(atlas.mips.size());
    out.atlas = std::to_string(atlas.image.width) + "x" + std::to_string(atlas.image.height) +
                ", " + std::to_string(out.atlas_tiles) + " tiles, " +
                std::to_string(out.atlas_mips) + " mips from " + assets.cache_dir;
  } else {
    if (atlas_error.empty())
      atlas_error = "cannot upload the block atlas";
    out.atlas = atlas_error;
    destroy_scene_textures(&scene_textures);
  }
  const bool have_atlas = scene_textures.levels > 0;

  // The world view (14B steps 3 and 5). A live session from a real server: the
  // spawn batch first, then every column the server streams as the player walks.
  // The mesh is per column, so a frame rebuilds only the columns a chunk arrival
  // (or an unload) can have changed, and the rasteriser reads those lists in
  // place — a streaming frame copies no quads. Nothing here opens the jar;
  // preparation is still its only reader.
  ChunkStore world_store;
  std::unique_ptr<StreamingMesh> world_mesh;
  LiveSession session;
  LiveSession::Spawn spawn;
  Camera world_camera;
  PlayerState player;
  RenderStats world_stats;
  bool have_world = false;
  std::vector<std::pair<int, int>> dirty_columns;
  // The entities the frame draws, rebuilt from the session's store each frame:
  // the relay is the only source of their positions.
  std::vector<Billboard> billboards;
  // A removal run's two frames: the one with the entity and the one after the
  // server took it away.
  std::vector<std::uint32_t> entity_frame;
  std::vector<std::uint32_t> entity_removed_frame;
  // The first frame is on disk before the removal is waited for, so a test can
  // watch for the image instead of guessing at a sleep.
  bool entity_frame_written = false;
  int entity_frame_colours = 0;
  std::string entity_frame_error;
  if (options.world) {
    out.server = options.host + ":" + std::to_string(options.port);
    HeadlessOptions session_options;
    session_options.host = options.host;
    session_options.port = options.port;
    session_options.name = options.name;
    session_options.chat.clear();
    std::string session_error;
    if (!session.open(session_options, &world_store, &spawn, &session_error)) {
      out.world_error = session_error.empty() ? "the session failed" : session_error;
    } else if (!have_atlas) {
      out.world_error = "no block atlas to texture the chunk mesh with";
    } else {
      world_mesh = std::make_unique<StreamingMesh>(atlas);
      for (const auto& key : world_store.keys())
        dirty_columns.push_back(key);
      const auto mesh_start = std::chrono::steady_clock::now();
      out.stream_columns_meshed += world_mesh->update(world_store, &dirty_columns);
      out.world_ms += std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - mesh_start)
                          .count();
      player.x = spawn.x;
      player.y = spawn.y;
      player.z = spawn.z;
      player.yaw = spawn.yaw;
      player.pitch = spawn.pitch;
      world_camera.x = player.x;
      // Vanilla's eye height: the packet puts the player's feet on the ground.
      world_camera.y = player.y + kPlayerEyeHeight;
      world_camera.z = player.z;
      world_camera.yaw = player.yaw;
      world_camera.pitch = player.pitch;
      have_world = world_mesh->columns() > 0;
      if (!have_world)
        out.world_error = "the spawn batch meshed no visible block faces";
      // A creative client owns its own inventory slots, and an empty hand cannot
      // place a block: seed the hotbar with the four this slice's interaction
      // needs (keys 1..4 select them). This is exactly the write the creative
      // inventory screen sends; that screen is 14C's inventory slice, and until
      // it lands this is what makes placement usable at all. The server ignores
      // the write outside creative mode, which is vanilla's own gate.
      if (have_world && spawn.gamemode == 1) {
        static constexpr const char* kHotbarItems[] = {"minecraft:stone", "minecraft:dirt",
                                                      "minecraft:oak_planks", "minecraft:glass"};
        for (int slot = 0; slot < 4; ++slot) {
          const auto item = mc::world::ItemRegistry::instance().id_of(kHotbarItems[slot]);
          if (item && session.set_creative_slot(slot, *item, 64))
            ++out.hotbar_seeded;
        }
        session.set_held_slot(0);
      }
    }
    out.world = true;
  }

  // The summary's view of the world, refreshed at the end of every run (and at
  // the end of a streaming walk) from the store and the mesh that were actually
  // drawn, not from the spawn batch's counters.
  const auto sync_world_summary = [&]() {
    out.world_chunks = static_cast<int>(world_store.size());
    out.stream_peak_chunks = std::max(out.stream_peak_chunks, out.world_chunks);
    out.world_sections = world_mesh ? world_mesh->sections() : 0;
    out.world_quads = static_cast<int>(world_mesh ? world_mesh->quads() : 0);
    out.untextured = world_mesh ? world_mesh->untextured() : std::vector<std::string>{};
  };
  sync_world_summary();

  // The summary's view of the player menu, taken from the session's own store:
  // the slots the server sent, and the item the held hotbar slot shows.
  const auto sync_inventory = [&out](const LiveSession& live) {
    const PlayerInventory& inventory = live.inventory();
    out.inventory_slots = inventory.slots_reported;
    out.inventory_updates = inventory.updates;
    out.hotbar_items = 0;
    for (int slot = 0; slot < kHotbarSlots; ++slot) {
      if (!inventory.hotbar(slot).empty())
        ++out.hotbar_items;
    }
    const ItemStack held = inventory.held();
    out.held_item = held.empty()
                        ? std::string()
                        : std::string(mc::world::ItemRegistry::instance().name_of(held.item));
    out.held_count = held.count;
  };

  // The summary's view of the container window (14C's screens), from the
  // session's own store: the id, menu type and title open_screen named, and the
  // slots and item the content packet carried.
  const auto sync_container = [&out](const LiveSession& live) {
    const ContainerWindow& window = live.container();
    out.container_window = window.window;
    out.container_menu = window.menu_type;
    out.container_title = window.title;
    out.container_slots = window.slots_reported;
    out.container_updates = window.updates;
    out.container_items = window.non_empty();
  };

  // The first world frame, kept to prove the renderer is a pure function of the
  // batch and the camera (it reads no clock).
  std::vector<std::uint32_t> first_frame;

  SDL_Window* window = nullptr;
  if (options.open_window) {
    window = SDL_CreateWindow("+MC native client", options.width, options.height,
                              SDL_WINDOW_RESIZABLE);
    if (window == nullptr) {
      destroy_scene_textures(&scene_textures);
      destroy_menu_resources(&resources);
      SDL_DestroyRenderer(renderer);
      SDL_DestroySurface(surface);
      SDL_Quit();
      return fail(std::string("cannot open a window: ") + SDL_GetError());
    }
    out.had_window = true;
    if (have_world)
      SDL_SetWindowTitle(window, "+MC native client - click to capture the mouse, Esc releases");
  }

  MenuState menu;
  menu.screen = options.menu_screen;
  const auto back_to_title = [&]() {
    menu.screen = MenuScreen::Title;
    menu.selected = -1;
    menu.hovered = -1;
    menu.status.clear();
  };
  const auto open = [&](MenuScreen screen) {
    menu.screen = screen;
    menu.selected = -1;
    menu.hovered = -1;
    menu.status.clear();
  };
  // Every entry either changes screen, quits, or says honestly what is not wired
  // yet. Realms and Friends have no service behind them at all.
  const auto activate = [&](int index) {
    if (menu.screen == MenuScreen::Title) {
      switch (index) {
        case 0:
          open(MenuScreen::SelectWorld);
          break;
        case 1:
          open(MenuScreen::Multiplayer);
          break;
        case 2:
          menu.status = "Minecraft Realms is not part of +MC.";
          break;
        case 3:
          menu.status = "There is no friends service in +MC.";
          break;
        case 4:
          menu.status = "Language: +MC ships one language for now.";
          break;
        case 5:
          menu.status = "Accessibility settings need the options store.";
          break;
        case 6:
          menu.status = "Options arrive with the settings store.";
          break;
        default:
          return true; // Quit Game
      }
      return false;
    }
    if (menu.screen == MenuScreen::SelectWorld) {
      switch (index) {
        case 1:
          menu.status = "Creating a world arrives with the world renderer.";
          break;
        case 5:
          back_to_title();
          break;
        default:
          break; // Play Selected World and the rest need a selection.
      }
      return false;
    }
    switch (index) {
      case 1:
        menu.status = "Direct connection needs the play loop.";
        break;
      case 2:
        menu.status = "Adding a server lands with the play loop.";
        break;
      case 5:
        menu.status.clear(); // Refresh: no servers are known yet.
        break;
      case 6:
        back_to_title();
        break;
      default:
        break;
    }
    return false;
  };
  // Keyboard focus follows the visual order and skips the entries without a
  // service, as vanilla skips disabled widgets.
  const auto focus_step = [&](int count, int delta) {
    int index = menu.selected < 0 ? (delta > 0 ? -1 : count) : menu.selected;
    for (int step = 0; step < count; ++step) {
      index = (index + delta + count) % count;
      if (menu_button_enabled(menu.screen, index)) {
        menu.selected = index;
        return;
      }
    }
  };

  int distinct = 0;
  std::string error;
  bool quit = false;
  // The panorama's pan is the only clock-driven part of the screen; a
  // screenshot run never opens a window, so it stays at the frozen t=0 pose.
  // A 60 Hz display shows a frame every 16.67 ms, and a present that lands a
  // hair late waits for the next one. Pacing just inside that period keeps
  // every frame in its own refresh instead of dropping one every so often.
  constexpr Uint64 kFrameNanoseconds = 16200000;
  constexpr float kLookDegreesPerPixel = 0.15f;
  // Collision reads the same store the mesher does, so a block the client holds
  // is solid, shaped and drawn from one set of sections — and its boxes are the
  // ones the server's block state names.
  const ShapeQuery shape_query = [&world_store](int x, int y, int z) {
    return block_shape_at(world_store, x, y, z);
  };
  // Every poll's result is counted, wherever the poll happens. A column that
  // arrives during the walk below is as much a delivered column as one that
  // arrives in the frame loop, and the walk's own centre moves, prunes and
  // batches are what the streaming report is read for; a poll that dropped its
  // result made a 48-block walk cross three chunk boundaries and report zero of
  // everything it saw.
  const auto count_streamed = [&out](const LiveSession::PollResult& streamed) {
    out.stream_chunks_loaded += streamed.chunks;
    out.stream_chunks_pruned += streamed.pruned;
    out.stream_centre_moves += streamed.centre_moves;
    out.stream_batches += streamed.batches;
  };

  // The streaming smoke run (`ctest world-stream`): walk forward at the player's
  // own walk speed on a fixed 1/60 s step, send the position at vanilla's 20 Hz
  // cadence, and keep polling the session so the chunks arrive while the player
  // walks, exactly as the window loop does. Then wait until the server has sent
  // the final centre's whole square, mesh what is left and prove the incremental
  // mesh equals a from-scratch one. Only the clock is fixed; the server's own
  // generation is the part that cannot be made byte-identical, so nothing here
  // compares pixels across sessions.
  if (have_world && options.world_walk_blocks > 0) {
    constexpr double kStep = 1.0 / 60.0;
    PlayerInput walk;
    walk.forward = true;
    // The smoke walk is a player crossing ground, not a physics test: it hops
    // and takes a heading the client's own collision query agrees with, so a
    // spawn in a hollow still crosses chunk boundaries. The unit test owns the
    // movement model; this owns the streaming.
    //
    // A fixed quarter turn was not enough: the spawn sits in a dip, so the walk
    // circled it four times and crossed one boundary by luck. Choosing the
    // clearest heading costs eight collision probes per turn and reads the same
    // store the step does, so it can only pick ground the player can stand on;
    // a column the client has not received yet counts as blocked, which keeps
    // the walk out of unloaded air instead of dropping it into the void.
    walk.jump = true;
    const auto clear_ahead = [&](double yaw, int max_blocks) {
      constexpr double kDegreesToRadians = 3.14159265358979323846 / 180.0;
      const double radians = yaw * kDegreesToRadians;
      const double dx = -std::sin(radians); // yaw 0 looks towards +Z
      const double dz = std::cos(radians);
      const int feet = static_cast<int>(std::floor(player.y + 1e-3));
      for (int step = 1; step <= max_blocks; ++step) {
        const double px = player.x + dx * step;
        const double pz = player.z + dz * step;
        const int bx = static_cast<int>(std::floor(px));
        const int bz = static_cast<int>(std::floor(pz));
        if (world_store.find(static_cast<int>(std::floor(px / 16.0)),
                             static_cast<int>(std::floor(pz / 16.0))) == nullptr)
          return step - 1;
        bool clear = false;
        for (int rise = 0; rise <= 1 && !clear; ++rise) // one jump clears a step
          clear = shape_query(bx, feet + rise, bz).count == 0 &&
                  shape_query(bx, feet + rise + 1, bz).count == 0;
        if (!clear)
          return step - 1;
      }
      return max_blocks;
    };
    const auto pick_heading = [&]() {
      double best_yaw = static_cast<double>(player.yaw);
      int best = -1;
      for (int i = 0; i < 8; ++i) {
        const double yaw = i * 45.0;
        const int clear = clear_ahead(yaw, 12);
        if (clear > best) {
          best = clear;
          best_yaw = yaw;
        }
      }
      return std::make_pair(best_yaw, best);
    };
    player.yaw = static_cast<float>(pick_heading().first);
    double walked = 0.0;
    int steps = 0;
    int blocked = 0;
    int turns = 0;
    const auto walk_start = std::chrono::steady_clock::now();
    while (walked < options.world_walk_blocks && session.alive()) {
      const double before_x = player.x, before_z = player.z;
      step_player(&player, walk, kStep, shape_query);
      const double moved = std::hypot(player.x - before_x, player.z - before_z);
      walked += moved;
      ++steps;
      if (moved < 1e-5) {
        if (++blocked > 20) { // twenty steps against the same face
          const auto heading = pick_heading();
          player.yaw = static_cast<float>(heading.first);
          blocked = 0;
          ++turns;
          if (heading.second <= 0)
            break; // boxed in on every side: as far as this terrain allows
        }
      } else {
        blocked = 0;
      }
      if (steps % 3 == 0) // 20 Hz: the cadence vanilla reports its position at
        session.send_position(player.x, player.y, player.z, player.on_ground);
      count_streamed(session.poll(&world_store, &dirty_columns, 1.0, 256));
      out.stream_peak_chunks = std::max(out.stream_peak_chunks, out.world_chunks);
      out.stream_peak_chunks = std::max(out.stream_peak_chunks,
                                        static_cast<int>(world_store.size()));
      if (steps >= 60 * 120 || turns > 64 ||
          std::chrono::steady_clock::now() - walk_start > std::chrono::seconds(120))
        break;
    }
    if (session.alive())
      session.send_position(player.x, player.y, player.z, player.on_ground);
    out.stream_walk_blocks = walked;
    out.stream_positions_sent = session.positions_sent();
    if (std::getenv("PLUSMC_STREAM_DEBUG") != nullptr)
      std::fprintf(stderr,
                   "stream debug: walked %.2f in %d steps, %d turns, feet %.2f, "
                   "alive %d, centre (%d,%d) seen %d, held %zu, sent %d\n",
                   walked, steps, turns, player.y, session.alive() ? 1 : 0,
                   session.centre_x(), session.centre_z(), session.have_centre() ? 1 : 0,
                   world_store.size(), session.positions_sent());

    // The server streams the new square in batches; wait for the final centre's
    // whole cache square to be held, not merely for "some" chunks to arrive.
    const auto settle_start = std::chrono::steady_clock::now();
    const int cx = static_cast<int>(std::floor(player.x / 16.0));
    const int cz = static_cast<int>(std::floor(player.z / 16.0));
    const int radius = session.radius() < 0 ? 0 : session.radius();
    const auto expected = static_cast<std::size_t>((2 * radius + 1) * (2 * radius + 1));
    for (;;) {
      // Wait on the socket, not on the clock: `poll` never blocks, so a settle
      // pass that asked it in a loop burned a core for the whole wait.
      if (!session.readable())
        session.wait_readable(10);
      count_streamed(session.poll(&world_store, &dirty_columns, 0.0, 512));
      out.stream_peak_chunks = std::max(out.stream_peak_chunks,
                                        static_cast<int>(world_store.size()));
      const bool centred = session.have_centre() && session.centre_x() == cx &&
                           session.centre_z() == cz;
      if ((centred && world_store.size() == expected && !session.readable()) ||
          !session.alive() ||
          std::chrono::steady_clock::now() - settle_start > std::chrono::seconds(30))
        break;
    }
    // Drain anything already queued so no batch is left half-applied.
    for (int guard = 0; session.alive() && session.readable() && guard < 4096; ++guard)
      count_streamed(session.poll(&world_store, &dirty_columns, 0.0, 512));
    out.stream_wait_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - settle_start)
                             .count();
    if (world_mesh != nullptr) {
      const auto mesh_start = std::chrono::steady_clock::now();
      out.stream_columns_meshed += world_mesh->update(world_store, &dirty_columns);
      out.world_ms += std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - mesh_start)
                          .count();
      out.stream_mesh_matches_rebuild = dirty_columns.empty() &&
                                        world_mesh->matches_rebuild(world_store);
    }
    sync_world_summary();
    world_camera.x = player.x;
    world_camera.y = player.y + kPlayerEyeHeight;
    world_camera.z = player.z;
    world_camera.yaw = player.yaw;
    world_camera.pitch = player.pitch;
  }

  // The interaction smoke run (`ctest world-interact`): look straight down, break
  // the block under the player's feet, wait for the server's own block update,
  // then place a block back into that hole from the block below it and wait
  // again. It is the click path end to end — the same pick, the same packets, the
  // same store and the same remesh — with only the aim and the clock fixed.
  // Read the stream until `done`, taking what has arrived and waiting on the
  // socket for the rest. Both smoke runs below share this: they are waiting for
  // packets another process produces, so a busy loop would only burn a core.
  const auto pump_until = [&](const std::function<bool()>& done, double timeout_ms,
                              double* elapsed_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (session.alive() && !done()) {
      if (!session.readable())
        session.wait_readable(5);
      count_streamed(session.poll(&world_store, &dirty_columns, 0.0, 512));
      const double spent = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - start)
                               .count();
      if (spent > timeout_ms)
        break;
    }
    if (elapsed_ms != nullptr)
      *elapsed_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start)
                        .count();
  };

  if (have_world && options.world_interact) {
    out.interact_quads_before = world_mesh != nullptr ? world_mesh->quads() : 0;
    const double eye_y = player.y + kPlayerEyeHeight;
    const BlockPick under =
        pick_block(world_store, player.x, eye_y, player.z, player.yaw, 90.0f);
    ++out.interact_picks;
    if (!under.hit) {
      out.world_error = "the interaction smoke found no block under the player";
    } else {
      const int broken_state = world_store.id_at(under.x, under.y, under.z);
      out.interact_cell[0] = under.x;
      out.interact_cell[1] = under.y;
      out.interact_cell[2] = under.z;
      out.interact_broken = block_name_of(broken_state);
      // Wait for both halves of the round trip the click is: the server's block
      // update and the sequence ack that answers the action. A loop that stopped
      // at the update alone would read the next packet in the *next* pump and
      // report one ack short of the two actions it sent.
      const int ack_after_break = session.acks() + 1;
      session.dig(LiveSession::kDigStart, under.x, under.y, under.z, under.face);
      pump_until(
          [&] {
            return session.acks() >= ack_after_break &&
                   world_store.id_at(under.x, under.y, under.z) != broken_state;
          },
          5000.0, &out.interact_break_ms);
      if (world_store.id_at(under.x, under.y, under.z) == 0)
        ++out.interact_breaks;
      // The same downward ray now reaches through the hole: the block under it is
      // the one whose top face the placement lands on.
      const BlockPick hole =
          pick_block(world_store, player.x, eye_y, player.z, player.yaw, 90.0f);
      ++out.interact_picks;
      int tx = 0, ty = 0, tz = 0;
      if (hole.hit && placement_cell(hole, &tx, &ty, &tz) && tx == under.x &&
          ty == under.y && tz == under.z) {
        const int before_place = world_store.id_at(tx, ty, tz);
        const int ack_after_place = session.acks() + 1;
        session.place_block(hole.x, hole.y, hole.z, hole.face, hole.cursor);
        pump_until(
            [&] {
              return session.acks() >= ack_after_place &&
                     world_store.id_at(tx, ty, tz) != before_place;
            },
            5000.0, &out.interact_place_ms);
        const int placed_state = world_store.id_at(tx, ty, tz);
        if (placed_state > 0) {
          ++out.interact_places;
          out.interact_placed = block_name_of(placed_state);
        }
      }
    }
    out.interact_updates = session.block_updates();
    out.interact_acks = session.acks();
    if (world_mesh != nullptr) {
      out.stream_columns_meshed += world_mesh->update(world_store, &dirty_columns);
      out.interact_mesh_matches_rebuild =
          dirty_columns.empty() && world_mesh->matches_rebuild(world_store);
    }
    sync_world_summary();
  }

  // The entity smoke run (`ctest entity-stream`): wait for the relay to pair this
  // client with an entity (its Add Entity), turn to it, wait for one position
  // sync, and let the one frame the run draws show it. The summon comes from
  // another connection, so what is measured is the wire and the store rather
  // than the client's own spawn.
  if (have_world && options.world_entities) {
    constexpr double kRadiansToDegrees = 57.29577951308232;
    // A capture's synchronise-position can put the feet well above its surface
    // (this fixture's spawn point is 160 blocks up). Fall to the ground first,
    // the way the frame loop's physics would, so the camera and the entity are
    // in the same world instead of a valley apart.
    {
      const PlayerInput idle;
      for (int step = 0; step < 1200 && !player.on_ground; ++step)
        step_player(&player, idle, 1.0 / 60.0, shape_query);
    }
    // Report where that fall ended. The server's player relay pairs on distance,
    // and a client that never moves is still at the spawn point the server handed
    // it — 160 blocks up, outside every tracking range.
    session.send_position(player.x, player.y, player.z, player.on_ground);
    const double eye_y = player.y + kPlayerEyeHeight;
    pump_until([&] { return !session.entities().empty(); }, options.entity_wait_ms,
               &out.entity_wait_ms);
    double distance = 0.0;
    const Entity* nearest =
        session.entities().nearest(player.x, eye_y, player.z, 128.0, &distance);
    if (nearest == nullptr) {
      out.world_error = "the entity smoke waited for an Add Entity and none came";
      // A session that died during the wait is the real reason: name it rather
      // than reporting the symptom.
      if (!session.error().empty())
        out.world_error += " (" + session.error() + ")";
    } else {
      out.entity_nearest_id = nearest->id;
      out.entity_nearest_type = nearest->type;
      out.entity_nearest_distance = distance;
      out.entity_colour = billboard_colour(nearest->type);
      // What the smoke's own frame held, before a removal run waits one out.
      record_held(session.entities(), &out.entity_held, &out.entity_held_types);
      // The smoke aims the camera at the entity before drawing, the same way the
      // interaction smoke looks down: the frame has to show the thing under test
      // without a human turning the mouse. Yaw 0 faces +Z and pitch is positive
      // down, which is the camera's own convention.
      const double dx = nearest->x - player.x;
      const double dy = (nearest->y + 0.9) - eye_y;
      const double dz = nearest->z - player.z;
      const double horizontal = std::sqrt(dx * dx + dz * dz);
      player.yaw = static_cast<float>(std::atan2(-dx, dz) * kRadiansToDegrees);
      player.pitch = static_cast<float>(-std::atan2(dy, horizontal) * kRadiansToDegrees);
      // The spawn's position is the burst's snapshot; every tick after it is a
      // sync, so wait for one to land and report the store after it.
      const int moves_before = session.entity_moves();
      pump_until([&] { return session.entity_moves() > moves_before; }, 3000.0, nullptr);
      out.entity_moves = session.entity_moves();
    }
    world_camera.x = player.x;
    world_camera.y = player.y + kPlayerEyeHeight;
    world_camera.z = player.z;
    world_camera.yaw = player.yaw;
    world_camera.pitch = player.pitch;
    sync_world_summary();
  }

  // The inventory smoke run (`ctest inventory-stream`): the hotbar is the
  // server's player menu, not a local guess. A creative session seeded four
  // slots at join (the same set_creative_mode_slot write the creative screen
  // sends), so this waits for both halves of the server's answer — the content
  // packet and the slot echo — before the frame is drawn.
  if (have_world && options.world_inventory) {
    const auto& inventory = session.inventory();
    // Every seeded slot gets its own echo, and the server answers them in
    // order; stopping at the first one drew a hotbar with one stack in it while
    // the other three were still in the socket.
    const int seeded = out.hotbar_seeded;
    pump_until(
        [&] {
          if (inventory.slots_reported <= 0)
            return false;
          return seeded <= 0 || inventory.updates >= seeded;
        },
        15000.0, &out.inventory_wait_ms);
    if (inventory.slots_reported <= 0) {
      out.world_error = "the inventory smoke waited for the server's player menu and none came";
      if (!session.error().empty())
        out.world_error += " (" + session.error() + ")";
    } else if (seeded > 0 && inventory.updates < seeded) {
      out.world_error = "the inventory smoke waited for " + std::to_string(seeded) +
                        " seeded-slot echoes and got " +
                        std::to_string(inventory.updates);
    }
    sync_inventory(session);
  }

  // Both container smokes make their window the same way: break the block under
  // the player's feet, place the block into that hole from the block below it,
  // and right-click the placed block with nothing to place. The server turns that
  // into open_screen plus the window's content, which is what the frame draws.
  // `label` names the smoke in its errors.
  const auto open_block_window = [&](const char* block_name, const char* label) {
    const double eye_y = player.y + kPlayerEyeHeight;
    const BlockPick under = pick_block(world_store, player.x, eye_y, player.z, player.yaw, 90.0f);
    if (!under.hit) {
      out.world_error = std::string("the ") + label + " smoke found no block under the player";
      return false;
    }
    const int broken_state = world_store.id_at(under.x, under.y, under.z);
    out.container_broken = block_name_of(broken_state);
    const int ack_after_break = session.acks() + 1;
    session.dig(LiveSession::kDigStart, under.x, under.y, under.z, under.face);
    pump_until(
        [&] {
          return session.acks() >= ack_after_break &&
                 world_store.id_at(under.x, under.y, under.z) != broken_state;
        },
        5000.0, nullptr);
    const BlockPick hole = pick_block(world_store, player.x, eye_y, player.z, player.yaw, 90.0f);
    int tx = 0, ty = 0, tz = 0;
    if (!hole.hit || !placement_cell(hole, &tx, &ty, &tz)) {
      out.world_error = std::string("the ") + label + " smoke found no cell for " + block_name;
      return false;
    }
    session.place_block(hole.x, hole.y, hole.z, hole.face, hole.cursor);
    pump_until([&] { return block_name_of(world_store.id_at(tx, ty, tz)) == block_name; }, 5000.0,
               nullptr);
    out.container_block = block_name_of(world_store.id_at(tx, ty, tz));
    // The pick now reaches the placed block, and use_item_on on it is what the
    // server answers with open_screen and the window's content.
    const BlockPick target = pick_block(world_store, player.x, eye_y, player.z, player.yaw, 90.0f);
    if (!target.hit ||
        block_name_of(world_store.id_at(target.x, target.y, target.z)) != block_name) {
      out.world_error =
          std::string("the ") + label + " smoke could not pick the placed " + block_name;
      return false;
    }
    session.place_block(target.x, target.y, target.z, target.face, target.cursor);
    ++out.container_opens;
    pump_until(
        [&] {
          const ContainerWindow& window = session.container();
          return window.open() && window.slots_reported > 0;
        },
        static_cast<double>(options.container_wait_ms), &out.container_wait_ms);
    return session.container().open();
  };

  // The container-screen smoke run (`ctest container-stream`, 14C): place a chest
  // through the real click path, open it, and wait for the server's open_screen
  // and the content packet that fills the window. What the frame then draws is
  // the server's window, not a local sample.
  if (have_world && options.world_container) {
    const auto chest_item = mc::world::ItemRegistry::instance().id_of("minecraft:chest");
    const auto stone_item = mc::world::ItemRegistry::instance().id_of("minecraft:stone");
    if (!chest_item) {
      out.world_error = "the item registry has no minecraft:chest";
    } else if (!session.set_creative_slot(4, *chest_item, 1)) {
      out.world_error = "the container smoke could not seed a chest (a creative slot write)";
    } else if (!stone_item || !session.set_creative_slot(3, *stone_item, 7)) {
      // Something to click after the window is open. Seeded before it opens so
      // the window's recorded state id still matches the server's when the click
      // goes out; a creative write meanwhile bumps that id and would make the
      // first click a stale one.
      out.world_error = "the container smoke could not seed a stack to click";
    } else {
      session.set_held_slot(4);
      if (open_block_window("minecraft:chest", "container")) {
        // A real click into the open window: PICKUP the stone from the player's
        // hotbar slot 3, which the server numbers at the end of the window (its
        // own slots, then 27 main rows, then the 9 hotbar ones). The answer is a
        // container_set_slot for this window, so the window is what proves the
        // click landed.
        const int click_slot =
            static_cast<int>(session.container().slots.size()) - kHotbarSlots + 3;
        const int updates_before = session.container().updates;
        out.container_click_slot = click_slot;
        if (click_slot >= 0 &&
            static_cast<std::size_t>(click_slot) < session.container().slots.size() &&
            session.click_container_slot(click_slot, 0, LiveSession::kClickPickup)) {
          ++out.container_clicks;
          // The pick-up empties the slot and leaves the stone on the
          // cursor; the slot update and the cursor packet are separate, so
          // the wait asks for both before the next click is built.
          const auto slot_empty = [&] {
            const ContainerWindow& window = session.container();
            return window.open() && click_slot < static_cast<int>(window.slots.size()) &&
                   window.slots[static_cast<std::size_t>(click_slot)].empty();
          };
          pump_until(
              [&] {
                return slot_empty() && session.container().updates > updates_before &&
                       !session.container().carried.empty();
              },
              static_cast<double>(options.container_wait_ms),
              &out.container_click_wait_ms);
          out.container_click_taken =
              slot_empty() && session.container().updates > updates_before &&
              !session.container().carried.empty();
          // The second click puts the cursor's stone back into the slot it
          // came from. It is only applied if the carried stack the packet
          // names matches the server's cursor — a stale one makes the
          // server resync instead, which leaves the slot empty and the
          // update count where the first click left it.
          const int updates_after_first = session.container().updates;
          if (out.container_click_taken && session.container().carried.item == *stone_item &&
              session.container().carried.count == 7 &&
              session.click_container_slot(click_slot, 0, LiveSession::kClickPickup)) {
            ++out.container_clicks;
            pump_until(
                [&] {
                  const ContainerWindow& window = session.container();
                  return window.open() && window.updates > updates_after_first &&
                         click_slot < static_cast<int>(window.slots.size()) &&
                         !window.slots[static_cast<std::size_t>(click_slot)].empty();
                },
                static_cast<double>(options.container_wait_ms),
                &out.container_click_restored_ms);
            const ContainerWindow& window = session.container();
            out.container_click_restored =
                window.open() && window.updates > updates_after_first &&
                click_slot < static_cast<int>(window.slots.size()) &&
                window.slots[static_cast<std::size_t>(click_slot)].item == *stone_item &&
                window.slots[static_cast<std::size_t>(click_slot)].count == 7;
          }
        }
      }
    }
  }

  // The furnace smoke (`ctest container-stream`, 14C's data-slot half): the same
  // window, but fed through real menu clicks — coal into the fuel slot,
  // cobblestone into the input slot — so the server's container_set_data fills in
  // the flame and the cooking meter the frame draws.
  if (have_world && options.world_furnace) {
    const auto furnace_item = mc::world::ItemRegistry::instance().id_of("minecraft:furnace");
    const auto coal_item = mc::world::ItemRegistry::instance().id_of("minecraft:coal");
    const auto cobble_item = mc::world::ItemRegistry::instance().id_of("minecraft:cobblestone");
    if (!furnace_item || !coal_item || !cobble_item) {
      out.world_error = "the item registry has no furnace, coal or cobblestone";
    } else if (!session.set_creative_slot(4, *furnace_item, 1) ||
               !session.set_creative_slot(3, *coal_item, 1) ||
               !session.set_creative_slot(5, *cobble_item, 1)) {
      out.world_error = "the furnace smoke could not seed the furnace, coal and cobblestone";
    } else {
      session.set_held_slot(4);
      if (open_block_window("minecraft:furnace", "furnace")) {
        // A furnace window is 3 own slots then the player's 36, so the
        // hotbar's slot i is `hotbar_first + i`; the furnace's input and fuel
        // slots are 0 and 1.
        const int hotbar_first =
            static_cast<int>(session.container().slots.size()) - kHotbarSlots;
        const int coal_slot = hotbar_first + 3;
        const int cobble_slot = hotbar_first + 5;
        const auto pending = [&](int slot) -> const ItemStack& {
          return session.container().slots[static_cast<std::size_t>(slot)];
        };
        const auto click = [&](int slot, const std::function<bool()>& done) {
          if (!session.click_container_slot(slot, 0, LiveSession::kClickPickup))
            return false;
          ++out.container_clicks;
          pump_until(done, static_cast<double>(options.container_wait_ms), nullptr);
          return done();
        };
        bool fed = hotbar_first >= 0;
        fed = fed && click(coal_slot, [&] {
          return pending(coal_slot).empty() && !session.container().carried.empty();
        });
        fed = fed && click(1, [&] {
          return pending(1).count > 0 && session.container().carried.empty();
        });
        fed = fed && click(cobble_slot, [&] {
          return pending(cobble_slot).empty() && !session.container().carried.empty();
        });
        fed = fed && click(0, [&] {
          return pending(0).count > 0 && session.container().carried.empty();
        });
        out.furnace_fed = fed;
        // The timers: the fuel's ticks left and total, then the smelt's
        // progress and total. They arrive as container_set_data, so waiting
        // for a non-zero total is waiting for the decode.
        pump_until(
            [&] {
              const ContainerWindow& w = session.container();
              return w.open() && w.data.size() >= 4 && w.data[1] > 0 && w.data[3] > 0 &&
                     w.data[2] >= 2;
            },
            static_cast<double>(options.container_wait_ms), &out.furnace_wait_ms);
        const ContainerWindow& fed_window = session.container();
        out.furnace_data_slots = static_cast<int>(fed_window.data.size());
        if (fed_window.data.size() >= 4) {
          out.furnace_lit = fed_window.data[0];
          out.furnace_lit_total = fed_window.data[1];
          out.furnace_cooking = fed_window.data[2];
          out.furnace_cooking_total = fed_window.data[3];
        }
      }
    }
  }

  // The drag smoke (`ctest container-stream`, 14C's click types): a chest window
  // where a stack is dragged across slots twice — a right drag that puts one in
  // each, a left drag that divides one between them — and then gathered back onto
  // the cursor with a double-click. Each of those used to be answered with a
  // resync, so the counts read back here are the server's own distribution, not
  // the client's guess.
  if (have_world && options.world_drag) {
    const auto chest_item = mc::world::ItemRegistry::instance().id_of("minecraft:chest");
    const auto stone_item = mc::world::ItemRegistry::instance().id_of("minecraft:stone");
    if (!chest_item || !stone_item) {
      out.world_error = "the item registry has no chest or stone";
    } else if (!session.set_creative_slot(4, *chest_item, 1) ||
               !session.set_creative_slot(3, *stone_item, 7) ||
               !session.set_creative_slot(5, *stone_item, 5) ||
               !session.set_creative_slot(7, *stone_item, 3)) {
      out.world_error = "the drag smoke could not seed a chest and three stone stacks";
    } else {
      session.set_held_slot(4);
      if (open_block_window("minecraft:chest", "drag")) {
        const int hotbar = static_cast<int>(session.container().slots.size()) - kHotbarSlots;
        const auto slot_count = [&](int slot) {
          const ContainerWindow& window = session.container();
          return slot >= 0 && slot < static_cast<int>(window.slots.size())
                     ? window.slots[static_cast<std::size_t>(slot)].count
                     : 0;
        };
        const auto carried = [&] { return session.container().carried.count; };
        const auto settle = [&](const std::function<bool()>& done) {
          pump_until(done, static_cast<double>(options.container_wait_ms), nullptr);
          return done();
        };
        const auto click = [&](int slot, int button, int type, const std::function<bool()>& done) {
          if (!session.click_container_slot(slot, button, type))
            return false;
          ++out.container_clicks;
          return settle(done);
        };
        // One whole gesture: the start, the sweep of `slots`, then the end.
        const auto drag = [&](int kind, const std::vector<int>& slots) {
          bool sent = session.begin_drag(kind);
          for (const int slot : slots)
            sent = sent && session.drag_over(slot);
          sent = sent && session.end_drag();
          if (sent)
            out.container_clicks += 2 + static_cast<int>(slots.size());
          return sent;
        };
        bool okay = hotbar >= 0;
        // Three stone onto the cursor, swept right over three empty chest slots:
        // one in each, nothing left.
        okay = okay && click(hotbar + 7, 0, LiveSession::kClickPickup,
                             [&] { return carried() == 3; });
        okay = okay && drag(kDragRight, {5, 6, 7});
        okay = okay && settle([&] {
                 return slot_count(5) == 1 && slot_count(6) == 1 && slot_count(7) == 1 &&
                        carried() == 0;
               });
        out.drag_single_a = slot_count(5);
        out.drag_single_b = slot_count(6);
        out.drag_single_c = slot_count(7);
        // Seven more swept left over three more slots: the server divides them
        // between the slots and leaves the odd one on the cursor.
        okay = okay && click(hotbar + 3, 0, LiveSession::kClickPickup,
                             [&] { return carried() == 7; });
        okay = okay && drag(kDragLeft, {0, 1, 2});
        okay = okay && settle([&] {
                 return slot_count(0) == 2 && slot_count(1) == 2 && slot_count(2) == 2 &&
                        carried() == 1;
               });
        out.drag_even_a = slot_count(0);
        out.drag_even_b = slot_count(1);
        out.drag_even_c = slot_count(2);
        out.drag_cursor = carried();
        // The double-click gather from an empty slot: the cursor's one plus every
        // stone in the menu (two, two, two and one, one, one in the chest, five in
        // the hotbar) comes to fifteen, and the chest is left without stone.
        okay = okay && click(4, 0, LiveSession::kClickPickupAll, [&] { return carried() == 15; });
        out.drag_gathered = carried();
        out.drag_chest_stone = slot_count(0) + slot_count(1) + slot_count(2) + slot_count(5) +
                               slot_count(6) + slot_count(7);
        out.drag_ok = okay;
      }
    }
  }

  bool mouse_captured = false;
  bool ignore_motion_this_frame = false;
  BlockPick dig_target;
  Uint64 last_ticks = SDL_GetTicks();
  // Position reports to the server: 20 Hz, the tick a vanilla client moves on.
  Uint64 next_move_ns = 0;
  // Server-authoritative position (14C-5): every interactive frame records the
  // state it started from and the input it applied, and a `player_position`
  // packet reconciles against the tick the last report described. A packet
  // carries no tick in 777, so `last_sent_tick` is the newest tick the server
  // could have seen.
  PositionHistory position_history;
  ReconcileStats reconcile_stats;
  int client_tick = 0;
  int last_sent_tick = -1;
  // The server-reconcile smoke (`--world-reconcile`): the frame loop below with a
  // fixed 1/60 s step and the forward key held, so the client always has input
  // after the tick a report described. The server's own /tp command moves the
  // player mid-play, which is the only way this path ever runs: a normal session
  // sees just the join teleport, and that lands before the loop starts.
  const bool scripted = options.world_reconcile && window == nullptr;
  int reconcile_tick = 0;        // ticks the scripted loop has run
  int reconcile_seen = 0;        // position packets it has reconciled
  int reconcile_quiet_from = -1; // tick the reports stopped for the snap
  int reconcile_settled = 0;     // frames drawn after the second correction
  // The per-shape collision smoke (`--world-shapes`): the same frame loop on a
  // fixed 1/60 s step, but the geometry comes off the server. The client asks
  // its own /setblock for a bottom slab, a straight stair, a stone block level
  // with the stair's step and a fence on it, all hanging in the air, then /tp's
  // itself above the slab: the fall must land on the slab's own top (half a
  // block, not the cube's whole one), a walk backwards must climb from the slab
  // onto the stair's step, another half block up — the auto-step (0.6) crossing
  // a face a stop-at-the-face client would not, on the step's own top, not part
  // of the way up it — and the walk then continues onto the stone and stops at
  // the fence's post, a 0.25-wide column the walk meets inside the cell rather
  // than at its face. The fence is then taken away and the walk continues over
  // two more stones into a pane's post and then into a closed gate's 4-px plane
  // — two thin blocks, where a cube would stop the walk at the cell's face
  // instead. The gate is taken away in turn and a shut door set north of it;
  // the loop teleports behind the door and walks back south into it, where the
  // default (north-facing) state's 3-px panel stands against the cell's south
  // face and stops the walk 0.5125 in — the one stop on the far side of a
  // cell's boundary. Finally the door is taken away and a chest stands beyond
  // it: the walk goes on into the chest's 14-px box, which is inset 1 px from
  // every side but the floor and so stops it 1.2375 into the cell (a cube:
  // 1.3).
  const bool shapes_scripted = options.world_shapes && window == nullptr;
  int shape_tick = 0;
  int shape_phase = 0;
  int shape_slab[3] = {};   // the slab's cell
  int shape_stair[3] = {};  // the stair's cell, one block north of the slab
  int shape_stone[3] = {};  // the full block north of the stair
  int shape_fence[3] = {};  // the fence standing on the stone
  int shape_pane[3] = {};   // the pane two cells north of the fence
  int shape_gate[3] = {};   // the closed gate north of the pane
  int shape_door[3] = {};   // the shut door's lower half, north of the gate
  int shape_chest[3] = {};  // the chest north of the shut door
  double shape_slab_top = 0.0;
  if (have_world && shapes_scripted) {
    // The middle of the spawn chunk, well above the surface: neither column is
    // at a chunk edge and the terrain cannot be in the way of either cell.
    const int x = (static_cast<int>(std::floor(spawn.x)) & ~15) + 7;
    const int z = (static_cast<int>(std::floor(spawn.z)) & ~15) + 7;
    const int y = static_cast<int>(std::floor(spawn.y)) + 12;
    shape_slab[0] = x;
    shape_slab[1] = y;
    shape_slab[2] = z;
    // North of the slab: the command can only set a block's default state, and
    // a stair's default facing is north, so its step is on the far (north) half
    // and a walk backwards from the slab meets the step's face in mid-cell.
    shape_stair[0] = x;
    shape_stair[1] = y;
    shape_stair[2] = z - 1;
    // North of the stair, a full block whose top is level with the stair's own
    // top (base +1) and a fence standing on it: the walk that climbed the step
    // crosses onto the stone without another step and runs into the fence's
    // post. A fence's collision is its post and 1.5 tall, so the walk stops at
    // the post's face inside the cell and is not lifted over it.
    shape_stone[0] = x;
    shape_stone[1] = y;
    shape_stone[2] = z - 2;
    shape_fence[0] = x;
    shape_fence[1] = y + 1;
    shape_fence[2] = z - 2;
    // Two stones further north carry the pane, and one more carries the gate;
    // the walk crosses them at the step's own height, so the pane and gate
    // stop it inside their cells rather than making it fall.
    shape_pane[0] = x;
    shape_pane[1] = y + 1;
    shape_pane[2] = z - 4;
    shape_gate[0] = x;
    shape_gate[1] = y + 1;
    shape_gate[2] = z - 5;
    // North again, a shut door with a stone beyond it to stand on: the walk
    // meets the panel from its own side, where the 13 px of empty cell before it
    // is what a cube's face does not have.
    shape_door[0] = x;
    shape_door[1] = y + 1;
    shape_door[2] = z - 6;
    // Beyond the door: the walk that stopped at the panel carries on into this
    // chest once the door is gone. It stands on the stone the door was laid on.
    shape_chest[0] = x;
    shape_chest[1] = y + 1;
    shape_chest[2] = z - 7;
    shape_slab_top = static_cast<double>(y) + 0.5;
    out.shape_cell[0] = shape_stair[0];
    out.shape_cell[1] = shape_stair[1];
    out.shape_cell[2] = shape_stair[2];
    out.shape_fence_cell[0] = shape_fence[0];
    out.shape_fence_cell[1] = shape_fence[1];
    out.shape_fence_cell[2] = shape_fence[2];
    out.shape_pane_cell[0] = shape_pane[0];
    out.shape_pane_cell[1] = shape_pane[1];
    out.shape_pane_cell[2] = shape_pane[2];
    out.shape_gate_cell[0] = shape_gate[0];
    out.shape_gate_cell[1] = shape_gate[1];
    out.shape_gate_cell[2] = shape_gate[2];
    out.shape_door_cell[0] = shape_door[0];
    out.shape_door_cell[1] = shape_door[1];
    out.shape_door_cell[2] = shape_door[2];
    out.shape_chest_cell[0] = shape_chest[0];
    out.shape_chest_cell[1] = shape_chest[1];
    out.shape_chest_cell[2] = shape_chest[2];
  }
  // Deadlines, not per-frame sleeps: sleeping "the rest of 16.67 ms" every
  // frame lands late by the timer's own overshoot and quietly costs frames.
  Uint64 next_frame = SDL_GetTicksNS() + kFrameNanoseconds;
  for (int frame = 0; !quit && (options.frames <= 0 || frame < options.frames); ++frame) {
    const int frame_index = frame;
    const Uint64 frame_start = SDL_GetTicks();
    double dt = 0.0;
    if (window != nullptr) {
      dt = std::min(static_cast<double>(frame_start - last_ticks) / 1000.0, 0.05);
      menu.animation_seconds += static_cast<float>(dt);
      last_ticks = frame_start;
    }
    if (have_world) {
      // The stream: read what the server has sent, drop the columns a centre move
      // took away, and rebuild the columns whose faces changed — a slice of the
      // dirty list per frame while a window is presenting, so a burst of
      // arrivals cannot stall one frame, and everything at once offscreen.
      const auto streamed = session.poll(&world_store, &dirty_columns,
                                         window != nullptr ? 2.0 : 100.0, 512);
      count_streamed(streamed);
      if (streamed.teleported) {
        // The server's own position: fold the packet's relative fields into the
        // local state, then reconcile against the tick the last report described.
        // The replay keeps the client's own input after that tick, so a small
        // disagreement is predicted over rather than snapped away.
        const PositionSnapshot& packet = session.last_position();
        ServerPosition server;
        // The packet describes the position *after* the tick the last report
        // carried, so the replay resumes at the tick that follows it. With no
        // report yet (the join's own teleport) that is tick 0.
        server.tick = last_sent_tick + 1;
        server.x = packet.x;
        server.y = packet.y;
        server.z = packet.z;
        server.yaw = packet.yaw;
        server.pitch = packet.pitch;
        // 777 has no on-ground field: the client's own prediction is the only
        // answer, and the server's next position report does not overrule it.
        server.on_ground = player.on_ground;
        const ServerPosition absolute =
            fold_relative_position(server, packet.relatives, player);
        const ReconcileStats before_stats = reconcile_stats;
        if (scripted) {
          if (reconcile_seen == 0) {
            // The first packet: what the wire carried and what the fold made of
            // it, so the check can compare the two and see the correction. The
            // local state it replaced is the first's too: the second packet
            // would otherwise report itself against the first's target.
            out.reconcile_before[0] = player.x;
            out.reconcile_before[1] = player.y;
            out.reconcile_before[2] = player.z;
            out.reconcile_relative_bits = packet.relatives;
            out.reconcile_packet[0] = packet.x;
            out.reconcile_packet[1] = packet.y;
            out.reconcile_packet[2] = packet.z;
            out.reconcile_folded[0] = absolute.x;
            out.reconcile_folded[1] = absolute.y;
            out.reconcile_folded[2] = absolute.z;
          } else if (reconcile_seen == 1) {
            // The second: the velocity the snap has to drop.
            out.reconcile_velocity_before = speed_of(player);
          }
        }
        apply_server_position(&player, absolute, shape_query, &position_history,
                              &reconcile_stats);
        if (scripted) {
          ++reconcile_seen;
          if (reconcile_seen == 1) {
            out.reconcile_replayed = reconcile_stats.replayed - before_stats.replayed;
            out.reconcile_after[0] = player.x;
            out.reconcile_after[1] = player.y;
            out.reconcile_after[2] = player.z;
          } else {
            out.reconcile_snapped = reconcile_stats.snapped - before_stats.snapped;
            out.reconcile_velocity_after = speed_of(player);
          }
        }
      }
      if (world_mesh != nullptr && !dirty_columns.empty()) {
        const auto mesh_start = std::chrono::steady_clock::now();
        const int meshed = world_mesh->update(
            world_store, &dirty_columns, window != nullptr ? 4 : (1 << 30));
        out.stream_columns_meshed += meshed;
        out.world_ms += std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - mesh_start)
                            .count();
      }
      out.stream_peak_chunks = std::max(out.stream_peak_chunks,
                                        static_cast<int>(world_store.size()));
      if (!session.alive() && out.world_error.empty())
        out.world_error = session.error();
      // What the frame draws for the entities the store holds, in id order so the
      // same set of packets always produces the same frame.
      billboards.clear();
      for (const Entity& entity : session.entities().ordered()) {
        Billboard billboard;
        billboard.x = entity.x;
        billboard.y = entity.y;
        billboard.z = entity.z;
        billboard.colour = billboard_colour(entity.type);
        billboards.push_back(billboard);
      }
    }
    if (have_world && (window != nullptr || scripted || shapes_scripted)) {
      PlayerInput input;
      if (window != nullptr) {
        SDL_PumpEvents();
        const bool* keys = SDL_GetKeyboardState(nullptr);
        if (keys != nullptr) {
          input.forward = keys[SDL_SCANCODE_W] || keys[SDL_SCANCODE_UP];
          input.back = keys[SDL_SCANCODE_S] || keys[SDL_SCANCODE_DOWN];
          input.left = keys[SDL_SCANCODE_A] || keys[SDL_SCANCODE_LEFT];
          input.right = keys[SDL_SCANCODE_D] || keys[SDL_SCANCODE_RIGHT];
          input.jump = keys[SDL_SCANCODE_SPACE];
          input.sprint = keys[SDL_SCANCODE_LSHIFT] || keys[SDL_SCANCODE_RSHIFT];
        }
      } else if (scripted) {
        // The reconcile smoke holds the forward key throughout: a replay is
        // only interesting when the client has input the server has not seen.
        input.forward = true;
      } else if (shapes_scripted) {
        // The shape smoke walks backwards (into the stair north of the slab,
        // then on into the fence, the pane, the gate and the door) while a walk
        // is due; the waits for the server's blocks stand still, so a block
        // that has not arrived yet cannot let the walk off the end of the
        // stones.
        input.back = shape_phase == 3 || shape_phase == 4 || shape_phase == 6 ||
                     shape_phase == 8 || shape_phase == 13;
        // ...and the door is walked into from its own side, southwards.
        input.forward = shape_phase == 11;
      }
      // A scripted run steps at a fixed 1/60 s — ticks, not the wall clock, so
      // the snapshot a packet reconciles against is always inside the history
      // rather than hundreds of frames old on a fast offscreen loop.
      const double step_dt = window != nullptr ? dt : 1.0 / 60.0;
      // Record the state this frame starts from before stepping, the way a
      // replay needs it: `position_history` is what a server packet rewinds to.
      record_tick(&position_history, client_tick, player, input, step_dt);
      step_player(&player, input, step_dt, shape_query);
      ++client_tick;
      world_camera.x = player.x;
      world_camera.y = player.y + kPlayerEyeHeight;
      world_camera.z = player.z;
      world_camera.yaw = player.yaw;
      world_camera.pitch = player.pitch;
      // Tell the server where we are; its chunk centre follows, and the new
      // square streams in. Movement itself stays local until 14C.
      if (session.alive()) {
        bool report = window != nullptr && SDL_GetTicksNS() >= next_move_ns;
        if (scripted) {
          // 20 Hz, and withheld from the moment the first correction lands: the
          // second teleport must arrive when the tick the last report described
          // has already fallen out of the 64-tick history, which is the only
          // way the snap path can be reached on the wire.
          const bool quiet = reconcile_quiet_from >= 0 && reconcile_seen < 2;
          report = !quiet && reconcile_tick % 3 == 0;
        } else if (shapes_scripted) {
          report = shape_tick % 3 == 0;
        }
        if (report) {
          session.send_position(player.x, player.y, player.z, player.on_ground);
          last_sent_tick = client_tick - 1;
          next_move_ns = SDL_GetTicksNS() + 50000000ull;
        }
      }
      if (scripted) {
        // Reports stop a moment before the first teleport. The packet has to
        // arrive after the client has recorded input *past* the tick its last
        // report carried, or the history has nothing to replay and the
        // correction snaps — a one-frame delay between the report and the
        // packet left exactly that gap.
        if (reconcile_tick == 48)
          reconcile_quiet_from = reconcile_tick;
        // The first teleport while strolling: the packet arrives with the loop
        // running, the history full of the client's own input, and the two
        // corrections far enough apart to reach both paths.
        if (reconcile_tick == 68) {
          char command[96];
          std::snprintf(command, sizeof(command), "/tp %.3f %.3f %.3f", spawn.x + 40.5,
                        spawn.y + 120.0, spawn.z + 0.5);
          session.send_chat(command);
        }
        // The second one 150 ticks later: the tick the last report described has
        // fallen out of the 64-tick history by then, so this one must snap — and
        // the player is still falling from the first, which is the velocity the
        // snap has to drop.
        if (reconcile_tick == reconcile_quiet_from + 150) {
          char command[96];
          std::snprintf(command, sizeof(command), "/tp %.3f %.3f %.3f", spawn.x + 0.5,
                        spawn.y + 4.0, spawn.z + 80.5);
          session.send_chat(command);
        }
        ++reconcile_tick;
        // A few frames after the second correction, so the summary is filled
        // from a loop that really ended rather than one cut off mid-step.
        if (reconcile_seen >= 2 && ++reconcile_settled > 20) {
          out.reconcile_final = true;
          quit = true;
        }
      }
      if (shapes_scripted) {
        char command[192];
        switch (shape_phase) {
          case 0:
            // The shapes first: the landing and the walk both need them. A plain
            // name is the block's default state (a bottom slab, a stair facing
            // north with `shape=straight`, a stone cube, and a fence with no
            // connections — its post), which is exactly the geometry this smoke
            // asks about.
            if (shape_tick < 5)
              break;
            std::snprintf(command, sizeof(command), "/setblock %d %d %d oak_slab",
                          shape_slab[0], shape_slab[1], shape_slab[2]);
            session.send_chat(command);
            std::snprintf(command, sizeof(command), "/setblock %d %d %d oak_stairs",
                          shape_stair[0], shape_stair[1], shape_stair[2]);
            session.send_chat(command);
            std::snprintf(command, sizeof(command), "/setblock %d %d %d stone",
                          shape_stone[0], shape_stone[1], shape_stone[2]);
            session.send_chat(command);
            std::snprintf(command, sizeof(command), "/setblock %d %d %d oak_fence",
                          shape_fence[0], shape_fence[1], shape_fence[2]);
            session.send_chat(command);
            shape_phase = 1;
            shape_tick = 0;
            break;
          case 1: {
            // Every block update is in the store; stand above the slab.
            const int* const placed[] = {shape_slab, shape_stair, shape_stone, shape_fence};
            bool all_placed = true;
            for (const int* cell : placed)
              all_placed =
                  all_placed && block_shape_at(world_store, cell[0], cell[1], cell[2]).count > 0;
            if (all_placed) {
              std::snprintf(command, sizeof(command), "/tp %.3f %.3f %.3f",
                            shape_slab[0] + 0.5, shape_slab_top + 2.0, shape_slab[2] + 0.5);
              session.send_chat(command);
              shape_phase = 2;
              shape_tick = 0;
            }
            break;
          }
          case 2:
            // The slab's own top is the landing: half a block above its base.
            if (player.on_ground && std::fabs(player.y - shape_slab_top) < 0.01) {
              out.shape_slab_y = player.y;
              shape_phase = 3;
              shape_tick = 0;
            }
            break;
          case 3:
            // The step is another 0.5 above the base the walk is already on, so
            // vanilla's 0.6 auto-step carries the player onto its top: the walk
            // ends the first frame the feet are on that top, before the step's
            // far edge is crossed. The threshold is the step's own 0.5, not a
            // part-way height, so half a climb cannot pass for one.
            if (player.on_ground && player.y > shape_slab_top + 0.49) {
              out.shape_step_z = player.z;
              out.shape_step_y = player.y;
              // Keep walking: the step's top is level with the stone north of
              // it, so the walk crosses onto the stone and reaches the fence.
              shape_phase = 4;
              shape_tick = 0;
            } else if (shape_tick > 90) {
              // Long enough to cross the 0.8 to the face and climb it (about a
              // dozen ticks); still at the base's height means the step was not
              // taken. Name that here instead of leaving it to the 900-tick
              // ceiling, whose message is about scenes that never settled at
              // all.
              out.world_error = "the walk did not climb the stair's step";
              quit = true;
            }
            break;
          case 4:
            // On the step's top and still walking north. The fence's post is
            // 6..10 px into its cell, so the leading face is 0.375 in and a
            // 0.3-wide box stops with its centre 0.675 into the cell — where a
            // cube would have stopped it at 1.3, and a shape low enough to step
            // would have been climbed. `on_ground` is the stone's or the step's
            // top and `vz` zero is the sweep that hit the post.
            if (player.on_ground && player.vz == 0.0 && shape_tick > 1) {
              out.shape_fence_z = player.z;
              out.shape_fence_y = player.y;
              shape_phase = 5;
              shape_tick = 0;
            } else if (shape_tick > 90) {
              out.world_error = "the walk did not stop at the fence's post";
              quit = true;
            }
            break;
          case 5:
            // Take the fence away and lay two more stones north, with a pane on
            // the far one: the walk that stopped at the fence continues over
            // them and meets the pane's post.
            if (shape_tick == 1) {
              std::snprintf(command, sizeof(command), "/setblock %d %d %d air",
                            shape_fence[0], shape_fence[1], shape_fence[2]);
              session.send_chat(command);
              for (int step = 1; step <= 2; ++step) {
                std::snprintf(command, sizeof(command), "/setblock %d %d %d stone",
                              shape_slab[0], shape_slab[1], shape_slab[2] - 2 - step);
                session.send_chat(command);
              }
              std::snprintf(command, sizeof(command), "/setblock %d %d %d glass_pane",
                            shape_pane[0], shape_pane[1], shape_pane[2]);
              session.send_chat(command);
              break;
            }
            // All of it is in the store: the fence gone, the two stones and the
            // pane present.
            if (block_shape_at(world_store, shape_fence[0], shape_fence[1],
                               shape_fence[2]).count == 0 &&
                block_shape_at(world_store, shape_slab[0], shape_slab[1],
                               shape_slab[2] - 3).count > 0 &&
                block_shape_at(world_store, shape_slab[0], shape_slab[1],
                               shape_slab[2] - 4).count > 0 &&
                block_shape_at(world_store, shape_pane[0], shape_pane[1],
                               shape_pane[2]).count > 0) {
              shape_phase = 6;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the pane and the stones after the fence never arrived";
              quit = true;
            }
            break;
          case 6:
            // The pane's post is 7..9 px into its cell, so the 0.6-wide box
            // stops with its centre 0.8625 into the cell — where a cube would
            // have stopped it at the cell's face. The pane is a whole block
            // tall, so there is no 0.6 step onto it.
            if (player.on_ground && player.vz == 0.0 && shape_tick > 1 &&
                player.z < static_cast<double>(shape_pane[2]) + 1.0) {
              out.shape_pane_z = player.z;
              out.shape_pane_y = player.y;
              shape_phase = 7;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the walk did not stop at the pane's post";
              quit = true;
            }
            break;
          case 7:
            // Swap the pane for a closed gate (the command sets the default
            // facing, north, so its plane is thin in z). Standing still while
            // the update lands keeps the walk clear of the new box.
            if (shape_tick == 1) {
              std::snprintf(command, sizeof(command), "/setblock %d %d %d air",
                            shape_pane[0], shape_pane[1], shape_pane[2]);
              session.send_chat(command);
              std::snprintf(command, sizeof(command), "/setblock %d %d %d stone",
                            shape_gate[0], shape_gate[1] - 1, shape_gate[2]);
              session.send_chat(command);
              std::snprintf(command, sizeof(command), "/setblock %d %d %d oak_fence_gate",
                            shape_gate[0], shape_gate[1], shape_gate[2]);
              session.send_chat(command);
              break;
            }
            if (block_shape_at(world_store, shape_pane[0], shape_pane[1],
                               shape_pane[2]).count == 0 &&
                block_shape_at(world_store, shape_gate[0], shape_gate[1] - 1,
                               shape_gate[2]).count > 0 &&
                block_shape_at(world_store, shape_gate[0], shape_gate[1],
                               shape_gate[2]).count > 0) {
              shape_phase = 8;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the closed gate never replaced the pane";
              quit = true;
            }
            break;
          case 8:
            // A closed gate is a 4-px plane across the middle of the cell and
            // 1.5 tall, so a walk from the south stops with its centre 0.925
            // into the cell — the same contact a fence post makes, where a cube
            // would have stopped it at 1.3 — and is not lifted over it. (An
            // open gate has no collision at all; the unit test checks that half.)
            if (player.on_ground && player.vz == 0.0 && shape_tick > 1 &&
                player.z < static_cast<double>(shape_gate[2]) + 1.0) {
              out.shape_gate_z = player.z;
              out.shape_gate_y = player.y;
              shape_phase = 9;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the walk did not stop at the closed gate";
              quit = true;
            }
            break;
          case 9:
            // Take the gate away, lay a stone under the door and one beyond it
            // and set it. The command takes only int and bool properties, so
            // this is the default north-facing lower half, its panel against
            // the cell's south face.
            if (shape_tick == 1) {
              std::snprintf(command, sizeof(command), "/setblock %d %d %d air",
                            shape_gate[0], shape_gate[1], shape_gate[2]);
              session.send_chat(command);
              for (int step = 0; step < 2; ++step) {
                std::snprintf(command, sizeof(command), "/setblock %d %d %d stone",
                              shape_door[0], shape_door[1] - 1, shape_door[2] - step);
                session.send_chat(command);
              }
              std::snprintf(command, sizeof(command), "/setblock %d %d %d oak_door",
                            shape_door[0], shape_door[1], shape_door[2]);
              session.send_chat(command);
              break;
            }
            // The stones are there too: the box crosses into the door's cell to
            // reach the panel, so the stop needs a floor under it.
            if (block_shape_at(world_store, shape_gate[0], shape_gate[1],
                               shape_gate[2]).count == 0 &&
                block_shape_at(world_store, shape_door[0], shape_door[1] - 1,
                               shape_door[2] - 1).count > 0 &&
                block_shape_at(world_store, shape_door[0], shape_door[1] - 1,
                               shape_door[2]).count > 0 &&
                block_shape_at(world_store, shape_door[0], shape_door[1],
                               shape_door[2]).count > 0) {
              // Stand on the far stone: the walk has to meet the panel from its
              // own side to see the 3 px.
              std::snprintf(command, sizeof(command), "/tp %.3f %.3f %.3f",
                            shape_door[0] + 0.5, static_cast<double>(shape_door[1]),
                            shape_door[2] - 0.5);
              session.send_chat(command);
              shape_phase = 10;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the shut door never replaced the gate";
              quit = true;
            }
            break;
          case 10:
            // Only once the server's position packet has put the feet on that
            // stone does the southward walk start. The reconcile replays the
            // ticks its history holds past the packet's tick, so the landing can
            // be a little off the teleport's centre: accept the stone's cell.
            if (player.on_ground &&
                std::fabs(player.y - static_cast<double>(shape_door[1])) < 0.01 &&
                player.z < static_cast<double>(shape_door[2]) - 0.1 &&
                player.z > static_cast<double>(shape_door[2]) - 1.1) {
              shape_phase = 11;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the teleport behind the door never landed";
              quit = true;
            }
            break;
          case 11:
            // The panel stands against the cell's south face, 13 px in from the
            // north one, so the 0.6-wide box crosses the boundary and stops with
            // its centre 0.5125 in — the panel's 0.8125 face less the 0.3
            // half-width, where a cube's face at the boundary would have left it
            // 0.3 outside. The feet still on the door's own floor is what
            // separates this stop from one reached after falling off the stones.
            if (player.on_ground && player.vz == 0.0 && shape_tick > 1 &&
                std::fabs(player.y - static_cast<double>(shape_door[1])) < 0.01 &&
                player.z > static_cast<double>(shape_door[2]) + 0.4) {
              out.shape_door_z = player.z;
              out.shape_door_y = player.y;
              shape_phase = 12;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the walk did not stop at the shut door's panel";
              quit = true;
            }
            break;
          case 12:
            // Take the door away and stand a chest in the cell beyond it, on the
            // stone the door was laid on: the walk can then go on north.
            if (shape_tick == 1) {
              std::snprintf(command, sizeof(command), "/setblock %d %d %d air",
                            shape_door[0], shape_door[1], shape_door[2]);
              session.send_chat(command);
              std::snprintf(command, sizeof(command), "/setblock %d %d %d chest",
                            shape_chest[0], shape_chest[1], shape_chest[2]);
              session.send_chat(command);
              break;
            }
            if (block_shape_at(world_store, shape_door[0], shape_door[1],
                               shape_door[2]).count == 0 &&
                block_shape_at(world_store, shape_chest[0], shape_chest[1],
                               shape_chest[2]).count > 0) {
              shape_phase = 13;
              shape_tick = 0;
            } else if (shape_tick > 120) {
              out.world_error = "the chest never replaced the shut door";
              quit = true;
            }
            break;
          case 13:
            // The chest's near face is inset 1 px from the cell's boundary, so
            // the walk gets past where a cube's face would have stopped it:
            // its centre ends 1.2375 into the cell (a cube: 1.3). Fourteen
            // pixels is above the 0.6 step, so the feet stay on the stone.
            if (player.on_ground && player.vz == 0.0 && shape_tick > 1 &&
                player.z < static_cast<double>(shape_chest[2]) + 1.3) {
              out.shape_chest_z = player.z;
              out.shape_chest_y = player.y;
              out.shape_final = true;
              quit = true;
            } else if (shape_tick > 120) {
              out.world_error = "the walk did not stop at the chest's inset face";
              quit = true;
            }
            break;
        }
        if (!out.shape_final && shape_tick > 900) {
          out.world_error = "the shape smoke never settled on its blocks";
          quit = true;
        }
        ++shape_tick;
      }
    }
    if (have_world) {
      // The world frame is the client's own buffer: the rasteriser writes every
      // pixel (sky, terrain, fog), so the renderer's clear and present are not
      // used for it and cannot draw over it.
      SDL_LockSurface(surface);
      const auto render_start = std::chrono::steady_clock::now();
      const std::size_t pixels = static_cast<std::size_t>(options.width) *
                                 static_cast<std::size_t>(options.height);
      auto* frame = static_cast<std::uint32_t*>(surface->pixels);
      const std::vector<const std::vector<MeshQuad>*> no_batches;
      render_world_batches(frame, options.width, options.height, atlas,
                           world_mesh != nullptr ? world_mesh->batches() : no_batches,
                           world_camera, &world_stats,
                           billboards.empty() ? nullptr : &billboards);
      out.render_ms += std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - render_start)
                           .count();
      if (window != nullptr)
        draw_crosshair(frame, options.width, options.height);
      // The hotbar is the server's inventory: a window always draws it, and the
      // inventory smoke run draws it offscreen so a test can read it. The other
      // smoke frames stay pure terrain, which is what they compare.
      if (window != nullptr || options.world_inventory) {
        HotbarStats hotbar;
        draw_hotbar(frame, options.width, options.height, session.inventory(), atlas, &hotbar);
        out.hotbar_slots_drawn = hotbar.slots;
        out.hotbar_icons = hotbar.icons;
        out.hotbar_pixels = hotbar.pixels;
      }
      // A block menu the server opened draws over the world and the hotbar: its
      // title, the container's own slots and the player's inventory below them.
      if (session.container().open()) {
        ContainerScreenStats screen;
        draw_container_screen(frame, options.width, options.height, session.container(), atlas,
                              &screen);
        out.container_window = session.container().window;
        out.container_menu = session.container().menu_type;
        out.container_title = session.container().title;
        out.container_slots = session.container().slots_reported;
        out.container_updates = session.container().updates;
        out.container_items = session.container().non_empty();
        out.container_screen_slots = screen.slots;
        out.container_screen_icons = screen.icons;
        out.container_screen_pixels = screen.pixels;
        out.furnace_screen_flame = screen.flame_pixels;
        out.furnace_screen_progress = screen.progress_pixels;
      }
      if (out.frames == 0) {
        first_frame.assign(frame, frame + pixels);
      } else {
        out.frame_stable = first_frame.size() == pixels &&
                           std::equal(first_frame.begin(), first_frame.end(), frame);
      }
      SDL_UnlockSurface(surface);
      // A removal run keeps this frame, waits for the server to take the entity
      // away, and lets the next one draw the world without it: the store is the
      // only thing that changed, so the difference between the two images is the
      // billboard the entity owned.
      if (options.world_entities && !options.entity_removed_screenshot.empty()) {
        if (frame_index == 0 && entity_frame.empty()) {
          entity_frame.assign(frame, frame + pixels);
          // The first frame's own billboards, before the removal is waited for:
          // the summary's entity_billboards/pixels describe this image.
          out.entity_billboards = world_stats.billboards;
          out.entity_pixels = world_stats.billboard_pixels;
          if (!options.screenshot.empty())
            entity_frame_written = write_ppm(
                entity_frame.data(), static_cast<std::size_t>(options.width) * 4,
                options.width, options.height, options.screenshot, &entity_frame_colours,
                &entity_frame_error);
          if (!session.entities().empty()) {
            const int removals_before = session.entity_removals();
            pump_until([&] { return session.entities().empty(); }, options.entity_wait_ms,
                       &out.entity_removed_wait_ms);
            out.entity_removed_seen = session.entities().empty() &&
                                      session.entity_removals() > removals_before;
          }
          record_held(session.entities(), &out.entity_held_after_removal,
                      &out.entity_held_after_removal_types);
        } else if (frame_index == 1 && entity_removed_frame.empty()) {
          entity_removed_frame.assign(frame, frame + pixels);
          out.entity_removed_billboards = world_stats.billboards;
          out.entity_removed_pixels = world_stats.billboard_pixels;
        }
      }
    } else {
      SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0xFF);
      SDL_RenderClear(renderer);
      if (options.scene)
        draw_scene(renderer, options.width, options.height,
                   have_atlas ? &scene_textures : nullptr);
      else if (options.atlas_smoke)
        draw_atlas_smoke(renderer, options.width, options.height,
                         have_atlas ? &scene_textures : nullptr, options.atlas_mip);
      else
        draw_menu(renderer, options.width, options.height, menu, &resources);
      SDL_RenderPresent(renderer);
    }
    ++out.frames;
    if (window != nullptr) {
      // Recompute the hit rects per event: a press can change the screen, and
      // the two screens put their buttons in different places.
      const auto hit_at = [&](float x, float y) {
        return menu_button_at(menu_layout(options.width, options.height, menu.screen), x, y);
      };
      SDL_Event event;
      while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT) {
          quit = true;
        } else if (have_world) {
          // Click to capture the mouse; motion is relative while captured.
          // Movement itself is read from SDL's key state once per frame.
          if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
              event.button.button == SDL_BUTTON_LEFT && !mouse_captured) {
            mouse_captured = SDL_SetWindowRelativeMouseMode(window, true);
            // The capture call usually warps the cursor to the window centre;
            // on some platforms that warp arrives as a relative motion event.
            // Skip motion for the rest of this frame, not the first real move.
            ignore_motion_this_frame = mouse_captured;
          } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && mouse_captured &&
                     !session.container().open()) {
            // A click while a block menu is open belongs to that screen, not to
            // the crosshair behind it — which is also what stops a click from
            // breaking the chest the window shows. Sending it to the menu is the
            // next slice.
            // A click is the crosshair's block: one voxel clip from the camera the
            // frame is drawn from, i.e. the same walk the server's own projectiles
            // use. Creative breaks on START_DESTROY_BLOCK; survival tracks the dig
            // and finishes it on release, because mining time is not modelled yet
            // (that is 14C's mining slice, not this one).
            const BlockPick pick =
                pick_block(world_store, world_camera.x, world_camera.y, world_camera.z,
                           world_camera.yaw, world_camera.pitch);
            if (!pick.hit) {
              // Nothing in reach: the click is not a dig and not a placement.
            } else if (event.button.button == SDL_BUTTON_LEFT) {
              session.dig(LiveSession::kDigStart, pick.x, pick.y, pick.z, pick.face);
              if (spawn.gamemode != 1)
                dig_target = pick;
            } else if (event.button.button == SDL_BUTTON_RIGHT) {
              session.place_block(pick.x, pick.y, pick.z, pick.face, pick.cursor);
            }
          } else if (event.type == SDL_EVENT_MOUSE_BUTTON_UP && dig_target.hit &&
                     event.button.button == SDL_BUTTON_LEFT) {
            session.dig(LiveSession::kDigStop, dig_target.x, dig_target.y, dig_target.z,
                        dig_target.face);
            dig_target = BlockPick{};
          } else if (event.type == SDL_EVENT_KEY_DOWN && event.key.key >= SDLK_1 &&
                     event.key.key <= SDLK_9) {
            // 1..9 select a hotbar slot; the server owns what is in it.
            session.set_held_slot(static_cast<int>(event.key.key - SDLK_1));
          } else if (event.type == SDL_EVENT_MOUSE_MOTION && mouse_captured) {
            if (!ignore_motion_this_frame) {
              player.yaw += event.motion.xrel * kLookDegreesPerPixel;
              player.pitch = std::clamp(
                  player.pitch + event.motion.yrel * kLookDegreesPerPixel, -90.0f, 90.0f);
            }
          } else if (event.type == SDL_EVENT_KEY_DOWN &&
                     event.key.key == SDLK_ESCAPE && mouse_captured) {
            // Escape leaves the container screen first, as the game's does, and
            // only then releases the mouse: the close is the server's packet,
            // so its own close and this one cannot disagree.
            if (session.container().open())
              session.close_container();
            SDL_SetWindowRelativeMouseMode(window, false);
            mouse_captured = false;
            ignore_motion_this_frame = false;
          } else if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
            SDL_SetWindowRelativeMouseMode(window, false);
            mouse_captured = false;
            ignore_motion_this_frame = false;
          }
        } else if (event.type == SDL_EVENT_MOUSE_MOTION) {
          menu.hovered = hit_at(event.motion.x, event.motion.y);
          if (menu.hovered >= 0 && menu_button_enabled(menu.screen, menu.hovered))
            menu.selected = menu.hovered;
        } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                   event.button.button == SDL_BUTTON_LEFT) {
          const int hit = hit_at(event.button.x, event.button.y);
          if (hit >= 0)
            quit = activate(hit);
        } else if (event.type == SDL_EVENT_KEY_DOWN) {
          const int count = menu_layout(options.width, options.height, menu.screen).count;
          switch (event.key.key) {
            case SDLK_ESCAPE:
              // The title does not close on Escape, as vanilla's does not; a
              // submenu returns to it.
              if (menu.screen != MenuScreen::Title)
                back_to_title();
              break;
            case SDLK_TAB:
              focus_step(count, (event.key.mod & SDL_KMOD_SHIFT) != 0 ? -1 : 1);
              break;
            case SDLK_DOWN:
            case SDLK_RIGHT:
              focus_step(count, 1);
              break;
            case SDLK_UP:
            case SDLK_LEFT:
              focus_step(count, -1);
              break;
            case SDLK_RETURN:
            case SDLK_KP_ENTER:
            case SDLK_SPACE:
              if (menu.selected >= 0)
                quit = activate(menu.selected);
              break;
            default:
              break;
          }
        }
      }
      ignore_motion_this_frame = false;
      SDL_Surface* screen = SDL_GetWindowSurface(window);
      if (screen != nullptr) {
        SDL_BlitSurface(surface, nullptr, screen, nullptr);
        SDL_UpdateWindowSurface(window);
      }
      // Presenting already waits for the display, so sleep only what is left of
      // the frame; the last stretch is taken in short steps, which keeps the
      // wake-up overshoot well under a millisecond.
      Uint64 now = SDL_GetTicksNS();
      while (now < next_frame) {
        const Uint64 remaining = next_frame - now;
        if (remaining > 3000000)
          SDL_DelayNS(remaining - 2000000);
        else if (remaining > 300000)
          SDL_DelayNS(remaining - 200000);
        // The last fifth of a millisecond is spun out: a sleep that short
        // overshoots by more than the time it was meant to take.
        now = SDL_GetTicksNS();
      }
      // A late frame does not shift every later one: each deadline is the
      // previous plus exactly one frame, and a stall past a whole frame starts
      // a fresh schedule instead of an unreachable catch-up burst.
      next_frame += kFrameNanoseconds;
      if (now > next_frame + kFrameNanoseconds)
        next_frame = now + kFrameNanoseconds;
    }
  }

  if (have_world) {
    out.camera[0] = player.x;
    out.camera[1] = player.y + kPlayerEyeHeight;
    out.camera[2] = player.z;
    out.camera[3] = player.yaw;
    out.camera[4] = player.pitch;
    sync_world_summary();
    sync_inventory(session);
    sync_container(session);
    out.stream_positions_sent = session.positions_sent();
    out.reconcile_packets = reconcile_seen;
    if (!session.alive() && out.world_error.empty())
      out.world_error = session.error();
    if (scripted && reconcile_seen < 2 && out.world_error.empty())
      out.world_error = "the reconcile smoke waited for two teleports and saw " +
                        std::to_string(reconcile_seen);
  }

  // The entity smoke already wrote the frame it kept (before waiting for the
  // removal); the removed frame is written here, because the surface holds only
  // the last one. Every other run writes the surface.
  bool screenshot_written = true;
  if (!entity_frame.empty()) {
    if (!options.screenshot.empty()) {
      if (entity_frame_written) {
        distinct = entity_frame_colours;
      } else {
        screenshot_written = false;
        error = entity_frame_error.empty() ? "the first frame was not written"
                                           : entity_frame_error;
      }
    }
    if (screenshot_written && !entity_removed_frame.empty() &&
        !options.entity_removed_screenshot.empty()) {
      int removed_distinct = 0;
      screenshot_written = write_ppm(entity_removed_frame.data(),
                                     static_cast<std::size_t>(options.width) * 4,
                                     options.width, options.height,
                                     options.entity_removed_screenshot, &removed_distinct,
                                     &error);
    }
  } else if (!options.screenshot.empty()) {
    // SDL3's lock is a bool (true on success), not the int SDL2's was.
    if (!SDL_LockSurface(surface)) {
      screenshot_written = false;
      error = std::string("cannot lock the surface: ") + SDL_GetError();
    } else {
      screenshot_written =
          write_ppm(static_cast<const std::uint32_t*>(surface->pixels),
                    static_cast<std::size_t>(surface->pitch), surface->w, surface->h,
                    options.screenshot, &distinct, &error);
      SDL_UnlockSurface(surface);
    }
  }
  if (!screenshot_written) {
    if (window != nullptr)
      SDL_DestroyWindow(window);
    destroy_scene_textures(&scene_textures);
    destroy_menu_resources(&resources);
    SDL_DestroyRenderer(renderer);
    SDL_DestroySurface(surface);
    SDL_Quit();
    return fail(std::move(error));
  }

  if (window != nullptr)
    SDL_DestroyWindow(window);
  destroy_scene_textures(&scene_textures);
  destroy_menu_resources(&resources);
  SDL_DestroyRenderer(renderer);
  SDL_DestroySurface(surface);
  SDL_Quit();

  out.ok = true;
  out.distinct_colours = distinct;
  out.world_quads_drawn = world_stats.quads;
  out.entity_spawns = session.entity_spawns();
  out.entity_removals = session.entity_removals();
  out.entity_moves = std::max(out.entity_moves, session.entity_moves());
  out.entity_data = session.entity_data();
  // A removal run reports what it held when the first frame was drawn (the
  // smoke set it); every other run reports the store as it ended.
  if (!options.world_entities)
    record_held(session.entities(), &out.entity_held, &out.entity_held_types);
  // A removal run's world_stats are the last frame's (drawn without the entity);
  // the run recorded the frame with it above.
  if (options.entity_removed_screenshot.empty()) {
    out.entity_billboards = world_stats.billboards;
    out.entity_pixels = world_stats.billboard_pixels;
  }
  out.world_triangles = world_stats.triangles;
  out.world_pixels = world_stats.pixels;
  *summary = std::move(out);
  return 0;
#endif
}

} // namespace mc::client
