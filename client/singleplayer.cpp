// SPDX-License-Identifier: GPL-3.0-or-later
#include "singleplayer.h"

#include "assets.h"
#include "content/installed_jar.h"
#include "picking.h"
#include "settings.h"
#include "sha1.h"
#include "world/container.h"
#include "world/item.h"
#include "world/registry.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <random>

namespace mc::client {
namespace {
namespace fs = std::filesystem;
std::string lower(std::string s) {
  for (auto& c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
std::string display(std::string s) {
  std::replace(s.begin(), s.end(), '_', ' ');
  return s;
}
int64_t seed_of(const std::string& text) {
  if (text.empty())
    return int64_t(std::mt19937_64(std::random_device{}())());
  int64_t seed = 0;
  auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), seed);
  if (ec == std::errc{} && end == text.data() + text.size())
    return seed;
  uint32_t hash = 0;
  for (unsigned char c : text)
    hash = 31 * hash + c;
  return int32_t(hash);
}
void edit(const SDL_Event& e, std::string& value, size_t limit) {
  const auto append = [&](std::string_view text) {
    for (unsigned char c : text)
      if (c >= 32 && c < 127 && value.size() < limit)
        value += c;
  };
  if (e.type == SDL_EVENT_TEXT_INPUT)
    append(e.text.text);
  if (e.type != SDL_EVENT_KEY_DOWN)
    return;
  bool shortcut = e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI);
  if (shortcut && e.key.key == SDLK_V) {
    auto* s = SDL_GetClipboardText();
    if (s)
      append(s);
    SDL_free(s);
  }
  if (e.key.key == SDLK_BACKSPACE && !value.empty()) {
    if (shortcut)
      value.clear();
    else
      value.pop_back();
  }
}
constexpr const char* blocks[] = {
    "minecraft:stone",      "minecraft:grass_block", "minecraft:dirt",
    "minecraft:oak_planks", "minecraft:oak_log",     "minecraft:bricks",
    "minecraft:sand",       "minecraft:obsidian",    "minecraft:glowstone"};
constexpr int page = 7;

// PauseScreen (26.3) geometry: a two-column GridLayout whose default cell has
// 4px left/top/right padding and no bottom padding. The full-width rows are
// 204 wide, the half rows 98, the icon row is 92 wide (4 x 20 plus 3 x 4 gap),
// and the completed 212x166 grid is aligned at (centre, 25% down).
constexpr int kPauseGridWidth = 212;
constexpr int kPauseGridHeight = 166;
enum PauseFocusStop {
  kPauseFocusBack = 0,
  kPauseFocusAdvancements,
  kPauseFocusStatistics,
  kPauseFocusIcons,
  kPauseFocusOptions,
  kPauseFocusWorldOptions,
  kPauseFocusQuit,
  kPauseFocusCount,
};
enum PauseActionId {
  kPauseActionBack = 0,
  kPauseActionAdvancements,
  kPauseActionStatistics,
  kPauseActionReportBugs,
  kPauseActionFeedback,
  kPauseActionFriends,
  kPauseActionPlayerReporting,
  kPauseActionOptions,
  kPauseActionWorldOptions,
  kPauseActionQuit,
};
struct PauseLayout {
  int scale = 1;
  int ox = 0, oy = 0;
  int logical_w = 0, logical_h = 0;
  int grid_x = 0, grid_y = 0;
  RectPx back, advancements, statistics, options, world_options, quit;
  RectPx icons[4];
};
PauseLayout pause_screen_layout(int width, int height) {
  PauseLayout layout;
  layout.scale = menu_scale(width, height);
  const int s = layout.scale;
  layout.logical_w = width / s;
  layout.logical_h = height / s;
  layout.ox = (width - layout.logical_w * s) / 2;
  layout.oy = (height - layout.logical_h * s) / 2;
  layout.grid_x = static_cast<int>(static_cast<float>(layout.logical_w - kPauseGridWidth) * 0.5f);
  layout.grid_y = static_cast<int>(static_cast<float>(layout.logical_h - kPauseGridHeight) * 0.25f);
  const auto place = [&](int lx, int ly, int lw, int lh) {
    return RectPx{static_cast<float>(layout.ox + lx * s), static_cast<float>(layout.oy + ly * s),
                  static_cast<float>(lw * s), static_cast<float>(lh * s)};
  };
  layout.back = place(layout.grid_x + 4, layout.grid_y + 50, 204, 20);
  layout.advancements = place(layout.grid_x + 4, layout.grid_y + 74, 98, 20);
  layout.statistics = place(layout.grid_x + 110, layout.grid_y + 74, 98, 20);
  for (int i = 0; i < 4; ++i)
    layout.icons[i] = place(layout.grid_x + 60 + i * 24, layout.grid_y + 98, 20, 20);
  layout.options = place(layout.grid_x + 4, layout.grid_y + 122, 98, 20);
  layout.world_options = place(layout.grid_x + 110, layout.grid_y + 122, 98, 20);
  layout.quit = place(layout.grid_x + 4, layout.grid_y + 146, 204, 20);
  return layout;
}
int pause_action_at(const PauseLayout& layout, float x, float y) {
  if (layout.back.contains(x, y))
    return kPauseActionBack;
  if (layout.advancements.contains(x, y))
    return kPauseActionAdvancements;
  if (layout.statistics.contains(x, y))
    return kPauseActionStatistics;
  for (int i = 0; i < 4; ++i)
    if (layout.icons[i].contains(x, y))
      return kPauseActionReportBugs + i;
  if (layout.options.contains(x, y))
    return kPauseActionOptions;
  if (layout.world_options.contains(x, y))
    return kPauseActionWorldOptions;
  if (layout.quit.contains(x, y))
    return kPauseActionQuit;
  return -1;
}
// Only Back to Game and Save and Quit to Title are implemented in this client.
// Every other pause-menu control is drawn disabled and cannot be activated.
bool pause_action_enabled(int action) {
  return action == kPauseActionBack || action == kPauseActionQuit;
}

bool pause_focus_enabled(int focus) {
  return focus == kPauseFocusBack || focus == kPauseFocusQuit;
}

int pause_action_caption_key(int action) {
  switch (action) {
  case kPauseActionAdvancements:
    return 0;
  case kPauseActionStatistics:
    return 1;
  case kPauseActionReportBugs:
    return 2;
  case kPauseActionFeedback:
    return 3;
  case kPauseActionFriends:
    return 4;
  case kPauseActionPlayerReporting:
    return 5;
  case kPauseActionOptions:
    return 6;
  case kPauseActionWorldOptions:
    return 7;
  default:
    return -1;
  }
}

// Keyboard focus only visits live controls. Down/Up clamp at the ends (the
// singleplayer smoke relies on repeated Down landing on Save and Quit), while
// Tab wraps around.
int pause_focus_step(int focus, int delta, bool wrap) {
  int next = focus;
  for (int i = 0; i < int(kPauseFocusCount); ++i) {
    next += delta;
    if (wrap) {
      const int count = int(kPauseFocusCount);
      next = (next % count + count) % count;
    } else if (next < 0 || next >= int(kPauseFocusCount)) {
      return focus;
    }
    if (pause_focus_enabled(next))
      return next;
  }
  return focus;
}

int pause_focus_action(int focus, int icon_focus) {
  (void)icon_focus;
  if (focus == kPauseFocusQuit)
    return kPauseActionQuit;
  if (focus == kPauseFocusBack)
    return kPauseActionBack;
  return -1; // Disabled stops are never returned to keyboard activation.
}
} // namespace
Singleplayer::Singleplayer(MenuState& m, SDL_Window* w, int x, int y, const std::string& settings)
    : menu(m), window(w), width(x), height(y) {
  directory =
      (settings.empty() ? launcher::default_settings_path() : fs::path(settings)).parent_path() /
      "saves";
  for (int i = 0; i < 9; ++i)
    if (auto id = world::ItemRegistry::instance().id_of(blocks[i]))
      inventory.hotbar(i) = {*id, 64};
  open();
}
Singleplayer::~Singleplayer() {
  for (SDL_Texture*& texture : pause_icons) {
    if (texture != nullptr)
      SDL_DestroyTexture(texture);
    texture = nullptr;
  }
  pause_icon_renderer = nullptr;
  SDL_StopTextInput(window);
}
void Singleplayer::resize(int w, int h) {
  width = w;
  height = h;
  // A window resize replaces the software renderer, which destroys the
  // textures owned by the old one. Let the next pause draw upload them again.
  for (SDL_Texture*& texture : pause_icons)
    texture = nullptr;
  pause_icon_renderer = nullptr;
  pause_icons_loaded = false;
}
void Singleplayer::ensure_pause_icons(SDL_Renderer* renderer, const MenuAssets& assets) {
  if (renderer == nullptr || !assets.vanilla)
    return;
  if (pause_icon_renderer != renderer) {
    for (SDL_Texture*& texture : pause_icons)
      texture = nullptr;
    pause_icon_renderer = renderer;
    pause_icons_loaded = false;
  }
  if (pause_icons_loaded)
    return;
  // The three real 26.3 pause-menu sprites that MenuResources does not carry.
  // They are read from the player's own installation at run time, never copied
  // into the repository and never replaced with generated art.
  static constexpr const char* kPauseSprites[3] = {
      "assets/minecraft/textures/gui/sprites/pause_menu/bug.png",
      "assets/minecraft/textures/gui/sprites/pause_menu/social_interactions.png",
      "assets/minecraft/textures/gui/sprites/pause_menu/player_reporting.png",
  };
  if (!pause_icon_images_loaded) {
    pause_icon_images_loaded = true;
    bool jar_open_tried = false, jar_open = false;
    mc::content::InstalledJar jar;
    for (int i = 0; i < 3; ++i) {
      const AssetCacheFile* entry = find_asset_cache_file(assets.manifest, kPauseSprites[i]);
      if (entry == nullptr)
        continue;
      std::string bytes, error;
      bool read = false;
      if (assets.manifest.source) {
        read = read_installed_asset(assets.manifest, *entry, &bytes, &error);
      } else {
        // window.cpp releases the manifest's jar handle after the block atlas
        // is built, so reopen the installed jar for these three tiny sprites.
        if (!jar_open_tried) {
          jar_open_tried = true;
          jar_open = jar.open(assets.manifest.source_jar, &error, {}, true);
        }
        if (jar_open) {
          std::vector<std::uint8_t> data;
          if (jar.read(entry->path, &data)) {
            bytes.assign(data.begin(), data.end());
            read = bytes.size() == entry->size && sha1_hex(bytes) == entry->sha1;
          }
        }
      }
      if (!read)
        continue;
      if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
                      &pause_icon_images[i], &error) ||
          !pause_icon_images[i].valid())
        continue; // no generated replacement: the button keeps its empty frame
    }
  }
  pause_icons_loaded = true;
  for (int i = 0; i < 3; ++i) {
    const Image& image = pause_icon_images[i];
    if (!image.valid())
      continue;
    SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                             SDL_TEXTUREACCESS_STATIC, image.width, image.height);
    if (texture == nullptr)
      continue;
    SDL_UpdateTexture(texture, nullptr, image.rgba.data(), image.width * 4);
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    pause_icons[i] = texture;
  }
}
void Singleplayer::focus(int field) {
  menu.field = field;
  if (window == nullptr)
    return;
  if (field >= 0)
    SDL_StartTextInput(window);
  else
    SDL_StopTextInput(window);
}
void Singleplayer::open() {
  leave = false;
  show(Play);
  const float clock = menu.animation_seconds;
  menu = {};
  menu.animation_seconds = clock;
  menu.screen = MenuScreen::SelectWorld;
  refresh();
  // SelectWorldScreen focuses its search EditBox when the screen opens.
  focus(2);
}
void Singleplayer::refresh() {
  saves.clear();
  menu.servers.clear();
  menu.server = -1;
  menu.scroll = 0;
  menu.selected = menu.hovered = -1;
  std::error_code ec;
  for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->path().extension() != ".pmcw" || !it->is_regular_file(ec))
      continue;
    auto save = LocalSave::read(it->path(), true);
    if (save && lower(save->name).find(lower(menu.filter)) != std::string::npos)
      saves.push_back(std::move(*save));
  }
  if (ec && ec != std::errc::no_such_file_or_directory)
    menu.status = "Unable to read saves.";
  std::sort(saves.begin(), saves.end(), [](const auto& a, const auto& b) {
    return std::tie(a.name, a.path) < std::tie(b.name, b.path);
  });
  for (const auto& s : saves)
    menu.servers.push_back(
        {s.name, "Creative   Seed " + std::to_string(s.seed), kDimensions[s.dimension]});
}
bool Singleplayer::activate(int i) {
  if (!menu_button_enabled(menu, i))
    return false;
  menu.status.clear();
  menu.hovered = menu.selected = -1;
  if (menu.dialog != ServerDialog::None) {
    if (!i) {
      if (menu.dialog == ServerDialog::Add) {
        LocalSave save;
        std::error_code ec;
        do {
          save.path = directory / (std::to_string(seed_of("")) + ".pmcw");
        } while (fs::exists(save.path, ec));
        save.seed = seed_of(menu.address);
        save.name = menu.name;
        if (!save.write(menu.status))
          return false;
        launch = std::move(save);
        menu.filter.clear();
      } else if (menu.dialog == ServerDialog::Edit) {
        auto save = LocalSave::read(saves.at(menu.server).path);
        if (!save) {
          menu.status = "Cannot read this world.";
          return false;
        }
        save->name = menu.name;
        if (!save->write(menu.status))
          return false;
      } else if (menu.dialog == ServerDialog::Delete) {
        std::error_code ec;
        auto path = saves.at(menu.server).path;
        fs::create_directories(directory / "archive", ec);
        if (!ec)
          fs::rename(path,
                     directory / "archive" /
                         (std::to_string(seed_of("")) + "-" + path.filename().string()),
                     ec);
        if (ec) {
          menu.status = "Cannot archive this world.";
          return false;
        }
      }
    }
    menu.dialog = ServerDialog::None;
    focus(-1);
    refresh();
    return false;
  }
  if (i == 5)
    return true;
  if (i == 0) {
    launch = LocalSave::read(saves.at(menu.server).path);
    if (!launch)
      menu.status = "Cannot read this save. The file was left untouched.";
    focus(-1);
    return false;
  }
  menu.name = i == 1 ? "" : saves.at(menu.server).name;
  menu.address = i == 4 ? std::to_string(saves.at(menu.server).seed) : "";
  if (i == 4)
    menu.name = menu.name.substr(0, 57) + " (copy)";
  menu.dialog = i == 2 ? ServerDialog::Edit : i == 3 ? ServerDialog::Delete : ServerDialog::Add;
  focus(i == 3 ? -1 : 0);
  return false;
}
bool Singleplayer::event(const SDL_Event& e) {
  const auto layout = menu_layout(width, height, menu.screen, menu.dialog);
  const bool list = menu.dialog == ServerDialog::None;
  const auto select = [&](int n) {
    if (n < 0 || n >= int(saves.size()))
      return;
    menu.server = n;
    menu.selected = -1;
    focus(-1);
    menu.scroll = std::clamp(menu.scroll, std::max(0, n - layout.visible_rows + 1), n);
  };
  if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_MOTION) {
    bool motion = e.type == SDL_EVENT_MOUSE_MOTION;
    int w = width, h = height;
    SDL_GetWindowSize(window, &w, &h);
    float x = (motion ? e.motion.x : e.button.x) * width / std::max(w, 1),
          y = (motion ? e.motion.y : e.button.y) * height / std::max(h, 1);
    menu.hovered = menu_button_at(layout, x, y);
    if (motion || e.button.button != SDL_BUTTON_LEFT)
      return false;
    if (menu.hovered >= 0)
      return activate(menu.hovered);
    if (list && layout.list.contains(x, y)) {
      int n = menu.scroll + int((y - layout.list.y) / (36 * layout.scale));
      if (n < int(saves.size())) {
        select(n);
        if (e.button.clicks >= 2)
          return activate(0);
      }
    } else if (menu.dialog != ServerDialog::Delete) {
      if (layout.fields[0].contains(x, y))
        focus(list ? 2 : 0);
      else if (menu.dialog == ServerDialog::Add && layout.fields[1].contains(x, y))
        focus(1);
      else if (list)
        focus(-1);
    }
  } else if (e.type == SDL_EVENT_MOUSE_WHEEL && list) {
    menu.scroll = std::clamp(menu.scroll - (e.wheel.y > 0 ? 1 : -1), 0,
                             std::max(0, int(saves.size()) - layout.visible_rows));
  } else if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) {
    if (menu.field == 2)
      focus(-1);
    else
      return activate(list ? 5 : 1);
  } else if (menu.field >= 0) {
    if (e.type == SDL_EVENT_KEY_DOWN &&
        (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER || e.key.key == SDLK_TAB)) {
      if (list) {
        focus(-1);
        select(0);
      } else if (menu.dialog == ServerDialog::Add && (!menu.field || e.key.key == SDLK_TAB))
        focus(1 - menu.field);
      else
        return activate(0);
    } else {
      auto& value = list ? menu.filter : menu.field ? menu.address : menu.name;
      auto before = value;
      edit(e, value, 64);
      if (list && before != value)
        refresh();
    }
  } else if (e.type == SDL_EVENT_KEY_DOWN) {
    auto key = e.key.key;
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE)
      return activate(menu.selected >= 0 ? menu.selected : list && menu.server < 0 ? 1 : 0);
    if (list && key == SDLK_DOWN)
      select(menu.server + 1);
    if (list && key == SDLK_UP)
      select(menu.server - 1);
    if (key == SDLK_TAB || key == SDLK_RIGHT || key == SDLK_LEFT) {
      int step = key == SDLK_LEFT || (e.key.mod & SDL_KMOD_SHIFT) ? -1 : 1;
      do {
        menu.selected = (menu.selected + step + layout.count) % layout.count;
      } while (!menu_button_enabled(menu, menu.selected));
    }
  }
  return false;
}
void Singleplayer::show(Panel next) {
  panel = next;
  first = selected = 0;
  query.clear();
  if (panel == Pause) {
    // Vanilla's pause menu opens with no widget focused; the first keyboard
    // navigation shows the highlight and moves from the first row.
    pause_focus = kPauseFocusBack;
    pause_icon_focus = 0;
    pause_focus_visible = false;
    pause_hover_action = -1;
    pause_status.clear();
  }
  if (panel == Biomes)
    SDL_StartTextInput(window);
  else
    SDL_StopTextInput(window);
}
std::vector<Destination> Singleplayer::matches() const {
  std::vector<Destination> result;
  auto term = lower(display(query));
  for (auto& d : destinations())
    if (display(d.biome).find(term) != std::string::npos)
      result.push_back(d);
  return result;
}
RectPx Singleplayer::row(int i) const {
  int s = menu_scale(width, height);
  return {width * .5f - 126 * s, height * .5f + (i * 23 - 78) * s, 252.f * s, 20.f * s};
}
void Singleplayer::overlay(SDL_Renderer* r, const MenuResources* resources, const LocalWorld& world,
                           const PlayerState& p, int chunks) {
  int s = menu_scale(width, height);
  const bool vanilla =
      resources != nullptr && resources->assets != nullptr && resources->assets->vanilla;
  const MenuAssets* a = vanilla ? resources->assets : nullptr;
  const auto label = [&](const char* key, const char* english) {
    return a != nullptr ? menu_text(*a, key, english) : std::string(english);
  };
  const auto measure = [&](const std::string& value) {
    return vanilla ? static_cast<int>(std::lround(menu_text_width(*resources, value, float(s))))
                   : text_width(value, s);
  };
  const auto text = [&](int x, int y, const std::string& value, Rgb8 color) {
    if (vanilla)
      draw_menu_text(r, *resources, static_cast<float>(x), static_cast<float>(y), value,
                     static_cast<float>(s), color);
    else
      draw_text(r, x, y, value, s, color);
  };
  const auto centered = [&](int y, const std::string& value, Rgb8 color = Rgb8{255, 255, 255}) {
    text((width - measure(value)) / 2, y, value, color);
  };
  // Pause and biome rows use the game's real widget sprites and font when the
  // menu resources are there; the placeholder font stays as a fallback only.
  const auto button = [&](int i, bool active, const std::string& value) {
    const auto box = row(i);
    if (vanilla) {
      draw_menu_button(r, *resources, box, s, true, active, value);
      return;
    }
    SDL_FRect rect{box.x, box.y, box.w, box.h};
    SDL_SetRenderDrawColor(r, active ? 225 : 95, active ? 244 : 105, active ? 234 : 114, 255);
    SDL_RenderFillRect(r, &rect);
    rect.x += s;
    rect.y += s;
    rect.w -= 2 * s;
    rect.h -= 2 * s;
    SDL_SetRenderDrawColor(r, active ? 53 : 41, active ? 106 : 48, active ? 82 : 56, 245);
    SDL_RenderFillRect(r, &rect);
    centered(int(box.y) + 6 * s, value);
  };
  std::string dim = kDimensions[world.dimension()];
  if (!world.ready) {
    SDL_SetRenderDrawColor(r, 23, 32, 44, 255);
    SDL_RenderClear(r);
    centered(height / 2 - 12 * s, "Generating " + dim + "...");
    centered(height / 2 + 10 * s, "Esc to return to worlds");
    return;
  }
  if (panel == Play) {
    auto coord = [](double x) { return std::to_string(int(std::floor(x))); };
    text(6 * s, 6 * s, dim + " / " + display(world.biome()), {255, 255, 255});
    text(6 * s, 18 * s,
         coord(p.x) + "  " + coord(p.y) + "  " + coord(p.z) + "    " + std::to_string(chunks) +
             " chunks",
         {239, 239, 239});
    text(6 * s, 30 * s,
         world.flying ? "F Walk   Space / Ctrl Fly   Esc Menu" : "F Fly   B Biomes   Esc Menu",
         {230, 230, 230});
    if (world.searching())
      centered(height / 2 - 24 * s, "Finding biome...  Esc to cancel");
  } else if (panel == Pause) {
    // PauseScreen (26.3): the world stays behind a 25% black veil (the
    // unmodified inworld_menu_background.png is a uniform 16x16 black at alpha
    // 64), with a 212x166 centred grid aligned a quarter of the way down.
    const PauseLayout pl = pause_screen_layout(width, height);
    const int ps = pl.scale;
    if (vanilla)
      ensure_pause_icons(r, *a);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    if (vanilla)
      SDL_SetRenderDrawColor(r, 0, 0, 0, 64);
    else
      SDL_SetRenderDrawColor(r, 8, 10, 17, 160);
    SDL_RenderFillRect(r, nullptr);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);

    const std::string heading = label("menu.game", "Game Menu");
    const std::string back_label = label("menu.returnToGame", "Back to Game");
    const std::string adv_label = label("gui.advancements", "Advancements");
    const std::string stats_label = label("gui.stats", "Statistics");
    const std::string options_label = label("menu.options", "Options...");
    const std::string world_options_label =
        label("options.worldOptions.button", "World Options...");
    const std::string quit_label = label("menu.returnToMenu", "Save and Quit to Title");
    const int heading_w =
        vanilla ? static_cast<int>(std::lround(menu_text_width(*resources, heading, 1.0f)))
                : text_width(heading, 1);
    const int heading_lx = pl.logical_w / 2 - heading_w / 2;
    text(pl.ox + heading_lx * ps, pl.oy + 40 * ps, heading, {255, 255, 255});

    const int focused_action =
        pause_focus_visible ? pause_focus_action(pause_focus, pause_icon_focus) : -1;
    const auto highlighted = [&](int action) {
      return pause_hover_action == action || focused_action == action;
    };
    const auto placeholder = [&](const RectPx& box, bool enabled, bool active,
                                 const std::string& value) {
      SDL_FRect rect{box.x, box.y, box.w, box.h};
      const bool lit = enabled && active;
      SDL_SetRenderDrawColor(r, lit ? 225 : 95, lit ? 244 : 105, lit ? 234 : 114, 255);
      SDL_RenderFillRect(r, &rect);
      rect.x += ps;
      rect.y += ps;
      rect.w -= 2 * ps;
      rect.h -= 2 * ps;
      SDL_SetRenderDrawColor(r, lit ? 53 : 41, lit ? 106 : 48, lit ? 82 : 56, 245);
      SDL_RenderFillRect(r, &rect);
      if (!value.empty()) {
        const int w = text_width(value, ps);
        draw_text(r, int(box.x) + (int(box.w) - w) / 2, int(box.y) + 6 * ps, value, ps,
                  enabled ? Rgb8{255, 255, 255} : Rgb8{160, 160, 160});
      }
    };
    const auto draw_button = [&](const RectPx& box, bool enabled, bool focused,
                                 const std::string& value) {
      if (vanilla)
        draw_menu_button(r, *resources, box, ps, enabled, focused, value);
      else
        placeholder(box, enabled, focused, value);
    };
    draw_button(pl.back, true, highlighted(kPauseActionBack), back_label);
    // Advancements, Statistics, Options..., World Options... and all four icon
    // actions have no native implementation. They use the game's disabled
    // button sprite and grey label, and never respond to clicks or keyboard
    // activation; hovering explains why in a tooltip.
    draw_button(pl.advancements, false, false, adv_label);
    draw_button(pl.statistics, false, false, stats_label);
    // Icon row order from PauseScreen.createPauseMenu: report bugs, give
    // feedback, friends, player reporting. None are wired in singleplayer;
    // player reporting is also inactive because there are no other players.
    for (int i = 0; i < 4; ++i) {
      if (vanilla) {
        draw_menu_button(r, *resources, pl.icons[i], ps, false, false, "");
        SDL_Texture* sprite = i == 0   ? pause_icons[0]
                              : i == 1 ? pause_icons[1]
                              : i == 2 ? resources->friends_icon
                                       : pause_icons[2];
        if (sprite != nullptr) {
          // CenteredIcon: x + width/2 - spriteWidth/2 = x + 10 - 7 = x + 3.
          const SDL_FRect destination{pl.icons[i].x + 3.0f * ps, pl.icons[i].y + 3.0f * ps,
                                      15.0f * ps, 15.0f * ps};
          SDL_RenderTexture(r, sprite, nullptr, &destination);
        }
      } else {
        placeholder(pl.icons[i], false, false, "");
      }
    }
    draw_button(pl.options, false, false, options_label);
    draw_button(pl.world_options, false, false, world_options_label);
    draw_button(pl.quit, true, highlighted(kPauseActionQuit), quit_label);

    if (!pause_status.empty()) {
      const int status_w =
          vanilla ? static_cast<int>(std::lround(menu_text_width(*resources, pause_status, 1.0f)))
                  : text_width(pause_status, 1);
      const int status_lx = pl.logical_w / 2 - status_w / 2;
      const int status_ly = pl.grid_y + kPauseGridHeight + 10;
      text(pl.ox + status_lx * ps, pl.oy + status_ly * ps, pause_status, {255, 255, 255});
    }

    if (vanilla) {
      int tip_action = -1;
      if (pause_hover_action >= 0 && !pause_action_enabled(pause_hover_action))
        tip_action = pause_hover_action;
      else if (pause_focus_visible && focused_action >= 0 && !pause_action_enabled(focused_action))
        tip_action = focused_action;
      if (tip_action >= 0) {
        static constexpr const char* kTipKeys[8] = {"gui.advancements",
                                                    "gui.stats",
                                                    "menu.reportBugs",
                                                    "menu.sendFeedback",
                                                    "gui.friends.open.tooltip",
                                                    "menu.playerReporting.no_players",
                                                    "menu.options",
                                                    "options.worldOptions.button"};
        static constexpr const char* kTipEnglish[8] = {
            "Advancements",  "Statistics",      "Report Bugs",
            "Give Feedback", "Friends",         "There are no players to report in this world",
            "Options...",    "World Options..."};
        const int key_index = pause_action_caption_key(tip_action);
        std::string tip_text =
            key_index >= 0 ? label(kTipKeys[key_index], kTipEnglish[key_index]) : std::string();
        if (!tip_text.empty() && tip_action != kPauseActionPlayerReporting)
          tip_text += ": " + label("options.narrator.notavailable", "Not Available");
        if (!tip_text.empty()) {
          const int tip_w =
              static_cast<int>(std::lround(menu_text_width(*resources, tip_text, 1.0f)));
          const float box_w = static_cast<float>(tip_w + 8) * ps;
          const float box_h = 16.0f * ps;
          RectPx anchor = pl.icons[0];
          if (tip_action == kPauseActionBack)
            anchor = pl.back;
          else if (tip_action == kPauseActionAdvancements)
            anchor = pl.advancements;
          else if (tip_action == kPauseActionStatistics)
            anchor = pl.statistics;
          else if (tip_action >= kPauseActionReportBugs &&
                   tip_action <= kPauseActionPlayerReporting)
            anchor = pl.icons[tip_action - kPauseActionReportBugs];
          else if (tip_action == kPauseActionOptions)
            anchor = pl.options;
          else if (tip_action == kPauseActionWorldOptions)
            anchor = pl.world_options;
          else if (tip_action == kPauseActionQuit)
            anchor = pl.quit;
          float bx = anchor.x;
          float by = anchor.y + anchor.h + 4.0f * ps;
          if (pause_hover_action == tip_action) {
            bx = std::round(pause_mouse_x) + 12.0f;
            by = std::round(pause_mouse_y) - 12.0f;
          }
          bx = std::clamp(bx, 2.0f, std::max(2.0f, static_cast<float>(width) - box_w - 2.0f));
          by = std::clamp(by, 2.0f, std::max(2.0f, static_cast<float>(height) - box_h - 2.0f));
          SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
          SDL_SetRenderDrawColor(r, 0x50, 0x00, 0xFF, 0xFF);
          SDL_FRect box{bx, by, box_w, box_h};
          SDL_RenderFillRect(r, &box);
          SDL_SetRenderDrawColor(r, 0x10, 0x10, 0x10, 0xF0);
          box = {bx + ps, by + ps, box_w - 2.0f * ps, box_h - 2.0f * ps};
          SDL_RenderFillRect(r, &box);
          SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
          text(int(std::lround(bx + 4.0f * ps)), int(std::lround(by + 4.0f * ps)), tip_text,
               {255, 255, 255});
        }
      }
    }
  } else if (panel == Biomes) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 8, 10, 17, 175);
    SDL_RenderFillRect(r, nullptr);
    auto list = matches();
    int count = std::min(page, int(list.size()) - first);
    centered(height / 2 - 103 * s, "Find a Biome   " + std::to_string(list.size()) + " matches");
    centered(height / 2 - 90 * s, "Search  " + query + "_", {166, 231, 184});
    if (count == 0)
      centered(height / 2, "No matching biomes");
    for (int i = 0; i < count; ++i) {
      const std::string item =
          display(list[first + i].biome) + "  /  " + kDimensions[list[first + i].dimension];
      button(i, i + first == selected, item);
    }
    centered(height / 2 + 88 * s, "Type to filter   Up / Down   Enter   Esc Back");
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
  }
  if (!world.status.empty())
    centered(height / 2 + 102 * s, world.status, {255, 176, 126});
}
bool Singleplayer::play_event(const SDL_Event& e, LocalWorld& world, PlayerState& p,
                              ChunkStore& store) {
  const auto key = e.type == SDL_EVENT_KEY_DOWN ? e.key.key : SDLK_UNKNOWN;
  if (!world.ready) {
    if (key == SDLK_ESCAPE)
      leave = world.save();
    return true;
  }
  if (world.searching()) {
    if (key == SDLK_ESCAPE)
      world.cancel_search();
    return true;
  }
  // An open container is a modal screen owned by the window's shared
  // ContainerInputController; let its events reach that path.
  if (world.container_open())
    return false;
  if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST && panel == Play) {
    show(Pause);
    return true;
  }
  if (key == SDLK_ESCAPE) {
    if (panel == Biomes) {
      show(Play);
      return true;
    }
    show(panel == Pause ? Play : Pause);
    return true;
  }
  if (panel == Pause) {
    const PauseLayout layout = pause_screen_layout(width, height);
    const auto activate = [&](int action) {
      if (!pause_action_enabled(action))
        return; // Disabled controls never run; hover shows the reason.
      switch (action) {
      case kPauseActionBack:
        show(Play);
        break;
      case kPauseActionQuit:
        leave = world.save();
        break;
      default:
        break;
      }
    };
    if (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
      const bool motion = e.type == SDL_EVENT_MOUSE_MOTION;
      int w = width, h = height;
      SDL_GetWindowSize(window, &w, &h);
      const float x = (motion ? e.motion.x : e.button.x) * width / std::max(w, 1);
      const float y = (motion ? e.motion.y : e.button.y) * height / std::max(h, 1);
      pause_mouse_x = x;
      pause_mouse_y = y;
      const int hit = pause_action_at(layout, x, y);
      pause_hover_action = hit;
      if (!motion && e.button.button == SDL_BUTTON_LEFT && hit >= 0 && pause_action_enabled(hit))
        activate(hit);
      return true;
    }
    if (e.type == SDL_EVENT_KEY_DOWN) {
      switch (key) {
      case SDLK_DOWN:
        pause_focus = pause_focus_step(pause_focus, 1, false);
        pause_focus_visible = true;
        pause_status.clear();
        break;
      case SDLK_UP:
        pause_focus = pause_focus_step(pause_focus, -1, false);
        pause_focus_visible = true;
        pause_status.clear();
        break;
      case SDLK_LEFT:
      case SDLK_RIGHT:
        pause_focus = pause_focus_step(pause_focus, key == SDLK_RIGHT ? 1 : -1, false);
        pause_focus_visible = true;
        pause_status.clear();
        break;
      case SDLK_TAB: {
        const int step = (e.key.mod & SDL_KMOD_SHIFT) ? -1 : 1;
        pause_focus = pause_focus_step(pause_focus, step, true);
        pause_focus_visible = true;
        pause_status.clear();
        break;
      }
      case SDLK_RETURN:
      case SDLK_KP_ENTER:
      case SDLK_SPACE:
        if (pause_focus_visible) {
          pause_status.clear();
          const int action = pause_focus_action(pause_focus, pause_icon_focus);
          if (pause_action_enabled(action))
            activate(action);
        } else {
          pause_focus_visible = true;
        }
        break;
      default:
        break;
      }
    }
    return true;
  }
  if (panel == Biomes) {
    auto old = query;
    edit(e, query, 30);
    if (old != query)
      first = selected = 0;
    auto list = matches();
    int count = int(list.size());
    if (!count)
      return true;
    bool accept = key == SDLK_RETURN || key == SDLK_KP_ENTER;
    if (key == SDLK_UP || key == SDLK_DOWN || e.type == SDL_EVENT_MOUSE_WHEEL) {
      int delta = key == SDLK_UP || (e.type == SDL_EVENT_MOUSE_WHEEL && e.wheel.y > 0) ? -1 : 1;
      selected = std::clamp(selected + delta, 0, count - 1);
      first = std::clamp(first, std::max(0, selected - page + 1), selected);
    }
    if (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
      bool motion = e.type == SDL_EVENT_MOUSE_MOTION;
      int w = width, h = height;
      SDL_GetWindowSize(window, &w, &h);
      float x = (motion ? e.motion.x : e.button.x) * width / std::max(w, 1),
            y = (motion ? e.motion.y : e.button.y) * height / std::max(h, 1);
      for (int i = 0; i < page && i + first < count; ++i)
        if (row(i).contains(x, y)) {
          selected = first + i;
          accept = !motion && e.button.button == SDL_BUTTON_LEFT;
        }
    }
    if (accept) {
      world.locate(list[selected]);
      show(Play);
    }
    return true;
  }
  if (key == SDLK_B) {
    show(Biomes);
    return true;
  }
  if (key == SDLK_F && !e.key.repeat) {
    int x = int(std::floor(p.x)), y = int(std::floor(p.y)), z = int(std::floor(p.z));
    if (!world.flying || (!block_solid_at(store, x, y, z) && !block_solid_at(store, x, y + 1, z)))
      world.flying = !world.flying;
    return true;
  }
  if (key >= SDLK_1 && key <= SDLK_9) {
    inventory.held_slot = key - SDLK_1;
    return true;
  }
  if (e.type == SDL_EVENT_MOUSE_WHEEL) {
    inventory.held_slot = (inventory.held_slot + (e.wheel.y > 0 ? 8 : 1)) % 9;
    return true;
  }
  if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && SDL_GetWindowRelativeMouseMode(window)) {
    auto pick = pick_block(store, p.x, p.y + kPlayerEyeHeight, p.z, p.yaw, p.pitch);
    if (pick.hit) {
      if (e.button.button == SDL_BUTTON_LEFT)
        world.change(pick.x, pick.y, pick.z, 0);
      if (e.button.button == SDL_BUTTON_RIGHT) {
        auto block_state = world::block_state_by_id(store.id_at(pick.x, pick.y, pick.z));
        if (block_state && world::container_spec_for_block(block_state->name)) {
          world.set_player_inventory(&inventory);
          world.open_container_at(pick.x, pick.y, pick.z);
          return true;
        }
        // Place what the held hotbar slot actually holds, not a fixed sample
        // block: the inventory screen can move any stack into the hotbar.
        int x, y, z;
        const ItemStack held = inventory.held();
        auto state =
            held.empty()
                ? std::optional<world::DefaultBlockState>{}
                : world::default_block_state(world::ItemRegistry::instance().name_of(held.item));
        if (state && placement_cell(pick, &x, &y, &z) && !block_solid_at(store, x, y, z))
          world.change(x, y, z, state->id);
      }
    }
    return true;
  }
  return false;
}
} // namespace mc::client
