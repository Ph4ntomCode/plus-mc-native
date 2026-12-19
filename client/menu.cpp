// SPDX-License-Identifier: GPL-3.0-or-later
//
// The title screen from docs/VANILLA_CLIENT_UI.md §2-§3. The geometry is the
// 26.3 one: a 256x44 wordmark at y=30, three 200x20 main buttons at
// H/4+48/72/96, a centred row of three 20x20 icons at H/4+120, and the split
// 98x20 Options/Quit row at H/4+144. All of it is laid out in logical GUI
// pixels, so the same numbers hold at every GUI scale.
//
// There is one rendering of that geometry: the player's own textures (wordmark,
// edition, the six panorama faces, the widget sprites, the icons, the full
// installed font chain and the installed language files), read from their
// Minecraft install by client/assets.cpp. Nothing is bundled, so the build
// redistributes no Mojang art — and nothing is generated to stand in for it.
// Without those textures the menu refuses to draw rather than substitute art
// that is not the player's.

#include "menu.h"

#include "assets.h"
#include "scale.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(PLUSMC_HAVE_SDL3)
#include <SDL3/SDL.h>
#endif

namespace mc::client {
namespace {

constexpr int kMainWidth = 200;
constexpr int kMainHeight = 20;
constexpr int kMainStride = 24;
constexpr int kIconSize = 20;
constexpr int kIconGap = 4;
constexpr int kIconRowWidth = 3 * kIconSize + 2 * kIconGap; // 68
constexpr int kBottomWidth = 98;
constexpr float kPi = 3.14159265f;

// Title order from the reference: the three main rows, then Friends, Language
// and Accessibility, then the split Options/Quit row. The empty labels belong
// to the icon buttons, which carry no text.
constexpr MenuIcon kTitleIcons[8] = {MenuIcon::None,     MenuIcon::None,        MenuIcon::Realms,
                                     MenuIcon::Friends,  MenuIcon::Language,    MenuIcon::Accessibility,
                                     MenuIcon::None,     MenuIcon::None};

// 0 is Auto; a positive value is clamped to the automatic maximum by
// menu_scale(), as the game's own GUI scale option does.
int g_gui_scale_override = 0;

// Button indices for the OptionsScreen grid, in vanilla's init order.
enum OptionButton {
  kOptFov = 0,
  kOptOnline = 1,
  kOptSkin = 2,
  kOptSounds = 3,
  kOptVideo = 4,
  kOptControls = 5,
  kOptLanguage = 6,
  kOptChat = 7,
  kOptPacks = 8,
  kOptAccessibility = 9,
  kOptTelemetry = 10,
  kOptCredits = 11,
  kOptDone = 12,
  kOptionsCount = 13
};

// AccessibilityOptionsScreen widgets, in the order OptionsList adds them.
enum AccessibilityButton {
  kAccNarrator = 0,
  kAccControls,
  kAccCaptions,
  kAccHighContrast,
  kAccMenuBlur,
  kAccTextOpacity,
  kAccTextBackground,
  kAccChatOpacity,
  kAccLineSpacing,
  kAccChatDelay,
  kAccNotificationTime,
  kAccViewBobbing,
  kAccDistortion,
  kAccFovEffects,
  kAccDarkness,
  kAccDamageTilt,
  kAccGlintSpeed,
  kAccGlintStrength,
  kAccHideFlashes,
  kAccMonochromeLogo,
  kAccPanoramaSpeed,
  kAccHideSplash,
  kAccNarratorHotkey,
  kAccRotateMinecart,
  kAccBlockOutline,
  kAccReduceMotion,
  kAccGuide,
  kAccDone,
  kAccessibilityCount
};

// VideoSettingsScreen widgets (Display, Quality & Performance, Preferences),
// with OptionsList's full-width rows and section headers.
enum VideoButton {
  kVideoResolution = 0,
  kVideoFramerate,
  kVideoVsync,
  kVideoInactivityFps,
  kVideoGuiScale,
  kVideoFullscreen,
  kVideoExclusiveFullscreen,
  kVideoBrightness,
  kVideoGraphicsApi,
  kVideoGraphicsPreset,
  kVideoBiomeBlend,
  kVideoRenderDistance,
  kVideoChunkBuilder,
  kVideoSimulationDistance,
  kVideoSmoothLighting,
  kVideoClouds,
  kVideoParticles,
  kVideoMipmaps,
  kVideoEntityShadows,
  kVideoEntityDistance,
  kVideoMenuBlur,
  kVideoCloudDistance,
  kVideoSeeThroughLeaves,
  kVideoImprovedTransparency,
  kVideoTextureFiltering,
  kVideoAnisotropic,
  kVideoWeatherRadius,
  kVideoAutosave,
  kVideoVignette,
  kVideoAttackIndicator,
  kVideoChunkFade,
  kVideoDone,
  kVideoCount
};

struct ListEntrySpec {
  bool header = false;
  bool big = false;
  int padding_top = 0;
  const char* header_key = nullptr;
  const char* header_english = nullptr;
  int widgets[2] = {-1, -1};
  int widget_count = 0;
};

ListEntrySpec list_row(int first, int second = -1, bool big = false) {
  ListEntrySpec entry;
  entry.big = big;
  entry.widgets[0] = first;
  entry.widget_count = second >= 0 ? 2 : 1;
  if (second >= 0)
    entry.widgets[1] = second;
  return entry;
}

ListEntrySpec list_header(const char* key, const char* english, int padding_top) {
  ListEntrySpec entry;
  entry.header = true;
  entry.padding_top = padding_top;
  entry.header_key = key;
  entry.header_english = english;
  return entry;
}

// The real AccessibilityOptionsScreen rows: Narrator is paired with the
// Controls button, then the 23 remaining real options follow in pairs. The
// +MC "Reduce Motion" toggle fills the empty slot of the last row.
const std::vector<ListEntrySpec>& accessibility_entries() {
  static const std::vector<ListEntrySpec> entries = {
      list_row(kAccNarrator, kAccControls),
      list_row(kAccCaptions, kAccHighContrast),
      list_row(kAccMenuBlur, kAccTextOpacity),
      list_row(kAccTextBackground, kAccChatOpacity),
      list_row(kAccLineSpacing, kAccChatDelay),
      list_row(kAccNotificationTime, kAccViewBobbing),
      list_row(kAccDistortion, kAccFovEffects),
      list_row(kAccDarkness, kAccDamageTilt),
      list_row(kAccGlintSpeed, kAccGlintStrength),
      list_row(kAccHideFlashes, kAccMonochromeLogo),
      list_row(kAccPanoramaSpeed, kAccHideSplash),
      list_row(kAccNarratorHotkey, kAccRotateMinecart),
      list_row(kAccBlockOutline, kAccReduceMotion),
  };
  return entries;
}

// The real VideoSettingsScreen list: Display / Quality & Performance /
// Preferences headers, one full-width row under Display and one under Quality.
const std::vector<ListEntrySpec>& video_entries() {
  static const std::vector<ListEntrySpec> entries = {
      list_header("options.video.display.header", "Display", 0),
      list_row(kVideoResolution, -1, true),
      list_row(kVideoFramerate, kVideoVsync),
      list_row(kVideoInactivityFps, kVideoGuiScale),
      list_row(kVideoFullscreen, kVideoExclusiveFullscreen),
      list_row(kVideoBrightness, kVideoGraphicsApi),
      list_header("options.video.quality.header", "Quality & Performance", 18),
      list_row(kVideoGraphicsPreset, -1, true),
      list_row(kVideoBiomeBlend, kVideoRenderDistance),
      list_row(kVideoChunkBuilder, kVideoSimulationDistance),
      list_row(kVideoSmoothLighting, kVideoClouds),
      list_row(kVideoParticles, kVideoMipmaps),
      list_row(kVideoEntityShadows, kVideoEntityDistance),
      list_row(kVideoMenuBlur, kVideoCloudDistance),
      list_row(kVideoSeeThroughLeaves, kVideoImprovedTransparency),
      list_row(kVideoTextureFiltering, kVideoAnisotropic),
      list_row(kVideoWeatherRadius),
      list_header("options.video.preferences.header", "Preferences", 18),
      list_row(kVideoAutosave, kVideoVignette),
      list_row(kVideoAttackIndicator, kVideoChunkFade),
  };
  return entries;
}

const std::vector<ListEntrySpec>& option_list_entries(MenuScreen screen) {
  static const std::vector<ListEntrySpec> empty;
  if (screen == MenuScreen::Accessibility)
    return accessibility_entries();
  if (screen == MenuScreen::Video)
    return video_entries();
  return empty;
}

int list_entry_height(const ListEntrySpec& entry) {
  return entry.header ? entry.padding_top + 18 : 25;
}

int option_list_height(MenuScreen screen) {
  int height = 0;
  for (const ListEntrySpec& entry : option_list_entries(screen))
    height += list_entry_height(entry);
  return height;
}

} // namespace

int menu_auto_scale(int width, int height) {
  // The game's auto rule: the largest scale that still leaves at least 320x240
  // logical pixels. No four-step cap — a 4K window legitimately reaches 9.
  return std::max(1, std::min(width / 320, height / 240));
}

int menu_scale(int width, int height) {
  const int automatic = menu_auto_scale(width, height);
  return g_gui_scale_override > 0 ? std::min(g_gui_scale_override, automatic) : automatic;
}

void set_menu_gui_scale_override(int scale) {
  g_gui_scale_override = std::max(0, scale);
}

int menu_button_count(MenuScreen screen) {
  switch (screen) {
    case MenuScreen::Title:
      return 8;
    case MenuScreen::SelectWorld:
      return 6;
    case MenuScreen::Multiplayer:
      return 7;
    case MenuScreen::Language:
      return 2; // Font Settings..., Done
    case MenuScreen::Options:
      return kOptionsCount;
    case MenuScreen::Accessibility:
      return kAccessibilityCount;
    case MenuScreen::Video:
      return kVideoCount;
  }
  return 0;
}

MenuIcon menu_button_icon(MenuScreen screen, int index) {
  if (index < 0 || index >= menu_button_count(screen))
    return MenuIcon::None;
  return screen == MenuScreen::Title ? kTitleIcons[index] : MenuIcon::None;
}

bool menu_button_unsupported(MenuScreen screen, int index) {
  if (index < 0 || index >= menu_button_count(screen))
    return false;
  switch (screen) {
    case MenuScreen::Title:
      return index == 2 || index == 3; // Realms and Friends have no service.
    case MenuScreen::Language:
      return index == 0; // Font Settings... has no native screen.
    case MenuScreen::Options:
      // FOV, Video Settings..., Language..., Accessibility Settings... and Done
      // are the controls the native client implements.
      return !(index == kOptFov || index == kOptVideo || index == kOptLanguage ||
               index == kOptAccessibility || index == kOptDone);
    case MenuScreen::Accessibility:
      // Panorama Scroll Speed, Hide Splash Texts, Reduce Motion and Done.
      return !(index == kAccPanoramaSpeed || index == kAccHideSplash ||
               index == kAccReduceMotion || index == kAccDone);
    case MenuScreen::Video:
      // GUI Scale, Fullscreen and Done.
      return !(index == kVideoGuiScale || index == kVideoFullscreen ||
               index == kVideoDone);
    case MenuScreen::SelectWorld:
    case MenuScreen::Multiplayer:
      return false;
  }
  return false;
}

bool menu_button_enabled(const MenuState& state, int index) {
  const auto screen = state.screen;
  if (index < 0 || index >= menu_button_count(screen))
    return false;
  if (menu_button_unsupported(screen, index))
    return false;
  if (screen == MenuScreen::Title)
    return true;
  if (screen == MenuScreen::Language || screen == MenuScreen::Options ||
      screen == MenuScreen::Accessibility || screen == MenuScreen::Video)
    return state.dialog == ServerDialog::None;
  if (state.busy)
    return state.probing && index == 6;
  if (state.dialog != ServerDialog::None)
    return index == 1 ||
           (index == 0 && (state.dialog == ServerDialog::Delete ||
                           state.dialog == ServerDialog::Optional ||
                           (screen == MenuScreen::SelectWorld ? state.name.find_first_not_of(' ') != std::string::npos : !state.address.empty())));
  // With no worlds and no servers, the game greys out everything that needs a
  // selection; the rest really are live.
  if (screen == MenuScreen::SelectWorld)
    return state.server >= 0 || index == 1 || index == 5;
  if (screen == MenuScreen::Multiplayer)
    return state.server >= 0 || index == 1 || index == 2 ||
           index >= 5; // Direct, Add, Refresh, Cancel
  return false;
}

bool menu_button_is_slider(MenuScreen screen, int index) {
  if (screen == MenuScreen::Options)
    return index == kOptFov;
  if (screen == MenuScreen::Accessibility) {
    switch (index) {
      case kAccMenuBlur:
      case kAccTextOpacity:
      case kAccChatOpacity:
      case kAccLineSpacing:
      case kAccChatDelay:
      case kAccNotificationTime:
      case kAccDistortion:
      case kAccFovEffects:
      case kAccDarkness:
      case kAccDamageTilt:
      case kAccGlintSpeed:
      case kAccGlintStrength:
      case kAccPanoramaSpeed:
        return true;
      default:
        return false;
    }
  }
  if (screen == MenuScreen::Video) {
    switch (index) {
      case kVideoResolution:
      case kVideoFramerate:
      case kVideoBrightness:
      case kVideoBiomeBlend:
      case kVideoRenderDistance:
      case kVideoSimulationDistance:
      case kVideoMipmaps:
      case kVideoEntityDistance:
      case kVideoMenuBlur:
      case kVideoCloudDistance:
      case kVideoAnisotropic:
      case kVideoWeatherRadius:
      case kVideoChunkFade:
        return true;
      default:
        return false;
    }
  }
  return false;
}

float menu_slider_fraction(const MenuState& state, const MenuSettings& settings, int index) {
  // Only sliders the client actually implements have a live fraction. Every
  // unsupported slider is drawn disabled and never shows an invented value.
  auto clamp01 = [](float value) { return std::clamp(value, 0.0f, 1.0f); };
  if (state.screen == MenuScreen::Options && index == kOptFov)
    return clamp01((static_cast<float>(settings.fov) - 30.0f) / 80.0f);
  if (state.screen == MenuScreen::Accessibility && index == kAccPanoramaSpeed)
    return clamp01(static_cast<float>(settings.panorama_speed) / 100.0f);
  return 0.0f;
}

std::vector<int> menu_filtered_languages(const MenuState& state, const MenuAssets& assets) {
  std::vector<int> indices;
  const auto lower = [](std::string_view text) {
    std::string out(text);
    for (char& c : out)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
  };
  const std::string needle = lower(state.filter);
  for (int i = 0; i < static_cast<int>(assets.languages.size()); ++i) {
    if (needle.empty()) {
      indices.push_back(i);
      continue;
    }
    const LanguageInfo& language = assets.languages[static_cast<std::size_t>(i)];
    if (lower(language.name).find(needle) != std::string::npos ||
        lower(language.region).find(needle) != std::string::npos)
      indices.push_back(i);
  }
  return indices;
}

MenuLayout menu_layout(int width, int height, MenuScreen screen, ServerDialog dialog,
                       int scroll, int option_scroll) {
  MenuLayout layout;
  layout.scale = menu_scale(width, height);
  const int scale = layout.scale;
  const int logical_w = width / scale;
  const int logical_h = height / scale;
  // A window that is not a multiple of the scale leaves a strip; centre the
  // logical canvas in it, as the game's GUI does.
  const int ox = (width - logical_w * scale) / 2;
  const int oy = (height - logical_h * scale) / 2;
  const int cx = logical_w / 2;
  (void)scroll;

  const auto place = [&](int index, int lx, int ly, int lw, int lh) {
    if (index < 0 || index >= MenuLayout::kMaxButtons)
      return;
    layout.buttons[index] = RectPx{static_cast<float>(ox + lx * scale),
                                   static_cast<float>(oy + ly * scale),
                                   static_cast<float>(lw * scale),
                                   static_cast<float>(lh * scale)};
  };

  if (screen == MenuScreen::Title) {
    const int top = logical_h / 4 + 48;
    for (int i = 0; i < 3; ++i)
      place(i, cx - kMainWidth / 2, top + i * kMainStride, kMainWidth, kMainHeight);
    for (int i = 0; i < 3; ++i)
      place(3 + i, cx - kIconRowWidth / 2 + i * (kIconSize + kIconGap), logical_h / 4 + 120,
            kIconSize, kIconSize);
    place(6, cx - kMainWidth / 2, logical_h / 4 + 144, kBottomWidth, kMainHeight);
    place(7, cx + 2, logical_h / 4 + 144, kBottomWidth, kMainHeight);
    layout.count = 8;
  } else if (screen == MenuScreen::SelectWorld && dialog == ServerDialog::None) {
    layout.visible_rows = std::max(0, (logical_h - 111) / 36);
    layout.list = {float(ox + (cx - 135) * scale), float(oy + 51 * scale), float(270 * scale),
                   float(layout.visible_rows * 36 * scale)};
    layout.fields[0] = {float(ox + (cx - 100) * scale), float(oy + 22 * scale), float(200 * scale), float(20 * scale)};
    // SelectWorldScreen: a footer 60 high holding the four-column grid, so the
    // two rows sit at height-52 and height-28 (20 high, 4 apart, centred).
    const int left = cx - 154;
    place(0, left, logical_h - 52, 150, 20);       // Play Selected World
    place(1, left + 158, logical_h - 52, 150, 20); // Create New World
    place(2, left, logical_h - 28, 71, 20);        // Edit
    place(3, left + 79, logical_h - 28, 71, 20);   // Delete
    place(4, left + 158, logical_h - 28, 71, 20);  // Re-Create
    place(5, left + 237, logical_h - 28, 71, 20);  // Cancel
    layout.count = 6;
  } else if (screen == MenuScreen::Language) {
    // Real LanguageSelectScreen: a header (12 + 9 + 15 = 36) with title and a
    // 200x15 search box, a 53-high footer with the warning and two buttons, and
    // an 18-pixel-row list. Rows start two pixels below the list top.
    layout.visible_rows = std::max(0, (logical_h - 53 - 38) / 18);
    layout.row_height = 18 * scale;
    layout.list = {float(ox + (cx - 135) * scale), float(oy + 38 * scale), float(270 * scale),
                   float((logical_h - 53 - 38) * scale)};
    layout.fields[0] = {float(ox + (cx - 100) * scale), float(oy + 17 * scale),
                        float(200 * scale), float(15 * scale)};
    place(0, cx - 154, logical_h - 28, 150, 20); // Font Settings...
    place(1, cx + 4, logical_h - 28, 150, 20);   // Done
    layout.count = 2;
  } else if (screen == MenuScreen::Options) {
    // Real OptionsScreen HeaderAndFooterLayout(this, 61, 33): a 61-high header
    // holding the title and the FOV/Online row, a centred 2-column grid in the
    // contents frame, and a 200x20 Done button in the 33-high footer.
    const int header_content_top = (61 - (9 + 8 + 20)) / 2; // 12
    (void)header_content_top;
    place(kOptFov, cx - 154, 12 + 9 + 8, 150, 20);
    place(kOptOnline, cx + 4, 12 + 9 + 8, 150, 20);
    const int grid_height = 5 * 24;
    const int grid_top = std::min(61 + 30, logical_h - 33 - grid_height);
    for (int i = 0; i < 10; ++i) {
      const int column = i % 2;
      const int row = i / 2;
      place(kOptSkin + i, cx - 154 + column * 158, grid_top + row * 24, 150, 20);
    }
    place(kOptDone, cx - 100, logical_h - 27, 200, 20);
    layout.count = kOptionsCount;
  } else if (screen == MenuScreen::Accessibility || screen == MenuScreen::Video) {
    // Both are OptionsSubScreen screens: HeaderAndFooterLayout 33/33, title at
    // y=12, a full-width OptionsList panel whose first entry sits at top+2 and
    // whose 20-high widgets sit at entryY+2 (150-wide columns at cx-155 and
    // cx+5, or a 310-wide big row), and a footer at height-27.
    const int list_top = 33;
    const int list_bottom = logical_h - 33;
    const int list_height = std::max(0, list_bottom - list_top);
    layout.list = {float(ox), float(oy + list_top * scale), float(logical_w * scale),
                   float(list_height * scale)};
    layout.clip = layout.list;
    const int total_height = option_list_height(screen);
    layout.option_max_scroll = std::max(0, 2 + total_height - list_height);
    int entry_y = list_top + 2 - option_scroll;
    for (const ListEntrySpec& entry : option_list_entries(screen)) {
      if (!entry.header) {
        const int widget_y = entry_y + 2;
        for (int i = 0; i < entry.widget_count; ++i) {
          const int index = entry.widgets[i];
          const int widget_x = entry.big ? cx - 155 : cx - 155 + i * 160;
          const int widget_w = entry.big ? 310 : 150;
          place(index, widget_x, widget_y, widget_w, 20);
          if (index >= 0 && index < MenuLayout::kMaxButtons)
            layout.clipped[index] = true;
        }
      }
      entry_y += list_entry_height(entry);
    }
    if (screen == MenuScreen::Accessibility) {
      place(kAccGuide, cx - 154, logical_h - 27, 150, 20);
      place(kAccDone, cx + 4, logical_h - 27, 150, 20);
      layout.count = kAccessibilityCount;
    } else {
      place(kVideoDone, cx - 100, logical_h - 27, 200, 20);
      layout.count = kVideoCount;
    }
  } else {
    if (dialog != ServerDialog::None) {
      const int mid = logical_h / 2;
      for (int i = 0; i < 2; ++i) {
        place(i, cx - 100, mid - 55 + i * 42, 200, 20);
        layout.fields[i] = layout.buttons[i];
      }
      place(0, cx - 100, mid + 39, 200, 20);
      place(1, cx - 100, mid + 63, 200, 20);
      layout.count = 2;
      return layout;
    }
    layout.visible_rows = std::max(0, (logical_h - 95) / 36);
    layout.list = {float(ox + (cx - 152) * scale), float(oy + 35 * scale), float(305 * scale),
                   float(layout.visible_rows * 36 * scale)};
    // JoinMultiplayerScreen: a 60-high footer with two centred rows 4 apart.
    // The top row is three 100-wide buttons (Join, Direct, Add); the bottom is
    // four 74-wide ones (Edit, Delete, Refresh, Cancel). Both rows total 308.
    const int upper_left = cx - 154;
    place(0, upper_left, logical_h - 52, 100, 20);       // Join Server
    place(1, upper_left + 104, logical_h - 52, 100, 20); // Direct Connection
    place(2, upper_left + 208, logical_h - 52, 100, 20); // Add Server
    place(3, upper_left, logical_h - 28, 74, 20);        // Edit
    place(4, upper_left + 78, logical_h - 28, 74, 20);   // Delete
    place(5, upper_left + 156, logical_h - 28, 74, 20);  // Refresh
    place(6, upper_left + 234, logical_h - 28, 74, 20);  // Cancel
    layout.count = 7;
  }
  return layout;
}

int menu_button_at(const MenuLayout& layout, float x, float y) {
  for (int i = 0; i < layout.count; ++i) {
    if (layout.clipped[i] && !layout.clip.contains(x, y))
      continue;
    if (layout.buttons[i].contains(x, y))
      return i;
  }
  return -1;
}

#if defined(PLUSMC_HAVE_SDL3)

namespace {

struct Gui {
  SDL_Renderer* renderer = nullptr;
  int scale = 1;
  int ox = 0;
  int oy = 0;
  int width = 0;  // logical pixels
  int height = 0; // logical pixels

  float sx(float logical) const { return static_cast<float>(ox) + logical * scale; }
  float sy(float logical) const { return static_cast<float>(oy) + logical * scale; }
  int tx(int logical) const { return ox + logical * scale; }
  int ty(int logical) const { return oy + logical * scale; }
};

void pop_codepoint(std::string* text) {
  if (text->empty())
    return;
  std::size_t i = text->size() - 1;
  while (i > 0 && (static_cast<unsigned char>((*text)[i]) & 0xC0) == 0x80)
    --i;
  text->erase(i);
}

std::string_view drop_first_codepoint(std::string_view text) {
  if (text.empty())
    return text;
  const unsigned char b = static_cast<unsigned char>(text[0]);
  std::size_t n = 1;
  if ((b & 0xE0) == 0xC0)
    n = 2;
  else if ((b & 0xF0) == 0xE0)
    n = 3;
  else if ((b & 0xF8) == 0xF0)
    n = 4;
  return text.substr(std::min(n, text.size()));
}

std::uint32_t next_codepoint(std::string_view text, std::size_t* pos) {
  const unsigned char b0 = static_cast<unsigned char>(text[(*pos)++]);
  if (b0 < 0x80)
    return b0;
  int extra = 0;
  std::uint32_t cp = 0;
  if ((b0 & 0xE0) == 0xC0) {
    extra = 1;
    cp = b0 & 0x1F;
  } else if ((b0 & 0xF0) == 0xE0) {
    extra = 2;
    cp = b0 & 0x0F;
  } else if ((b0 & 0xF8) == 0xF0) {
    extra = 3;
    cp = b0 & 0x07;
  } else {
    return 0xFFFD;
  }
  for (int i = 0; i < extra; ++i) {
    if (*pos >= text.size())
      return 0xFFFD;
    const unsigned char b = static_cast<unsigned char>(text[(*pos)++]);
    if ((b & 0xC0) != 0x80)
      return 0xFFFD;
    cp = (cp << 6) | (b & 0x3F);
  }
  return cp;
}

// Trims a status line to the logical width rather than letting it run off the
// screen at 320 pixels wide.
template <typename Measure>
std::string fit_text(std::string_view text, int max_width, Measure measure) {
  if (max_width <= 0)
    return {};
  if (measure(text, 1) <= max_width)
    return std::string(text);
  std::string cut(text);
  while (!cut.empty() && measure(cut + "...", 1) > max_width)
    pop_codepoint(&cut);
  if (cut.empty())
    return {};
  cut += "...";
  return cut;
}

// ---------------------------------------------------------------------------
// Vanilla: the player's own textures.
// ---------------------------------------------------------------------------

constexpr int kVanillaTextHeight = 8; // the bitmap provider's glyph box

SDL_Texture* make_texture(SDL_Renderer* renderer, const Image& image, bool streaming = false) {
  if (!image.valid())
    return nullptr;
  SDL_Texture* texture =
      SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                        streaming ? SDL_TEXTUREACCESS_STREAMING : SDL_TEXTUREACCESS_STATIC,
                        image.width, image.height);
  if (texture == nullptr)
    return nullptr;
  if (!streaming)
    SDL_UpdateTexture(texture, nullptr, image.rgba.data(), image.width * 4);
  SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
  return texture;
}

const Image* source_image(const MenuResources& resources, SDL_Texture* texture) {
  if (resources.assets == nullptr)
    return nullptr;
  const MenuAssets& assets = *resources.assets;
  if (texture == resources.wordmark)
    return &assets.wordmark;
  if (texture == resources.edition)
    return &assets.edition;
  if (texture == resources.button)
    return &assets.button;
  if (texture == resources.button_highlighted)
    return &assets.button_highlighted;
  if (texture == resources.button_disabled)
    return &assets.button_disabled;
  if (texture == resources.realms_badge)
    return &assets.realms_badge;
  if (texture == resources.news_icon)
    return &assets.news_icon;
  if (texture == resources.friends_icon)
    return &assets.friends_icon;
  if (texture == resources.language_icon)
    return &assets.language_icon;
  if (texture == resources.accessibility_icon)
    return &assets.accessibility_icon;
  if (texture == resources.text_field)
    return &assets.text_field;
  if (texture == resources.text_field_highlighted)
    return &assets.text_field_highlighted;
  if (texture == resources.slider)
    return &assets.slider;
  if (texture == resources.slider_highlighted)
    return &assets.slider_highlighted;
  if (texture == resources.slider_handle)
    return &assets.slider_handle;
  if (texture == resources.slider_handle_highlighted)
    return &assets.slider_handle_highlighted;
  if (texture == resources.scroller)
    return &assets.scroller;
  if (texture == resources.scroller_background)
    return &assets.scroller_background;
  if (texture == resources.list_background)
    return &assets.list_background;
  if (texture == resources.header_separator)
    return &assets.header_separator;
  if (texture == resources.footer_separator)
    return &assets.footer_separator;
  if (texture == resources.font)
    return &assets.font.image;
  for (std::size_t i = 0; i < resources.font_sheets.size() && i < assets.font_sheets.size();
       ++i)
    if (texture == resources.font_sheets[i])
      return &assets.font_sheets[i].image;
  return nullptr;
}

// Returns a nearest-neighbour integer-scale copy of `source`, built from the
// decoded image the first time this GUI scale needs it. Generated textures
// (splash, unifont) are not in the map and fall back to the original texture.
SDL_Texture* scaled_texture(SDL_Renderer* renderer, const MenuResources& resources,
                            SDL_Texture* source, int scale) {
  if (source == nullptr || scale <= 1)
    return source;
  const Image* image = source_image(resources, source);
  if (image == nullptr || !image->valid())
    return source;
  if (resources.scaled_gui_scale != scale) {
    for (auto& entry : resources.scaled_textures)
      SDL_DestroyTexture(entry.second);
    resources.scaled_textures.clear();
    resources.scaled_gui_scale = scale;
  }
  const auto found = resources.scaled_textures.find(source);
  if (found != resources.scaled_textures.end())
    return found->second;
  const int width = image->width * scale;
  const int height = image->height * scale;
  // Streaming keeps the software renderer from RLE-encoding the 9x nearest
  // copies (static textures are RLE-encoded and decode slowly per draw).
  SDL_Texture* scaled = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                          SDL_TEXTUREACCESS_STREAMING, width, height);
  if (scaled == nullptr)
    return source;
  std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
  for (int y = 0; y < height; ++y) {
    const std::uint8_t* src =
        image->rgba.data() +
        static_cast<std::size_t>(y / scale) * static_cast<std::size_t>(image->width) * 4;
    std::uint8_t* dst = pixels.data() + static_cast<std::size_t>(y) * width * 4;
    for (int x = 0; x < width; ++x)
      std::memcpy(dst + static_cast<std::size_t>(x) * 4,
                  src + static_cast<std::size_t>(x / scale) * 4, 4);
  }
  SDL_UpdateTexture(scaled, nullptr, pixels.data(), width * 4);
  SDL_SetTextureScaleMode(scaled, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(scaled, SDL_BLENDMODE_BLEND);
  resources.scaled_textures.emplace(source, scaled);
  return scaled;
}

void blit(SDL_Renderer* renderer, SDL_Texture* texture, float x, float y, float w, float h) {
  if (texture == nullptr)
    return;
  const SDL_FRect destination{x, y, w, h};
  SDL_RenderTexture(renderer, texture, nullptr, &destination);
}

// Draws a whole decoded image at an integer GUI scale, using the cached
// pre-scaled texture so the software renderer copies it 1:1.
void blit_image(SDL_Renderer* renderer, const MenuResources& resources,
                SDL_Texture* texture, float x, float y, float w, float h, int scale) {
  if (texture == nullptr)
    return;
  SDL_Texture* drawn = scaled_texture(renderer, resources, texture, scale);
  const SDL_FRect destination{x, y, w, h};
  SDL_RenderTexture(renderer, drawn, nullptr, &destination);
}

// Advance of one code point in logical pixels: the space provider's override,
// the ASCII sheet, the extra bitmap providers, GNU Unifont (`width/2 + 1`), or
// the missing-glyph placeholder.
float code_advance(const MenuAssets& assets, std::uint32_t cp) {
  const auto override_advance = assets.font_advances.find(cp);
  if (override_advance != assets.font_advances.end())
    return static_cast<float>(override_advance->second);
  if (cp < 128)
    return static_cast<float>(assets.font.advance[cp]);
  const auto glyph = assets.font_glyphs.find(cp);
  if (glyph != assets.font_glyphs.end())
    return static_cast<float>(glyph->second.advance);
  const auto uni = assets.unifont.find(cp);
  if (uni != assets.unifont.end())
    return static_cast<float>(uni->second.width / 2 + 1);
  return 4.0f;
}

float vanilla_width(const MenuAssets& assets, std::string_view text, float scale) {
  float total = 0.0f;
  std::size_t pos = 0;
  while (pos < text.size())
    total += code_advance(assets, next_codepoint(text, &pos)) * scale;
  return total;
}

// One white-on-transparent texture per GNU Unifont code point, built the first
// time the glyph is drawn and kept for the life of the resource set.
SDL_Texture* unifont_texture(SDL_Renderer* renderer, const MenuResources& resources,
                             std::uint32_t cp) {
  const auto cached = resources.unifont_textures.find(cp);
  if (cached != resources.unifont_textures.end())
    return cached->second;
  if (resources.assets == nullptr)
    return nullptr;
  const auto found = resources.assets->unifont.find(cp);
  if (found == resources.assets->unifont.end() || found->second.width == 0)
    return nullptr;
  const UniGlyph& glyph = found->second;
  const int width = glyph.width;
  std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * 16 * 4, 0);
  for (int row = 0; row < 16; ++row) {
    for (int col = 0; col < width; ++col) {
      if ((glyph.rows[row] >> (width - 1 - col)) & 1u) {
        std::uint8_t* px = &pixels[(static_cast<std::size_t>(row) * width + col) * 4];
        px[0] = px[1] = px[2] = 0xFF;
        px[3] = 0xFF;
      }
    }
  }
  SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                           SDL_TEXTUREACCESS_STATIC, width, 16);
  if (texture == nullptr)
    return nullptr;
  SDL_UpdateTexture(texture, nullptr, pixels.data(), width * 4);
  SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
  resources.unifont_textures.emplace(cp, texture);
  return texture;
}

// GNU Unifont is 16 pixels tall, but a logical line is 8 pixels tall. At GUI
// scale 1 the glyph is drawn 8 pixels tall; sampling the 16-pixel source with
// nearest filtering drops half its rows and garbles CJK strokes. Build a 2x2
// max-alpha half-size copy once per code point and draw that 1:1 at scale 1.
SDL_Texture* unifont_half_texture(SDL_Renderer* renderer, const MenuResources& resources,
                                  std::uint32_t cp) {
  const auto cached = resources.unifont_half_textures.find(cp);
  if (cached != resources.unifont_half_textures.end())
    return cached->second;
  if (resources.assets == nullptr)
    return nullptr;
  const auto found = resources.assets->unifont.find(cp);
  if (found == resources.assets->unifont.end() || found->second.width == 0)
    return nullptr;
  const UniGlyph& glyph = found->second;
  const int width = glyph.width;
  const int half_w = std::max(1, (width + 1) / 2);
  const int half_h = 8;
  std::vector<std::uint8_t> pixels(static_cast<std::size_t>(half_w) * half_h * 4, 0);
  for (int row = 0; row < half_h; ++row) {
    for (int col = 0; col < half_w; ++col) {
      bool ink = false;
      for (int dy = 0; dy < 2 && !ink; ++dy) {
        for (int dx = 0; dx < 2 && !ink; ++dx) {
          const int sx = col * 2 + dx;
          const int sy = row * 2 + dy;
          if (sx < width && sy < 16 && ((glyph.rows[sy] >> (width - 1 - sx)) & 1u))
            ink = true;
        }
      }
      if (ink) {
        std::uint8_t* px = &pixels[(static_cast<std::size_t>(row) * half_w + col) * 4];
        px[0] = px[1] = px[2] = 0xFF;
        px[3] = 0xFF;
      }
    }
  }
  SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                           SDL_TEXTUREACCESS_STATIC, half_w, half_h);
  if (texture == nullptr)
    return nullptr;
  SDL_UpdateTexture(texture, nullptr, pixels.data(), half_w * 4);
  SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
  SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
  resources.unifont_half_textures.emplace(cp, texture);
  return texture;
}

// One draw per glyph. The ASCII sheet, the extra bitmap sheets and GNU Unifont
// are all tinted for the colour and for the shadow, so the pixels and the
// advances are the game's; a filled rect per font pixel cost about a thousand
// draw calls a frame.
void vanilla_text(SDL_Renderer* renderer, const MenuResources& resources, float x, float y,
                  std::string_view text, float scale, Rgb8 colour) {
  if (resources.font == nullptr || resources.assets == nullptr)
    return;
  const MenuAssets& assets = *resources.assets;
  const Image& image = assets.font.image;
  const int cell_w = std::max(1, image.width / 16);
  const int cell_h = std::max(1, image.height / 16);
  const int integer_scale =
      (scale >= 1.0f && std::fabs(scale - std::round(scale)) < 0.001f)
          ? static_cast<int>(std::lround(scale))
          : 1;
  const Rgb8 shadow{static_cast<std::uint8_t>(colour.r / 4),
                    static_cast<std::uint8_t>(colour.g / 4),
                    static_cast<std::uint8_t>(colour.b / 4)};
  // Land every glyph on a whole physical pixel. A fractional destination makes
  // the nearest sampler drop a column of the glyph cell, which thins the strokes.
  const float base_x = std::round(x);
  const float base_y = std::round(y);
  const auto pass = [&](float offset, Rgb8 tint) {
    float pen = base_x + offset;
    std::size_t pos = 0;
    while (pos < text.size()) {
      const std::uint32_t cp = next_codepoint(text, &pos);
      const float advance = code_advance(assets, cp) * scale;
      const auto override_advance = assets.font_advances.find(cp);
      if (cp < 128 && override_advance == assets.font_advances.end()) {
        const unsigned char code = static_cast<unsigned char>(cp);
        SDL_Texture* font =
            scaled_texture(renderer, resources, resources.font, integer_scale);
        const float font_mul = font != resources.font ? static_cast<float>(integer_scale) : 1.0f;
        SDL_SetTextureColorMod(font, tint.r, tint.g, tint.b);
        const SDL_FRect source{static_cast<float>((code % 16) * cell_w) * font_mul,
                               static_cast<float>((code / 16) * cell_h) * font_mul,
                               static_cast<float>(cell_w) * font_mul,
                               static_cast<float>(cell_h) * font_mul};
        const SDL_FRect destination{std::round(pen), base_y + offset,
                                    static_cast<float>(cell_w) * scale,
                                    static_cast<float>(cell_h) * scale};
        SDL_RenderTexture(renderer, font, &source, &destination);
        pen += advance;
        continue;
      }
      if (override_advance != assets.font_advances.end()) {
        // Space providers carry an advance and no glyph.
        pen += advance;
        continue;
      }
      const auto glyph_it = assets.font_glyphs.find(cp);
      if (glyph_it != assets.font_glyphs.end()) {
        const FontGlyph& glyph = glyph_it->second;
        if (glyph.sheet >= 0 && glyph.sheet < static_cast<int>(resources.font_sheets.size())) {
          SDL_Texture* original_sheet = resources.font_sheets[glyph.sheet];
          if (original_sheet != nullptr) {
            SDL_Texture* sheet =
                scaled_texture(renderer, resources, original_sheet, integer_scale);
            const float sheet_mul =
                sheet != original_sheet ? static_cast<float>(integer_scale) : 1.0f;
            SDL_SetTextureColorMod(sheet, tint.r, tint.g, tint.b);
            const SDL_FRect source{static_cast<float>(glyph.sx) * sheet_mul,
                                   static_cast<float>(glyph.sy) * sheet_mul,
                                   static_cast<float>(glyph.sw) * sheet_mul,
                                   static_cast<float>(glyph.sh) * sheet_mul};
            const SDL_FRect destination{
                std::round(pen + glyph.dx * scale),
                std::round(base_y + offset + glyph.dy * scale),
                static_cast<float>(glyph.sw) * scale, static_cast<float>(glyph.sh) * scale};
            SDL_RenderTexture(renderer, sheet, &source, &destination);
          }
        }
        pen += advance;
        continue;
      }
      const auto uni_it = assets.unifont.find(cp);
      if (uni_it != assets.unifont.end()) {
        const bool half = scale < 1.5f;
        SDL_Texture* texture = half ? unifont_half_texture(renderer, resources, cp)
                                    : unifont_texture(renderer, resources, cp);
        if (texture != nullptr) {
          SDL_SetTextureColorMod(texture, tint.r, tint.g, tint.b);
          const float w = half ? static_cast<float>((uni_it->second.width + 1) / 2)
                               : static_cast<float>(uni_it->second.width) * 0.5f * scale;
          const float h = 8.0f * scale;
          const SDL_FRect destination{std::round(pen), base_y + offset, w, h};
          SDL_RenderTexture(renderer, texture, nullptr, &destination);
        }
        pen += advance;
        continue;
      }
      // No glyph: keep the missing-glyph advance and draw nothing.
      pen += advance;
    }
  };
  pass(scale, shadow);
  pass(0.0f, colour);
  SDL_SetTextureColorMod(resources.font, 0xFF, 0xFF, 0xFF);
  SDL_SetTextureColorMod(scaled_texture(renderer, resources, resources.font, integer_scale),
                         0xFF, 0xFF, 0xFF);
}

// SplashRenderer: the line is centred on the pivot, scaled to the text's own
// width, and tilted -20 degrees. The line is composed once at 1x
// (`create_menu_resources`), so a fractional scale resamples the finished line
// instead of duplicating individual font pixels apart from each other, and the
// tilted draw is a single rotated blit.
void vanilla_text_rotated(SDL_Renderer* renderer, const MenuResources& resources, float pivot_x,
                          float pivot_y, float scale, Rgb8 colour, float degrees) {
  if (resources.splash == nullptr || resources.splash_width <= 0)
    return;
  const float width = static_cast<float>(resources.splash_width) * scale;
  const float height = static_cast<float>(resources.splash_height) * scale;
  const SDL_FRect destination{pivot_x - width / 2.0f, pivot_y - 8.0f * scale, width, height};
  SDL_SetTextureColorMod(resources.splash, colour.r, colour.g, colour.b);
  SDL_RenderTextureRotated(renderer, resources.splash, nullptr, &destination,
                           static_cast<double>(degrees), nullptr, SDL_FLIP_NONE);
  SDL_SetTextureColorMod(resources.splash, 0xFF, 0xFF, 0xFF);
}

// Separable box blur over the RGB channels of an opaque RGBA buffer. Two
// horizontal-and-vertical passes give a smooth, cheap approximation of a
// Gaussian; the radius is in raster pixels.
void box_blur_rgb(std::uint8_t* pixels, int width, int height, int radius) {
  if (radius <= 0 || width < 2 || height < 2)
    return;
  const int window = radius * 2 + 1;
  std::vector<std::uint8_t> temp(static_cast<std::size_t>(width) * height * 4);
  const auto blur_line = [&](const std::uint8_t* src, std::uint8_t* dst, int count, int stride) {
    int sum[3] = {0, 0, 0};
    for (int k = -radius; k <= radius; ++k) {
      const std::uint8_t* p = src + std::clamp(k, 0, count - 1) * stride;
      sum[0] += p[0];
      sum[1] += p[1];
      sum[2] += p[2];
    }
    for (int i = 0; i < count; ++i) {
      std::uint8_t* out = dst + i * stride;
      out[0] = static_cast<std::uint8_t>((sum[0] + window / 2) / window);
      out[1] = static_cast<std::uint8_t>((sum[1] + window / 2) / window);
      out[2] = static_cast<std::uint8_t>((sum[2] + window / 2) / window);
      out[3] = 0xFF;
      const std::uint8_t* leaving = src + std::clamp(i - radius, 0, count - 1) * stride;
      const std::uint8_t* entering = src + std::clamp(i + radius + 1, 0, count - 1) * stride;
      sum[0] += entering[0] - leaving[0];
      sum[1] += entering[1] - leaving[1];
      sum[2] += entering[2] - leaving[2];
    }
  };
  for (int pass = 0; pass < 2; ++pass) {
    for (int y = 0; y < height; ++y)
      blur_line(pixels + static_cast<std::size_t>(y) * width * 4,
                temp.data() + static_cast<std::size_t>(y) * width * 4, width, 4);
    for (int x = 0; x < width; ++x)
      blur_line(temp.data() + x * 4, pixels + x * 4, height, width * 4);
  }
}

// The panorama is the six faces seen through an 85-degree camera that spins,
// the way the game's CubeMap does it. The 26.3 faces are a horizontal ring of
// four (0..3, in that order, no flips) plus the sky and ground caps (4 and 5).
// The camera also tilts the ten degrees up that PanoramaRenderer applies, which
// lowers the horizon in the frame and puts the top of a 16:9 window inside the
// sky cap.
//
// Each pixel is a ray: its face, the place along that face and the height into
// it all come from the ray, and the tilt mixes the row into the azimuth, so the
// work is per pixel rather than per column. The read is a bilinear tap, because
// the faces are 1024 square and shrink by roughly two texels a pixel at these
// window sizes, where a nearest read sparkles. The raster is kept until the
// view has moved far enough to show it, rather than rebuilt every frame.
// Projects the cube into `pixels` (width x height, RGBA) for this spin. Shared
// by the title's own panorama and by the blurred backdrop the menus sit on.
void raster_panorama(const MenuAssets& assets, int width, int height, float yaw,
                     std::uint8_t* pixels) {
  constexpr float kPitch = 10.0f * kPi / 180.0f; // PanoramaRenderer's tilt
  const float aspect = static_cast<float>(width) / static_cast<float>(std::max(1, height));
  const float tan_half = std::tan(42.5f * kPi / 180.0f);
  const float cos_yaw = std::cos(yaw);
  const float sin_yaw = std::sin(yaw);
  const float pitch_cos = std::cos(kPitch);
  const float pitch_sin = std::sin(kPitch);
  // Horizontal ray components depend only on x; compute them once per raster.
  std::vector<float> vx(static_cast<std::size_t>(width));
  for (int x = 0; x < width; ++x)
    vx[static_cast<std::size_t>(x)] =
        (2.0f * (static_cast<float>(x) + 0.5f) / static_cast<float>(width) - 1.0f) *
        aspect * tan_half;
#if defined(__SSE2__)
  const __m128i zero = _mm_setzero_si128();
  const __m128i round = _mm_set1_epi32(128);
#endif
  const auto render_rows = [&](int first, int last) {
    for (int y = first; y < last; ++y) {
      const float dy =
          (1.0f - 2.0f * (static_cast<float>(y) + 0.5f) / static_cast<float>(height)) *
          tan_half;
      // The tilt splits the row's rise into the ray's height and its reach.
      const float up = dy * pitch_cos + pitch_sin;
      const float forward = pitch_cos - dy * pitch_sin;
      const float rx_origin = -forward * sin_yaw;
      const float rz_origin = -forward * cos_yaw;
      std::uint8_t* out = pixels + static_cast<std::size_t>(y) * width * 4;
      for (int x = 0; x < width; ++x, out += 4) {
        const float vx_x = vx[static_cast<std::size_t>(x)];
        // Camera space is +x right, +y up, forward +z; the spin turns it.
        const float rx = vx_x * cos_yaw + rx_origin;
        const float rz = -vx_x * sin_yaw + rz_origin;
        const float ax = std::fabs(rx);
        const float az = std::fabs(rz);
        // A cube face is a plane a unit from the centre, so the ray lands on it
        // at (side / depth, up / depth). Both coordinates divide by that one
        // depth, and the face is the one its axis dominates: no square root, and
        // the picture is projected onto the plane rather than onto a cylinder.
        int face;
        float u;
        float v;
        if (up > ax && up > az) { // the sky cap
          face = 4;
          const float inv = 0.5f / up;
          u = 0.5f + rx * inv;
          v = 0.5f + rz * inv;
        } else if (-up > ax && -up > az) { // the ground cap
          face = 5;
          const float inv = -0.5f / up;
          u = 0.5f + rx * inv;
          v = 0.5f - rz * inv;
        } else {
          float inv;
          if (rz > 0.0f && rz >= ax) { // centred on +z
            face = 0;
            inv = 0.5f / rz;
            u = 0.5f + rx * inv;
          } else if (rx > 0.0f && rx >= az) { // centred on +x
            face = 1;
            inv = 0.5f / rx;
            u = 0.5f - rz * inv;
          } else if (rz < 0.0f) { // centred on -z
            face = 2;
            inv = -0.5f / rz;
            u = 0.5f + rx * inv;
          } else { // centred on -x
            face = 3;
            inv = -0.5f / rx;
            u = 0.5f - rz * inv;
          }
          v = 0.5f - up * inv;
        }
        const Image& image = assets.panorama[face];
        const int iw = image.width;
        const int ih = image.height;
        // Sample at texel centres and blend: the game reads this cube through a
        // filtered sampler, so a nearest read sparkles as it moves. The tap is
        // 8-bit fixed point; on x86_64 the four channels are blended together
        // with SSE2 instead of 12 float operations per pixel.
        const float tex_x = std::clamp(u * static_cast<float>(iw) - 0.5f, 0.0f,
                                       static_cast<float>(iw - 1));
        const float tex_y = std::clamp(v * static_cast<float>(ih) - 0.5f, 0.0f,
                                       static_cast<float>(ih - 1));
        const int x0 = static_cast<int>(tex_x);
        const int y0 = static_cast<int>(tex_y);
        const int x1 = std::min(x0 + 1, iw - 1);
        const int y1 = std::min(y0 + 1, ih - 1);
        int fx = static_cast<int>((tex_x - static_cast<float>(x0)) * 256.0f + 0.5f);
        int fy = static_cast<int>((tex_y - static_cast<float>(y0)) * 256.0f + 0.5f);
        fx = std::clamp(fx, 0, 256);
        fy = std::clamp(fy, 0, 256);
        const int gx = 256 - fx;
        const int gy = 256 - fy;
        const std::uint8_t* top =
            image.rgba.data() + static_cast<std::size_t>(y0) * iw * 4;
        const std::uint8_t* bottom =
            image.rgba.data() + static_cast<std::size_t>(y1) * iw * 4;
        const std::uint8_t* p00 = top + x0 * 4;
        const std::uint8_t* p01 = top + x1 * 4;
        const std::uint8_t* p10 = bottom + x0 * 4;
        const std::uint8_t* p11 = bottom + x1 * 4;
#if defined(__SSE2__)
        std::uint32_t v00, v01, v10, v11;
        std::memcpy(&v00, p00, 4);
        std::memcpy(&v01, p01, 4);
        std::memcpy(&v10, p10, 4);
        std::memcpy(&v11, p11, 4);
        const __m128i wh = _mm_set_epi16(fx, gx, fx, gx, fx, gx, fx, gx);
        __m128i t = _mm_unpacklo_epi8(
            _mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(v00)),
                              _mm_cvtsi32_si128(static_cast<int>(v01))),
            zero);
        __m128i b = _mm_unpacklo_epi8(
            _mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(v10)),
                              _mm_cvtsi32_si128(static_cast<int>(v11))),
            zero);
        __m128i top32 = _mm_madd_epi16(t, wh);
        __m128i bottom32 = _mm_madd_epi16(b, wh);
        top32 = _mm_srli_epi32(_mm_add_epi32(top32, round), 8);
        bottom32 = _mm_srli_epi32(_mm_add_epi32(bottom32, round), 8);
        const __m128i top16 = _mm_packs_epi32(top32, top32);
        const __m128i bottom16 = _mm_packs_epi32(bottom32, bottom32);
        const __m128i both = _mm_unpacklo_epi16(top16, bottom16);
        const __m128i wv = _mm_set_epi16(fy, gy, fy, gy, fy, gy, fy, gy);
        __m128i blended = _mm_madd_epi16(both, wv);
        blended = _mm_srli_epi32(_mm_add_epi32(blended, round), 8);
        const __m128i blended16 = _mm_packs_epi32(blended, blended);
        const __m128i blended8 = _mm_packus_epi16(blended16, blended16);
        const std::uint32_t px =
            static_cast<std::uint32_t>(_mm_cvtsi128_si32(blended8)) | 0xFF000000u;
        std::memcpy(out, &px, 4);
#else
        for (int channel = 0; channel < 3; ++channel) {
          const int upper = (p00[channel] * gx + p01[channel] * fx + 128) >> 8;
          const int lower = (p10[channel] * gx + p11[channel] * fx + 128) >> 8;
          out[channel] = static_cast<std::uint8_t>((upper * gy + lower * fy + 128) >> 8);
        }
        out[3] = 0xFF;
#endif
      }
    }
  };
  // The raster is the most expensive thing in the frame and its rows are
  // independent, so it is spread across the cores like the upscales.
  parallel_rows(height, render_rows);
}

// PanoramaRenderer: spin += delta * speed * 0.1 degrees a tick, twenty ticks a
// second, so two degrees a second at the default speed. The opening frame looks
// at the camp under the big green tree, half a turn in. `speed_scale` is the
// player's own percentage multiplier (zero freezes the view for Reduced Motion).
float panorama_yaw(const MenuAssets& assets, float seconds, float speed_scale) {
  return kPi + seconds * assets.panorama_speed * speed_scale * 0.0349066f;
}

// Both drawings need all six faces; the vanilla path loads them, so this is the
// one place that has to say so.
bool panorama_ready(const MenuResources& resources) {
  if (resources.assets == nullptr)
    return false;
  for (const Image& face : resources.assets->panorama)
    if (!face.valid())
      return false;
  return true;
}

// Draws one cached panorama layer: the title's crisp view or the submenus'
// blurred backdrop. `threshold` is the spin change that merits a new
// raster. The blurred layer is rastered at up to 1280x720 and gets a box blur
// before the bilinear upscale, so the background is a real blur instead of a
// tiny picture stretched into blocks. A rebuild is never done on two draws in
// a row, so slow frames cannot make the picture rebuild every frame.
void draw_panorama_layer(SDL_Surface* target, const MenuResources& resources,
                         PanoramaLayer& layer, float seconds, float speed_scale,
                         float threshold, bool blurred) {
  if (target == nullptr || target->format != SDL_PIXELFORMAT_ARGB8888 ||
      layer.raster.empty() || layer.frame.empty() ||
      target->w != layer.width || target->h != layer.height || !panorama_ready(resources))
    return;
  const MenuAssets& assets = *resources.assets;
  const float yaw = panorama_yaw(assets, seconds, speed_scale);
  const bool moved = !layer.rastered || std::fabs(yaw - layer.rastered_yaw) >= threshold;
  const bool rebuild = !layer.rastered || (moved && !layer.rebuilt_previous_draw);
  if (rebuild) {
    raster_panorama(assets, layer.raster_width, layer.raster_height, yaw, layer.raster.data());
    if (blurred)
      box_blur_rgb(layer.raster.data(), layer.raster_width, layer.raster_height,
                   std::max(4, std::min(layer.raster_width, layer.raster_height) / 64));
    // The raster is RGBA bytes; the frame buffer holds B,G,R,A bytes, which is
    // the ARGB8888 target on little-endian hosts, so swap red and blue while
    // upscaling into it.
    scale_bilinear(layer.raster.data(), layer.raster_width, layer.raster_height,
                   static_cast<std::size_t>(layer.raster_width) * 4, layer.frame.data(),
                   layer.width, layer.height, static_cast<std::size_t>(layer.width) * 4, true,
                   false);
    if (blurred) {
      // 26.3's menu_background.png is a uniform 16x16 black at alpha 64, laid
      // over the blurred panorama by every submenu. Composite that 25% veil
      // into the cached frame; bytes are B,G,R,A on the ARGB8888 surface.
      for (std::size_t i = 0; i + 3 < layer.frame.size(); i += 4) {
        layer.frame[i] = static_cast<std::uint8_t>((layer.frame[i] * 191 + 127) / 255);
        layer.frame[i + 1] = static_cast<std::uint8_t>((layer.frame[i + 1] * 191 + 127) / 255);
        layer.frame[i + 2] = static_cast<std::uint8_t>((layer.frame[i + 2] * 191 + 127) / 255);
      }
    }
    layer.rastered = true;
    layer.rastered_yaw = yaw;
  }
  layer.rebuilt_previous_draw = rebuild;
  if (!SDL_LockSurface(target))
    return;
  auto* dst = static_cast<std::uint8_t*>(target->pixels);
  const auto* src = layer.frame.data();
  const std::size_t row_bytes = static_cast<std::size_t>(layer.width) * 4;
#if SDL_BYTEORDER == SDL_LIL_ENDIAN
  if (target->pitch == static_cast<int>(row_bytes)) {
    std::memcpy(dst, src, row_bytes * static_cast<std::size_t>(layer.height));
  } else {
    for (int y = 0; y < layer.height; ++y)
      std::memcpy(dst + static_cast<std::size_t>(y) * target->pitch,
                  src + static_cast<std::size_t>(y) * row_bytes, row_bytes);
  }
#else
  // On a big-endian host, ARGB8888 pixels are stored A,R,G,B; the frame holds
  // B,G,R,A, so reverse each pixel while copying.
  for (int y = 0; y < layer.height; ++y) {
    const auto* in = src + static_cast<std::size_t>(y) * row_bytes;
    auto* out = dst + static_cast<std::size_t>(y) * target->pitch;
    for (int x = 0; x < layer.width; ++x, in += 4, out += 4) {
      out[0] = in[3];
      out[1] = in[2];
      out[2] = in[1];
      out[3] = in[0];
    }
  }
#endif
  SDL_UnlockSurface(target);
}

void vanilla_panorama(SDL_Surface* target, const MenuResources& resources, float seconds,
                      float speed_scale) {
  const PanoramaLayer& layer = resources.panorama;
  if (layer.width <= 0 || layer.height <= 0 || resources.assets == nullptr)
    return;
  // Rebuild only when the view has moved far enough to show: 1.5 screen pixels
  // between rebuilds is invisible on the slow pan, and a rebuild costs the
  // raster plus the full-window upscale.
  const float aspect = static_cast<float>(layer.width) / static_cast<float>(layer.height);
  const float across = 2.0f * std::atan(std::tan(42.5f * kPi / 180.0f) * aspect);
  const float step = std::max(across / static_cast<float>(layer.width) * 1.5f,
                              std::fabs(resources.assets->panorama_speed * speed_scale *
                                        0.0349066f) * 0.05f);
  draw_panorama_layer(target, resources, resources.panorama, seconds, speed_scale, step,
                      false);
}

// Every screen behind the title sits on the same panorama, blurred and dimmed
// like the game's menu background. The blur hides small motion, so the backdrop
// refreshes when the spin has moved two hundredths of a radian.
void vanilla_backdrop(SDL_Surface* target, const MenuResources& resources, float seconds,
                      float speed_scale) {
  draw_panorama_layer(target, resources, resources.backdrop, seconds, speed_scale, 0.02f,
                      true);
}

// A widget sprite's nine-slice with the edge sizes its .mcmeta declares. The
// cached pre-scaled copy makes every slice a 1:1 draw at integer GUI scales.
void blit_nine_sides(SDL_Renderer* renderer, const MenuResources& resources,
                     SDL_Texture* texture, const RectPx& r, float scale, float left,
                     float top, float right, float bottom) {
  if (texture == nullptr)
    return;
  float tex_w = 0.0f;
  float tex_h = 0.0f;
  if (!SDL_GetTextureSize(texture, &tex_w, &tex_h) || tex_w <= 0.0f || tex_h <= 0.0f)
    return;
  const int integer_scale =
      (scale >= 1.0f && std::fabs(scale - std::round(scale)) < 0.001f)
          ? static_cast<int>(std::lround(scale))
          : 1;
  SDL_Texture* drawn = scaled_texture(renderer, resources, texture, integer_scale);
  const float mul = drawn != texture ? static_cast<float>(integer_scale) : 1.0f;
  const float l = std::min(std::max(0.0f, left), tex_w / 2.0f);
  const float rr = std::min(std::max(0.0f, right), tex_w - l);
  const float t = std::min(std::max(0.0f, top), tex_h / 2.0f);
  const float b = std::min(std::max(0.0f, bottom), tex_h - t);
  const float xs[4] = {0.0f, l * mul, (tex_w - rr) * mul, tex_w * mul};
  const float ys[4] = {0.0f, t * mul, (tex_h - b) * mul, tex_h * mul};
  const float dxs[4] = {r.x, r.x + l * scale, r.x + r.w - rr * scale, r.x + r.w};
  const float dys[4] = {r.y, r.y + t * scale, r.y + r.h - b * scale, r.y + r.h};
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 3; ++column) {
      const SDL_FRect source{xs[column], ys[row], xs[column + 1] - xs[column],
                             ys[row + 1] - ys[row]};
      const SDL_FRect destination{dxs[column], dys[row], dxs[column + 1] - dxs[column],
                                  dys[row + 1] - dys[row]};
      if (destination.w <= 0.0f || destination.h <= 0.0f)
        continue;
      SDL_RenderTexture(renderer, drawn, &source, &destination);
    }
  }
}

void blit_nine(SDL_Renderer* renderer, const MenuResources& resources,
               SDL_Texture* texture, const RectPx& r, float scale, float border = 3.0f) {
  blit_nine_sides(renderer, resources, texture, r, scale, border, border, border, border);
}

void draw_widget_label(SDL_Renderer* renderer, const MenuResources& resources, const RectPx& r,
                       int scale, bool enabled, std::string_view label) {
  if (label.empty())
    return;
  const MenuAssets& assets = *resources.assets;
  const float text_scale = static_cast<float>(scale);
  const int button_w = static_cast<int>(r.w) / scale;
  // AbstractButton centres in logical pixels with integer halves, then keeps a
  // two-pixel margin on each side; a long label scrolls in vanilla, while this
  // client trims it with an ellipsis so it cannot spill out of the widget.
  const auto measure = [&](std::string_view text, int measure_scale) {
    return static_cast<int>(
        std::lround(vanilla_width(assets, text, static_cast<float>(measure_scale))));
  };
  const std::string shown =
      fit_text(label, std::max(0, button_w - 4), measure);
  if (shown.empty())
    return;
  const int label_w = measure(shown, 1);
  const int text_x =
      static_cast<int>(r.x) + ((button_w - label_w) / 2) * scale;
  const int text_y =
      static_cast<int>(r.y) + (static_cast<int>(r.h) - kVanillaTextHeight * scale) / 2;
  vanilla_text(renderer, resources, static_cast<float>(text_x), static_cast<float>(text_y),
               shown, text_scale,
               enabled ? Rgb8{0xFF, 0xFF, 0xFF} : Rgb8{0xA0, 0xA0, 0xA0});
}

void vanilla_widget(SDL_Renderer* renderer, const MenuResources& resources, const RectPx& r,
                    int scale, MenuIcon icon, bool enabled, bool focused,
                    std::string_view label) {
  const MenuAssets& assets = *resources.assets;
  SDL_Texture* texture = !enabled ? resources.button_disabled
                                  : (focused ? resources.button_highlighted : resources.button);
  blit_nine(renderer, resources, texture, r, static_cast<float>(scale),
            !enabled ? 1.0f : 3.0f);

  const auto centered = [&](SDL_Texture* texture, const Image& image) {
    blit_image(renderer, resources, texture,
               r.x + (r.w - static_cast<float>(image.width) * scale) * 0.5f,
               r.y + (r.h - static_cast<float>(image.height) * scale) * 0.5f,
               static_cast<float>(image.width) * scale,
               static_cast<float>(image.height) * scale, scale);
  };
  if (icon == MenuIcon::Friends)
    centered(resources.friends_icon, assets.friends_icon);
  else if (icon == MenuIcon::Language)
    centered(resources.language_icon, assets.language_icon);
  else if (icon == MenuIcon::Accessibility)
    centered(resources.accessibility_icon, assets.accessibility_icon);
  else if (icon == MenuIcon::Realms) {
    // 26.3 keeps the plain button sprite for Realms and puts its two badges
    // against the right edge: the gem, then the news page.
    const float news_w = static_cast<float>(assets.news_icon.width) * scale;
    const float news_h = static_cast<float>(assets.news_icon.height) * scale;
    const float news_x = r.x + r.w - 3.0f * scale - news_w;
    blit_image(renderer, resources, resources.news_icon, news_x, r.y + 3.0f * scale,
               news_w, news_h, scale);
    // The badge is a 6-frame 8x8 strip; the first frame is the gem.
    const float gem = 8.0f * scale;
    if (resources.realms_badge != nullptr) {
      SDL_Texture* badge =
          scaled_texture(renderer, resources, resources.realms_badge, scale);
      const float badge_mul = badge != resources.realms_badge ? static_cast<float>(scale) : 1.0f;
      const SDL_FRect gem_source{0.0f, 0.0f, 8.0f * badge_mul, 8.0f * badge_mul};
      const SDL_FRect gem_destination{news_x - 4.0f * scale - gem,
                                      r.y + (r.h - gem) * 0.5f, gem, gem};
      SDL_RenderTexture(renderer, badge, &gem_source, &gem_destination);
    }
  }

  draw_widget_label(renderer, resources, r, scale, enabled, label);
}

// Real AbstractSliderButton: the 200x20 slider nine-slice (border 1) with an
// 8x20 handle (nine-slice borders 2/2/2/3) positioned along the track, then the
// same centred label as a button.
void vanilla_slider(SDL_Renderer* renderer, const MenuResources& resources, const RectPx& r,
                    int scale, bool enabled, bool focused, std::string_view label,
                    float fraction) {
  if (!enabled) {
    // A disabled slider is a disabled button: no live track fill and no handle.
    vanilla_widget(renderer, resources, r, scale, MenuIcon::None, false, false, label);
    return;
  }
  SDL_Texture* track = focused ? resources.slider_highlighted : resources.slider;
  float border = 1.0f;
  if (track == nullptr) {
    track = !enabled ? resources.button_disabled
                     : (focused ? resources.button_highlighted : resources.button);
    border = !enabled ? 1.0f : 3.0f;
  }
  blit_nine(renderer, resources, track, r, static_cast<float>(scale), border);
  SDL_Texture* handle =
      focused ? resources.slider_handle_highlighted : resources.slider_handle;
  if (handle == nullptr)
    handle = resources.slider_handle;
  if (handle != nullptr) {
    const float handle_w = 8.0f * static_cast<float>(scale);
    const float handle_x =
        r.x + std::clamp(fraction, 0.0f, 1.0f) * std::max(0.0f, r.w - handle_w);
    const RectPx handle_rect{handle_x, r.y, handle_w, r.h};
    blit_nine_sides(renderer, resources, handle, handle_rect, static_cast<float>(scale),
                    2.0f, 2.0f, 2.0f, 3.0f);
  }
  draw_widget_label(renderer, resources, r, scale, enabled, label);
}

// Vanilla translation strings use %s placeholders and %% for a literal percent.
std::string format_template(std::string_view pattern,
                            std::initializer_list<std::string_view> args) {
  const std::vector<std::string_view> values(args);
  std::string out;
  std::size_t next = 0;
  for (std::size_t i = 0; i < pattern.size(); ++i) {
    const char c = pattern[i];
    if (c == '%' && i + 1 < pattern.size()) {
      const char code = pattern[i + 1];
      if (code == '%') {
        out.push_back('%');
        ++i;
        continue;
      }
      if (code == 's' && next < values.size()) {
        out.append(values[next++]);
        ++i;
        continue;
      }
    }
    out.push_back(c);
  }
  return out;
}

std::string generic_label(const MenuAssets& assets, const char* key, const char* english,
                          std::string_view value) {
  const std::string pattern = menu_text(assets, "options.generic_value", "%s: %s");
  const std::string caption = menu_text(assets, key, english);
  return format_template(pattern, {caption, value});
}

std::string percent_label(const MenuAssets& assets, const char* key, const char* english,
                          int percent) {
  const std::string pattern = menu_text(assets, "options.percent_value", "%s: %s%%");
  const std::string caption = menu_text(assets, key, english);
  const std::string value = std::to_string(percent);
  return format_template(pattern, {caption, value});
}

std::string on_off_text(const MenuAssets& assets, bool value) {
  return value ? menu_text(assets, "options.on", "ON")
               : menu_text(assets, "options.off", "OFF");
}

std::string toggle_label(const MenuAssets& assets, const char* key, const char* english,
                         bool value) {
  return generic_label(assets, key, english, on_off_text(assets, value));
}

std::string cycle_label(const MenuAssets& assets, const char* key, const char* english,
                        const char* value_key, const char* value_english) {
  return generic_label(assets, key, english, menu_text(assets, value_key, value_english));
}

// The caption of a control without any value. Unsupported controls use this
// instead of their old hardcoded slider/toggle value so a disabled widget never
// pretends to hold a live setting.
std::string disabled_button_caption(const MenuAssets& assets, MenuScreen screen, int index) {
  struct Caption {
    const char* key;
    const char* english;
  };
  if (screen == MenuScreen::Title) {
    if (index == 2)
      return menu_text(assets, "menu.online", "Minecraft Realms");
    return {}; // Friends is an icon-only button.
  }
  if (screen == MenuScreen::Language)
    return index == 0 ? menu_text(assets, "options.font", "Font Settings...") : std::string();
  if (screen == MenuScreen::Options) {
    switch (index) {
      case kOptOnline:
        return menu_text(assets, "options.online", "Online...");
      case kOptSkin:
        return menu_text(assets, "options.skinCustomisation", "Skin Customization...");
      case kOptSounds:
        return menu_text(assets, "options.sounds", "Music & Sounds...");
      case kOptControls:
        return menu_text(assets, "options.controls", "Controls...");
      case kOptChat:
        return menu_text(assets, "options.chat", "Chat Settings...");
      case kOptPacks:
        return menu_text(assets, "options.resourcepack", "Resource Packs...");
      case kOptTelemetry:
        return menu_text(assets, "options.telemetry", "Telemetry Data...");
      case kOptCredits:
        return menu_text(assets, "options.credits_and_attribution",
                         "Credits & Attribution...");
      default:
        return {};
    }
  }
  if (screen == MenuScreen::Accessibility) {
    static constexpr Caption kCaptions[kAccessibilityCount] = {
        {"options.narrator", "Narrator"},
        {"options.controls", "Controls..."},
        {"options.showSubtitles", "Closed Captions"},
        {"options.accessibility.high_contrast", "High Contrast"},
        {"options.accessibility.menu_background_blurriness", "Menu Background Blur"},
        {"options.accessibility.text_background_opacity", "Text Background Opacity"},
        {"options.accessibility.text_background", "Text Background"},
        {"options.chat.opacity", "Chat Text Opacity"},
        {"options.chat.line_spacing", "Line Spacing"},
        {"options.chat.delay", "Chat Delay"},
        {"options.notifications.display_time", "Notification Time"},
        {"options.viewBobbing", "View Bobbing"},
        {"options.screenEffectScale", "Distortion Effects"},
        {"options.fovEffectScale", "FOV Effects"},
        {"options.darknessEffectScale", "Darkness Pulsing"},
        {"options.damageTiltStrength", "Damage Tilt"},
        {"options.glintSpeed", "Glint Speed"},
        {"options.glintStrength", "Glint Strength"},
        {"options.hideLightningFlashes", "Hide Sky Flashes"},
        {"options.darkMojangStudiosBackgroundColor", "Monochrome Logo"},
        {"options.accessibility.panorama_speed", "Panorama Scroll Speed"},
        {"options.hideSplashTexts", "Hide Splash Texts"},
        {"options.accessibility.narrator_hotkey", "Narrator Hotkey"},
        {"options.rotateWithMinecart", "Rotate with Minecarts"},
        {"options.accessibility.high_contrast_block_outline", "High Contrast Block Outlines"},
        {"", "Reduce Motion"},
        {"options.accessibility.link", "Accessibility Guide"},
        {"gui.done", "Done"},
    };
    if (index >= 0 && index < kAccessibilityCount)
      return menu_text(assets, kCaptions[index].key, kCaptions[index].english);
    return {};
  }
  if (screen == MenuScreen::Video) {
    static constexpr Caption kCaptions[kVideoCount] = {
        {"options.fullscreen.resolution", "Fullscreen Resolution"},
        {"options.framerateLimit", "Max Framerate"},
        {"options.vsync", "VSync"},
        {"options.inactivityFpsLimit", "Reduce fps when"},
        {"options.guiScale", "GUI Scale"},
        {"options.fullscreen", "Fullscreen"},
        {"options.exclusiveFullscreen", "Exclusive Fullscreen"},
        {"options.gamma", "Brightness"},
        {"options.graphicsApi", "Graphics API"},
        {"options.graphics", "Graphics"},
        {"options.biomeBlendRadius", "Biome Blend"},
        {"options.renderDistance", "Render Distance"},
        {"options.prioritizeChunkUpdates", "Chunk Builder"},
        {"options.simulationDistance", "Simulation Distance"},
        {"options.ao", "Smooth Lighting"},
        {"options.renderClouds", "Clouds"},
        {"options.particles", "Particles"},
        {"options.mipmapLevels", "Mipmap Levels"},
        {"options.entityShadows", "Entity Shadows"},
        {"options.entityDistanceScaling", "Entity Distance"},
        {"options.accessibility.menu_background_blurriness", "Menu Background Blur"},
        {"options.renderCloudsDistance", "Cloud Distance"},
        {"options.cutoutLeaves", "See-Through Leaves"},
        {"options.improvedTransparency", "Improved Transparency"},
        {"options.textureFiltering", "Texture Filtering"},
        {"options.maxAnisotropy", "Anisotropic Filtering"},
        {"options.weatherRadius", "Weather Effect Radius"},
        {"options.autosaveIndicator", "Autosave Indicator"},
        {"options.vignette", "Show Vignette"},
        {"options.attackIndicator", "Attack Indicator"},
        {"options.chunkFade", "Chunk Fade Time"},
        {"gui.done", "Done"},
    };
    if (index >= 0 && index < kVideoCount)
      return menu_text(assets, kCaptions[index].key, kCaptions[index].english);
    return {};
  }
  return {};
}

std::string unavailable_text(const MenuAssets& assets) {
  return menu_text(assets, "options.narrator.notavailable", "Not Available");
}

std::string unavailable_label(const MenuAssets& assets, std::string_view caption) {
  if (caption.empty())
    return {};
  const std::string pattern = menu_text(assets, "options.generic_value", "%s: %s");
  return format_template(pattern, {caption, unavailable_text(assets)});
}

// The label for each button slot, from the active language's own strings where
// the game has a key for it, and with the live option values on Options,
// Accessibility and Video Settings.
std::string localized_button_label(const MenuAssets& assets, const MenuState& state, int index,
                                   const MenuSettings& settings) {
  if (state.dialog != ServerDialog::None) {
    const bool worlds = state.screen == MenuScreen::SelectWorld;
    if (index == 1)
      return menu_text(assets, "gui.cancel", "Cancel");
    switch (state.dialog) {
      case ServerDialog::Add:
        if (worlds)
          return menu_text(assets, "selectWorld.create", "Create New World");
        return menu_text(assets, "gui.done", "Done");
      case ServerDialog::Delete:
        if (worlds)
          return "Archive";
        return menu_text(assets, "selectServer.deleteButton", "Delete");
      case ServerDialog::Direct:
      case ServerDialog::Optional:
        return menu_text(assets, "selectServer.select", "Join Server");
      default:
        return menu_text(assets, "gui.done", "Done");
    }
  }
  switch (state.screen) {
    case MenuScreen::Title: {
      static const char* keys[8] = {"menu.singleplayer", "menu.multiplayer", "menu.online", "",
                                    "", "", "menu.options", "menu.quit"};
      static const char* english[8] = {"Singleplayer", "Multiplayer", "Minecraft Realms", "",
                                       "", "", "Options...", "Quit Game"};
      if (index < 0 || index >= 8)
        return {};
      return menu_text(assets, keys[index], english[index]);
    }
    case MenuScreen::SelectWorld: {
      static const char* keys[6] = {"selectWorld.select", "selectWorld.create",
                                    "selectWorld.edit", "selectWorld.delete",
                                    "selectWorld.recreate", "gui.cancel"};
      static const char* english[6] = {"Play Selected World", "Create New World", "Edit",
                                       "Delete", "Re-Create", "Cancel"};
      if (index < 0 || index >= 6)
        return {};
      return menu_text(assets, keys[index], english[index]);
    }
    case MenuScreen::Multiplayer: {
      static const char* keys[7] = {"selectServer.select", "selectServer.direct",
                                    "selectServer.add", "selectServer.edit",
                                    "selectServer.delete", "selectServer.refresh", "gui.cancel"};
      static const char* english[7] = {"Join Server", "Direct Connection", "Add Server", "Edit",
                                       "Delete", "Refresh", "Cancel"};
      if (index < 0 || index >= 7)
        return {};
      return menu_text(assets, keys[index], english[index]);
    }
    case MenuScreen::Language:
      if (index == 0)
        return menu_text(assets, "options.font", "Font Settings...");
      return menu_text(assets, "gui.done", "Done");
    case MenuScreen::Options:
      switch (index) {
        case kOptFov:
          return generic_label(assets, "options.fov", "FOV", std::to_string(settings.fov));
        case kOptOnline:
          return menu_text(assets, "options.online", "Online...");
        case kOptSkin:
          return menu_text(assets, "options.skinCustomisation", "Skin Customization...");
        case kOptSounds:
          return menu_text(assets, "options.sounds", "Music & Sounds...");
        case kOptVideo:
          return menu_text(assets, "options.video", "Video Settings...");
        case kOptControls:
          return menu_text(assets, "options.controls", "Controls...");
        case kOptLanguage:
          return menu_text(assets, "options.language", "Language...");
        case kOptChat:
          return menu_text(assets, "options.chat", "Chat Settings...");
        case kOptPacks:
          return menu_text(assets, "options.resourcepack", "Resource Packs...");
        case kOptAccessibility:
          return menu_text(assets, "options.accessibility", "Accessibility Settings...");
        case kOptTelemetry:
          return menu_text(assets, "options.telemetry", "Telemetry Data...");
        case kOptCredits:
          return menu_text(assets, "options.credits_and_attribution",
                           "Credits & Attribution...");
        case kOptDone:
          return menu_text(assets, "gui.done", "Done");
        default:
          return {};
      }
    case MenuScreen::Accessibility:
      switch (index) {
        case kAccNarrator:
          return cycle_label(assets, "options.narrator", "Narrator", "options.narrator.off", "OFF");
        case kAccControls:
          return menu_text(assets, "options.controls", "Controls...");
        case kAccCaptions:
          return toggle_label(assets, "options.showSubtitles", "Closed Captions", false);
        case kAccHighContrast:
          return toggle_label(assets, "options.accessibility.high_contrast", "High Contrast",
                              false);
        case kAccMenuBlur:
          return percent_label(assets, "options.accessibility.menu_background_blurriness",
                               "Menu Background Blur", 50);
        case kAccTextOpacity:
          return percent_label(assets, "options.accessibility.text_background_opacity",
                               "Text Background Opacity", 100);
        case kAccTextBackground:
          return cycle_label(assets, "options.accessibility.text_background", "Text Background",
                             "options.accessibility.text_background.chat", "Chat");
        case kAccChatOpacity:
          return percent_label(assets, "options.chat.opacity", "Chat Text Opacity", 100);
        case kAccLineSpacing:
          return percent_label(assets, "options.chat.line_spacing", "Line Spacing", 100);
        case kAccChatDelay:
          return menu_text(assets, "options.chat.delay_none", "Chat Delay: None");
        case kAccNotificationTime:
          return percent_label(assets, "options.notifications.display_time", "Notification Time",
                               100);
        case kAccViewBobbing:
          return toggle_label(assets, "options.viewBobbing", "View Bobbing", true);
        case kAccDistortion:
          return percent_label(assets, "options.screenEffectScale", "Distortion Effects", 100);
        case kAccFovEffects:
          return percent_label(assets, "options.fovEffectScale", "FOV Effects", 100);
        case kAccDarkness:
          return percent_label(assets, "options.darknessEffectScale", "Darkness Pulsing", 100);
        case kAccDamageTilt:
          return percent_label(assets, "options.damageTiltStrength", "Damage Tilt", 100);
        case kAccGlintSpeed:
          return percent_label(assets, "options.glintSpeed", "Glint Speed", 50);
        case kAccGlintStrength:
          return percent_label(assets, "options.glintStrength", "Glint Strength", 100);
        case kAccHideFlashes:
          return toggle_label(assets, "options.hideLightningFlashes", "Hide Sky Flashes", false);
        case kAccMonochromeLogo:
          return toggle_label(assets, "options.darkMojangStudiosBackgroundColor", "Monochrome Logo",
                              false);
        case kAccPanoramaSpeed:
          return percent_label(assets, "options.accessibility.panorama_speed",
                               "Panorama Scroll Speed", settings.panorama_speed);
        case kAccHideSplash:
          return toggle_label(assets, "options.hideSplashTexts", "Hide Splash Texts",
                              settings.hide_splash);
        case kAccNarratorHotkey:
          return toggle_label(assets, "options.accessibility.narrator_hotkey", "Narrator Hotkey",
                              true);
        case kAccRotateMinecart:
          return toggle_label(assets, "options.rotateWithMinecart", "Rotate with Minecarts", false);
        case kAccBlockOutline:
          return toggle_label(assets, "options.accessibility.high_contrast_block_outline",
                              "High Contrast Block Outlines", false);
        case kAccReduceMotion:
          return generic_label(assets, "", "Reduce Motion", on_off_text(assets, settings.reduce_motion));
        case kAccGuide:
          return menu_text(assets, "options.accessibility.link", "Accessibility Guide");
        case kAccDone:
          return menu_text(assets, "gui.done", "Done");
        default:
          return {};
      }
    case MenuScreen::Video:
      switch (index) {
        case kVideoResolution:
          return cycle_label(assets, "options.fullscreen.resolution", "Fullscreen Resolution",
                             "options.fullscreen.current", "Current");
        case kVideoFramerate:
          return generic_label(assets, "options.framerateLimit", "Max Framerate",
                               format_template(menu_text(assets, "options.framerate", "%s fps"),
                                               {"120"}));
        case kVideoVsync:
          return toggle_label(assets, "options.vsync", "VSync", true);
        case kVideoInactivityFps:
          return cycle_label(assets, "options.inactivityFpsLimit", "Reduce fps when",
                             "options.inactivityFpsLimit.minimized", "Minimized");
        case kVideoGuiScale:
          return generic_label(assets, "options.guiScale", "GUI Scale",
                               settings.gui_scale <= 0
                                   ? menu_text(assets, "options.guiScale.auto", "Auto")
                                   : std::to_string(settings.gui_scale));
        case kVideoFullscreen:
          return toggle_label(assets, "options.fullscreen", "Fullscreen", settings.fullscreen);
        case kVideoExclusiveFullscreen:
          return toggle_label(assets, "options.exclusiveFullscreen", "Exclusive Fullscreen",
                              false);
        case kVideoBrightness:
          return percent_label(assets, "options.gamma", "Brightness", 50);
        case kVideoGraphicsApi:
          return cycle_label(assets, "options.graphicsApi", "Graphics API",
                             "options.graphicsApi.default", "Default");
        case kVideoGraphicsPreset:
          return cycle_label(assets, "options.graphics", "Graphics", "options.graphics.fancy",
                             "Fancy");
        case kVideoBiomeBlend:
          return generic_label(assets, "options.biomeBlendRadius", "Biome Blend", "2x2");
        case kVideoRenderDistance:
          return generic_label(assets, "options.renderDistance", "Render Distance", "12");
        case kVideoChunkBuilder:
          return cycle_label(assets, "options.prioritizeChunkUpdates", "Chunk Builder",
                             "options.prioritizeChunkUpdates.none", "Threaded");
        case kVideoSimulationDistance:
          return generic_label(assets, "options.simulationDistance", "Simulation Distance", "12");
        case kVideoSmoothLighting:
          return toggle_label(assets, "options.ao", "Smooth Lighting", true);
        case kVideoClouds:
          return cycle_label(assets, "options.renderClouds", "Clouds", "options.clouds.fancy",
                             "Fancy");
        case kVideoParticles:
          return cycle_label(assets, "options.particles", "Particles", "options.particles.all",
                             "All");
        case kVideoMipmaps:
          return generic_label(assets, "options.mipmapLevels", "Mipmap Levels", "4");
        case kVideoEntityShadows:
          return toggle_label(assets, "options.entityShadows", "Entity Shadows", true);
        case kVideoEntityDistance:
          return percent_label(assets, "options.entityDistanceScaling", "Entity Distance", 100);
        case kVideoMenuBlur:
          return percent_label(assets, "options.accessibility.menu_background_blurriness",
                               "Menu Background Blur", 50);
        case kVideoCloudDistance:
          return percent_label(assets, "options.renderCloudsDistance", "Cloud Distance", 100);
        case kVideoSeeThroughLeaves:
          return toggle_label(assets, "options.cutoutLeaves", "See-Through Leaves", false);
        case kVideoImprovedTransparency:
          return toggle_label(assets, "options.improvedTransparency", "Improved Transparency",
                              false);
        case kVideoTextureFiltering:
          return cycle_label(assets, "options.textureFiltering", "Texture Filtering",
                             "options.textureFiltering.none", "None");
        case kVideoAnisotropic:
          return generic_label(assets, "options.maxAnisotropy", "Anisotropic Filtering", "OFF");
        case kVideoWeatherRadius:
          return percent_label(assets, "options.weatherRadius", "Weather Effect Radius", 100);
        case kVideoAutosave:
          return toggle_label(assets, "options.autosaveIndicator", "Autosave Indicator", true);
        case kVideoVignette:
          return toggle_label(assets, "options.vignette", "Show Vignette", true);
        case kVideoAttackIndicator:
          return cycle_label(assets, "options.attackIndicator", "Attack Indicator",
                             "options.attackIndicator.crosshair", "Crosshair");
        case kVideoChunkFade:
          return generic_label(assets, "options.chunkFade", "Chunk Fade Time", "None");
        case kVideoDone:
          return menu_text(assets, "gui.done", "Done");
        default:
          return {};
      }
  }
  return {};
}

void vanilla_title(SDL_Surface* target, SDL_Renderer* renderer, const MenuResources& resources,
                   const Gui& gui, const MenuState& state, const MenuSettings& settings) {
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  const float speed_scale =
      settings.reduce_motion ? 0.0f : static_cast<float>(settings.panorama_speed) / 100.0f;
  // The panorama always covers the whole window, not just the logical canvas.
  vanilla_panorama(target, resources, state.animation_seconds, speed_scale);

  blit_image(renderer, resources, resources.wordmark,
             gui.sx(static_cast<float>(gui.width / 2 - 128)), gui.sy(30.0f),
             static_cast<float>(256 * s), static_cast<float>(44 * s), s);
  blit_image(renderer, resources, resources.edition,
             gui.sx(static_cast<float>(gui.width / 2 - 64)), gui.sy(67.0f),
             static_cast<float>(128 * s), static_cast<float>(14 * s), s);

  if (!assets.splash.empty() && !settings.hide_splash) {
    // SplashRenderer: pulse = 1.8 - |sin(seconds * 2pi)| * 0.1, scaled so the
    // line is always about the same width whatever its text is.
    const float phase =
        1.8f - std::fabs(std::sin(std::fmod(state.animation_seconds, 1.0f) * 6.2831853f)) * 0.1f;
    const float text_width = vanilla_width(assets, assets.splash, 1.0f);
    const float splash_scale = text_width > 0.0f ? phase * 100.0f / (text_width + 32.0f) : 1.0f;
    vanilla_text_rotated(renderer, resources, gui.sx(static_cast<float>(gui.width / 2 + 123)),
                         gui.sy(69.0f), splash_scale, Rgb8{0xFF, 0xFF, 0x00}, -20.0f);
  }

  vanilla_text(renderer, resources, gui.sx(2.0f), gui.sy(static_cast<float>(gui.height - 10)),
               "Minecraft 26.3", static_cast<float>(s), Rgb8{0xFF, 0xFF, 0xFF});
  constexpr std::string_view kCopyright = "Copyright Mojang AB. Do not distribute!";
  const float copyright_w = vanilla_width(assets, kCopyright, static_cast<float>(s));
  vanilla_text(renderer, resources,
               gui.sx(static_cast<float>(gui.width)) - copyright_w - 2.0f * s,
               gui.sy(static_cast<float>(gui.height - 10)), kCopyright, static_cast<float>(s),
               Rgb8{0xFF, 0xFF, 0xFF});
}

// Both list screens open with a centered heading. Select World also has the
// game's own 200x20 search field under it; the box is focused and empty when the
// screen opens, and EditBox does not draw its hint while focused, so it reads
// blank in vanilla.
void vanilla_heading(const MenuResources& resources, const Gui& gui, std::string_view heading,
                     int top) {
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  const int heading_w =
      static_cast<int>(std::lround(vanilla_width(assets, heading, static_cast<float>(s))));
  vanilla_text(gui.renderer, resources,
               static_cast<float>(gui.tx((gui.width - heading_w / s) / 2)),
               gui.sy(static_cast<float>(top)), heading, static_cast<float>(s),
               Rgb8{0xFF, 0xFF, 0xFF});
}

void vanilla_search_field(const MenuResources& resources, const Gui& gui, const RectPx& field,
                          bool focused) {
  SDL_Texture* texture =
      focused && resources.text_field_highlighted != nullptr ? resources.text_field_highlighted
                                                             : resources.text_field;
  if (texture == nullptr)
    return;
  blit_nine(gui.renderer, resources, texture, field, static_cast<float>(gui.scale), 1.0f);
}

// AbstractSelectionList.extractListBackground covers the whole content rect with
// menu_list_background.png; extractListSeparators then blits a two-pixel strip at
// getY()-2 and at getBottom(). In 26.3 the panel is 16x16 black at alpha 112.
void vanilla_list_panel(SDL_Renderer* renderer, const MenuResources& resources, const Gui& gui,
                        int top, int bottom) {
  const float x = static_cast<float>(gui.ox);
  const float width = static_cast<float>(gui.width * gui.scale);
  const float y = static_cast<float>(gui.ty(top));
  const float height = static_cast<float>(gui.ty(bottom) - gui.ty(top));
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
  // 26.3's list background is a solid 16x16 black at alpha 112. Filling the
  // rect with that colour is pixel-identical to stretching the sprite and is
  // far faster in the software renderer than a full-width blended scale.
  const Image& background = resources.assets->list_background;
  bool uniform = background.valid() && background.width > 0 && background.height > 0 &&
                 background.rgba.size() >= 4;
  if (uniform) {
    const std::uint8_t r = background.rgba[0], g = background.rgba[1],
                      b = background.rgba[2], a = background.rgba[3];
    for (std::size_t i = 4; i + 4 <= background.rgba.size(); i += 4) {
      if (background.rgba[i] != r || background.rgba[i + 1] != g ||
          background.rgba[i + 2] != b || background.rgba[i + 3] != a) {
        uniform = false;
        break;
      }
    }
    if (uniform) {
      SDL_SetRenderDrawColor(renderer, r, g, b, a);
      const SDL_FRect panel{x, y, width, height};
      SDL_RenderFillRect(renderer, &panel);
    }
  }
  if (!uniform)
    blit(renderer, resources.list_background, x, y, width, height);
  blit(renderer, resources.header_separator, x,
       static_cast<float>(gui.ty(top) - 2 * gui.scale), width,
       static_cast<float>(2 * gui.scale));
  blit(renderer, resources.footer_separator, x, static_cast<float>(gui.ty(bottom)), width,
       static_cast<float>(2 * gui.scale));
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
}

// SelectWorldScreen's header sits 8 below the top of its 49-high strip, with the
// search field under the title.
void vanilla_select_world(const MenuResources& resources, const Gui& gui,
                          const MenuLayout& layout, const MenuState& state) {
  const MenuAssets& assets = *resources.assets;
  vanilla_heading(resources, gui, menu_text(assets, "selectWorld.title", "Select World"), 8);
  vanilla_search_field(resources, gui, layout.fields[0], state.field == 2);
}

// JoinMultiplayerScreen has no search field in vanilla; its 33-high header only
// centers the title, so the title sits at (33 - 9) / 2 = 12.
void vanilla_list_screen(const MenuResources& resources, const Gui& gui, const MenuLayout& layout,
                         const MenuState& state) {
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  const bool worlds = state.screen == MenuScreen::SelectWorld;
  const Rgb8 white{255, 255, 255}, grey{170, 170, 170};
  const auto draw = [&](float x, float y, std::string_view value, int width, Rgb8 colour) {
    const auto measure = [&](std::string_view text, int scale) {
      return int(std::lround(vanilla_width(assets, text, float(scale))));
    };
    vanilla_text(gui.renderer, resources, x, y, fit_text(value, width, measure), s, colour);
  };
  if (state.dialog != ServerDialog::None) {
    const int mid = gui.height / 2;
    if (state.dialog == ServerDialog::Delete || state.dialog == ServerDialog::Optional) {
      const std::string heading =
          state.dialog == ServerDialog::Delete
              ? (worlds ? std::string("Move this world to the archive?")
                        : menu_text(assets, "selectServer.deleteQuestion",
                                    "Are you sure you want to remove this server?"))
              : std::string("This server offers optional mods.");
      vanilla_heading(resources, gui, heading, mid - 42);
      if (state.dialog == ServerDialog::Delete)
        draw(layout.fields[0].x, gui.ty(mid - 18), state.name, 200, white);
      else
        vanilla_heading(resources, gui, "Join without them?", mid - 18);
      return;
    }
    const bool direct = state.dialog == ServerDialog::Direct;
    std::string heading;
    if (worlds)
      heading = state.dialog == ServerDialog::Add
                    ? menu_text(assets, "selectWorld.create", "Create New World")
                    : menu_text(assets, "selectWorld.edit.title", "Edit World");
    else if (direct)
      heading = menu_text(assets, "selectServer.direct", "Direct Connection");
    else if (state.dialog == ServerDialog::Add)
      heading = menu_text(assets, "manageServer.add.title", "Add Server");
    else
      heading = menu_text(assets, "addServer.title", "Edit Server Info");
    vanilla_heading(resources, gui, heading, mid - 92);
    for (int i = direct ? 1 : 0; i < (worlds && state.dialog == ServerDialog::Edit ? 1 : 2); ++i) {
      const auto& r = layout.fields[i];
      const std::string field_label =
          worlds ? (i ? menu_text(assets, "selectWorld.enterSeed",
                                  "Seed for the world generator")
                      : menu_text(assets, "selectWorld.enterName", "World Name"))
                 : (i ? menu_text(assets, "addServer.enterIp", "Server Address")
                      : menu_text(assets, "addServer.enterName", "Server Name"));
      draw(r.x, r.y - 12 * s, field_label, 200, grey);
      SDL_Texture* field_texture =
          state.field == i && resources.text_field_highlighted != nullptr
              ? resources.text_field_highlighted
              : resources.text_field;
      blit_nine(gui.renderer, resources, field_texture, r, static_cast<float>(s), 1.0f);
      std::string value = i ? state.address : state.name;
      if (state.field == i)
        value += "_";
      std::string_view shown(value);
      while (!shown.empty() && vanilla_width(assets, shown, 1.f) > 190)
        shown = drop_first_codepoint(shown);
      draw(r.x + 4 * s, r.y + 6 * s, shown, 192, white);
    }
    return;
  }
  vanilla_list_panel(gui.renderer, resources, gui, worlds ? 49 : 33, gui.height - 60);
  if (worlds) {
    vanilla_select_world(resources, gui, layout, state);
    const auto& field = layout.fields[0];
    const bool focused = state.field == 2;
    if (!state.filter.empty() || focused)
      draw(field.x + 4 * s, field.y + 6 * s, state.filter + (focused ? "_" : ""), 192, white);
    else
      draw(field.x + 4 * s, field.y + 6 * s,
           menu_text(assets, "gui.selectWorld.search", "Search..."), 192,
           Rgb8{0x70, 0x70, 0x70});
  } else {
    vanilla_heading(resources, gui, menu_text(assets, "multiplayer.title", "Play Multiplayer"),
                    state.status.empty() ? 12 : 4);
  }
  for (int row = 0; row < layout.visible_rows && row + state.scroll < int(state.servers.size());
       ++row) {
    const auto& entry = state.servers[row + state.scroll];
    const float x = layout.list.x, y = layout.list.y + row * 36 * s;
    if (state.server == row + state.scroll) {
      SDL_FRect r{x, y, layout.list.w, float(36 * s)};
      SDL_SetRenderDrawColor(gui.renderer, 255, 255, 255, 255);
      SDL_RenderFillRect(gui.renderer, &r);
      r = {x + s, y + s, layout.list.w - 2 * s, float(34 * s)};
      SDL_SetRenderDrawColor(gui.renderer, 0, 0, 0, 255);
      SDL_RenderFillRect(gui.renderer, &r);
    }
    draw(x + 6 * s, y + 5 * s, entry.name, 215, white);
    draw(x + 6 * s, y + 18 * s, entry.address, worlds ? 258 : 290, grey);
    draw(x + 228 * s, y + 5 * s, entry.status, worlds ? 35 : 72, grey);
  }
}

// AbstractScrollArea.extractScrollbar: a 6-wide column at the list's right
// edge, drawn with the real scroller_background and scroller sprites. Its x is
// getRight()-6; the list widget is screen-width, so the bar sits at the
// window's right edge like vanilla's.
void draw_scrollbar(SDL_Renderer* renderer, const MenuResources& resources, const Gui& gui,
                    int top, int bottom, int content_height, int scroll) {
  const int view_height = std::max(0, bottom - top);
  const int max_scroll = std::max(0, content_height - view_height);
  if (view_height <= 0 || max_scroll <= 0)
    return;
  if (resources.scroller_background == nullptr || resources.scroller == nullptr)
    return;
  const float s = static_cast<float>(gui.scale);
  const float x = gui.sx(static_cast<float>(gui.width - 6));
  const float y = gui.sy(static_cast<float>(top));
  const float w = 6.0f * s;
  const float h = static_cast<float>(view_height) * s;
  const RectPx background{x, y, w, h};
  blit_nine(renderer, resources, resources.scroller_background, background, s, 1.0f);
  const float thumb_h = std::clamp(static_cast<float>(view_height) * view_height /
                                       static_cast<float>(std::max(view_height, content_height)),
                                   2.0f, static_cast<float>(view_height));
  const float thumb_y = static_cast<float>(top) +
                        static_cast<float>(std::clamp(scroll, 0, max_scroll)) /
                            static_cast<float>(max_scroll) *
                            (static_cast<float>(view_height) - thumb_h);
  const RectPx thumb{x, gui.sy(thumb_y), w, thumb_h * s};
  blit_nine(renderer, resources, resources.scroller, thumb, s, 1.0f);
}

// OptionsSubScreen screens (Accessibility and Video): the full-width black
// list panel with its two separator strips, section headers, and the right-edge
// scrollbar. Widgets themselves are drawn by the common widget pass.
void vanilla_option_list_screen(SDL_Renderer* renderer, const MenuResources& resources,
                                const Gui& gui, const MenuLayout& layout,
                                const MenuState& state) {
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  vanilla_list_panel(renderer, resources, gui, 33, gui.height - 33);
  const std::vector<ListEntrySpec>& entries = option_list_entries(state.screen);
  if (!entries.empty()) {
    SDL_Rect clip{gui.ox, gui.ty(33), gui.width * s, std::max(0, (gui.height - 66) * s)};
    SDL_SetRenderClipRect(renderer, &clip);
    int entry_y = 33 + 2 - state.option_scroll;
    for (const ListEntrySpec& entry : entries) {
      if (entry.header) {
        const std::string heading = menu_text(assets, entry.header_key, entry.header_english);
        const int text_w =
            static_cast<int>(std::lround(vanilla_width(assets, heading, static_cast<float>(s))));
        const int y = entry_y + 2 + entry.padding_top;
        vanilla_text(renderer, resources,
                     static_cast<float>(gui.tx((gui.width - text_w / s) / 2)),
                     static_cast<float>(gui.sy(static_cast<float>(y))), heading,
                     static_cast<float>(s), Rgb8{0xFF, 0xFF, 0xFF});
      }
      entry_y += list_entry_height(entry);
    }
    SDL_SetRenderClipRect(renderer, nullptr);
  }
  const int content_height = std::max(gui.height - 66, 2 + option_list_height(state.screen));
  draw_scrollbar(renderer, resources, gui, 33, gui.height - 33, content_height,
                 state.option_scroll);
  (void)layout;
}

// LanguageSelectScreen, as the 26.3 class builds it: a 36-high header with the
// title and a focused 200x15 search box, an 18-row list with a 270-wide centred
// selection, the 53-high footer with the accuracy warning, Font Settings...
// and Done, and a real right-edge scrollbar.
void vanilla_language_screen(SDL_Renderer* renderer, const MenuResources& resources,
                             const Gui& gui, const MenuLayout& layout,
                             const MenuState& state) {
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  vanilla_list_panel(renderer, resources, gui, 36, gui.height - 53);
  vanilla_heading(resources, gui, menu_text(assets, "options.language.title", "Language"), 4);

  // Search field: active EditBox is highlighted; hint only while unfocused.
  SDL_Texture* field_texture =
      state.search_focused && resources.text_field_highlighted != nullptr
          ? resources.text_field_highlighted
          : resources.text_field;
  const RectPx& field = layout.fields[0];
  blit_nine(renderer, resources, field_texture, field, static_cast<float>(s), 1.0f);
  const float text_x = field.x + 4.0f * s;
  const float text_y = field.y + 3.0f * s;
  std::string search_value = state.filter;
  if (state.search_focused)
    search_value += "_";
  if (!search_value.empty()) {
    std::string_view shown(search_value);
    while (!shown.empty() && vanilla_width(assets, shown, 1.0f) > 192.0f)
      shown = drop_first_codepoint(shown);
    vanilla_text(renderer, resources, text_x, text_y, shown, static_cast<float>(s),
                 Rgb8{0xE0, 0xE0, 0xE0});
  } else if (!state.search_focused) {
    vanilla_text(renderer, resources, text_x, text_y,
                 menu_text(assets, "gui.language.search", "Search..."), static_cast<float>(s),
                 Rgb8{0x70, 0x70, 0x70});
  }

  const std::vector<int> filtered = menu_filtered_languages(state, assets);
  const int row_h = 18;
  SDL_Rect clip{gui.ox, gui.ty(36), gui.width * s, std::max(0, (gui.height - 53 - 36) * s)};
  SDL_SetRenderClipRect(renderer, &clip);
  const float row_x = gui.sx(static_cast<float>(gui.width / 2 - 135));
  const float row_w = 270.0f * static_cast<float>(s);
  for (int row = 0; row < layout.visible_rows + 1; ++row) {
    const int position = state.scroll + row;
    if (position < 0 || position >= static_cast<int>(filtered.size()))
      break;
    const int row_y_logical = 38 + row * row_h;
    if (row_y_logical >= gui.height - 53)
      break;
    const float y = gui.sy(static_cast<float>(row_y_logical));
    const int absolute = filtered[static_cast<std::size_t>(position)];
    if (absolute == state.server) {
      const std::uint8_t border = state.search_focused ? 0x80 : 0xFF;
      SDL_FRect border_rect{row_x, y, row_w, static_cast<float>(row_h * s)};
      SDL_SetRenderDrawColor(renderer, border, border, border, 255);
      SDL_RenderFillRect(renderer, &border_rect);
      border_rect = {row_x + s, y + s, row_w - 2.0f * s, static_cast<float>((row_h - 2) * s)};
      SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
      SDL_RenderFillRect(renderer, &border_rect);
    }
    const LanguageInfo& language = assets.languages[static_cast<std::size_t>(absolute)];
    const std::string label =
        language.name + (language.region.empty() ? std::string() : " (" + language.region + ")");
    const int label_w =
        static_cast<int>(std::lround(vanilla_width(assets, label, static_cast<float>(s))));
    vanilla_text(renderer, resources,
                 static_cast<float>(gui.tx(gui.width / 2)) - label_w / 2.0f,
                 gui.sy(static_cast<float>(row_y_logical + 4)), label, static_cast<float>(s),
                 Rgb8{0xFF, 0xFF, 0xFF});
  }
  SDL_SetRenderClipRect(renderer, nullptr);

  const int content_height = std::max(gui.height - 53 - 36,
                                      static_cast<int>(filtered.size()) * row_h + 4);
  draw_scrollbar(renderer, resources, gui, 36, gui.height - 53, content_height,
                 state.scroll * row_h);

  std::string warning = menu_text(assets, "options.languageAccuracyWarning",
                                  "(Language translations may not be 100%% accurate)");
  warning = format_template(warning, {});
  if (!warning.empty()) {
    const int warning_w =
        static_cast<int>(std::lround(vanilla_width(assets, warning, static_cast<float>(s))));
    vanilla_text(renderer, resources,
                 static_cast<float>(gui.tx((gui.width - warning_w / s) / 2)),
                 gui.sy(static_cast<float>(gui.height - 45)), warning, static_cast<float>(s),
                 Rgb8{0xBA, 0xBA, 0xBA});
  }
  (void)text_x;
  (void)text_y;
}


// Vanilla tooltip box: dark purple outer border, near-black body, white text.
void draw_tooltip_box(SDL_Renderer* renderer, const MenuResources& resources, const Gui& gui,
                      std::string_view text, float bx, float by) {
  if (text.empty() || resources.assets == nullptr)
    return;
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  const int text_w = static_cast<int>(std::lround(vanilla_width(assets, text, 1.0f)));
  const float box_w = static_cast<float>(text_w + 8) * s;
  const float box_h = 16.0f * s;
  const float full_w = static_cast<float>(gui.width * s);
  const float full_h = static_cast<float>(gui.height * s);
  bx = std::clamp(bx, 2.0f, std::max(2.0f, full_w - box_w - 2.0f));
  by = std::clamp(by, 2.0f, std::max(2.0f, full_h - box_h - 2.0f));
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
  SDL_SetRenderDrawColor(renderer, 0x50, 0x00, 0xFF, 0xFF);
  SDL_FRect box{bx, by, box_w, box_h};
  SDL_RenderFillRect(renderer, &box);
  SDL_SetRenderDrawColor(renderer, 0x10, 0x10, 0x10, 0xF0);
  box = {bx + s, by + s, box_w - 2.0f * s, box_h - 2.0f * s};
  SDL_RenderFillRect(renderer, &box);
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
  vanilla_text(renderer, resources, bx + 4.0f * s, by + 4.0f * s, text, static_cast<float>(s),
               Rgb8{0xFF, 0xFF, 0xFF});
}

// The title's icon buttons carry status tooltips: Realms and Friends explain
// that there is no service behind them, and Language/Accessibility show their
// names. Disabled Options entries (telemetry) explain themselves too. The box
// follows the mouse when hovered and sits under the widget when reached from
// the keyboard.
void vanilla_tooltips(SDL_Renderer* renderer, const MenuResources& resources,
                      const MenuLayout& layout, const Gui& gui, const MenuState& state) {
  if (state.dialog != ServerDialog::None)
    return;
  const MenuAssets& assets = *resources.assets;
  const int s = gui.scale;
  const auto place = [&](int index, std::string_view text) {
    float bx = 0, by = 0;
    if (state.hovered == index) {
      bx = std::round(state.mouse_x) + 12.0f;
      by = std::round(state.mouse_y) - 12.0f;
    } else if (index >= 0 && index < layout.count) {
      const RectPx& r = layout.buttons[index];
      bx = r.x;
      by = r.y + r.h + 4.0f * s;
    }
    draw_tooltip_box(renderer, resources, gui, text, bx, by);
  };
  if (state.screen == MenuScreen::Options &&
      (state.hovered == kOptTelemetry || state.selected == kOptTelemetry)) {
    place(kOptTelemetry, menu_text(assets, "options.telemetry.disabled", "Telemetry is disabled."));
    return;
  }
  if (state.screen == MenuScreen::Title) {
    int index = -1;
    if (state.hovered >= 2 && state.hovered <= 5)
      index = state.hovered;
    else if (state.selected >= 4 && state.selected <= 5)
      index = state.selected;
    if (index < 0)
      return;
    std::string text;
    switch (index) {
      case 2:
        text = menu_text(assets, "menu.online", "Minecraft Realms") + ": " + unavailable_text(assets);
        break;
      case 3:
        text = menu_text(assets, "gui.friends.open", "Friends") + ": " + unavailable_text(assets);
        break;
      case 4:
        text = menu_text(assets, "narrator.button.language", "Language");
        break;
      default:
        text = menu_text(assets, "narrator.button.accessibility", "Accessibility");
        break;
    }
    place(index, text);
    return;
  }
  // Every other disabled control explains itself. Hover is tracked even on a
  // disabled widget, and a selection left over from before the screen changed
  // is handled below as well.
  const int index = state.hovered >= 0 ? state.hovered
                     : (state.selected >= 0 ? state.selected : -1);
  if (index < 0 || !menu_button_unsupported(state.screen, index))
    return;
  const std::string caption = disabled_button_caption(assets, state.screen, index);
  if (caption.empty())
    return;
  place(index, caption + ": " + unavailable_text(assets));
}

void vanilla_screen(SDL_Surface* target, SDL_Renderer* renderer,
                    const MenuResources& resources, const MenuLayout& layout, const Gui& gui,
                    const MenuState& state, const MenuSettings& settings) {
  const MenuAssets& assets = *resources.assets;
  const int s = layout.scale;
  const float speed_scale =
      settings.reduce_motion ? 0.0f : static_cast<float>(settings.panorama_speed) / 100.0f;
  if (state.screen == MenuScreen::Title) {
    vanilla_title(target, renderer, resources, gui, state, settings);
  } else {
    // A submenu sits on the game's blurred, dimmed panorama, with no title art.
    vanilla_backdrop(target, resources, state.animation_seconds, speed_scale);
    switch (state.screen) {
      case MenuScreen::SelectWorld:
      case MenuScreen::Multiplayer:
        vanilla_list_screen(resources, gui, layout, state);
        break;
      case MenuScreen::Language:
        vanilla_language_screen(renderer, resources, gui, layout, state);
        break;
      case MenuScreen::Options:
        vanilla_heading(resources, gui, menu_text(assets, "options.title", "Options"), 12);
        break;
      case MenuScreen::Accessibility:
        vanilla_heading(resources, gui,
                        menu_text(assets, "options.accessibility.title",
                                  "Accessibility Settings"),
                        12);
        vanilla_option_list_screen(renderer, resources, gui, layout, state);
        break;
      case MenuScreen::Video:
        vanilla_heading(resources, gui, menu_text(assets, "options.videoTitle", "Video Settings"),
                        12);
        vanilla_option_list_screen(renderer, resources, gui, layout, state);
        break;
      case MenuScreen::Title:
        break;
    }
  }

  const auto draw_widget = [&](int i) {
    const bool enabled = menu_button_enabled(state, i);
    const bool unsupported = menu_button_unsupported(state.screen, i);
    const bool focused = enabled && (state.hovered == i || state.selected == i);
    // A permanently unsupported control never shows a live value: its label is
    // the real caption plus the game's own "Not Available" wording. Disabled
    // selection buttons on Select World / Multiplayer keep their normal labels
    // because they become live as soon as a row is selected.
    std::string label = localized_button_label(assets, state, i, settings);
    if (unsupported && state.screen != MenuScreen::Title) {
      // Title's Realms/Friends keep their vanilla captions on the greyed
      // disabled widget; their hover tooltip and disabled sprite already make
      // the state clear (and the brand wordmark must stay centred).
      const std::string caption = disabled_button_caption(assets, state.screen, i);
      label = caption.empty() ? std::string() : unavailable_label(assets, caption);
    }
    if (menu_button_is_slider(state.screen, i)) {
      vanilla_slider(renderer, resources, layout.buttons[i], s, enabled, focused, label,
                     menu_slider_fraction(state, settings, i));
    } else {
      vanilla_widget(renderer, resources, layout.buttons[i], s, menu_button_icon(state.screen, i),
                     enabled, focused, label);
    }
  };
  bool has_clipped = false;
  for (int i = 0; i < layout.count; ++i)
    if (layout.clipped[i]) {
      has_clipped = true;
      break;
    }
  if (has_clipped) {
    SDL_Rect clip{static_cast<int>(layout.clip.x), static_cast<int>(layout.clip.y),
                  static_cast<int>(layout.clip.w), static_cast<int>(layout.clip.h)};
    SDL_SetRenderClipRect(renderer, &clip);
    for (int i = 0; i < layout.count; ++i)
      if (layout.clipped[i])
        draw_widget(i);
    SDL_SetRenderClipRect(renderer, nullptr);
  }
  for (int i = 0; i < layout.count; ++i)
    if (!layout.clipped[i])
      draw_widget(i);

  if (!state.status.empty()) {
    const auto measure = [&](std::string_view text, int scale) {
      return static_cast<int>(std::lround(vanilla_width(assets, text, static_cast<float>(scale))));
    };
    const std::string line = fit_text(state.status, gui.width - 12, measure);
    if (!line.empty()) {
      float bx = 4.0f * s;
      float by = 4.0f * s;
      if (state.mouse_x > 0.0f || state.mouse_y > 0.0f) {
        bx = std::round(state.mouse_x) + 12.0f;
        by = std::round(state.mouse_y) - 12.0f;
      }
      draw_tooltip_box(renderer, resources, gui, line, bx, by);
    }
  }
  vanilla_tooltips(renderer, resources, layout, gui, state);
}

} // namespace

bool create_menu_resources(SDL_Renderer* renderer, const MenuAssets& assets, int width, int height,
                           MenuResources* out, std::string* error) {
  MenuResources resources;
  resources.assets = &assets;
  if (!assets.vanilla) {
    if (error != nullptr)
      *error = "the menu needs the player's own Minecraft textures; no generated art is shipped";
    *out = MenuResources{};
    return false;
  }
  resources.wordmark = make_texture(renderer, assets.wordmark);
  resources.edition = make_texture(renderer, assets.edition);
  resources.button = make_texture(renderer, assets.button);
  resources.button_highlighted = make_texture(renderer, assets.button_highlighted);
  resources.button_disabled = make_texture(renderer, assets.button_disabled);
  resources.realms_badge = make_texture(renderer, assets.realms_badge);
  resources.news_icon = make_texture(renderer, assets.news_icon);
  resources.friends_icon = make_texture(renderer, assets.friends_icon);
  resources.language_icon = make_texture(renderer, assets.language_icon);
  resources.accessibility_icon = make_texture(renderer, assets.accessibility_icon);
  resources.text_field = make_texture(renderer, assets.text_field);
  resources.text_field_highlighted = make_texture(renderer, assets.text_field_highlighted);
  resources.slider = make_texture(renderer, assets.slider);
  resources.slider_highlighted = make_texture(renderer, assets.slider_highlighted);
  resources.slider_handle = make_texture(renderer, assets.slider_handle);
  resources.slider_handle_highlighted = make_texture(renderer, assets.slider_handle_highlighted);
  resources.scroller = make_texture(renderer, assets.scroller);
  resources.scroller_background = make_texture(renderer, assets.scroller_background);
  resources.list_background = make_texture(renderer, assets.list_background);
  resources.header_separator = make_texture(renderer, assets.header_separator);
  resources.footer_separator = make_texture(renderer, assets.footer_separator);
  resources.font = make_texture(renderer, assets.font.image);
  resources.font_sheets.reserve(assets.font_sheets.size());
  for (const FontSheet& sheet : assets.font_sheets)
    resources.font_sheets.push_back(make_texture(renderer, sheet.image));
  // The splash line as one texture: the game's own glyph cells laid out with
  // the game's own advances, white so a colour mod can tint it yellow.
  if (!assets.splash.empty() && assets.font.image.valid()) {
    const Image& glyphs = assets.font.image;
    const int cell_w = std::max(1, glyphs.width / 16);
    const int cell_h = std::max(1, glyphs.height / 16);
    const int width = std::max(
        1, static_cast<int>(std::lround(vanilla_width(assets, assets.splash, 1.0f))));
    const int height = 9; // the game's line height
    std::vector<std::uint8_t> line(static_cast<std::size_t>(width) * height * 4, 0);
    float pen = 0.0f;
    for (const char ch : assets.splash) {
      const unsigned char code = static_cast<unsigned char>(ch);
      const int col = code % 16;
      const int row = code / 16;
      const int origin = static_cast<int>(pen);
      for (int gy = 0; gy < cell_h && gy < height; ++gy) {
        for (int gx = 0; gx < cell_w; ++gx) {
          const int sx = col * cell_w + gx;
          const int sy = row * cell_h + gy;
          if (sx >= glyphs.width || sy >= glyphs.height)
            continue;
          const std::uint8_t* texel =
              &glyphs.rgba[(static_cast<std::size_t>(sy) * glyphs.width + sx) * 4];
          const int dx = origin + gx;
          if (texel[3] == 0 || dx < 0 || dx >= width)
            continue;
          std::uint8_t* target = &line[(static_cast<std::size_t>(gy) * width + dx) * 4];
          target[0] = target[1] = target[2] = 0xFF;
          target[3] = texel[3];
        }
      }
      pen += code_advance(assets, code);
    }
    resources.splash = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                         SDL_TEXTUREACCESS_STATIC, width, height);
    if (resources.splash != nullptr) {
      resources.splash_width = width;
      resources.splash_height = height;
      SDL_SetTextureScaleMode(resources.splash, SDL_SCALEMODE_NEAREST);
      SDL_SetTextureBlendMode(resources.splash, SDL_BLENDMODE_BLEND);
      SDL_UpdateTexture(resources.splash, nullptr, line.data(), width * 4);
    }
  }

  // Two cached views of the panorama. The raster buffer holds RGBA bytes and
  // the full-window frame holds the render target's ARGB8888 layout, so the
  // background is copied straight into the frame surface without a texture
  // upload or a renderer fill. Both rasters are full window pixels up to
  // 1280x720 and scale down the projection above that; the backdrop gets a box
  // blur and dim wash before the bilinear upscale, so it never shows sample
  // blocks at fullscreen sizes.
  const auto raster_size = [](int w, int h, int max_w, int max_h) {
    w = std::max(2, w);
    h = std::max(2, h);
    if (w > max_w || h > max_h) {
      const double scale = std::min(static_cast<double>(max_w) / w,
                                    static_cast<double>(max_h) / h);
      w = std::max(2, static_cast<int>(std::lround(w * scale)));
      h = std::max(2, static_cast<int>(std::lround(h * scale)));
    }
    return std::pair<int, int>{w, h};
  };
  const auto add_layer = [&](std::pair<int, int> size, PanoramaLayer* layer) {
    layer->raster_width = size.first;
    layer->raster_height = size.second;
    layer->raster.assign(
        static_cast<std::size_t>(layer->raster_width) * layer->raster_height * 4, 0);
    layer->width = width;
    layer->height = height;
    layer->frame.assign(static_cast<std::size_t>(width) * height * 4, 0);
  };
  const std::pair<int, int> layer_size = raster_size(width, height, 1280, 720);
  add_layer(layer_size, &resources.panorama);
  add_layer(layer_size, &resources.backdrop);

  if (resources.wordmark == nullptr || resources.edition == nullptr ||
      resources.button == nullptr || resources.text_field == nullptr ||
      resources.list_background == nullptr || resources.header_separator == nullptr ||
      resources.footer_separator == nullptr || resources.font == nullptr ||
      resources.panorama.frame.empty() || resources.backdrop.frame.empty()) {
    if (error != nullptr)
      *error = "cannot upload the vanilla textures";
    destroy_menu_resources(&resources);
    *out = MenuResources{};
    return false;
  }
  *out = std::move(resources);
  return true;
}

void destroy_menu_resources(MenuResources* resources) {
  const auto drop = [](SDL_Texture*& texture) {
    if (texture != nullptr) {
      SDL_DestroyTexture(texture);
      texture = nullptr;
    }
  };
  for (auto& entry : resources->scaled_textures)
    drop(entry.second);
  resources->scaled_textures.clear();
  resources->scaled_gui_scale = 0;
  drop(resources->wordmark);
  drop(resources->edition);
  drop(resources->button);
  drop(resources->button_highlighted);
  drop(resources->button_disabled);
  drop(resources->realms_badge);
  drop(resources->news_icon);
  drop(resources->friends_icon);
  drop(resources->language_icon);
  drop(resources->accessibility_icon);
  drop(resources->text_field);
  drop(resources->text_field_highlighted);
  drop(resources->slider);
  drop(resources->slider_highlighted);
  drop(resources->slider_handle);
  drop(resources->slider_handle_highlighted);
  drop(resources->scroller);
  drop(resources->scroller_background);
  drop(resources->list_background);
  drop(resources->header_separator);
  drop(resources->footer_separator);
  drop(resources->font);
  for (SDL_Texture*& sheet : resources->font_sheets)
    drop(sheet);
  resources->font_sheets.clear();
  for (auto& entry : resources->unifont_textures)
    drop(entry.second);
  resources->unifont_textures.clear();
  for (auto& entry : resources->unifont_half_textures)
    drop(entry.second);
  resources->unifont_half_textures.clear();
  drop(resources->splash);
  resources->splash_width = 0;
  resources->splash_height = 0;
  const auto drop_layer = [&](PanoramaLayer& layer) {
    layer.raster.clear();
    layer.frame.clear();
    layer.raster_width = 0;
    layer.raster_height = 0;
    layer.width = 0;
    layer.height = 0;
    layer.rastered = false;
    layer.rastered_yaw = 0.0f;
    layer.rebuilt_previous_draw = false;
  };
  drop_layer(resources->backdrop);
  drop_layer(resources->panorama);
}

#endif // PLUSMC_HAVE_SDL3

std::string menu_text(const MenuAssets& assets, const char* key, const char* english) {
  if (key != nullptr) {
    auto it = assets.strings.find(key);
    if (it != assets.strings.end() && !it->second.empty())
      return it->second;
    it = assets.en_strings.find(key);
    if (it != assets.en_strings.end() && !it->second.empty())
      return it->second;
  }
  return english != nullptr ? english : "";
}

float menu_text_width(const MenuResources& resources, const std::string& text, float scale) {
#if defined(PLUSMC_HAVE_SDL3)
  if (resources.assets == nullptr)
    return 0.0f;
  return vanilla_width(*resources.assets, text, scale);
#else
  (void)resources;
  (void)text;
  (void)scale;
  return 0.0f;
#endif
}

void draw_menu_text(SDL_Renderer* renderer, const MenuResources& resources, float x, float y,
                    const std::string& text, float scale, Rgb8 colour) {
#if defined(PLUSMC_HAVE_SDL3)
  vanilla_text(renderer, resources, x, y, text, scale, colour);
#else
  (void)renderer;
  (void)resources;
  (void)x;
  (void)y;
  (void)text;
  (void)scale;
  (void)colour;
#endif
}

void draw_menu_button(SDL_Renderer* renderer, const MenuResources& resources, const RectPx& rect,
                      int scale, bool enabled, bool focused, const std::string& label) {
#if defined(PLUSMC_HAVE_SDL3)
  if (resources.assets == nullptr)
    return;
  vanilla_widget(renderer, resources, rect, scale, MenuIcon::None, enabled, focused, label);
#else
  (void)renderer;
  (void)resources;
  (void)rect;
  (void)scale;
  (void)enabled;
  (void)focused;
  (void)label;
#endif
}

void draw_menu(SDL_Renderer* renderer, SDL_Surface* target, int width, int height,
               const MenuState& state, const MenuResources* resources,
               const MenuSettings* settings) {
#if defined(PLUSMC_HAVE_SDL3)
  const MenuLayout layout = menu_layout(width, height, state.screen, state.dialog, state.scroll,
                                        state.option_scroll);
  const int scale = layout.scale;
  const int logical_w = width / scale;
  const int logical_h = height / scale;
  const Gui gui{renderer, scale, (width - logical_w * scale) / 2, (height - logical_h * scale) / 2,
                logical_w, logical_h};
  if (resources == nullptr || target == nullptr || resources->panorama.frame.empty() ||
      resources->assets == nullptr || !resources->assets->vanilla) {
    // No fallback exists: without the player's own textures there is no menu to
    // draw. `run_window` refuses the run before it reaches here.
    return;
  }
  MenuSettings defaults;
  vanilla_screen(target, renderer, *resources, layout, gui, state,
                 settings ? *settings : defaults);
#else
  (void)renderer;
  (void)target;
  (void)width;
  (void)height;
  (void)state;
  (void)resources;
  (void)settings;
#endif
}

} // namespace mc::client
