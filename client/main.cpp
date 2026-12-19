// SPDX-License-Identifier: GPL-3.0-or-later
//
// `plusmc-client`: the Phase 14A native headless probe. It is a normal C++
// executable linked against the engine's protocol code; no JVM is started or
// embedded.

#include "asset_cache.h"
#include "headless_client.h"
#include "account.h"
#include "window.h"

#include <charconv>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

void usage(const char* program) {
  std::cout << "Usage: " << program << " [options]\n"
            << "\n"
            << "Join a plusmc 777 server with a native C++ headless client.\n"
            << "\n"
            << "Options:\n"
            << "  --host <host>       Server address (default 127.0.0.1)\n"
            << "  --port <port>       Server port (default 25565)\n"
            << "  --name <name>       Offline player name, 1..16 bytes (default NativeClient)\n"
            << "  --chat <message>    Message to send and wait for (default "
               "\"hello from plusmc-client\")\n"
            << "  --no-chat           Join and move without sending chat\n"
            << "  --safe-mode         Decline all companion packs\n"
            << "  --profile <dir>     Per-server profile selected by the launcher\n"
            << "  --mods <dir>        Load mandatory client ABI 1 mods from <dir>\n"
            << "  --mod-smoke <ppm>   Load --mods, tick once, draw one native world frame\n"
            << "                      through the real mod host and write it as a PPM\n"
            << "  --timeout <ms>      Socket receive timeout, 1000..120000 (default 30000)\n"
            << "  --json              Print one machine-readable report\n"
            << "\n"
            << "Window (Phase 14B):\n"
            << "  --window            Open the client window on the title screen and run\n"
            << "                      until it is closed\n"
            << "  --menu-smoke <ppm>  Render the menu offscreen and write it as a PPM\n"
            << "  --menu-screen <id>  Menu to open on: title (default), select-world, multiplayer,\n"
            << "                      language, options, accessibility or video\n"
            << "  --menu-input-smoke  Drive every title and settings button with scripted\n"
            << "                      input and report the saved settings (needs a fresh\n"
            << "                      --launcher-settings directory; for CI)\n"
            << "  --scene             Draw the in-world placeholder scene instead of the menu\n"
            << "  --render-smoke <ppm>\n"
            << "                      Render one placeholder scene frame offscreen and write it\n"
            << "                      as a PPM; works with SDL_VIDEODRIVER=dummy (no display)\n"
            << "  --size <WxH>        Frame size (default 960x540)\n"
            << "  --atlas-smoke       Report the installed block atlas RGB digest in memory\n"
            << "  --atlas-mip <0..4>  Which level --atlas-smoke draws (default 0)\n"
            << "  --world             Join, draw the spawn chunk batch from the live\n"
            << "                      atlas and keep streaming as you walk, in first person\n"
            << "                      until the window is closed (needs --host/--port; click\n"
            << "                      to capture the mouse, WASD to walk, Shift to sprint,\n"
            << "                      Space to jump, Esc releases the mouse)\n"
            << "  --world-smoke <ppm>\n"
            << "                      Render one first-person world frame from a server's\n"
            << "                      spawn batch and write it as a PPM, then exit\n"
            << "  --world-stream <ppm> [--walk <blocks>]\n"
            << "                      Join, walk that many blocks (default 40) so the server\n"
            << "                      streams new chunks, wait for the final square, draw one\n"
            << "                      frame and write it as a PPM, then exit\n"
            << "  --world-reconcile <ppm>\n"
            << "  --world-shapes <ppm>\n"
            << "                      Drive the frame loop itself on a fixed 1/60 s walk\n"
            << "                      while the server teleports the player mid-play, and\n"
            << "                      report the folded packet, the replayed input and the\n"
            << "                      snap that drops its carried velocity\n"
            << "  --world-interact <ppm>\n"
            << "  --world-entities <ppm> [--entity-removed <ppm>] [--entity-wait-ms <ms>]\n"
            << "  --world-inventory <ppm>\n"
            << "  --world-container <ppm> [--container-wait-ms <ms>]\n"
            << "  --world-furnace <ppm>\n"
            << "  --world-drag <ppm>\n"
            << "                      Place a chest, open it and draw the container screen\n"
            << "                      the server opens, then write one frame as a PPM\n"
            << "                      Join, break the block under the player and place a\n"
            << "                      block back into the hole through the real click path,\n"
            << "                      write one frame as a PPM, then exit\n"
            << "  --frames <n>        Frames to render in --window mode (default 0 = until closed)\n"
            << "  --assets <path>     Installed Minecraft directory or version jar for the\n"
            << "                      title screen and world (default: auto-detect)\n"
            << "  --cache <dir>       Asset index root (default: the per-user cache)\n"
            << "\n"
            << "The menu draws only the textures in your own Minecraft install. The\n"
            << "index stores only paths, sizes and hashes. Without installed textures,\n"
            << "a menu run fails and says what is missing.\n"
            << "\n"
            << "Assets (Phase 14B):\n"
            << "  --prepare-assets    Index the installed game without extracting assets\n"
            << "                      and exit. The installation is required at runtime.\n"
            << "  --version <id>      Version id for --prepare-assets (default: the jar's\n"
            << "                      own version.json)\n"
            << "  --help              Show this help\n";
}

bool parse_int(std::string_view text, int minimum, int maximum, int* out) {
  int value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size())
    return false;
  if (value < minimum || value > maximum)
    return false;
  *out = value;
  return true;
}

std::string json_escape(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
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
      if (byte < 0x20) {
        constexpr char kHex[] = "0123456789abcdef";
        out += "\\u00";
        out += kHex[byte >> 4];
        out += kHex[byte & 0x0F];
      } else {
        out += c;
      }
    }
  }
  return out;
}

// A list of integers, for the summaries that carry one (the entity types a run
// held, in id order).
std::string json_ints(const std::vector<int>& values) {
  std::string out = "[";
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0)
      out += ',';
    out += std::to_string(values[i]);
  }
  out += ']';
  return out;
}

void print_json(const mc::client::HeadlessSummary& summary) {
  std::cout << "{\"ok\":" << (summary.ok ? "true" : "false")
            << ",\"protocol\":" << summary.protocol
            << ",\"name\":\"" << json_escape(summary.name) << "\""
            << ",\"compression\":" << summary.compression
            << ",\"brand\":\"" << json_escape(summary.brand) << "\""
            << ",\"registries\":" << summary.registries
            << ",\"tag_bytes\":" << summary.tag_bytes
            << ",\"joined\":" << (summary.joined ? "true" : "false")
            << ",\"entity_id\":" << summary.entity_id
            << ",\"view_distance\":" << summary.view_distance
            << ",\"chunks\":" << summary.chunks
            << ",\"batch_count\":" << summary.batch_count
            << ",\"first_chunk\":[" << summary.first_chunk_x << ","
            << summary.first_chunk_z << "]"
            << ",\"entities\":" << summary.entity_packets
            << ",\"inventory_slots\":" << summary.inventory_slots
            << ",\"system_chats\":" << summary.system_chats
            << ",\"chat_echo\":" << (summary.chat_echo ? "true" : "false")
            << ",\"jvm\":false"
            << ",\"elapsed_ms\":" << summary.elapsed_ms;
  if (!summary.error.empty())
    std::cout << ",\"error\":\"" << json_escape(summary.error) << "\"";
  std::cout << "}\n";
}

void print_human(const mc::client::HeadlessSummary& summary) {
  if (!summary.ok) {
    std::cerr << "plusmc-client: " << summary.error << "\n";
    return;
  }
  std::cout << "plusmc-client: native C++ session, protocol " << summary.protocol
            << ", no JVM\n";
  std::cout << "login: name=" << summary.name;
  if (summary.compression >= 0)
    std::cout << " compression=" << summary.compression;
  std::cout << "\n";
  std::cout << "configuration: brand=" << (summary.brand.empty() ? "(none)" : summary.brand)
            << " registries=" << summary.registries
            << " tags=" << summary.tag_bytes << " bytes\n";
  std::cout << "play: entity=" << summary.entity_id
            << " view_distance=" << summary.view_distance
            << " chunks=" << summary.chunks
            << " batch=" << summary.batch_count
            << " first_chunk=(" << summary.first_chunk_x << "," << summary.first_chunk_z
            << ")\n";
  if (summary.inventory_slots >= 0)
    std::cout << "inventory: " << summary.inventory_slots << " slots\n";
  if (summary.system_chats > 0)
    std::cout << "chat: " << summary.system_chats << " system message(s)"
              << (summary.chat_echo ? ", echo confirmed" : "") << "\n";
  std::cout << "done in " << summary.elapsed_ms << " ms\n";
}

} // namespace

int main(int argc, char** argv) {
  mc::client::HeadlessOptions options;
  mc::client::WindowOptions window_options;
  bool json = false;
  bool window_mode = false;
  bool online = false;
  bool prepare_assets = false;
  std::string prepare_version;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    auto next = [&](std::string_view option) -> std::string_view {
      if (i + 1 >= argc) {
        std::cerr << "plusmc-client: " << option << " needs a value\n";
        return {};
      }
      return argv[++i];
    };

    if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return 0;
    } else if (arg == "--json") {
      json = true;
    } else if (arg == "--no-chat") {
      options.chat.clear();
    } else if (arg == "--host") {
      const std::string_view value = next("--host");
      if (value.empty()) {
        std::cerr << "plusmc-client: --host needs a non-empty value\n";
        return 2;
      }
      options.host.assign(value);
      window_options.host.assign(value);
    } else if (arg == "--port") {
      const std::string_view value = next("--port");
      int port = 0;
      if (!parse_int(value, 1, 65535, &port)) {
        std::cerr << "plusmc-client: --port must be 1..65535\n";
        return 2;
      }
      options.port = static_cast<uint16_t>(port);
      window_options.port = static_cast<uint16_t>(port);
    } else if (arg == "--name") {
      const std::string_view value = next("--name");
      if (value.empty() || value.size() > 16) {
        std::cerr << "plusmc-client: --name must be 1..16 UTF-8 bytes\n";
        return 2;
      }
      options.name.assign(value);
      window_options.name.assign(value);
    } else if (arg == "--chat") {
      const std::string_view value = next("--chat");
      if (value.size() > 256) {
        std::cerr << "plusmc-client: --chat must be at most 256 UTF-8 bytes\n";
        return 2;
      }
      options.chat.assign(value);
    } else if (arg == "--profile") {
      const std::string_view value = next("--profile");
      if (value.empty()) {
        std::cerr << "plusmc-client: --profile needs a non-empty value\n";
        return 2;
      }
      options.profile.assign(value);
      window_options.profile = options.profile;
    } else if (arg == "--mods") {
      const std::string_view value = next("--mods");
      if (value.empty()) {
        std::cerr << "plusmc-client: --mods needs a directory\n";
        return 2;
      }
      window_options.mods_dir.assign(value);
    } else if (arg == "--mod-smoke") {
      const std::string_view value = next("--mod-smoke");
      if (value.empty()) {
        std::cerr << "plusmc-client: --mod-smoke needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.mod_smoke = true;
      window_options.frames = 1;
      window_options.width = 320;
      window_options.height = 180;
      window_options.screenshot.assign(value);
    } else if (arg == "--safe-mode") {
      options.safe_mode = window_options.safe_mode = true;
    } else if (arg == "--timeout") {
      const std::string_view value = next("--timeout");
      if (!parse_int(value, 1000, 120000, &options.timeout_ms)) {
        std::cerr << "plusmc-client: --timeout must be 1000..120000 ms\n";
        return 2;
      }
    } else if (arg == "--online-stdin") {
      online = true;
    } else if (arg == "--launcher-menu") {
      // Older launchers pass this flag. Multiplayer is always in-window now.
    } else if (arg == "--launcher-settings") {
      window_options.launcher_settings = next("--launcher-settings");
    } else if (arg == "--singleplayer-smoke") {
      window_options.singleplayer_smoke = true;
    } else if (arg == "--multiplayer-smoke") {
      window_options.multiplayer_smoke = true;
    } else if (arg == "--menu-input-smoke") {
      window_mode = true;
      window_options.open_window = true;
      window_options.menu_input_smoke = true;
    } else if (arg == "--local-container-input-smoke") {
      window_mode = true;
      window_options.open_window = true;
      window_options.local_container_input_smoke = true;
    } else if (arg == "--window") {
      window_mode = true;
      window_options.open_window = true;
      window_options.frames = 0; // until the window is closed
    } else if (arg == "--scene") {
      window_options.scene = true;
    } else if (arg == "--world") {
      // The world view: the client joins, meshes the spawn batch and draws it in
      // first person. With --window it presents into a window; on its own it
      // renders offscreen (which is what a headless check runs).
      window_mode = true;
      window_options.world = true;
    } else if (arg == "--world-smoke") {
      const std::string_view value = next("--world-smoke");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-smoke needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
    } else if (arg == "--world-stream") {
      const std::string_view value = next("--world-stream");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-stream needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
      if (window_options.world_walk_blocks <= 0)
        window_options.world_walk_blocks = 40.0;
    } else if (arg == "--world-reconcile") {
      const std::string_view value = next("--world-reconcile");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-reconcile needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_reconcile = true;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
      // The run quits itself once both corrections have landed; this is only the
      // cap for a server that never sends one.
      window_options.frames = 4000;
    } else if (arg == "--world-shapes") {
      const std::string_view value = next("--world-shapes");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-shapes needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_shapes = true;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
      // The run quits itself once it has walked into the step; this is only the
      // cap for a server whose blocks never arrive.
      window_options.frames = 4000;
    } else if (arg == "--world-interact") {
      const std::string_view value = next("--world-interact");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-interact needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_interact = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
    } else if (arg == "--world-entities") {
      const std::string_view value = next("--world-entities");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-entities needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_entities = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
    } else if (arg == "--world-inventory") {
      const std::string_view value = next("--world-inventory");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-inventory needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_inventory = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
    } else if (arg == "--world-container") {
      const std::string_view value = next("--world-container");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-container needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_container = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
    } else if (arg == "--world-furnace") {
      const std::string_view value = next("--world-furnace");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-furnace needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_furnace = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
    } else if (arg == "--world-drag") {
      const std::string_view value = next("--world-drag");
      if (value.empty()) {
        std::cerr << "plusmc-client: --world-drag needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.world = true;
      window_options.world_drag = true;
      window_options.frames = 1;
      window_options.width = 640;
      window_options.height = 360;
      window_options.screenshot.assign(value);
    } else if (arg == "--container-wait-ms") {
      const std::string_view value = next("--container-wait-ms");
      if (value.empty()) {
        std::cerr << "plusmc-client: --container-wait-ms needs a number\n";
        return 2;
      }
      window_options.container_wait_ms = std::atoi(std::string(value).c_str());
    } else if (arg == "--entity-removed") {
      const std::string_view value = next("--entity-removed");
      if (value.empty()) {
        std::cerr << "plusmc-client: --entity-removed needs a path\n";
        return 2;
      }
      window_options.entity_removed_screenshot.assign(value);
      // Two frames: the one with the entity and the one after it is gone.
      window_options.frames = 2;
    } else if (arg == "--entity-wait-ms") {
      const std::string_view value = next("--entity-wait-ms");
      int ms = 0;
      if (!parse_int(value, 100, 120000, &ms)) {
        std::cerr << "plusmc-client: --entity-wait-ms must be 100..120000 ms\n";
        return 2;
      }
      window_options.entity_wait_ms = ms;
    } else if (arg == "--walk") {
      const std::string_view value = next("--walk");
      int blocks = 0;
      if (!parse_int(value, 1, 100000, &blocks)) {
        std::cerr << "plusmc-client: --walk must be 1..100000 blocks\n";
        return 2;
      }
      window_options.world_walk_blocks = static_cast<double>(blocks);
    } else if (arg == "--render-smoke") {
      const std::string_view value = next("--render-smoke");
      if (value.empty()) {
        std::cerr << "plusmc-client: --render-smoke needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.scene = true;
      window_options.frames = 1;
      window_options.screenshot.assign(value);
    } else if (arg == "--menu-smoke") {
      const std::string_view value = next("--menu-smoke");
      if (value.empty()) {
        std::cerr << "plusmc-client: --menu-smoke needs a path\n";
        return 2;
      }
      window_mode = true;
      window_options.frames = 1;
      window_options.screenshot.assign(value);
    } else if (arg == "--menu-screen") {
      const std::string_view value = next("--menu-screen");
      if (value == "title") {
        window_options.menu_screen = mc::client::MenuScreen::Title;
      } else if (value == "select-world") {
        window_options.menu_screen = mc::client::MenuScreen::SelectWorld;
      } else if (value == "multiplayer") {
        window_options.menu_screen = mc::client::MenuScreen::Multiplayer;
      } else if (value == "language") {
        window_options.menu_screen = mc::client::MenuScreen::Language;
      } else if (value == "options") {
        window_options.menu_screen = mc::client::MenuScreen::Options;
      } else if (value == "accessibility") {
        window_options.menu_screen = mc::client::MenuScreen::Accessibility;
      } else if (value == "video") {
        window_options.menu_screen = mc::client::MenuScreen::Video;
      } else {
        std::cerr << "plusmc-client: --menu-screen must be title, select-world, multiplayer, "
                     "language, options, accessibility or video\n";
        return 2;
      }
    } else if (arg == "--assets") {
      const std::string_view value = next("--assets");
      if (value.empty()) {
        std::cerr << "plusmc-client: --assets needs a game directory or client jar\n";
        return 2;
      }
      window_options.minecraft_dir.assign(value);
    } else if (arg == "--size") {
      const std::string_view value = next("--size");
      const auto x = value.find('x');
      int width = 0, height = 0;
      if (x == std::string_view::npos || !parse_int(value.substr(0, x), 64, 7680, &width) ||
          !parse_int(value.substr(x + 1), 64, 4320, &height)) {
        std::cerr << "plusmc-client: --size must be <W>x<H> (64..7680, 64..4320)\n";
        return 2;
      }
      window_options.width = width;
      window_options.height = height;
    } else if (arg == "--frames") {
      const std::string_view value = next("--frames");
      if (!parse_int(value, 1, 100000, &window_options.frames)) {
        std::cerr << "plusmc-client: --frames must be 1..100000\n";
        return 2;
      }
    } else if (arg == "--atlas-smoke") {
      window_mode = true;
      window_options.atlas_smoke = true;
      window_options.frames = 1;
      window_options.width = 256;
      window_options.height = 256;
    } else if (arg == "--atlas-mip") {
      const std::string_view value = next("--atlas-mip");
      if (!parse_int(value, 0, 4, &window_options.atlas_mip)) {
        std::cerr << "plusmc-client: --atlas-mip must be 0..4\n";
        return 2;
      }
      const int span = 256 >> window_options.atlas_mip;
      window_options.width = span;
      window_options.height = span;
    } else if (arg == "--cache") {
      const std::string_view value = next("--cache");
      if (value.empty()) {
        std::cerr << "plusmc-client: --cache needs a directory\n";
        return 2;
      }
      window_options.cache_root.assign(value);
    } else if (arg == "--prepare-assets") {
      prepare_assets = true;
    } else if (arg == "--version") {
      const std::string_view value = next("--version");
      if (value.empty()) {
        std::cerr << "plusmc-client: --version needs a version id\n";
        return 2;
      }
      prepare_version.assign(value);
    } else {
      std::cerr << "plusmc-client: unknown option " << arg << "\n";
      usage(argv[0]);
      return 2;
    }
  }

  if (window_options.menu_input_smoke && window_options.frames <= 0)
    window_options.frames = 240;
  if (window_options.local_container_input_smoke && window_options.frames <= 0)
    window_options.frames = 600;
  if (window_options.mod_smoke && window_options.mods_dir.empty()) {
    std::cerr << "plusmc-client: --mod-smoke needs --mods <dir>\n";
    return 2;
  }
  if (online && !mc::account::read_profile(options.name)) {
    std::cerr << "plusmc-client: Online profile expired or invalid. Sign in again.\n";
    return 1;
  }
  if (prepare_assets) {
    mc::client::PrepareAssetsOptions prepare_options;
    prepare_options.minecraft_dir = window_options.minecraft_dir;
    prepare_options.cache_dir = window_options.cache_root;
    prepare_options.version = prepare_version;
    mc::client::PrepareAssetsSummary prepared;
    const bool ok = mc::client::prepare_asset_cache(prepare_options, &prepared);
    for (const std::string& warning : prepared.warnings)
      std::cerr << "plusmc-client: " << warning << "\n";
    if (json) {
      std::cout << "{\"ok\":" << (ok ? "true" : "false")
                << ",\"cache\":\"" << json_escape(prepared.cache_dir) << "\""
                << ",\"version\":\"" << json_escape(prepared.version) << "\""
                << ",\"assetIndex\":\"" << json_escape(prepared.asset_index) << "\""
                << ",\"sourceJar\":\"" << json_escape(prepared.source_jar) << "\""
                << ",\"files\":" << prepared.files
                << ",\"bytes\":" << prepared.bytes
                << ",\"warnings\":[";
      for (std::size_t i = 0; i < prepared.warnings.size(); ++i) {
        if (i != 0)
          std::cout << ",";
        std::cout << "\"" << json_escape(prepared.warnings[i]) << "\"";
      }
      std::cout << "]";
      if (!ok)
        std::cout << ",\"error\":\"" << json_escape(prepared.error) << "\"";
      std::cout << "}\n";
    } else if (ok) {
      std::cout << "cache:  " << prepared.cache_dir << " (version " << prepared.version;
      if (!prepared.asset_index.empty())
        std::cout << ", asset index " << prepared.asset_index;
      std::cout << ")\n";
      std::cout << "from:   " << prepared.source_jar << "\n";
      std::cout << "indexed: " << prepared.files << " files, "
                << (static_cast<double>(prepared.bytes) / 1'000'000.0) << " MB\n";
    } else {
      std::cerr << "plusmc-client: " << prepared.error << "\n";
    }
    return ok ? 0 : 1;
  }

  if (window_mode) {
    if (json && window_options.open_window && !window_options.menu_input_smoke &&
        !window_options.local_container_input_smoke) {
      std::cerr << "plusmc-client: --json is for the headless report; --window is interactive\n";
      return 2;
    }
    mc::client::WindowSummary window_summary;
    const int status = mc::client::run_window(window_options, &window_summary);
    if (json) {
      std::cout << "{\"ok\":" << (window_summary.ok ? "true" : "false")
                << ",\"driver\":\"" << window_summary.video_driver << "\""
                << ",\"width\":" << window_summary.width
                << ",\"height\":" << window_summary.height
                << ",\"frames\":" << window_summary.frames
                << ",\"distinct_colours\":" << window_summary.distinct_colours
                << ",\"assets\":\""
                << (window_summary.vanilla_assets ? "vanilla" : "none") << "\""
                << ",\"assets_source\":\"" << json_escape(window_summary.assets) << "\""
                << ",\"atlas_sha1\":\"" << window_summary.atlas_sha1 << "\""
                << ",\"atlas_tiles\":" << window_summary.atlas_tiles
                << ",\"atlas_mips\":" << window_summary.atlas_mips
                << ",\"atlas\":\"" << json_escape(window_summary.atlas) << "\""
                << ",\"panorama_speed\":" << window_summary.panorama_speed
                << ",\"world\":" << (window_summary.world ? "true" : "false")
                << ",\"server\":\"" << json_escape(window_summary.server) << "\""
                << ",\"world_chunks\":" << window_summary.world_chunks
                << ",\"world_sections\":" << window_summary.world_sections
                << ",\"world_quads\":" << window_summary.world_quads
                << ",\"world_quads_drawn\":" << window_summary.world_quads_drawn
                << ",\"world_triangles\":" << window_summary.world_triangles
                << ",\"world_pixels\":" << window_summary.world_pixels
                << ",\"world_ms\":" << window_summary.world_ms
                << ",\"render_ms\":" << window_summary.render_ms
                << ",\"stream_chunks_loaded\":" << window_summary.stream_chunks_loaded
                << ",\"stream_chunks_pruned\":" << window_summary.stream_chunks_pruned
                << ",\"stream_centre_moves\":" << window_summary.stream_centre_moves
                << ",\"stream_batches\":" << window_summary.stream_batches
                << ",\"stream_columns_meshed\":" << window_summary.stream_columns_meshed
                << ",\"stream_peak_chunks\":" << window_summary.stream_peak_chunks
                << ",\"stream_positions_sent\":" << window_summary.stream_positions_sent
                << ",\"stream_walk_blocks\":" << window_summary.stream_walk_blocks
                << ",\"stream_wait_ms\":" << window_summary.stream_wait_ms
                << ",\"stream_mesh_matches_rebuild\":"
                << (window_summary.stream_mesh_matches_rebuild ? "true" : "false")
                << ",\"reconcile_packets\":" << window_summary.reconcile_packets
                << ",\"reconcile_relative_bits\":"
                << window_summary.reconcile_relative_bits
                << ",\"reconcile_packet\":[" << window_summary.reconcile_packet[0]
                << "," << window_summary.reconcile_packet[1] << ","
                << window_summary.reconcile_packet[2] << "]"
                << ",\"reconcile_folded\":[" << window_summary.reconcile_folded[0]
                << "," << window_summary.reconcile_folded[1] << ","
                << window_summary.reconcile_folded[2] << "]"
                << ",\"reconcile_before\":[" << window_summary.reconcile_before[0]
                << "," << window_summary.reconcile_before[1] << ","
                << window_summary.reconcile_before[2] << "]"
                << ",\"reconcile_after\":[" << window_summary.reconcile_after[0]
                << "," << window_summary.reconcile_after[1] << ","
                << window_summary.reconcile_after[2] << "]"
                << ",\"reconcile_replayed\":" << window_summary.reconcile_replayed
                << ",\"reconcile_snapped\":" << window_summary.reconcile_snapped
                << ",\"shape_cell\":[" << window_summary.shape_cell[0] << ","
                << window_summary.shape_cell[1] << "," << window_summary.shape_cell[2]
                << "]"
                << ",\"shape_slab_y\":" << window_summary.shape_slab_y
                << ",\"shape_step_y\":" << window_summary.shape_step_y
                << ",\"shape_step_z\":" << window_summary.shape_step_z
                << ",\"shape_fence_cell\":[" << window_summary.shape_fence_cell[0]
                << "," << window_summary.shape_fence_cell[1] << ","
                << window_summary.shape_fence_cell[2] << "]"
                << ",\"shape_fence_y\":" << window_summary.shape_fence_y
                << ",\"shape_fence_z\":" << window_summary.shape_fence_z
                << ",\"shape_pane_cell\":[" << window_summary.shape_pane_cell[0]
                << "," << window_summary.shape_pane_cell[1] << ","
                << window_summary.shape_pane_cell[2] << "]"
                << ",\"shape_pane_y\":" << window_summary.shape_pane_y
                << ",\"shape_pane_z\":" << window_summary.shape_pane_z
                << ",\"shape_gate_cell\":[" << window_summary.shape_gate_cell[0]
                << "," << window_summary.shape_gate_cell[1] << ","
                << window_summary.shape_gate_cell[2] << "]"
                << ",\"shape_gate_y\":" << window_summary.shape_gate_y
                << ",\"shape_gate_z\":" << window_summary.shape_gate_z
                << ",\"shape_door_cell\":[" << window_summary.shape_door_cell[0]
                << "," << window_summary.shape_door_cell[1] << ","
                << window_summary.shape_door_cell[2] << "]"
                << ",\"shape_door_y\":" << window_summary.shape_door_y
                << ",\"shape_door_z\":" << window_summary.shape_door_z
                << ",\"shape_chest_cell\":[" << window_summary.shape_chest_cell[0]
                << "," << window_summary.shape_chest_cell[1] << ","
                << window_summary.shape_chest_cell[2] << "]"
                << ",\"shape_chest_y\":" << window_summary.shape_chest_y
                << ",\"shape_chest_z\":" << window_summary.shape_chest_z
                << ",\"shape_final\":"
                << (window_summary.shape_final ? "true" : "false")
                << ",\"reconcile_velocity_before\":"
                << window_summary.reconcile_velocity_before
                << ",\"reconcile_velocity_after\":"
                << window_summary.reconcile_velocity_after
                << ",\"reconcile_final\":"
                << (window_summary.reconcile_final ? "true" : "false")
                << ",\"hotbar_seeded\":" << window_summary.hotbar_seeded
                << ",\"inventory_slots\":" << window_summary.inventory_slots
                << ",\"inventory_updates\":" << window_summary.inventory_updates
                << ",\"hotbar_items\":" << window_summary.hotbar_items
                << ",\"hotbar_icons\":" << window_summary.hotbar_icons
                << ",\"hotbar_slots_drawn\":" << window_summary.hotbar_slots_drawn
                << ",\"hotbar_pixels\":" << window_summary.hotbar_pixels
                << ",\"held_item\":\"" << json_escape(window_summary.held_item) << "\""
                << ",\"held_count\":" << window_summary.held_count
                << ",\"inventory_wait_ms\":" << window_summary.inventory_wait_ms
                << ",\"container_window\":" << window_summary.container_window
                << ",\"container_menu\":" << window_summary.container_menu
                << ",\"container_title\":\""
                << json_escape(window_summary.container_title) << "\""
                << ",\"container_slots\":" << window_summary.container_slots
                << ",\"container_updates\":" << window_summary.container_updates
                << ",\"container_items\":" << window_summary.container_items
                << ",\"container_screen_slots\":" << window_summary.container_screen_slots
                << ",\"container_screen_icons\":" << window_summary.container_screen_icons
                << ",\"container_screen_pixels\":" << window_summary.container_screen_pixels
                << ",\"container_wait_ms\":" << window_summary.container_wait_ms
                << ",\"container_clicks\":" << window_summary.container_clicks
                << ",\"container_click_slot\":" << window_summary.container_click_slot
                << ",\"container_click_taken\":"
                << (window_summary.container_click_taken ? "true" : "false")
                << ",\"container_click_wait_ms\":" << window_summary.container_click_wait_ms
                << ",\"container_click_restored\":"
                << (window_summary.container_click_restored ? "true" : "false")
                << ",\"container_click_restored_ms\":"
                << window_summary.container_click_restored_ms
                << ",\"furnace_data_slots\":" << window_summary.furnace_data_slots
                << ",\"furnace_lit\":" << window_summary.furnace_lit
                << ",\"furnace_lit_total\":" << window_summary.furnace_lit_total
                << ",\"furnace_cooking\":" << window_summary.furnace_cooking
                << ",\"furnace_cooking_total\":" << window_summary.furnace_cooking_total
                << ",\"furnace_fed\":" << (window_summary.furnace_fed ? "true" : "false")
                << ",\"furnace_wait_ms\":" << window_summary.furnace_wait_ms
                << ",\"furnace_screen_flame\":" << window_summary.furnace_screen_flame
                << ",\"furnace_screen_progress\":" << window_summary.furnace_screen_progress
                << ",\"drag_ok\":" << (window_summary.drag_ok ? "true" : "false")
                << ",\"drag_even_a\":" << window_summary.drag_even_a
                << ",\"drag_even_b\":" << window_summary.drag_even_b
                << ",\"drag_even_c\":" << window_summary.drag_even_c
                << ",\"drag_single_a\":" << window_summary.drag_single_a
                << ",\"drag_single_b\":" << window_summary.drag_single_b
                << ",\"drag_single_c\":" << window_summary.drag_single_c
                << ",\"drag_cursor\":" << window_summary.drag_cursor
                << ",\"drag_gathered\":" << window_summary.drag_gathered
                << ",\"drag_chest_stone\":" << window_summary.drag_chest_stone
                << ",\"container_broken\":\""
                << json_escape(window_summary.container_broken) << "\""
                << ",\"container_block\":\""
                << json_escape(window_summary.container_block) << "\""
                << ",\"container_opens\":" << window_summary.container_opens
                << ",\"interact_picks\":" << window_summary.interact_picks
                << ",\"interact_breaks\":" << window_summary.interact_breaks
                << ",\"interact_places\":" << window_summary.interact_places
                << ",\"interact_updates\":" << window_summary.interact_updates
                << ",\"interact_acks\":" << window_summary.interact_acks
                << ",\"interact_break_ms\":" << window_summary.interact_break_ms
                << ",\"interact_place_ms\":" << window_summary.interact_place_ms
                << ",\"interact_cell\":[" << window_summary.interact_cell[0] << ","
                << window_summary.interact_cell[1] << "," << window_summary.interact_cell[2]
                << "]"
                << ",\"interact_broken\":\"" << json_escape(window_summary.interact_broken)
                << "\""
                << ",\"interact_placed\":\"" << json_escape(window_summary.interact_placed)
                << "\""
                << ",\"interact_quads_before\":" << window_summary.interact_quads_before
                << ",\"interact_mesh_matches_rebuild\":"
                << (window_summary.interact_mesh_matches_rebuild ? "true" : "false")
                << ",\"entity_spawns\":" << window_summary.entity_spawns
                << ",\"entity_removals\":" << window_summary.entity_removals
                << ",\"entity_moves\":" << window_summary.entity_moves
                << ",\"entity_data\":" << window_summary.entity_data
                << ",\"entity_held\":" << window_summary.entity_held
                << ",\"entity_held_types\":"
                << json_ints(window_summary.entity_held_types)
                << ",\"entity_nearest_id\":" << window_summary.entity_nearest_id
                << ",\"entity_nearest_type\":" << window_summary.entity_nearest_type
                << ",\"entity_nearest_distance\":"
                << window_summary.entity_nearest_distance
                << ",\"entity_wait_ms\":" << window_summary.entity_wait_ms
                << ",\"entity_billboards\":" << window_summary.entity_billboards
                << ",\"entity_pixels\":" << window_summary.entity_pixels
                << ",\"entity_colour\":" << window_summary.entity_colour
                << ",\"entity_removed_seen\":"
                << (window_summary.entity_removed_seen ? "true" : "false")
                << ",\"entity_held_after_removal\":"
                << window_summary.entity_held_after_removal
                << ",\"entity_held_after_removal_types\":"
                << json_ints(window_summary.entity_held_after_removal_types)
                << ",\"entity_removed_wait_ms\":" << window_summary.entity_removed_wait_ms
                << ",\"entity_removed_billboards\":"
                << window_summary.entity_removed_billboards
                << ",\"entity_removed_pixels\":" << window_summary.entity_removed_pixels
                << ",\"frame_stable\":" << (window_summary.frame_stable ? "true" : "false")
                << ",\"camera\":[" << window_summary.camera[0] << "," << window_summary.camera[1]
                << "," << window_summary.camera[2] << "," << window_summary.camera[3] << ","
                << window_summary.camera[4] << "]"
                << ",\"untextured\":[";
      for (std::size_t i = 0; i < window_summary.untextured.size(); ++i)
        std::cout << (i != 0 ? "," : "") << "\"" << json_escape(window_summary.untextured[i])
                  << "\"";
      std::cout << "]"
                << ",\"world_error\":\"" << json_escape(window_summary.world_error)
                << "\""
                << ",\"mods_loaded\":" << window_summary.mods_loaded
                << ",\"mod_ticks\":" << window_summary.mod_ticks
                << ",\"mod_frames\":" << window_summary.mod_frames
                                << ",\"menu_input_ok\":" << (window_summary.menu_input_ok ? "true" : "false")
                << ",\"menu_error\":\"" << json_escape(window_summary.menu_error) << "\""
                << ",\"menu_checks\":" << window_summary.menu_checks
                << ",\"menu_checks_passed\":" << window_summary.menu_checks_passed
                << ",\"local_container_input_ok\":"
                << (window_summary.local_container_input_ok ? "true" : "false")
                << ",\"local_container_input_error\":\""
                << json_escape(window_summary.local_container_input_error) << "\""
                << ",\"local_container_input_checks\":"
                << window_summary.local_container_input_checks
                << ",\"local_container_input_checks_passed\":"
                << window_summary.local_container_input_checks_passed
                << ",\"local_container_hud_hidden\":"
                << (window_summary.local_container_hud_hidden ? "true" : "false")
                << ",\"local_container_hud_frames_checked\":"
                << window_summary.local_container_hud_frames_checked
                << ",\"local_container_hud_open_crosshair_pixels\":"
                << window_summary.local_container_hud_open_crosshair_pixels
                << ",\"local_container_hud_open_hotbar_pixels\":"
                << window_summary.local_container_hud_open_hotbar_pixels
                << ",\"local_container_hud_closed_crosshair_pixels\":"
                << window_summary.local_container_hud_closed_crosshair_pixels
                << ",\"local_container_hud_closed_hotbar_pixels\":"
                << window_summary.local_container_hud_closed_hotbar_pixels
                << ",\"server_container_hud_hidden\":"
                << (window_summary.server_container_hud_hidden ? "true" : "false")
                << ",\"settings_gui_scale\":" << window_summary.settings_gui_scale
                << ",\"settings_hide_splash\":"
                << (window_summary.settings_hide_splash ? "true" : "false")
                << ",\"settings_reduce_motion\":"
                << (window_summary.settings_reduce_motion ? "true" : "false")
                << ",\"settings_panorama_speed\":" << window_summary.settings_panorama_speed
                << ",\"settings_fov\":" << window_summary.settings_fov
                << ",\"settings_fullscreen\":"
                << (window_summary.settings_fullscreen ? "true" : "false")
                << ",\"settings_language\":\"" << json_escape(window_summary.settings_language)
                << "\""
                << ",\"screenshot\":\"" << json_escape(window_summary.screenshot) << "\"";
      if (!window_summary.ok)
        std::cout << ",\"error\":\"" << json_escape(window_summary.error) << "\"";
      std::cout << "}\n";
    } else if (window_summary.ok) {
      std::cout << "window: " << window_summary.width << "x" << window_summary.height
                << " via " << window_summary.video_driver << ", " << window_summary.frames
                << " frame(s), " << window_summary.distinct_colours << " distinct colours\n";
      std::cout << "assets: " << (window_summary.vanilla_assets ? "vanilla" : "none")
                << " (" << window_summary.assets << ")\n";
      if (!window_summary.atlas_sha1.empty())
        std::cout << "atlas RGB SHA-1: " << window_summary.atlas_sha1 << "\n";
      std::cout << "atlas:  " << window_summary.atlas << "\n";
      if (window_summary.world) {
        if (window_summary.world_error.empty())
          std::cout << "world:  " << window_summary.world_chunks << " chunks, "
                    << window_summary.world_sections << " sections, "
                    << window_summary.world_quads << " quads, "
                    << window_summary.world_triangles << " triangles from "
                    << window_summary.server << ", " << window_summary.world_pixels
                    << " pixels, " << window_summary.world_ms << " ms to mesh, "
                    << window_summary.render_ms << " ms to draw"
                    << (window_summary.frames > 1
                            ? (window_summary.frame_stable ? ", frames identical\n"
                                                          : ", frames differ\n")
                            : "\n");
        else
          std::cout << "world:  " << window_summary.world_error << "\n";
        if (window_summary.stream_chunks_loaded > 0 ||
            window_summary.stream_walk_blocks > 0)
          std::cout << "stream: " << window_summary.stream_chunks_loaded
                    << " chunks loaded, " << window_summary.stream_chunks_pruned
                    << " pruned, " << window_summary.stream_centre_moves
                    << " centre moves, " << window_summary.stream_positions_sent
                    << " positions sent, " << window_summary.stream_peak_chunks
                    << " held at most, " << window_summary.stream_columns_meshed
                    << " columns meshed"
                    << (window_summary.stream_walk_blocks > 0
                            ? ", walked " +
                                  std::to_string(window_summary.stream_walk_blocks) + " blocks"
                            : std::string())
                    << "\n";
        if (window_summary.reconcile_packets > 0)
          std::cout << "reconci: " << window_summary.reconcile_packets
                    << " position packet(s), " << window_summary.reconcile_replayed
                    << " replayed, " << window_summary.reconcile_snapped << " snapped, "
                    << "velocity " << window_summary.reconcile_velocity_before
                    << " -> " << window_summary.reconcile_velocity_after << "\n";
      }
      if (window_summary.shape_slab_y != 0.0)
        std::cout << "shapes: slab top " << window_summary.shape_slab_y << " (base "
                  << window_summary.shape_cell[1] << "), walked up the stair at ("
                  << window_summary.shape_cell[0] << "," << window_summary.shape_cell[1]
                  << "," << window_summary.shape_cell[2] << ") to z "
                  << window_summary.shape_step_z << " with feet " << window_summary.shape_step_y
                  << ", then stopped at the fence at ("
                  << window_summary.shape_fence_cell[0] << ","
                  << window_summary.shape_fence_cell[1] << ","
                  << window_summary.shape_fence_cell[2] << ") at z +"
                  << window_summary.shape_fence_z - window_summary.shape_fence_cell[2]
                  << " with feet "
                  << window_summary.shape_fence_y - window_summary.shape_cell[1]
                  << " up, then stopped at a pane at ("
                  << window_summary.shape_pane_cell[0] << ","
                  << window_summary.shape_pane_cell[1] << ","
                  << window_summary.shape_pane_cell[2] << ") at z +"
                  << window_summary.shape_pane_z - window_summary.shape_pane_cell[2]
                  << " and at a closed gate at ("
                  << window_summary.shape_gate_cell[0] << ","
                  << window_summary.shape_gate_cell[1] << ","
                  << window_summary.shape_gate_cell[2] << ") at z +"
                  << window_summary.shape_gate_z - window_summary.shape_gate_cell[2]
                  << " with feet "
                  << window_summary.shape_gate_y - window_summary.shape_cell[1]
                  << " up, then stopped at a shut door at ("
                  << window_summary.shape_door_cell[0] << ","
                  << window_summary.shape_door_cell[1] << ","
                  << window_summary.shape_door_cell[2] << ") at z +"
                  << window_summary.shape_door_z - window_summary.shape_door_cell[2]
                  << " with feet "
                  << window_summary.shape_door_y - window_summary.shape_cell[1]
                  << " up, then stopped at a chest at ("
                  << window_summary.shape_chest_cell[0] << ","
                  << window_summary.shape_chest_cell[1] << ","
                  << window_summary.shape_chest_cell[2] << ") at z +"
                  << window_summary.shape_chest_z - window_summary.shape_chest_cell[2]
                  << " with feet "
                  << window_summary.shape_chest_y - window_summary.shape_cell[1] << " up\n";
      if (window_summary.interact_picks > 0)
        std::cout << "blocks: " << window_summary.interact_picks << " picks, "
                  << window_summary.interact_breaks << " broken ("
                  << window_summary.interact_broken << " at "
                  << window_summary.interact_cell[0] << ","
                  << window_summary.interact_cell[1] << ","
                  << window_summary.interact_cell[2] << ", "
                  << window_summary.interact_break_ms << " ms), "
                  << window_summary.interact_places << " placed ("
                  << window_summary.interact_placed << ", "
                  << window_summary.interact_place_ms << " ms), "
                  << window_summary.interact_updates << " updates, "
                  << window_summary.interact_acks << " acks\n";
      if (window_summary.entity_spawns > 0 || window_summary.entity_held > 0)
        std::cout << "entities: " << window_summary.entity_spawns << " spawned, "
                  << window_summary.entity_removals << " removed, "
                  << window_summary.entity_held << " held ["
                  << json_ints(window_summary.entity_held_types) << "], "
                  << window_summary.entity_moves << " position syncs, "
                  << window_summary.entity_data << " data packets; nearest "
                  << window_summary.entity_nearest_id << " (type "
                  << window_summary.entity_nearest_type << ") at "
                  << window_summary.entity_nearest_distance << " blocks after "
                  << window_summary.entity_wait_ms << " ms; "
                  << window_summary.entity_billboards << " billboard(s), "
                  << window_summary.entity_pixels << " pixels";
      if (window_summary.entity_held_after_removal >= 0)
        std::cout << "; removed " << window_summary.entity_removals << " after "
                  << window_summary.entity_removed_wait_ms << " ms, "
                  << window_summary.entity_held_after_removal << " held ["
                  << json_ints(window_summary.entity_held_after_removal_types)
                  << "], second frame "
                  << window_summary.entity_removed_billboards << " billboard(s), "
                  << window_summary.entity_removed_pixels << " pixels";
      std::cout << "\n";
      if (!window_summary.screenshot.empty())
        std::cout << "image: " << window_summary.screenshot << "\n";
    } else {
      std::cerr << "plusmc-client: " << window_summary.error << "\n";
    }
    if (window_options.singleplayer_smoke && !window_summary.singleplayer_returned)
      return 1;
    if (window_options.multiplayer_smoke && !window_summary.multiplayer_returned)
      return 1;
    if (window_options.menu_input_smoke && !window_summary.menu_input_ok)
      return 1;
    if (window_options.local_container_input_smoke &&
        !window_summary.local_container_input_ok)
      return 1;
    return status;
  }

  mc::client::HeadlessSummary summary;
  const int status = mc::client::run_headless(options, &summary);
  if (json)
    print_json(summary);
  else
    print_human(summary);
  return status;
}
