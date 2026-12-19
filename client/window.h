// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 14B: the native client's first frame (docs/NATIVE-CLIENT.md §7).
//
// The scene here is deliberately a placeholder — a sky gradient, a sun and a
// ground of the game's own block textures from the prepared cache — because
// 14B's real content is chunk meshing, which arrives on top of this frame loop. What this
// file owns is the part that must be right first: a surface the renderer draws
// into, one deterministic image from it, and (when a display exists) a window
// that presents that surface.
//
// Rendering always goes through a software surface, so the same code produces
// the same pixels with or without a window, and `ctest -R client-window` can
// check the frame headless with SDL's dummy video driver.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "menu.h"

namespace mc::client {

struct WindowOptions {
  std::string launcher_settings;
  bool multiplayer_smoke = false;
  bool singleplayer_smoke = false;
  // Scripted menu input smoke (`--menu-input-smoke`): click every title and
  // settings button and step through the language rows with synthetic events,
  // then report the settings it saved. Needs a fresh --launcher-settings dir.
  bool menu_input_smoke = false;
  // Scripted local-container window-input smoke (`--local-container-input-smoke`):
  // creates a chest, opens it and drives hover, left/right clicks, Shift quick
  // move, number-key swap and Escape through the real SDL event queue. Its HUD
  // rendered-frame probe requires the solid-colour HUD probe sprites supplied
  // by tests/local_container_input_test.py.
  bool local_container_input_smoke = false;
  int width = 960;
  int height = 540;
  // Frames rendered before the window closes itself; 0 means "until the window
  // is closed", which is what an interactive run wants.
  int frames = 1;
  // False draws the title screen (the client's first frame); true draws the
  // placeholder in-world scene.
  bool scene = false;
  // Empty means "do not write an image". A PPM (P6) is written otherwise.
  std::string screenshot;
  // Draw the block atlas itself, one texel per pixel, instead of a screen. This
  // is how the atlas's own pixels are checked against the cache's textures.
  bool atlas_smoke = false;
  // Which mip level `atlas_smoke` draws: 0 is the atlas itself, 1..4 its halved
  // levels (128, 64, 32, 16 texels square).
  int atlas_mip = 0;
  // Read textures from the installed profile. Empty searches standard game locations.
  // The asset index stores references and integrity metadata only.
  std::string minecraft_dir;
  // Asset cache root (`asset_cache.h`). Empty means the per-user default.
  std::string cache_root;
  // False renders offscreen only — no window, no display needed.
  bool open_window = false;
  // Which menu the window opens on. The title screen is the default; the list
  // screens are reachable through it, and a smoke run can start on either.
  MenuScreen menu_screen = MenuScreen::Title;
  // The world view (Phase 14B steps 3–5): join a server, draw the spawn chunk
  // batch, then keep the session open and stream the columns the server sends
  // as the player walks. Input moves the camera locally with mouse look, WASD,
  // sprint and jump, and the position is reported to the server at 20 Hz so it
  // moves the chunk centre with the player. The mesh is rebuilt per column and
  // the renderer reads it in place.
  bool world = false;
  // Streaming smoke run: walk forward this many blocks before the first frame,
  // on a fixed 1/60 s step, polling and remeshing as the chunks arrive. 0 draws
  // the spawn batch as it stands. `--world-stream` sets it.
  double world_walk_blocks = 0;
  // Server-reconcile smoke run (`--world-reconcile`): the frame loop itself on a
  // fixed 1/60 s step, walking forward and reporting at 20 Hz while the server's
  // own /tp command moves the player mid-play, then reporting the folded packet,
  // the replay and the snap it took. Needs `world` and a screenshot path.
  bool world_reconcile = false;
  // Per-shape collision smoke run (`--world-shapes`): the frame loop itself on a
  // fixed 1/60 s step, asking the server's own /setblock to put a slab and a
  // straight stair in the air and its /tp to stand the player above the slab:
  // the landing is the slab's own top and the walk back into the stair climbs
  // the step. Needs `world` and a screenshot path.
  bool world_shapes = false;
  // Block-interaction smoke run: look straight down, break the block under the
  // player, wait for the server's block update, then place one back into the
  // hole from the block below it. `--world-interact` sets it (with `screenshot`).
  bool world_interact = false;
  // Entity smoke run: wait for the server to pair this client with an entity,
  // turn to it, wait for one position sync, then let the one frame the run draws
  // show it as a billboard. `--world-entities` sets it (with `screenshot`).
  bool world_entities = false;
  // Inventory smoke run (14C): wait for the server's player-menu content and the
  // slot update that answers the creative seed, then let the one frame draw the
  // hotbar from that inventory. `--world-inventory` sets it (with `screenshot`).
  bool world_inventory = false;
  // Container-screen smoke run (14C): place a chest through the real click path,
  // open it, wait for the server's open_screen and the content packet that fills
  // it, then let the one frame draw that screen. `--world-container` sets it.
  bool world_container = false;
  // Furnace smoke run (14C's data slots): place a furnace, open it, feed it coal
  // and cobblestone through real menu clicks, and wait for the server's
  // container_set_data to fill in the flame and the cooking meter.
  // `--world-furnace` sets it.
  bool world_furnace = false;
  // Drag smoke run (14C's click types): place a chest, then drag one stack
  // across its slots with a right drag and another with a left drag, and gather
  // the lot back onto the cursor with a double-click. `--world-drag` sets it.
  bool world_drag = false;
  // How long the container and furnace smokes wait for the server to answer.
  int container_wait_ms = 10000;
  // Where the post-removal frame goes. When set, the run draws two frames: the
  // first with the entity, then — after the server removes it — one without, so
  // a test can see the billboard leave as well as arrive.
  std::string entity_removed_screenshot;
  // How long those waits are allowed to take: the summon and the kill come from
  // another connection, so neither packet is on the wire when the run starts.
  int entity_wait_ms = 15000;
  std::string profile;
  bool safe_mode = false;
  // Native client mods directory (`--mods`). Empty loads no mods.
  std::string mods_dir;
  // Offscreen loader/UI smoke (`--mod-smoke <ppm>`): tick once and dispatch one
  // world frame through the real client host path to a software surface.
  bool mod_smoke = false;
  std::string host = "127.0.0.1";
  std::uint16_t port = 25565;
  std::string name = "NativeClient";
};

struct WindowSummary {
  bool multiplayer_returned = false;
  bool singleplayer_returned = false;
  // The scripted menu input smoke: every check passed, the first failure, the
  // checks run, and the settings the run left saved.
  bool menu_input_ok = false;
  bool menu_probe_cancelled = false;
  std::string menu_error;
  int menu_checks = 0;
  int menu_checks_passed = 0;
  // The scripted local-container input smoke.
  bool local_container_input_ok = false;
  std::string local_container_input_error;
  int local_container_input_checks = 0;
  int local_container_input_checks_passed = 0;
  // Rendered-frame HUD coverage: true when every checked open-container frame
  // had no crosshair or hotbar probe pixels. The server flag records the
  // screen_open guard path for server containers.
  bool local_container_hud_hidden = false;
  bool server_container_hud_hidden = false;
  // Actual rendered-frame HUD probe for the local-container smoke. The test
  // install gives the HUD solid sentinel sprites, so these count exact pixels
  // in the final frame: open-container frames must have none, and a closed
  // container frame must have both to prove the probe can see them.
  int local_container_hud_frames_checked = 0;
  int local_container_hud_open_crosshair_pixels = 0;
  int local_container_hud_open_hotbar_pixels = 0;
  int local_container_hud_closed_crosshair_pixels = 0;
  int local_container_hud_closed_hotbar_pixels = 0;
  int settings_gui_scale = 0;
  bool settings_hide_splash = false;
  bool settings_reduce_motion = false;
  int settings_panorama_speed = 100;
  int settings_fov = 70;
  bool settings_fullscreen = false;
  std::string settings_language;
  bool ok = false;
  std::string error;
  std::string video_driver;
  int width = 0;
  int height = 0;
  int frames = 0;
  int distinct_colours = 0;
  std::string screenshot;
  bool had_window = false;
  // True when the menu's own textures were loaded from the prepared cache.
  bool vanilla_assets = false;
  // Which cache they came from, or why they are unavailable.
  std::string assets;
  // The block atlas built from that cache: tiles placed, mip levels beyond the
  // base, and either "256x256, 241 tiles, 4 mips" or why there is none.
  int atlas_tiles = 0;
  int atlas_mips = 0;
  std::string atlas;
  std::string atlas_sha1;
  // The player's Panorama Scroll Speed setting, 0..1.
  float panorama_speed = 1.0f;
  // The world view: the server, the spawn batch's size, the mesh built from it
  // and the frame the rasteriser drew.
  bool world = false;
  std::string server;
  int world_chunks = 0;
  int world_sections = 0;
  int world_quads = 0;
  // Quads the frame actually drew (the rest were behind the camera or clipped
  // away). Each one fans into one to three triangles, so `world_triangles` is a
  // multiple of this, never of the whole mesh's quad count.
  int world_quads_drawn = 0;
  int world_triangles = 0;
  long long world_pixels = 0;
  // x, y, z, yaw, pitch of the camera the frame was drawn from.
  double camera[5] = {};
  // The most common block names the cache had no texture for, if any.
  std::vector<std::string> untextured;
  // Mesh build and per-frame rasterisation time in milliseconds (the measured
  // cost of the two halves of the world view).
  double world_ms = 0;
  double render_ms = 0;
  // Streaming (14B step 5): what arrived, what was rebuilt and what was dropped
  // while the session ran.
  int stream_chunks_loaded = 0;
  int stream_chunks_pruned = 0;
  int stream_centre_moves = 0;
  int stream_batches = 0;
  int stream_columns_meshed = 0;
  // The most columns held at once: the cache-radius square, never more.
  int stream_peak_chunks = 0;
  // Position packets sent at the 20 Hz cadence: what tells the server to move
  // its chunk centre, so a stream that never starts shows up here first.
  int stream_positions_sent = 0;
  // Server-authoritative reconciliation (14C-5) as the smoke run saw it: the
  // position packets that arrived mid-play, the relative bits the first carried,
  // its body, the folded absolute position, the local state the correction
  // replaced and the state it took, plus whether the second packet reached the
  // snap path and what it did to the carried velocity.
  int reconcile_packets = 0;
  unsigned int reconcile_relative_bits = 0;
  double reconcile_packet[3] = {};
  double reconcile_folded[3] = {};
  double reconcile_before[3] = {};
  double reconcile_after[3] = {};
  int reconcile_replayed = 0;
  int reconcile_snapped = 0;
  double reconcile_velocity_before = 0.0;
  double reconcile_velocity_after = 0.0;
  bool reconcile_final = false;
  // Per-shape collision, auto-step, fences, walls, panes, gates, doors and
  // chests (14C-6..14C-11) as the shape smoke saw it: the stair's cell, the feet's
  // height standing on the slab's own top, the feet's height and z where the
  // walk stepped onto the stair's step, the fence's cell with the feet's height
  // and z where its post stopped the walk, and then the pane's, the closed
  // gate's and the shut door's cells with the feet's height and z their boxes
  // stopped the walk at. Without the step the feet would stay half a block
  // lower and the walk would stop at the step's face; without the fence's,
  // pane's, gate's or door's own boxes the walk would have stopped at a cell's
  // face instead of the thin box's — and the door's panel is the one stop on
  // the far side of a cell's boundary, while the chest's inset box stops the
  // walk 1 px past where a cube's face would.
  int shape_cell[3] = {};
  double shape_slab_y = 0.0;
  double shape_step_y = 0.0;
  double shape_step_z = 0.0;
  int shape_fence_cell[3] = {};
  double shape_fence_y = 0.0;
  double shape_fence_z = 0.0;
  int shape_pane_cell[3] = {};
  double shape_pane_y = 0.0;
  double shape_pane_z = 0.0;
  int shape_gate_cell[3] = {};
  double shape_gate_y = 0.0;
  double shape_gate_z = 0.0;
  int shape_door_cell[3] = {};
  double shape_door_y = 0.0;
  double shape_door_z = 0.0;
  int shape_chest_cell[3] = {};
  double shape_chest_y = 0.0;
  double shape_chest_z = 0.0;
  bool shape_final = false;
  // Blocks the streaming smoke run actually walked (a wall can stop it early)
  // and how long it waited for the server to finish the last batch.
  double stream_walk_blocks = 0;
  double stream_wait_ms = 0;
  // The incremental mesh equals a from-scratch mesh of the same columns.
  bool stream_mesh_matches_rebuild = false;
  // Block interaction (14C): the picks the crosshair made, the dig and the
  // placement, the server's block updates and sequence acks, and the round trip
  // each took from packet to applied cell.
  int interact_picks = 0;
  int interact_breaks = 0;
  int interact_places = 0;
  int interact_updates = 0;
  int interact_acks = 0;
  double interact_break_ms = 0;
  double interact_place_ms = 0;
  int interact_cell[3] = {};
  std::string interact_broken;
  std::string interact_placed;
  long long interact_quads_before = 0;
  bool interact_mesh_matches_rebuild = false;
  // Entities (14C): what the relay paired this client with, what the store held,
  // how long the spawn took to arrive, and what the frame drew for it.
  int entity_spawns = 0;
  int entity_removals = 0;
  int entity_moves = 0;
  int entity_data = 0;
  int entity_held = 0;
  // The type ids entity_held counted, in id order. A run that paired with two
  // things reports both (a pig and a player, say) instead of only "2", so a
  // failure names what paired rather than just counting it.
  std::vector<int> entity_held_types;
  int entity_nearest_id = -1;
  int entity_nearest_type = -1;
  double entity_nearest_distance = 0;
  double entity_wait_ms = 0;
  int entity_billboards = 0;
  long long entity_pixels = 0;
  // The second frame of a removal run: the removal that emptied the store, what
  // the store held after it, and what the frame then drew (nothing, if the
  // billboard really left with the entity).
  bool entity_removed_seen = false;
  int entity_held_after_removal = -1;
  // The type ids that count still counted: empty when the kill really emptied
  // the store, and the survivor's own type when it did not.
  std::vector<int> entity_held_after_removal_types;
  double entity_removed_wait_ms = 0;
  int entity_removed_billboards = 0;
  long long entity_removed_pixels = 0;
  // The billboard's 0xRRGGBB colour, so a test can count exactly the pixels the
  // entity owns in the frame it wrote.
  unsigned int entity_colour = 0;
  // Hotbar slots a creative session seeded itself with (see window.cpp: a
  // creative client owns its inventory, and an empty hand cannot place).
  int hotbar_seeded = 0;
  // The player menu the server described (14C's inventory slice): the slots the
  // content packet carried, the packets applied, the hotbar's stacks, what the
  // HUD drew and the item the held slot shows.
  int inventory_slots = 0;
  int inventory_updates = 0;
  int hotbar_items = 0;
  int hotbar_icons = 0;
  int hotbar_slots_drawn = 0;
  long long hotbar_pixels = 0;
  std::string held_item;
  int held_count = 0;
  double inventory_wait_ms = 0;
  // The container screen (14C): the window the server opened (its id, menu type
  // and title), the slots its content packet carried, the item it holds, and
  // what the screen drew for it.
  int container_window = -1;
  int container_menu = -1;
  std::string container_title;
  int container_slots = 0;
  int container_updates = 0;
  int container_items = 0;
  int container_screen_slots = 0;
  int container_screen_icons = 0;
  long long container_screen_pixels = 0;
  double container_wait_ms = 0;
  // A click into the open window (14C-4): the menu slot it named, whether the
  // server's answer emptied it, and how long that took.
  int container_clicks = 0;
  int container_click_slot = -1;
  bool container_click_taken = false;
  double container_click_wait_ms = 0;
  // The second click puts the cursor's stack back into the slot it came from;
  // it is only applied if the cursor packet kept the window's carried stack
  // current (a stale one makes the server resync instead).
  bool container_click_restored = false;
  double container_click_restored_ms = 0;
  // The furnace smoke: the data slots the window holds (the furnace's four
  // timers), what the screen drew from them, and whether the clicks landed.
  int furnace_data_slots = 0;
  int furnace_lit = 0;
  int furnace_lit_total = 0;
  int furnace_cooking = 0;
  int furnace_cooking_total = 0;
  int furnace_screen_flame = 0;
  int furnace_screen_progress = 0;
  double furnace_wait_ms = 0;
  bool furnace_fed = false;
  // The drag smoke: the counts a right drag put in three chest slots and a left
  // drag spread over three more, the cursor's remainder, the double-click
  // gather's total, and the stone left in the menu afterwards.
  int drag_even_a = 0, drag_even_b = 0, drag_even_c = 0;
  int drag_single_a = 0, drag_single_b = 0, drag_single_c = 0;
  int drag_cursor = 0;
  int drag_gathered = 0;
  int drag_chest_stone = 0;
  bool drag_ok = false;
  // The blocks the smoke broke and placed to make the window: the block under
  // the player's feet, then the chest, as the client's own store names them.
  std::string container_broken;
  std::string container_block;
  int container_opens = 0;
  // True when every world frame after the first was byte-identical to it: the
  // renderer reads no clock, so a static batch draws the same pixels.
  bool frame_stable = false;
  std::string world_error;
  // Native client mods: loaded modules and callbacks delivered during the run.
  int mods_loaded = 0;
  int mod_ticks = 0;
  int mod_frames = 0;
};

// Renders the placeholder frame. Returns 0 on success; `summary` is filled on
// both success and failure so the CLI can report what happened.
int run_window(const WindowOptions& options, WindowSummary* summary);

} // namespace mc::client
