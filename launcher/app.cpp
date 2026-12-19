// SPDX-License-Identifier: GPL-3.0-or-later
//
// Desktop launcher and shared asynchronous client launch operations.

#include "app.h"

#include "account.h"
#include "fox.h"
#include "json.hpp"
#include "pixel_font.h"
#include "servers.h"
#include "settings.h"
#include "text.h"
#include "woodland.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif !defined(_WIN32)
#include <unistd.h>
#endif

#ifndef PLUSMC_VERSION_STRING
#define PLUSMC_VERSION_STRING "0.1.0"
#endif

namespace mc::launcher {
namespace {

using mc::client::Rgb8;

constexpr int kTopbarHeight = 80;
constexpr int kContentPadding = 30;
constexpr int kControlWidth = 360;
constexpr int kRowHeight = 34;

// The palette is the committed design's token set, not an approximation. The
// only colour that changes independently is the accent.
struct Palette {
  Rgb8 bg;
  Rgb8 app;
  Rgb8 panel;
  Rgb8 panel2;
  Rgb8 panel3;
  Rgb8 line;
  Rgb8 line2;
  Rgb8 text;
  Rgb8 muted;
  Rgb8 quiet;
  Rgb8 accent;
  Rgb8 accent_hi;
  Rgb8 accent_ink;
  Rgb8 selected;
  Rgb8 hover;
  Rgb8 warning;
  Rgb8 sky0;
  Rgb8 sky1;
  Rgb8 sky2;
  Rgb8 sky3;
  Rgb8 scene_sun;
  Rgb8 ridge_back;
  Rgb8 ridge_mid;
  Rgb8 ridge_front;
  Rgb8 cabin;
  Rgb8 cabin_window;
};

Rgb8 mix(Rgb8 a, Rgb8 b, float t) {
  const auto channel = [t](std::uint8_t from, std::uint8_t to) {
    return static_cast<std::uint8_t>(
        std::clamp(static_cast<int>(std::lround(from + (to - from) * t)), 0, 255));
  };
  return Rgb8{channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b)};
}

Rgb8 hex_colour(std::string_view value) {
  Rgb8 out{};
  if (value.size() != 7 || value.front() != '#')
    return out;
  const auto nibble = [](char ch) -> int {
    if (ch >= '0' && ch <= '9')
      return ch - '0';
    if (ch >= 'a' && ch <= 'f')
      return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
      return ch - 'A' + 10;
    return -1;
  };
  const int values[6] = {nibble(value[1]), nibble(value[2]), nibble(value[3]),
                         nibble(value[4]), nibble(value[5]), nibble(value[6])};
  for (const int part : values) {
    if (part < 0)
      return out;
  }
  out.r = static_cast<std::uint8_t>((values[0] << 4) | values[1]);
  out.g = static_cast<std::uint8_t>((values[2] << 4) | values[3]);
  out.b = static_cast<std::uint8_t>((values[4] << 4) | values[5]);
  return out;
}

Palette make_palette(Theme theme, std::string_view accent) {
  Palette p;
  if (theme == Theme::ShallowBlue) {
    p.bg = Rgb8{0x05, 0x08, 0x0b};
    p.app = Rgb8{0x09, 0x0e, 0x12};
    p.panel = Rgb8{0x10, 0x1a, 0x21};
    p.panel2 = Rgb8{0x13, 0x20, 0x29};
    p.panel3 = Rgb8{0x18, 0x26, 0x2f};
    p.line = Rgb8{0x20, 0x32, 0x3b};
    p.line2 = Rgb8{0x31, 0x4a, 0x57};
    p.text = Rgb8{0xe7, 0xf0, 0xf3};
    p.muted = Rgb8{0x91, 0xa3, 0xab};
    p.quiet = Rgb8{0x61, 0x74, 0x7c};
    p.accent = Rgb8{0x6f, 0xc6, 0xd8};
    p.selected = Rgb8{0x12, 0x23, 0x2b};
    p.hover = Rgb8{0x10, 0x1b, 0x21};
    p.warning = Rgb8{0xe5, 0x94, 0x8c};
    p.sky0 = Rgb8{0x05, 0x0d, 0x17};
    p.sky1 = Rgb8{0x10, 0x2a, 0x42};
    p.sky2 = Rgb8{0x3a, 0x64, 0x7b};
    p.sky3 = Rgb8{0xa9, 0xc9, 0xd2};
    p.scene_sun = Rgb8{0xe8, 0xf2, 0xea};
    p.ridge_back = Rgb8{0x46, 0x60, 0x6f};
    p.ridge_mid = Rgb8{0x26, 0x39, 0x45};
    p.ridge_front = Rgb8{0x0d, 0x17, 0x1e};
    p.cabin = Rgb8{0x16, 0x20, 0x24};
    p.cabin_window = Rgb8{0xf2, 0xc4, 0x7b};
  } else {
    p.bg = Rgb8{0x08, 0x06, 0x05};
    p.app = Rgb8{0x0d, 0x0a, 0x09};
    p.panel = Rgb8{0x16, 0x11, 0x0f};
    p.panel2 = Rgb8{0x1c, 0x15, 0x12};
    p.panel3 = Rgb8{0x23, 0x1a, 0x16};
    p.line = Rgb8{0x30, 0x24, 0x1f};
    p.line2 = Rgb8{0x44, 0x31, 0x29};
    p.text = Rgb8{0xf0, 0xe8, 0xdf};
    p.muted = Rgb8{0xa0, 0x8f, 0x84};
    p.quiet = Rgb8{0x6f, 0x5f, 0x56};
    p.accent = Rgb8{0xe5, 0x8a, 0x61};
    p.selected = Rgb8{0x21, 0x16, 0x11};
    p.hover = Rgb8{0x1b, 0x14, 0x11};
    p.warning = Rgb8{0xe5, 0x94, 0x8c};
    p.sky0 = Rgb8{0x1e, 0x12, 0x28};
    p.sky1 = Rgb8{0x6b, 0x35, 0x4d};
    p.sky2 = Rgb8{0xd9, 0x7a, 0x5a};
    p.sky3 = Rgb8{0xff, 0xc4, 0x87};
    p.scene_sun = Rgb8{0xff, 0xd3, 0x8a};
    p.ridge_back = Rgb8{0x79, 0x52, 0x60};
    p.ridge_mid = Rgb8{0x3d, 0x2a, 0x35};
    p.ridge_front = Rgb8{0x1a, 0x13, 0x18};
    p.cabin = Rgb8{0x1a, 0x12, 0x15};
    p.cabin_window = Rgb8{0xff, 0xc4, 0x6b};
  }

  if (!accent.empty() && valid_accent(accent))
    p.accent = hex_colour(accent);
  const float luma = (0.2126f * p.accent.r + 0.7152f * p.accent.g + 0.0722f * p.accent.b) / 255.0f;
  p.accent_hi = mix(p.accent, Rgb8{0xff, 0xff, 0xff}, 0.16f);
  p.accent_ink = luma > 0.52f ? Rgb8{0x08, 0x0f, 0x12} : Rgb8{0xff, 0xf8, 0xf3};
  p.quiet = mix(p.muted, p.text, 0.10f);
  p.muted = mix(p.muted, p.text, 0.38f);
  p.selected = mix(p.panel, p.accent, 0.10f);
  p.hover = mix(p.panel, p.accent, 0.045f);
  return p;
}

struct Rect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;

  [[nodiscard]] bool contains(float px, float py) const {
    return px >= static_cast<float>(x) && py >= static_cast<float>(y) &&
           px < static_cast<float>(x + w) && py < static_cast<float>(y + h);
  }
};

Rect inset(Rect r, int amount) {
  return Rect{r.x + amount, r.y + amount, std::max(0, r.w - amount * 2),
              std::max(0, r.h - amount * 2)};
}

void fill(SDL_Renderer* renderer, Rect r, Rgb8 colour) {
  if (r.w <= 0 || r.h <= 0)
    return;
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
  const SDL_FRect rect{static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.w),
                       static_cast<float>(r.h)};
  SDL_RenderFillRect(renderer, &rect);
}

void line(SDL_Renderer* renderer, int x1, int y1, int x2, int y2, Rgb8 colour) {
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
  SDL_RenderLine(renderer, static_cast<float>(x1), static_cast<float>(y1), static_cast<float>(x2),
                 static_cast<float>(y2));
}

// A software-renderer rounded rectangle. Drawing rows rather than relying on a
// geometry shader keeps the result identical in the window and the PPM smoke
// image.
void round_fill(SDL_Renderer* renderer, Rect r, Rgb8 colour, int radius, Uint8 alpha = 255,
                int outline = 0) {
  if (r.w <= 0 || r.h <= 0)
    return;
  radius = std::clamp(radius, 0, std::min(r.w, r.h) / 2);
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, alpha);
  for (int y = 0; y < r.h; ++y) {
    int inset = 0;
    if (y < radius) {
      const float dy = static_cast<float>(radius - y) - 0.5f;
      inset = static_cast<int>(
          std::ceil(static_cast<float>(radius) -
                    std::sqrt(std::max(0.0f, static_cast<float>(radius * radius) - dy * dy))));
    } else if (y >= r.h - radius) {
      const float dy = static_cast<float>(y - (r.h - radius)) + 0.5f;
      inset = static_cast<int>(
          std::ceil(static_cast<float>(radius) -
                    std::sqrt(std::max(0.0f, static_cast<float>(radius * radius) - dy * dy))));
    }
    if (outline && y >= outline && y < r.h - outline) {
      const int thickness = outline + (inset > 0);
      SDL_RenderLine(renderer, r.x + inset, r.y + y, r.x + inset + thickness - 1, r.y + y);
      SDL_RenderLine(renderer, r.x + r.w - inset - thickness, r.y + y, r.x + r.w - inset - 1,
                     r.y + y);
      continue;
    }
    SDL_RenderLine(renderer, static_cast<float>(r.x + inset), static_cast<float>(r.y + y),
                   static_cast<float>(r.x + r.w - inset - 1), static_cast<float>(r.y + y));
  }
}

void round_frame(SDL_Renderer* renderer, Rect r, Rgb8 outer, Rgb8 inner, int radius,
                 int thickness = 1) {
  round_fill(renderer, r, outer, radius);
  const Rect inside = inset(r, thickness);
  round_fill(renderer, inside, inner, std::max(0, radius - thickness));
}

void circle_fill(SDL_Renderer* renderer, int cx, int cy, int radius, Rgb8 colour) {
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
  for (int dy = -radius; dy <= radius; ++dy) {
    const int span = static_cast<int>(std::sqrt(std::max(0, radius * radius - dy * dy)));
    SDL_RenderLine(renderer, static_cast<float>(cx - span), static_cast<float>(cy + dy),
                   static_cast<float>(cx + span), static_cast<float>(cy + dy));
  }
}

void circle_frame(SDL_Renderer* renderer, int cx, int cy, int radius, Rgb8 colour) {
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
  for (int dy = -radius; dy <= radius; ++dy) {
    const int span = static_cast<int>(std::sqrt(std::max(0, radius * radius - dy * dy)));
    if (span <= 0)
      continue;
    SDL_RenderLine(renderer, static_cast<float>(cx - span), static_cast<float>(cy + dy),
                   static_cast<float>(cx - span + 1), static_cast<float>(cy + dy));
    SDL_RenderLine(renderer, static_cast<float>(cx + span - 1), static_cast<float>(cy + dy),
                   static_cast<float>(cx + span), static_cast<float>(cy + dy));
  }
  SDL_RenderLine(renderer, static_cast<float>(cx - radius), static_cast<float>(cy),
                 static_cast<float>(cx + radius), static_cast<float>(cy));
}

int string_width(std::string_view text, int scale) {
  return text_renderer().width(text, scale);
}

int string_height(int style) {
  return text_renderer().height(style);
}

std::string fit_text(std::string_view text, int max_width, int scale) {
  if (max_width <= 0)
    return {};
  if (string_width(text, scale) <= max_width)
    return std::string(text);
  std::string out = "...";
  if (string_width(out, scale) > max_width)
    return {};
  std::string tail;
  for (std::size_t i = text.size(); i > 0; --i) {
    tail.insert(tail.begin(), text[i - 1]);
    if (string_width("..." + tail, scale) > max_width)
      break;
    out = "..." + tail;
  }
  return out;
}

std::string display_path(const std::string& value) {
  const char* home = std::getenv("HOME");
#ifdef _WIN32
  if (home == nullptr || *home == '\0')
    home = std::getenv("USERPROFILE");
#endif
  if (home == nullptr || *home == '\0')
    return value;
  const std::string prefix(home);
  if (value == prefix)
    return "~";
  if (value.size() > prefix.size() && value.compare(0, prefix.size(), prefix) == 0 &&
      (value[prefix.size()] == '/' || value[prefix.size()] == '\\')) {
    return "~" + value.substr(prefix.size());
  }
  return value;
}

std::string upper_hex(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
  return value;
}

void text(SDL_Renderer* renderer, std::string_view value, int x, int y, int scale, Rgb8 colour) {
  text_renderer().draw(renderer, value, x, y, scale, colour);
}

void text_centred(SDL_Renderer* renderer, std::string_view value, Rect r, int scale, Rgb8 colour) {
  const int x = r.x + (r.w - string_width(value, scale)) / 2;
  const int y = r.y + (r.h - string_height(scale)) / 2;
  text(renderer, value, x, y, scale, colour);
}

void text_left(SDL_Renderer* renderer, std::string_view value, Rect r, int scale, Rgb8 colour) {
  const int y = r.y + (r.h - string_height(scale)) / 2;
  text(renderer, value, r.x, y, scale, colour);
}

enum class Field {
  None,
  ClientPath,
  OfflineName,
  CachePath,
  AccentHex,
};

enum class View {
  Home,
  Content,
  Settings,
};

enum class OperationKind {
  Client,
  Probe,
  Install,
  Play,
  Rollback,
  RemovePack,
};

enum class Action {
  None,
  NavHome,
  NavContent,
  NavSettings,
  Profile,
  Activity,
  SignIn,
  EditName,
  ThemeDefault,
  ThemeShallow,
  Accent0,
  Accent1,
  Accent2,
  Accent3,
  Accent4,
  AccentHex,
  AccentReset,
  ClientPath,
  ClientBrowse,
  OfflineName,
  CachePath,
  CacheBrowse,
  LaunchClient,
  Check,
  AuthorKey,
  Catalog,
  CatalogKey,
  ApproveTrustChange,
  CancelTrustChange,
  Install,
  Rollback,
  RemovePack,
  ClearAuthorKeys,
  InspectSigners,
};

bool accent_action(Action action, int* index) {
  const int value = static_cast<int>(action) - static_cast<int>(Action::Accent0);
  if (value < 0 || value > 4)
    return false;
  *index = value;
  return true;
}

enum class DialogTarget {
  None,
  Client,
  AuthorKey,
  Catalog,
  CatalogKey,
  Cache,
};

struct Operation {
  OperationKind kind = OperationKind::Probe;
  std::string server_key;
  bool join_if_vanilla = false;
  SDL_Process* process = nullptr;
  std::string output;
  ~Operation() {
    SDL_DestroyProcess(process);
  }
};

struct UiState {
  Settings settings;
  ServerStore servers;
  std::filesystem::path settings_path;
  std::filesystem::path servers_path;
  std::filesystem::path program_path;
  View view = View::Home;
  std::string status;
  bool status_error = false;
  Field focus = Field::None;
  std::string accent_buffer;
  std::string accent_backup;
  Action hovered = Action::None;
  std::unique_ptr<Operation> operation;
  std::string operation_label;
  DialogTarget dialog = DialogTarget::None;
  std::string dialog_server;
  bool quit = false;
  bool profile_open = false;
  bool activity_open = false;
  std::optional<account::Login> login;
  void cancel_login() {
    if (login)
      *login->cancelled = true;
    login.reset();
  }
  std::future<account::Login> login_task;
  Uint64 next_poll = 0;
  std::string login_error;
  SDL_Window* window = nullptr;
  bool raise_window = false;
  bool temporary_server = false;
  // A Refresh probe is transactional: probe results stay in memory until a
  // consuming action (select/connect/save/next refresh) commits them, and
  // Cancel restores the store without writing servers.toml.
  bool defer_server_persist = false;
  bool approval_pending = false;
  OperationKind approval_kind = OperationKind::Install;
  std::string approval_server;
  std::string approval_reason;
  std::vector<std::string> approval_signers;
  bool signers_open = false;
};

struct Layout {
  int width = 0;
  int height = 0;
  int content_x = 0;
  int content_right = 0;
  int control_x = 0;
  int title_y = 0;
  int appearance_y = 0;
  int theme_y = 0;
  int accent_y = 0;
  int client_y = 0;
  int storage_y = 0;
  Rect brand;
  Rect activity;
  Rect nav[3];
  Rect profile;
  Rect account;
  Rect signin;
  Rect edit_name;
  Rect theme[2];
  Rect swatch[5];
  Rect accent_hex;
  Rect accent_reset;
  Rect client_input;
  Rect client_browse;
  Rect name_input;
  Rect cache_input;
  Rect cache_browse;
  Rect footer;
};

struct WorkLayout {
  Rect scene;
  Rect landscapes[2];
  Rect gallery;
  Rect play;
  Rect manage;
  Rect card;
  Rect revisions;
  Rect content_signers;
  Rect content_key;
  Rect content_key_clear;
  Rect content_catalog;
  Rect content_catalog_key;
  Rect content_check;
  Rect content_install;
  Rect content_approve;
  Rect content_cancel;
  Rect content_rollback;
  Rect content_remove;
};

WorkLayout make_work_layout(View view, int width, int height) {
  WorkLayout l;
  const int x = kContentPadding;
  const int right = width - kContentPadding;
  const int top = kTopbarHeight + 28;
  if (view == View::Home) {
    l.scene = {0, 0, width, height};
    const int card_h = std::min(208, height / 4);
    const int card_w = std::min(480, (width - 96 - 96 - 48) / 2);
    const int bottom = height - 48 - card_h;
    l.play = {48, bottom / 2 + 35, 116, 42};
    l.manage = {l.play.x + l.play.w + 8, l.play.y, 42, 42};
    for (int i = 0; i < 2; ++i)
      l.landscapes[i] = {48 + i * (card_w + 24), bottom, card_w, card_h};
    l.gallery = {48 + 2 * (card_w + 24), bottom, 96, card_h};
  } else if (view == View::Content) {
    const int content_width = right - x;
    const int card_width = content_width * 60 / 100;
    const int card_top = top + 70;
    const int panel_height = std::max(390, height - card_top - 40);
    l.scene = {x, top + 60, content_width, 0};
    l.card = Rect{x, card_top, card_width, panel_height};
    l.revisions =
        Rect{l.card.x + l.card.w + 18, card_top, right - (l.card.x + l.card.w + 18), panel_height};
    const int key_y = l.card.y + l.card.h - 138;
    l.content_key = Rect{l.card.x + 20, key_y, 94, 26};
    l.content_key_clear = Rect{l.content_key.x + 100, key_y, 62, 26};
    l.content_catalog = Rect{l.card.x + 20, key_y + 30, 94, 26};
    l.content_catalog_key = Rect{l.card.x + 20, key_y + 60, 94, 26};
    l.content_signers = Rect{l.card.x + 12, l.card.y + 194, l.card.w - 24,
                             std::max(44, key_y - (l.card.y + 194) - 10)};
    l.content_check = Rect{l.card.x + 20, l.card.y + l.card.h - 44, 100, 32};
    l.content_install = Rect{l.content_check.x + 108, l.content_check.y, 132, 32};
    l.content_approve = Rect{l.content_check.x, l.content_check.y, 132, 32};
    l.content_cancel = Rect{l.content_approve.x + 140, l.content_approve.y, 100, 32};
    const int button_width = std::min(106, (l.revisions.w - 44) / 2);
    l.content_rollback =
        Rect{l.revisions.x + 18, l.revisions.y + l.revisions.h - 48, button_width, 30};
    l.content_remove =
        Rect{l.content_rollback.x + button_width + 8, l.content_rollback.y, button_width, 30};
  }
  return l;
}

Layout make_layout(int width, int height) {
  Layout l;
  l.width = width;
  l.height = height;
  l.brand = {36, 16, width > 1100 ? 180 : 48, 48};
  l.content_x = kContentPadding;
  l.content_right = width - kContentPadding;
  l.control_x = l.content_x + 22;
  l.title_y = kTopbarHeight + 28;
  l.appearance_y = l.title_y + 102;
  l.theme_y = l.appearance_y + 82;
  l.accent_y = l.theme_y + 154;
  l.client_y = l.appearance_y;
  l.storage_y = l.client_y + 238;

  const int start_nav = width > 1100 ? width / 2 - 137 : 108;
  l.nav[0] = {start_nav, 22, 78, 36};
  l.nav[1] = {start_nav + 82, 22, 78, 36};
  l.nav[2] = {start_nav + 164, 22, 110, 36};
  l.activity = {width - 126, 20, 40, 40};
  l.profile = {width - 80, 20, 40, 40};
  l.account = {width - 354, 70, 314, 200};
  l.signin = {l.account.x + 16, l.account.y + 142, 282, 40};
  l.edit_name = {l.account.x + 16, l.account.y + 93, 282, 38};

  l.theme[0] = Rect{l.control_x, l.theme_y, 176, 82};
  l.theme[1] = Rect{l.control_x + 184, l.theme_y, 176, 82};

  for (int i = 0; i < 5; ++i)
    l.swatch[i] = Rect{l.control_x + i * 24, l.accent_y + 7, 18, 18};
  l.accent_hex = Rect{l.control_x + 128, l.accent_y, 104, kRowHeight};
  l.accent_reset = Rect{l.control_x + 242, l.accent_y, 68, kRowHeight};

  const int start = l.content_x + kControlWidth + 84;
  const int span = l.content_right - start - 22;
  l.client_input = {start, l.client_y + 75, span - 96, kRowHeight};
  l.client_browse = {start + span - 96, l.client_input.y, 96, kRowHeight};
  l.name_input = {start, l.client_y + 150, span, kRowHeight};
  l.cache_input = {start, l.storage_y + 75, span - 96, kRowHeight};
  l.cache_browse = {start + span - 96, l.cache_input.y, 96, kRowHeight};
  l.footer = Rect{l.content_x, height - 32, l.content_right - l.content_x, 16};
  return l;
}

Action nav_at(const Layout& layout, float x, float y) {
  if (layout.activity.contains(x, y))
    return Action::Activity;
  if (layout.profile.contains(x, y))
    return Action::Profile;
  if (layout.brand.contains(x, y))
    return Action::NavHome;
  for (int i = 0; i < 3; ++i) {
    const Rect row = layout.nav[i];
    if (row.contains(x, y))
      return static_cast<Action>(static_cast<int>(Action::NavHome) + i);
  }
  return Action::None;
}

Action work_hit(const WorkLayout& l, View view, float x, float y, bool approval = false) {
  if (view == View::Home) {
    if (l.play.contains(x, y))
      return Action::LaunchClient;
    if (l.manage.contains(x, y) || l.gallery.contains(x, y))
      return Action::NavSettings;
    if (l.landscapes[0].contains(x, y))
      return Action::ThemeDefault;
    if (l.landscapes[1].contains(x, y))
      return Action::ThemeShallow;
  } else if (view == View::Content) {
    if (l.content_signers.contains(x, y))
      return Action::InspectSigners;
    if (approval) {
      if (l.content_approve.contains(x, y))
        return Action::ApproveTrustChange;
      if (l.content_cancel.contains(x, y))
        return Action::CancelTrustChange;
      return Action::None;
    }
    if (l.content_key.contains(x, y))
      return Action::AuthorKey;
    if (l.content_key_clear.contains(x, y))
      return Action::ClearAuthorKeys;
    if (l.content_catalog.contains(x, y))
      return Action::Catalog;
    if (l.content_catalog_key.contains(x, y))
      return Action::CatalogKey;
    if (l.content_check.contains(x, y))
      return Action::Check;
    if (l.content_install.contains(x, y))
      return Action::Install;
    if (l.content_rollback.contains(x, y))
      return Action::Rollback;
    if (l.content_remove.contains(x, y))
      return Action::RemovePack;
  }
  return Action::None;
}

Action hit_test(const Layout& l, float x, float y) {
  if (l.theme[0].contains(x, y))
    return Action::ThemeDefault;
  if (l.theme[1].contains(x, y))
    return Action::ThemeShallow;
  for (int i = 0; i < 5; ++i) {
    Rect swatch = l.swatch[i];
    swatch.x -= 3;
    swatch.y -= 3;
    swatch.w += 6;
    swatch.h += 6;
    if (swatch.contains(x, y))
      return static_cast<Action>(static_cast<int>(Action::Accent0) + i);
  }
  if (l.accent_hex.contains(x, y))
    return Action::AccentHex;
  if (l.accent_reset.contains(x, y))
    return Action::AccentReset;
  if (l.client_browse.contains(x, y))
    return Action::ClientBrowse;
  if (l.client_input.contains(x, y))
    return Action::ClientPath;
  if (l.name_input.contains(x, y))
    return Action::OfflineName;
  if (l.cache_browse.contains(x, y))
    return Action::CacheBrowse;
  if (l.cache_input.contains(x, y))
    return Action::CachePath;
  return Action::None;
}

void draw_sliders(SDL_Renderer* renderer, int x, int y, Rgb8 ink) {
  for (int i = 0; i < 3; ++i) {
    const int cy = y - 6 + i * 6;
    fill(renderer, {x - 9, cy, 18, 2}, ink);
    round_fill(renderer, {x + (i == 1 ? -6 : 2), cy - 2, 4, 6}, ink, 1);
  }
}

void draw_woodland(SDL_Renderer* renderer, Rect r, Theme theme, bool crop = false) {
  static Woodland autumn(false), twilight(true), day_home(false, true), night_home(true, true);
  auto& scene =
      theme == Theme::ShallowBlue ? (crop ? twilight : night_home) : (crop ? autumn : day_home);
  static_assert(sizeof(Rgb8) == 3);
  auto* surface = SDL_CreateSurfaceFrom(Woodland::width, Woodland::height, SDL_PIXELFORMAT_RGB24,
                                        scene.pixels.data(), Woodland::width * sizeof(Rgb8));
  if (!surface)
    return;
  if (auto* texture = SDL_CreateTextureFromSurface(renderer, surface)) {
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
    const float h = std::min(float(Woodland::height), float(Woodland::width * r.h) / r.w);
    // Very wide banners frame the canopy above the fox. Taller cards include the whole log.
    const float center = h < 50 ? 77.f : std::min(120.f, Woodland::height - h / 2);
    const SDL_FRect src{0, center - h / 2, Woodland::width, h};
    const SDL_FRect dest{float(r.x), float(r.y), float(r.w), float(r.h)};
    SDL_RenderTexture(renderer, texture, crop ? &src : nullptr, &dest);
    SDL_DestroyTexture(texture);
  }
  SDL_DestroySurface(surface);
}

void draw_theme_card(SDL_Renderer* renderer, Rect r, Theme theme, bool selected, bool hovered,
                     const Palette& p) {
  const Rgb8 outer = selected ? p.accent : (hovered ? p.line2 : p.line);
  round_frame(renderer, r, outer, p.panel, 8);
  const Rect preview = inset(r, 5);
  const Rect shot{preview.x, preview.y, preview.w, 48};
  draw_woodland(renderer, shot, theme, true);
  const Rect meta{preview.x, preview.y + 50, preview.w, 22};
  text_left(renderer, theme == Theme::Default ? "Autumn" : "Twilight", meta, 2, p.text);

  const int cx = r.x + r.w - 17;
  const int cy = r.y + r.h - 17;
  if (selected) {
    circle_fill(renderer, cx, cy, 8, p.accent);
    line(renderer, cx - 4, cy, cx - 1, cy + 3, p.accent_ink);
    line(renderer, cx - 1, cy + 3, cx + 4, cy - 4, p.accent_ink);
    line(renderer, cx - 3, cy, cx, cy + 2, p.accent_ink);
    line(renderer, cx, cy + 2, cx + 5, cy - 4, p.accent_ink);
  } else {
    circle_frame(renderer, cx, cy, 8, p.line2);
  }
}

void draw_path_field(SDL_Renderer* renderer, Rect input, Rect browse, std::string_view value,
                     bool focused, bool browse_hovered, const Palette& p) {
  const Rect whole{input.x, input.y, input.w + browse.w, input.h};
  round_frame(renderer, whole, focused ? p.accent : p.line, p.bg, 6);
  fill(renderer, Rect{browse.x, browse.y + 1, browse.w - 1, browse.h - 2},
       browse_hovered ? p.panel3 : p.panel2);
  line(renderer, browse.x, browse.y + 1, browse.x, browse.y + browse.h - 2, p.line);
  const std::string shown = fit_text(value, input.w - 18, 2);
  text_left(renderer, shown, Rect{input.x + 9, input.y, input.w - 12, input.h}, 2,
            value.empty() ? p.quiet : p.text);
  if (focused) {
    const int caret_x = input.x + 9 + string_width(shown, 2) + 2;
    fill(renderer, Rect{caret_x, input.y + 9, 2, input.h - 18}, p.accent);
  }
  text_centred(renderer, "Browse...", browse, 2, browse_hovered ? p.text : p.muted);
}

void draw_text_field(SDL_Renderer* renderer, Rect r, std::string_view value, bool focused,
                     const Palette& p) {
  round_frame(renderer, r, focused ? p.accent : p.line, p.bg, 6);
  const std::string shown = fit_text(value, r.w - 18, 2);
  text_left(renderer, shown, Rect{r.x + 9, r.y, r.w - 12, r.h}, 2,
            value.empty() ? p.quiet : p.text);
  if (focused) {
    const int caret_x = r.x + 9 + string_width(shown, 2) + 2;
    fill(renderer, Rect{caret_x, r.y + 9, 2, r.h - 18}, p.accent);
  }
}

void draw_fox(SDL_Renderer* renderer, int x, int y, int scale) {
  for (int row = 0; row < 16; ++row) {
    for (int col = 0; col < 16; ++col) {
      const int colour = kFox[row][col] - '0';
      if (colour != 0)
        fill(renderer, {x + col * scale, y + row * scale, scale, scale}, kFoxColours[colour - 1]);
    }
  }
}

void set_window_icon(SDL_Window* window) {
  SDL_Surface* icon = SDL_CreateSurface(64, 64, SDL_PIXELFORMAT_ARGB8888);
  if (!icon)
    return;
  if (auto* renderer = SDL_CreateSoftwareRenderer(icon)) {
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0);
    SDL_RenderClear(renderer);
    draw_fox(renderer, 0, 0, 4);
    SDL_RenderPresent(renderer);
    SDL_SetWindowIcon(window, icon);
    SDL_DestroyRenderer(renderer);
  }
  SDL_DestroySurface(icon);
}

void draw_avatar(SDL_Renderer* renderer, Rect r, const Palette& p) {
  const auto ink = hex_colour("#271e2e");
  const auto light = mix(p.accent, {255, 255, 255}, .40f);
  round_fill(renderer, r, p.accent, 6);
  const int unit = r.w / 8;
  for (int i = 0; i < 2; ++i) {
    const int x = r.x + (1 + i * 4) * unit;
    fill(renderer, {x, r.y + unit, 2 * unit, 2 * unit}, ink);
    fill(renderer, {x, r.y + unit * 4, 2 * unit, unit}, light);
    fill(renderer, {x + (1 - i) * unit, r.y + unit * 4, unit, unit}, ink);
  }
  fill(renderer, {r.x + 2 * unit, r.y + 5 * unit, 4 * unit, 2 * unit}, light);
  fill(renderer, {r.x + 3 * unit, r.y + 5 * unit, 2 * unit, unit}, ink);
}

void draw_topbar(SDL_Renderer* renderer, const Layout& l, const UiState& state, const Palette& p) {
  const bool home = state.view == View::Home;
  const Rgb8 white{255, 255, 255};
  const auto foreground = home ? white : p.text;
  draw_fox(renderer, l.brand.x, l.brand.y, 3);
  if (l.width > 1100)
    text_left(renderer, "PlusMC", {94, 0, 136, 80}, 4, foreground);
  const char* labels[] = {"Home", "Mods", "Settings"};
  for (int i = 0; i < 3; ++i) {
    const Rect r = l.nav[i];
    const bool active = static_cast<int>(state.view) == i;
    const bool hot = state.hovered == static_cast<Action>(static_cast<int>(Action::NavHome) + i);
    const auto ink = active || hot ? foreground : home ? Rgb8{218, 211, 216} : p.muted;
    if (active || hot) {
      SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
      round_fill(renderer, r, white, 10, active ? 30 : 19);
      if (active)
        round_fill(renderer, r, white, 10, 56, 1);
      SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
    }
    text_centred(renderer, labels[i], r, 2, ink);
  }
  {
    const int x = l.activity.x + 20;
    if (state.hovered == Action::Activity || state.activity_open)
      round_fill(renderer, l.activity, p.panel3, 10);
    for (int d = 0; d < 2; ++d) {
      for (int side : {-1, 1}) {
        line(renderer, x, 32 + d, x + side * 4, 34 + d, foreground);
        line(renderer, x + side * 4, 34 + d, x + side * 6, 37 + d, foreground);
        line(renderer, x + side * (6 - d), 37, x + side * (6 - d), 42, foreground);
        line(renderer, x + side * 6, 42 + d, x + side * 8, 45 + d, foreground);
      }
    }
    fill(renderer, {x - 8, 45, 17, 2}, foreground);
    fill(renderer, {x - 1, 30, 3, 3}, foreground);
    round_fill(renderer, {x - 2, 48, 5, 2}, foreground, 1);
    if (state.status_error)
      circle_fill(renderer, x + 8, 33, 4, p.warning);
  }
  const Rect a = l.profile;
  if (state.profile_open || state.hovered == Action::Profile)
    round_fill(renderer, a, p.panel3, 10);
  draw_avatar(renderer, inset(a, 4), p);
  circle_fill(renderer, a.x + 34, 53, 6, p.bg);
  circle_fill(renderer, a.x + 34, 53, 4, account::current().valid() ? Rgb8{96, 215, 146} : p.muted);
}

void draw_section_title(SDL_Renderer* renderer, std::string_view title, int x, int y,
                        const Palette& p) {
  text(renderer, title, x, y, 3, p.text);
}

std::string trim_copy(std::string_view value) {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0)
    ++begin;
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
    --end;
  return std::string(value.substr(begin, end - begin));
}

std::string short_hash(std::string_view hash) {
  return hash.size() <= 12 ? std::string(hash) : std::string(hash.substr(0, 12));
}

bool verified_signer_hash(std::string_view hash) {
  if (hash.size() != 64)
    return false;
  for (const char c : hash)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  return true;
}

// Split the stored verified-signer list into distinct identities, preserving
// first-seen order. Only full SHA-256 digests are treated as verified.
std::vector<std::string> split_verified_signers(std::string_view joined) {
  std::vector<std::string> result;
  std::size_t begin = 0;
  while (begin <= joined.size()) {
    const std::size_t comma = joined.find(',', begin);
    const std::string part = trim_copy(joined.substr(
        begin, comma == std::string_view::npos ? std::string_view::npos : comma - begin));
    if (verified_signer_hash(part) && std::find(result.begin(), result.end(), part) == result.end())
      result.push_back(part);
    if (comma == std::string_view::npos)
      break;
    begin = comma + 1;
  }
  return result;
}

std::string join_verified_signers(const std::vector<std::string>& signers) {
  std::string joined;
  for (const auto& signer : signers) {
    if (!joined.empty())
      joined += ", ";
    joined += signer;
  }
  return joined;
}

std::string relative_time(std::int64_t seconds) {
  if (seconds <= 0)
    return "Never";
  const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
  const std::int64_t delta = std::max<std::int64_t>(0, now - seconds);
  if (delta < 60)
    return "Just now";
  if (delta < 3600)
    return std::to_string(delta / 60) + "m ago";
  if (delta < 86400)
    return std::to_string(delta / 3600) + "h ago";
  if (delta < 172800)
    return "Yesterday";
  const std::time_t value = static_cast<std::time_t>(seconds);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &value);
#else
  localtime_r(&value, &local);
#endif
  char buffer[32]{};
  std::strftime(buffer, sizeof(buffer), "%b %d", &local);
  return buffer;
}

std::string server_address(const ServerProfile& server) {
  return server.host + ":" + std::to_string(server.port);
}

enum class ButtonStyle {
  Primary,
  Secondary,
  Quiet,
};

void draw_button(SDL_Renderer* renderer, Rect r, std::string_view label, ButtonStyle style,
                 bool enabled, bool hovered, const Palette& p) {
  Rgb8 outer = p.line;
  Rgb8 inner = p.panel2;
  Rgb8 ink = p.text;
  if (style == ButtonStyle::Primary) {
    inner = enabled ? (hovered ? p.accent_hi : p.accent) : p.panel3;
    outer = enabled ? p.accent : p.line;
    ink = enabled ? p.accent_ink : p.quiet;
  } else if (style == ButtonStyle::Quiet) {
    inner = hovered && enabled ? p.panel3 : p.panel;
    outer = hovered && enabled ? p.line2 : p.line;
    ink = enabled ? p.muted : p.quiet;
  } else if (hovered && enabled) {
    inner = p.panel3;
    outer = p.line2;
  }
  if (!enabled) {
    inner = p.panel2;
    outer = p.line;
    ink = p.quiet;
  }
  round_frame(renderer, r, outer, inner, 6);
  text_centred(renderer, fit_text(label, r.w - 16, 2), r, 2, ink);
}

void draw_home(SDL_Renderer* renderer, const WorkLayout& l, const UiState& state, Action hovered,
               const Palette& p) {
  draw_woodland(renderer, l.scene, state.settings.theme);
  const Rect b = l.play;
  const Rgb8 white{255, 255, 255};
  const Rgb8 shade{17, 14, 24};
  text_left(renderer, "26.3", {b.x - 2, b.y - 104, 300, 62}, 5, white);
  text_left(renderer, "PlusMC  ·  Native client", {b.x, b.y - 40, 300, 26}, 2, white);
  const bool busy = state.operation != nullptr;
  round_fill(renderer, b,
             busy                              ? p.panel3
             : hovered == Action::LaunchClient ? p.accent_hi
                                               : p.accent,
             10);
  text_centred(renderer, busy ? "Running" : "Play", b, 2, busy ? p.muted : p.accent_ink);
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
  round_fill(renderer, l.manage, white, 10, hovered == Action::NavSettings ? 64 : 32);
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
  draw_sliders(renderer, l.manage.x + 21, l.manage.y + 21, white);
  for (int i = 0; i < 2; ++i) {
    const Rect r = l.landscapes[i];
    const auto theme = i == 0 ? Theme::Default : Theme::ShallowBlue;
    const bool selected = state.settings.theme == theme;
    const bool hot = hovered == (i == 0 ? Action::ThemeDefault : Action::ThemeShallow);
    draw_woodland(renderer, r, theme, true);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    for (int y = 0; y < r.h; ++y) {
      const int opacity = std::clamp((y - r.h / 3) * 260 / r.h, 0, 175);
      SDL_SetRenderDrawColor(renderer, shade.r, shade.g, shade.b, opacity + (hot ? 36 : 0));
      SDL_RenderLine(renderer, r.x, r.y + y, r.x + r.w - 1, r.y + y);
    }
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
    round_fill(renderer, r, selected ? p.accent : hot ? white : p.line2, 12, 255, selected ? 2 : 1);
    text_left(renderer, i == 0 ? "Autumn" : "Twilight", {r.x + 24, r.y + r.h - 58, r.w - 48, 46}, 4,
              white);
  }
  const auto g = l.gallery;
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
  round_fill(renderer, g, white, 12, hovered == Action::NavSettings ? 46 : 22);
  round_fill(renderer, g, white, 12, 44, 1);
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
  for (int i = -1; i <= 1; ++i)
    for (int j = -1; j <= 1; ++j)
      circle_fill(renderer, g.x + g.w / 2 + i * 12, g.y + g.h / 2 + j * 12, 3, white);
}

std::vector<RevisionInfo> server_revisions(const UiState& state, const ServerProfile& server) {
  return installed_revisions(server_profile_path(state.settings.cache_path, server));
}

bool approval_pending_for(const UiState& state, const ServerProfile* server) {
  return state.approval_pending && server != nullptr &&
         state.approval_server == server_key(*server);
}

void draw_content(SDL_Renderer* renderer, const WorkLayout& l, const UiState& state, Action hovered,
                  const Palette& p) {
  const int x = kContentPadding;
  const ServerProfile* server = selected_server(state.servers);
  text(renderer, "Server mods", x, kTopbarHeight + 28, 4, p.text);
  text(renderer,
       fit_text(server == nullptr ? "Select a server first."
                                  : server->name + "   /   " + server_address(*server),
                l.scene.w, 2),
       x, kTopbarHeight + 66, 2, p.muted);

  if (l.scene.h >= 30)
    draw_woodland(renderer, l.scene, state.settings.theme, true);
  round_frame(renderer, l.card, p.line, p.panel, 14);
  text(renderer, "Signed mod pack", l.card.x + 20, l.card.y + 18, 2, p.accent);
  if (server == nullptr) {
    text(renderer, "Add a server in Play Multiplayer.", l.card.x + 20, l.card.y + 62, 2, p.quiet);
    return;
  }
  const std::string active =
      active_revision(server_profile_path(state.settings.cache_path, *server));
  const bool unknown = server->pack_id.empty() && server->last_status != "no-content";
  const std::string pack_name = unknown ? "Check for mods"
                                : server->pack_id.empty()
                                    ? "Vanilla profile"
                                    : server->pack_id + " " + server->pack_version;
  text(renderer, fit_text(pack_name, l.card.w - 40, 3), l.card.x + 20, l.card.y + 50, 3, p.text);
  const bool approval = approval_pending_for(state, server);
  std::string state_text;
  if (state.operation)
    state_text = state.operation_label;
  else if (approval)
    state_text = "Trust change requires approval: " + state.approval_reason;
  else if (active.empty())
    state_text = unknown                   ? "Check this server to see which mods are available."
                 : server->pack_id.empty() ? "No content pack advertised"
                                           : "Not installed";
  else if (!server->pack_sha256.empty() && active != server->pack_sha256)
    state_text = "Update available · " + short_hash(server->pack_sha256);
  else
    state_text = "Active revision " + short_hash(active);
  text(renderer, fit_text(state_text, l.card.w - 40, 1), l.card.x + 20, l.card.y + 92, 1,
       approval || !server->last_error.empty() ? p.warning : p.accent);
  line(renderer, l.card.x + 20, l.card.y + 120, l.card.x + l.card.w - 20, l.card.y + 120, p.line);
  const char* labels[] = {"Active revision", "Advertised revision", "Policy"};
  const std::string values[] = {active.empty() ? "Vanilla (no active pack)" : short_hash(active),
                                unknown                       ? "Unknown"
                                : server->pack_sha256.empty() ? "Nothing advertised"
                                                              : short_hash(server->pack_sha256),
                                unknown ? "Unknown"
                                : server->pack_id.empty()
                                    ? "No pack"
                                    : (server->pack_required ? "Required" : "Optional")};
  for (int i = 0; i < 3; ++i) {
    const int y = l.card.y + 132 + i * 22;
    text(renderer, labels[i], l.card.x + 20, y, 1, p.quiet);
    text(renderer, fit_text(values[i], l.card.w - 180, 1), l.card.x + 160, y, 1,
         i == 0 && active.empty() ? p.muted : p.text);
  }
  const auto verified = split_verified_signers(server->pack_signer);
  const auto shown_signers = approval ? state.approval_signers : verified;
  text(renderer, approval ? "Signers in this installation (approval required)" : "Verified signers",
       l.card.x + 20, l.card.y + 196, 1, approval ? p.warning : p.quiet);
  text(renderer, "click for full fingerprints",
       l.card.x + l.card.w - 20 - string_width("click for full fingerprints", 1), l.card.y + 196, 1,
       p.quiet);
  const int signer_top = l.card.y + 216;
  const int signer_bottom = l.content_signers.y + l.content_signers.h;
  if (shown_signers.empty()) {
    text(renderer, "Not verified", l.card.x + 20, signer_top, 1, p.quiet);
  } else {
    const int line_height = 17;
    const int rows = std::max(1, (signer_bottom - signer_top) / line_height);
    const int cols = std::max(1, (static_cast<int>(shown_signers.size()) + rows - 1) / rows);
    const int column_width = std::max(1, (l.card.w - 40) / cols);
    for (std::size_t i = 0; i < shown_signers.size(); ++i) {
      const int col = static_cast<int>(i) / rows;
      const int row = static_cast<int>(i) % rows;
      const std::string prefix = shown_signers[i].substr(0, 20);
      const std::string entry = std::to_string(i + 1) + ". " + prefix;
      text(renderer, fit_text(entry, column_width - 8, 1), l.card.x + 20 + col * column_width,
           signer_top + row * line_height, 1, p.text);
    }
  }
  draw_button(renderer, l.content_key, "Add key", ButtonStyle::Secondary, true,
              hovered == Action::AuthorKey, p);
  draw_button(renderer, l.content_key_clear, "Clear", ButtonStyle::Secondary,
              !server->author_keys.empty(), hovered == Action::ClearAuthorKeys, p);
  std::string key_name = "No trusted author key selected";
  if (!server->author_keys.empty()) {
    key_name = server->author_keys.size() == 1
                   ? std::filesystem::path(server->author_keys.front()).filename().string()
                   : std::to_string(server->author_keys.size()) + " keys: " +
                         std::filesystem::path(server->author_keys.front()).filename().string() +
                         " ...";
  }
  const int key_text_x = l.content_key_clear.x + l.content_key_clear.w + 10;
  text(renderer, fit_text(key_name, l.card.x + l.card.w - 20 - key_text_x, 1), key_text_x,
       l.content_key.y + 5, 1, server->author_keys.empty() ? p.quiet : p.muted);
  draw_button(renderer, l.content_catalog, "Catalog", ButtonStyle::Secondary, true,
              hovered == Action::Catalog, p);
  const auto catalog_name = server->catalog.empty()
                                ? std::string("Catalog not configured")
                                : std::filesystem::path(server->catalog).filename().string();
  text(renderer, fit_text(catalog_name, l.card.w - 150, 1), l.card.x + 130, l.content_catalog.y + 5,
       1, server->catalog.empty() ? p.quiet : p.muted);
  draw_button(renderer, l.content_catalog_key, "Root key", ButtonStyle::Secondary, true,
              hovered == Action::CatalogKey, p);
  const auto catalog_key_name =
      server->catalog_key.empty() ? std::string("Catalog root key not configured")
                                  : std::filesystem::path(server->catalog_key).filename().string();
  text(renderer, fit_text(catalog_key_name, l.card.w - 150, 1), l.card.x + 130,
       l.content_catalog_key.y + 5, 1, server->catalog_key.empty() ? p.quiet : p.muted);
  if (approval) {
    draw_button(renderer, l.content_approve, "Approve change", ButtonStyle::Primary, true,
                hovered == Action::ApproveTrustChange, p);
    draw_button(renderer, l.content_cancel, "Cancel", ButtonStyle::Secondary, true,
                hovered == Action::CancelTrustChange, p);
  } else {
    draw_button(renderer, l.content_check, "Check", ButtonStyle::Secondary, true,
                hovered == Action::Check, p);
    draw_button(renderer, l.content_install, active.empty() ? "Install" : "Update",
                ButtonStyle::Secondary,
                !server->pack_sha256.empty() && active != server->pack_sha256,
                hovered == Action::Install, p);
  }

  round_frame(renderer, l.revisions, p.line, p.panel, 14);
  text(renderer, "Installed revisions", l.revisions.x + 18, l.revisions.y + 18, 2, p.text);
  text(renderer, "Latest first · This server only", l.revisions.x + 18, l.revisions.y + 42, 1,
       p.quiet);
  const std::vector<RevisionInfo> revisions = server_revisions(state, *server);
  if (revisions.empty()) {
    text(renderer, "No verified revisions yet.", l.revisions.x + 18, l.revisions.y + 78, 1,
         p.quiet);
  } else {
    int index = 0;
    for (auto it = revisions.rbegin(); it != revisions.rend() && index < 5; ++it, ++index) {
      const int y = l.revisions.y + 70 + index * 42;
      if (it->active) {
        round_fill(renderer, Rect{l.revisions.x + 12, y - 4, l.revisions.w - 24, 34}, p.selected,
                   5);
        fill(renderer, Rect{l.revisions.x + 12, y + 3, 2, 20}, p.accent);
      }
      text(renderer, short_hash(it->sha256), l.revisions.x + 24, y + 2, 1, p.text);
      text(renderer, it->active ? "active now" : relative_time(it->modified_at), l.revisions.x + 24,
           y + 18, 1, it->active ? p.accent : p.quiet);
    }
  }
  text(renderer,
       fit_text("Local cache clear/deletion resets rollback floors.", l.revisions.w - 36, 1),
       l.revisions.x + 18, l.revisions.y + l.revisions.h - 70, 1, p.quiet);
  draw_button(renderer, l.content_rollback, "Roll back", ButtonStyle::Quiet,
              !active.empty() && revisions.size() > 1, hovered == Action::Rollback, p);
  draw_button(renderer, l.content_remove, "Remove", ButtonStyle::Quiet, !revisions.empty(),
              hovered == Action::RemovePack, p);
}

void draw_settings(SDL_Renderer* renderer, const Layout& l, const UiState& state, Action hovered,
                   const Palette& p) {
  const int x = l.control_x;
  const int right = l.client_input.x;
  const int span = l.content_right - right + 22;
  round_frame(renderer, {x - 22, l.appearance_y - 20, kControlWidth + 44, 376}, p.line, p.panel,
              14);
  round_frame(renderer, {right - 22, l.client_y - 20, span, 220}, p.line, p.panel, 14);
  round_frame(renderer, {right - 22, l.storage_y - 20, span, 138}, p.line, p.panel, 14);
  text(renderer, "Settings", l.content_x, l.title_y, 4, p.text);
  text(renderer, "Changes are saved on this device.", l.content_x, l.title_y + 38, 2, p.muted);

  draw_section_title(renderer, "Appearance", x, l.appearance_y, p);
  text_left(renderer, "Theme", Rect{x, l.theme_y - 36, 340, 32}, 2, p.text);
  draw_theme_card(renderer, l.theme[0], Theme::Default, state.settings.theme == Theme::Default,
                  hovered == Action::ThemeDefault, p);
  draw_theme_card(renderer, l.theme[1], Theme::ShallowBlue,
                  state.settings.theme == Theme::ShallowBlue, hovered == Action::ThemeShallow, p);

  text_left(renderer, "Accent", Rect{x, l.accent_y - 36, 340, kRowHeight}, 2, p.text);
  const std::string accent = effective_accent(state.settings);
  static constexpr const char* kPresets[] = {"#e58a61", "#d9a441", "#88a86a", "#6fc6d8", "#b49ad9"};
  for (int i = 0; i < 5; ++i) {
    const Rect sw = l.swatch[i];
    const int cx = sw.x + sw.w / 2;
    const int cy = sw.y + sw.h / 2;
    if (accent == kPresets[i])
      circle_frame(renderer, cx, cy, 11, p.accent);
    circle_fill(renderer, cx, cy, 8, hex_colour(kPresets[i]));
    if (hovered == static_cast<Action>(static_cast<int>(Action::Accent0) + i))
      circle_frame(renderer, cx, cy, 12, p.line2);
  }
  const bool accent_focused = state.focus == Field::AccentHex;
  draw_text_field(renderer, l.accent_hex, upper_hex(accent_focused ? state.accent_buffer : accent),
                  accent_focused, p);
  if (!state.settings.accent.empty()) {
    const bool reset_hovered = hovered == Action::AccentReset;
    round_frame(renderer, l.accent_reset, reset_hovered ? p.line2 : p.line,
                reset_hovered ? p.panel3 : p.panel, 6);
    text_centred(renderer, "Reset", l.accent_reset, 2, p.muted);
  }

  draw_section_title(renderer, "Client", right, l.client_y, p);
  text(renderer, "Client executable", right, l.client_input.y - 26, 2, p.muted);
  draw_path_field(renderer, l.client_input, l.client_browse,
                  state.focus == Field::ClientPath
                      ? std::string_view(state.settings.client_executable)
                      : std::string_view(display_path(state.settings.client_executable)),
                  state.focus == Field::ClientPath, hovered == Action::ClientBrowse, p);
  text(renderer, "Offline name", right, l.name_input.y - 26, 2, p.muted);
  draw_text_field(renderer, l.name_input, state.settings.offline_name,
                  state.focus == Field::OfflineName, p);

  draw_section_title(renderer, "Storage", right, l.storage_y, p);
  text(renderer, "Server mod folder", right, l.cache_input.y - 26, 2, p.muted);
  draw_path_field(renderer, l.cache_input, l.cache_browse,
                  state.focus == Field::CachePath
                      ? std::string_view(state.settings.cache_path)
                      : std::string_view(display_path(state.settings.cache_path)),
                  state.focus == Field::CachePath, hovered == Action::CacheBrowse, p);
  text(renderer, "Minecraft resources stay in your game installation.", x, l.height - 56, 1,
       p.quiet);
}

void draw_status_footer(SDL_Renderer* renderer, const Layout& l, const UiState& state,
                        const Palette& p) {
  const std::string left =
      state.operation ? state.operation_label : (state.status.empty() ? "" : state.status);
  if (!left.empty()) {
    text(renderer,
         fit_text(left, l.content_right - l.content_x - (state.view == View::Home ? 0 : 260), 1),
         l.content_x, l.height - 28, 1, state.status_error ? p.warning : p.quiet);
  }
  std::string right;
  if (state.view == View::Settings)
    right = display_path(state.settings_path.string());
  else if (state.view != View::Home && selected_server(state.servers))
    right = server_address(*selected_server(state.servers));
  if (!right.empty()) {
    const std::string shown = fit_text(right, 240, 1);
    text(renderer, shown, l.content_right - string_width(shown, 1), l.height - 28, 1, p.quiet);
  }
}

void draw_ui(SDL_Renderer* renderer, const Layout& l, const UiState& state) {
  const Palette p = make_palette(state.settings.theme, effective_accent(state.settings));
  fill(renderer, Rect{0, 0, l.width, l.height}, p.app);
  const WorkLayout work = make_work_layout(state.view, l.width, l.height);
  switch (state.view) {
  case View::Home:
    draw_home(renderer, work, state, state.hovered, p);
    break;
  case View::Content:
    draw_content(renderer, work, state, state.hovered, p);
    break;
  case View::Settings:
    draw_settings(renderer, l, state, state.hovered, p);
    break;
  }
  draw_topbar(renderer, l, state, p);
  draw_status_footer(renderer, l, state, p);
  if (state.activity_open) {
    const Rect a{l.account.x, l.account.y, l.account.w, 106};
    round_frame(renderer, a, p.line2, p.panel, 14);
    text(renderer, "Activity", a.x + 18, a.y + 15, 3, p.text);
    const auto latest = state.operation ? state.operation_label : state.status;
    text(renderer, fit_text(latest.empty() ? "No new notifications" : latest, a.w - 36, 2),
         a.x + 18, a.y + 58, 2, state.status_error ? p.warning : p.muted);
  }
  if (state.profile_open) {
    const auto a = l.account;
    round_frame(renderer, a, p.line2, p.panel, 14);
    const auto& profile = account::current();
    const bool online = profile.valid();
    const bool pending = state.login.has_value();
    text(renderer, pending ? "Microsoft sign-in" : "Player profile", a.x + 17, a.y + 15, 3, p.text);
    const auto& name = online ? profile.name : state.settings.offline_name;
    const auto title =
        pending ? (state.login->code.empty() ? std::string("Getting a code...") : state.login->code)
                : name;
    text(renderer, fit_text(title, 275, 2), a.x + 17, a.y + 45, 2, p.text);
    const auto detail = !state.login_error.empty() ? state.login_error
                        : pending                  ? (state.login->code.empty()
                                                          ? "Contacting Microsoft..."
                                                          : "Enter at " + state.login->verification_uri.substr(8))
                        : online                   ? "Online   /   Minecraft Java Edition"
                                                   : "Offline";
    text(renderer, fit_text(detail, 278, 1), a.x + 17, a.y + 67, 1,
         state.login_error.empty() ? p.muted : p.warning);
    if (pending)
      draw_button(renderer, l.edit_name, "Open Microsoft sign-in", ButtonStyle::Secondary,
                  !state.login->code.empty(), state.hovered == Action::EditName, p);
    else if (online)
      text_left(renderer, "Signed in for this session", l.edit_name, 2, p.muted);
    else if (state.focus == Field::OfflineName)
      draw_text_field(renderer, l.edit_name, state.settings.offline_name, true, p);
    else
      draw_button(renderer, l.edit_name, "Edit offline name", ButtonStyle::Secondary, true,
                  state.hovered == Action::EditName, p);
    draw_button(renderer, l.signin,
                pending  ? "Cancel sign-in"
                : online ? "Sign out"
                         : "Sign in with Microsoft",
                ButtonStyle::Primary, !state.operation && (pending || !state.login_task.valid()),
                state.hovered == Action::SignIn, p);
  }
  if (state.signers_open) {
    const Rect panel{40, 96, l.width - 80, l.height - 136};
    round_frame(renderer, panel, p.line2, p.panel, 14);
    text(renderer, "Full signer fingerprints", panel.x + 20, panel.y + 16, 3, p.text);
    const ServerProfile* server = selected_server(state.servers);
    std::vector<std::string> signers;
    if (server != nullptr)
      signers = approval_pending_for(state, server) ? state.approval_signers
                                                    : split_verified_signers(server->pack_signer);
    if (signers.empty()) {
      text(renderer, "No verified signer identity for this server.", panel.x + 20, panel.y + 58, 1,
           p.quiet);
    } else {
      constexpr int kLinesPerSigner = 3;
      const int line_height = 17;
      const int top = panel.y + 56;
      const int bottom = panel.y + panel.h - 30;
      const int rows_per_column = std::max(1, (bottom - top) / (line_height * kLinesPerSigner));
      const int columns =
          std::max(1, (static_cast<int>(signers.size()) + rows_per_column - 1) / rows_per_column);
      const int column_width = std::max(1, (panel.w - 40) / columns);
      for (std::size_t i = 0; i < signers.size(); ++i) {
        const int column = static_cast<int>(i) / rows_per_column;
        const int row = static_cast<int>(i) % rows_per_column;
        const int x = panel.x + 20 + column * column_width;
        const int y = top + row * line_height * kLinesPerSigner;
        text(renderer, fit_text("Signer " + std::to_string(i + 1), column_width - 10, 1), x, y, 1,
             approval_pending_for(state, server) ? p.warning : p.accent);
        text(renderer, fit_text(signers[i].substr(0, 32), column_width - 10, 1), x, y + line_height,
             1, p.text);
        if (signers[i].size() > 32)
          text(renderer, fit_text(signers[i].substr(32), column_width - 10, 1), x,
               y + line_height * 2, 1, p.text);
      }
    }
    text(renderer, "Click anywhere or press Escape to close", panel.x + 20, panel.y + panel.h - 22,
         1, p.quiet);
  }
}

// Native dialogs call back on an arbitrary thread. Keep the hand-off tiny and
// poll it from the UI thread; no SDL call is made from the callback.
std::mutex g_dialog_mutex;
bool g_dialog_ready = false;
bool g_dialog_error = false;
std::string g_dialog_path;

void SDLCALL dialog_callback(void* /*userdata*/, const char* const* filelist, int /*filter*/) {
  std::lock_guard<std::mutex> lock(g_dialog_mutex);
  g_dialog_ready = true;
  g_dialog_error = filelist == nullptr;
  g_dialog_path = (filelist != nullptr && filelist[0] != nullptr) ? filelist[0] : "";
}

void save(UiState* state) {
  std::string error;
  if (!save_settings(state->settings_path, state->settings, &error)) {
    state->status = std::move(error);
    state->status_error = true;
    return;
  }
  state->status = "Saved";
  state->status_error = false;
}

std::string* focused_text(UiState* state) {
  switch (state->focus) {
  case Field::ClientPath:
    return &state->settings.client_executable;
  case Field::OfflineName:
    return &state->settings.offline_name;
  case Field::CachePath:
    return &state->settings.cache_path;
  case Field::AccentHex:
    return &state->accent_buffer;
  case Field::None:
  default:
    return nullptr;
  }
}

Field next_field(Field field, bool backwards) {
  constexpr Field order[] = {Field::ClientPath, Field::OfflineName, Field::CachePath,
                             Field::AccentHex};
  constexpr int count = 4;
  int index = -1;
  for (int i = 0; i < count; ++i) {
    if (order[i] == field) {
      index = i;
      break;
    }
  }
  if (index < 0)
    return backwards ? Field::AccentHex : Field::ClientPath;
  index = (index + (backwards ? count - 1 : 1)) % count;
  return order[index];
}

bool commit_field(UiState* state, bool keep_focus_on_error = false) {
  if (state->focus == Field::None)
    return true;
  if (state->focus == Field::AccentHex) {
    const std::string normalized = normalize_accent(state->accent_buffer);
    if (state->accent_buffer.empty()) {
      state->settings.accent.clear();
    } else if (normalized.empty()) {
      state->status = "Accent needs six hex digits.";
      state->status_error = true;
      if (keep_focus_on_error)
        return false;
      state->settings.accent = state->accent_backup;
    } else {
      state->settings.accent = normalized;
    }
  } else {
    std::string* value = focused_text(state);
    if (value != nullptr) {
      const std::size_t begin = value->find_first_not_of(" \t\r\n");
      const std::size_t end = value->find_last_not_of(" \t\r\n");
      *value = begin == std::string::npos ? "" : value->substr(begin, end - begin + 1);
    }
    if (state->settings.offline_name.empty())
      state->settings.offline_name = default_settings().offline_name;
    if (state->settings.client_executable.empty())
      state->settings.client_executable = default_settings().client_executable;
    if (state->settings.cache_path.empty())
      state->settings.cache_path = default_settings().cache_path;
  }
  state->focus = Field::None;
  save(state);
  return true;
}

void begin_field(UiState* state, Field field) {
  if (state->focus == field)
    return;
  if (state->focus != Field::None && !commit_field(state))
    return;
  state->focus = field;
  if (field == Field::AccentHex) {
    state->accent_buffer = effective_accent(state->settings);
    state->accent_backup = state->settings.accent;
  }
  state->status.clear();
  state->status_error = false;
}

void cancel_field(UiState* state) {
  if (state->focus == Field::AccentHex)
    state->settings.accent = state->accent_backup;
  state->focus = Field::None;
  state->status.clear();
  state->status_error = false;
}

bool persist_servers(UiState* state) {
  if (state->temporary_server || state->defer_server_persist)
    return true;
  std::string error;
  if (!save_servers(state->servers_path, state->servers, &error)) {
    state->status = std::move(error);
    state->status_error = true;
    return false;
  }
  return true;
}

std::filesystem::path self_executable_path() {
#if defined(_WIN32)
  const char* base = SDL_GetBasePath();
  return base ? std::filesystem::path(base) / "plusmc-launcher.exe" : std::filesystem::path{};
#elif defined(__APPLE__)
  std::uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::vector<char> buffer(size + 1, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) != 0)
    return {};
  std::error_code error;
  const std::filesystem::path path = std::filesystem::weakly_canonical(buffer.data(), error);
  return error ? std::filesystem::path(buffer.data()) : path;
#else
  std::vector<char> buffer(4096, '\0');
  const ssize_t size = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (size <= 0)
    return {};
  return std::filesystem::path(std::string(buffer.data(), static_cast<std::size_t>(size)));
#endif
}

std::string resolve_tool(const UiState& state, std::string_view configured) {
  std::filesystem::path candidate(configured);
#if defined(_WIN32)
  if (!candidate.has_extension())
    candidate += ".exe";
#endif
  std::error_code ignored;
  if (candidate.is_absolute()) {
    return candidate.string();
  }
  if (candidate.has_parent_path()) {
    if (std::filesystem::exists(candidate, ignored))
      return std::filesystem::absolute(candidate).string();
    return candidate.string();
  }
  if (!state.program_path.empty()) {
    const std::filesystem::path sibling = state.program_path.parent_path() / candidate;
    if (std::filesystem::exists(sibling, ignored))
      return sibling.string();
  }
  if (std::filesystem::exists(candidate, ignored))
    return std::filesystem::absolute(candidate).string();
  return candidate.string();
}

std::string core_player_name(const UiState& state) {
  if (account::current().valid())
    return account::current().name;
  std::string name = trim_copy(state.settings.offline_name);
  if (name.empty())
    name = "Alex";
  if (name.size() > 16)
    name.resize(16);
  return name;
}

std::vector<std::string> core_join_command(const UiState& state, const ServerProfile& server) {
  const std::string cache =
      state.settings.cache_path.empty() ? default_cache_path().string() : state.settings.cache_path;
  std::vector<std::string> command = {resolve_tool(state, "plusmc-launch"),
                                      "--host",
                                      server.host,
                                      "--port",
                                      std::to_string(server.port),
                                      "--name",
                                      core_player_name(state),
                                      "--cache",
                                      cache,
                                      "--json"};
  if (!server.catalog.empty())
    command.insert(command.end(), {"--catalog", server.catalog});
  if (!server.catalog_key.empty())
    command.insert(command.end(), {"--catalog-key", server.catalog_key});
  return command;
}

struct CommandResult {
  int exit_code = -1;
  std::string output;
};

SDL_Process* start_command(const std::vector<std::string>& command, int profiles = 0) {
  const auto record = profiles ? account::current().record() : std::string{};
  if (profiles && record.empty())
    return nullptr;
  std::vector<const char*> args;
  for (const auto& arg : command)
    args.push_back(arg.c_str());
  if (profiles)
    args.push_back("--online-stdin");
  args.push_back(nullptr);
  const SDL_PropertiesID properties = SDL_CreateProperties();
  SDL_SetPointerProperty(properties, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, args.data());
  if (profiles)
    SDL_SetNumberProperty(properties, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_APP);
  SDL_SetNumberProperty(properties, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
  SDL_SetBooleanProperty(properties, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
  SDL_Process* process = SDL_CreateProcessWithProperties(properties);
  SDL_DestroyProperties(properties);
  if (process && profiles) {
    // The engine reads one record. On Join its child inherits the remaining record.
    auto* input = SDL_GetProcessInput(process);
    const auto data = profiles == 2 ? record + record : record;
    size_t sent = 0;
    const auto deadline = SDL_GetTicks() + 1000;
    while (input && sent < data.size() && SDL_GetTicks() < deadline) {
      auto n = SDL_WriteIO(input, data.data() + sent, data.size() - sent);
      if (!n && SDL_GetIOStatus(input) != SDL_IO_STATUS_NOT_READY)
        break;
      if (!n)
        SDL_Delay(1);
      sent += n;
    }
    if (input)
      SDL_CloseIO(input);
    if (sent != data.size()) {
      SDL_KillProcess(process, true);
      SDL_DestroyProcess(process);
      SDL_SetError("Could not deliver the online profile.");
      return nullptr;
    }
  }
  return process;
}

// Drain the nonblocking pipe before collecting the exit status. Bound the work
// per frame even when a running client produces a continuous stream of logs.
bool drain_output(Operation& operation) {
  auto* output = SDL_GetProcessOutput(operation.process);
  char buffer[4096];
  for (int i = 0; output && i < 32; ++i) {
    const auto bytes = SDL_ReadIO(output, buffer, sizeof(buffer));
    if (bytes == 0)
      return SDL_GetIOStatus(output) != SDL_IO_STATUS_NOT_READY;
    operation.output.append(buffer, bytes);
    if (operation.output.size() > 512 * 1024)
      operation.output.erase(0, operation.output.size() - 256 * 1024);
  }
  return !output;
}

std::optional<pj::J> parse_report(const std::string& output) {
  std::optional<pj::J> report;
  std::istringstream input(output);
  std::string line;
  while (std::getline(input, line)) {
    const std::string trimmed = trim_copy(line);
    if (trimmed.size() < 2 || trimmed.front() != '{' || trimmed.back() != '}')
      continue;
    try {
      report = pj::J::parse(trimmed);
    } catch (const std::exception&) {
    }
  }
  return report;
}

std::string report_string(const pj::J& report, const char* key) {
  const pj::J* value = report.find(key);
  return value != nullptr && value->is_string() ? value->as_string() : std::string{};
}

std::vector<std::string> report_verified_signer_list(const pj::J& report) {
  std::vector<std::string> signers;
  const auto add = [&](const std::string& signer) {
    if (verified_signer_hash(signer) &&
        std::find(signers.begin(), signers.end(), signer) == signers.end())
      signers.push_back(signer);
  };
  if (const pj::J* list = report.find("signers"); list != nullptr && list->is_array()) {
    for (const pj::J& item : list->array_items())
      add(report_string(item, "signer"));
  }
  if (signers.empty())
    add(report_string(report, "signer"));
  return signers;
}

std::string report_verified_signers(const pj::J& report) {
  return join_verified_signers(report_verified_signer_list(report));
}

bool report_bool(const pj::J& report, const char* key) {
  const pj::J* value = report.find(key);
  return value != nullptr && value->is_bool() && value->as_bool();
}

std::string report_error(const CommandResult& result, const std::optional<pj::J>& report) {
  if (report) {
    for (const char* key : {"error", "reason", "note"}) {
      const std::string text = report_string(*report, key);
      if (!text.empty())
        return text;
    }
    if (report_bool(*report, "disconnected"))
      return "the server disconnected the probe";
  }
  std::istringstream input(result.output);
  std::string line;
  while (std::getline(input, line)) {
    const std::string trimmed = trim_copy(line);
    if (!trimmed.empty())
      return fit_text(trimmed, 220, 1);
  }
  return result.exit_code == 127
             ? "the launcher engine was not found"
             : "the launcher engine reported exit code " + std::to_string(result.exit_code);
}

void start_operation(UiState* state, OperationKind kind, ServerProfile* server,
                     bool vanilla = false, bool approve_trust_change = false) {
  if (state->operation) {
    state->status = "Wait for the current operation to finish.";
    state->status_error = false;
    return;
  }
  const bool online = account::current().valid();
  const bool launches_client = kind == OperationKind::Client || kind == OperationKind::Play;
  if (state->login || (!account::current().token.empty() && !online)) {
    state->status = "Finish signing in or switch to offline play first.";
    state->status_error = true;
    return;
  }
  if (online) {
    // Never send session data to an arbitrary executable chosen in Settings or found on PATH.
    const auto bundled = [&](const std::string& executable, const std::string& expected) {
      const std::filesystem::path path(resolve_tool(*state, expected));
      std::error_code ec;
      return !state->program_path.empty() && path.is_absolute() &&
             path.parent_path() == state->program_path.parent_path() &&
             std::filesystem::is_regular_file(path, ec) && !std::filesystem::is_symlink(path, ec) &&
             !ec && resolve_tool(*state, executable) == path.string();
    };
    if ((launches_client && !bundled(state->settings.client_executable, "plusmc-client")) ||
        (kind != OperationKind::Client && !bundled("plusmc-launch", "plusmc-launch"))) {
      state->status = "Online play requires the bundled PlusMC client and launcher engine.";
      state->status_error = true;
      return;
    }
  }
  if (kind == OperationKind::Client) {
    auto operation = std::make_unique<Operation>();
    operation->kind = kind;
    std::vector<std::string> args{resolve_tool(*state, state->settings.client_executable),
                                  "--window", "--launcher-menu", "--name",
                                  core_player_name(*state)};
    if (!state->settings_path.empty())
      args.insert(args.end(), {"--launcher-settings", state->settings_path.string()});
    operation->process = start_command(args, online ? 1 : 0);
    if (!operation->process) {
      state->status = "Cannot open the client. Check its path in Settings.";
      state->status_error = true;
      return;
    }
    state->operation = std::move(operation);
    if (state->window)
      SDL_HideWindow(state->window);
    state->operation_label = "Client running";
    state->status.clear();
    state->status_error = false;
    return;
  }
  if (server == nullptr) {
    state->status = "Add or select a server first.";
    state->status_error = true;
    return;
  }
  if (approval_pending_for(*state, server)) {
    state->approval_pending = false;
    state->approval_server.clear();
    state->approval_reason.clear();
  }
  // Only an explicit Join may continue after checking a vanilla server.
  const bool joining = kind == OperationKind::Play;
  const auto active = active_revision(server_profile_path(state->settings.cache_path, *server));
  if (kind == OperationKind::Play && !vanilla) {
    vanilla = server->last_status == "no-content";
    if (!vanilla && (active.empty() || active != server->pack_sha256)) {
      state->view = View::Content;
      kind = OperationKind::Probe;
    }
  }
  if (kind == OperationKind::Install &&
      (server->pack_sha256.empty() || (state->view == View::Home && active == server->pack_sha256)))
    kind = OperationKind::Probe;
  if ((kind == OperationKind::Install || (kind == OperationKind::Play && !vanilla)) &&
      server->author_keys.empty()) {
    state->view = View::Content;
    state->status = "Choose a trusted author public key for this server first.";
    state->status_error = true;
    return;
  }
  auto command = core_join_command(*state, *server);
  if (kind != OperationKind::Probe && !vanilla) {
    for (const std::string& key : server->author_keys)
      command.insert(command.end(), {"--key", key});
  }
  std::string label;
  switch (kind) {
  case OperationKind::Client:
    return; // Launched without a server above.
  case OperationKind::Probe:
    command.insert(command.end(), {"--inspect", "--timeout", "5000"});
    label = "Checking " + server->name + "...";
    break;
  case OperationKind::Install:
    command.insert(command.end(), {"--accept", "--expect-revision", server->pack_sha256});
    if (approve_trust_change)
      command.push_back("--approve-trust-change");
    label = "Installing content for " + server->name + "...";
    break;
  case OperationKind::Play: {
    const std::string client = resolve_tool(*state, state->settings.client_executable);
    if (vanilla)
      command.push_back("--vanilla");
    else {
      command.insert(command.end(), {"--accept", "--expect-revision", server->pack_sha256});
      if (approve_trust_change)
        command.push_back("--approve-trust-change");
    }
    command.insert(command.end(),
                   {"--launch", client, "--launch-arg", "--window", "--launch-arg", "--world",
                    "--launch-arg", "--name", "--launch-arg", core_player_name(*state)});
    label = "Playing " + server->name + "...";
    break;
  }
  case OperationKind::Rollback:
    command.push_back("--rollback");
    label = "Rolling back " + server->name + "...";
    break;
  case OperationKind::RemovePack:
    command.push_back("--remove");
    label = "Removing the active revision...";
    break;
  }

  auto operation = std::make_unique<Operation>();
  const bool connects =
      kind == OperationKind::Probe || kind == OperationKind::Install || kind == OperationKind::Play;
  operation->process =
      start_command(command, online && connects ? (kind == OperationKind::Play ? 2 : 1) : 0);
  if (!operation->process) {
    state->status = std::string("Cannot start the launcher engine. ") + SDL_GetError();
    state->status_error = true;
    return;
  }
  operation->kind = kind;
  operation->server_key = server_key(*server);
  operation->join_if_vanilla = joining && kind == OperationKind::Probe;
  state->operation = std::move(operation);
  state->operation_label = label;
  state->status.clear();
  state->status_error = false;
}

void poll_operation(UiState* state) {
  if (!state->operation)
    return;
  Operation& operation = *state->operation;
  int exit_code = -1;
  if (!drain_output(operation) || !SDL_WaitProcess(operation.process, false, &exit_code))
    return;
  const OperationKind kind = operation.kind;
  const std::string key = operation.server_key;
  const bool join_if_vanilla = operation.join_if_vanilla;
  CommandResult result{exit_code, std::move(operation.output)};
  state->operation.reset();
  state->operation_label.clear();
  if (kind == OperationKind::Client) {
    if (result.output.find("plusmc-client: signed out") != std::string::npos)
      account::current() = {};
    state->raise_window = true;
    state->status_error = exit_code != 0;
    state->status.clear();
    if (state->status_error) {
      state->status = result.output.find("--prepare-assets") != std::string::npos
                          ? "Minecraft resources unavailable. Check your installation and run "
                            "plusmc-client --prepare-assets."
                          : "Could not open the client. " + trim_copy(result.output);
    } else if (!state->settings_path.empty()) {
      std::string error;
      Settings preferences;
      if (load_settings(state->settings_path, &preferences, &error))
        state->settings = std::move(preferences);
      ServerStore updated;
      if (load_servers(state->servers_path, &updated, &error))
        state->servers = std::move(updated);
      else {
        state->status = error;
        state->status_error = true;
      }
    }
    return;
  }
  const std::optional<pj::J> report = parse_report(result.output);
  ServerProfile* server = find_server(state->servers, key);
  if (server == nullptr) {
    state->status = "The server was removed before the operation finished.";
    state->status_error = true;
    return;
  }

  if (kind == OperationKind::Probe) {
    if (report && report_bool(*report, "ok") && report_bool(*report, "offered")) {
      server->last_status = "online";
      server->last_error.clear();
      server->last_event = "The server advertised content. Verify it during installation.";
      const pj::J* packs = report->find("packs");
      if (packs != nullptr && packs->is_array() && !packs->array_items().empty()) {
        const pj::J& pack = packs->array_items().front();
        server->pack_id = report_string(pack, "id");
        server->pack_version = report_string(pack, "version");
        server->pack_sha256 = report_string(*report, "revision");
        if (packs->array_items().size() > 1)
          server->pack_version += " + " + std::to_string(packs->array_items().size() - 1) + " more";
      }
      server->pack_required = report_bool(*report, "required");
      server->pack_signer.clear();
      state->approval_pending = false;
      state->approval_server.clear();
      state->approval_reason.clear();
      state->approval_signers.clear();
      state->status =
          server->pack_id.empty() ? "Content check completed." : "Content pack is available.";
      state->status_error = false;
    } else if (report && report_bool(*report, "ok") && !report_bool(*report, "offered")) {
      server->last_status = "no-content";
      server->last_error.clear();
      server->last_event = "Content check: this server is vanilla.";
      server->pack_id.clear();
      server->pack_version.clear();
      server->pack_sha256.clear();
      server->pack_required = false;
      state->status = "This server publishes no content pack.";
      state->status_error = false;
    } else {
      server->last_status = "offline";
      server->last_error = report_error(result, report);
      server->last_event = "Content check failed.";
      state->status = server->last_error;
      state->status_error = true;
    }
  } else if (kind == OperationKind::Install) {
    if (report && report_bool(*report, "ok") && report_bool(*report, "offered")) {
      server->last_status = "online";
      server->last_error.clear();
      server->last_event = "Installed and verified a content revision.";
      if (!report_string(*report, "id").empty())
        server->pack_id = report_string(*report, "id");
      if (!report_string(*report, "version").empty())
        server->pack_version = report_string(*report, "version");
      server->pack_required = report_bool(*report, "required");
      const auto* count = report->find("packs");
      if (count && count->is_number() && count->as_int() > 1)
        server->pack_version += " + " + std::to_string(count->as_int() - 1) + " more";
      if (!report_string(*report, "active").empty())
        server->pack_sha256 = report_string(*report, "active");
      server->pack_signer = report_verified_signers(*report);
      state->approval_pending = false;
      state->approval_server.clear();
      state->approval_reason.clear();
      state->approval_signers.clear();
      state->status = "Content installed and activated.";
      state->status_error = false;
    } else if (report && report_bool(*report, "ok")) {
      server->last_status = "no-content";
      server->last_error.clear();
      server->last_event = "No content pack was advertised.";
      server->pack_id.clear();
      server->pack_version.clear();
      server->pack_sha256.clear();
      server->pack_required = false;
      state->status = "This server publishes no content pack.";
      state->status_error = false;
    } else {
      server->last_error = report_error(result, report);
      server->last_event = "Content install failed.";
      const std::string error_code = report ? report_string(*report, "error_code") : std::string();
      if (error_code == "identity_change_required") {
        state->approval_pending = true;
        state->approval_kind = OperationKind::Install;
        state->approval_server = key;
        state->approval_reason = server->last_error;
        state->approval_signers =
            report ? report_verified_signer_list(*report) : std::vector<std::string>{};
        state->view = View::Content;
        state->status = "Trust change requires approval: " + server->last_error;
      } else {
        state->approval_signers.clear();
        state->status = server->last_error;
      }
      state->status_error = true;
    }
  } else if (kind == OperationKind::Play) {
    const bool launched = report && report_bool(*report, "launched");
    if (launched) {
      const int client_exit =
          report->find("exit_code") != nullptr && report->find("exit_code")->is_number()
              ? static_cast<int>(report->find("exit_code")->as_int())
              : exit_code;
      server->last_status = server->pack_sha256.empty() ? "no-content" : "online";
      if (client_exit == 0) {
        server->last_error.clear();
        server->last_played_at = static_cast<std::int64_t>(std::time(nullptr));
        server->last_event = "Client session ended cleanly.";
        const std::string signer = report ? report_verified_signers(*report) : std::string();
        if (!signer.empty())
          server->pack_signer = signer;
        state->approval_pending = false;
        state->approval_server.clear();
        state->approval_reason.clear();
        state->approval_signers.clear();
        state->status = "Client closed cleanly.";
      } else {
        server->last_error = "Client exited with code " + std::to_string(client_exit) + ".";
        std::istringstream logs(result.output);
        std::string line;
        while (std::getline(logs, line)) {
          if (line.rfind("plusmc-client: ", 0) == 0)
            server->last_error = trim_copy(line.substr(15, 220));
        }
        server->last_event = "Client session failed.";
        state->status = server->last_error;
      }
      state->status_error = client_exit != 0;
    } else {
      server->last_error = report_error(result, report);
      server->last_event = "Launch failed.";
      const std::string error_code = report ? report_string(*report, "error_code") : std::string();
      if (error_code == "identity_change_required") {
        state->approval_pending = true;
        state->approval_kind = OperationKind::Play;
        state->approval_server = key;
        state->approval_reason = server->last_error;
        state->approval_signers =
            report ? report_verified_signer_list(*report) : std::vector<std::string>{};
        state->view = View::Content;
        state->status = "Trust change requires approval: " + server->last_error;
      } else {
        state->approval_signers.clear();
        state->status = server->last_error;
      }
      state->status_error = true;
    }
  } else if (kind == OperationKind::Rollback) {
    if (report && report_bool(*report, "ok")) {
      server->last_event = "Rolled back to the previous active revision.";
      server->last_error.clear();
      const std::string signer = report_verified_signers(*report);
      if (!signer.empty())
        server->pack_signer = signer;
      state->approval_pending = false;
      state->approval_server.clear();
      state->approval_reason.clear();
      state->approval_signers.clear();
      state->status = "Rolled back the active revision.";
      state->status_error = false;
    } else {
      server->last_error = report_error(result, report);
      state->status = server->last_error;
      state->status_error = true;
    }
  } else if (kind == OperationKind::RemovePack) {
    if (report && report_bool(*report, "ok")) {
      server->last_event = "Removed the active content revision.";
      server->last_error.clear();
      const std::string signer = report_verified_signers(*report);
      if (report_string(*report, "active").empty())
        server->pack_signer.clear();
      else if (!signer.empty())
        server->pack_signer = signer;
      state->approval_pending = false;
      state->approval_server.clear();
      state->approval_reason.clear();
      state->approval_signers.clear();
      state->status = "The active revision was removed.";
      state->status_error = false;
    } else {
      server->last_error = report_error(result, report);
      state->status = server->last_error;
      state->status_error = true;
    }
  }
  persist_servers(state);
  if (join_if_vanilla && server->last_status == "no-content" && state->view == View::Content &&
      state->servers.selected == key && !state->status_error)
    start_operation(state, OperationKind::Play, server, true);
}

void navigate(UiState* state, View view) {
  if (state->focus != Field::None && !commit_field(state))
    return;
  state->view = view;
  state->status.clear();
  state->status_error = false;
}

void open_dialog(UiState* state, SDL_Window* window, DialogTarget target) {
  if (state->dialog != DialogTarget::None)
    return;
  if (!commit_field(state))
    return;
  if (window == nullptr) {
    state->status = "Native file pickers need a window.";
    state->status_error = true;
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_dialog_mutex);
    g_dialog_ready = false;
    g_dialog_error = false;
    g_dialog_path.clear();
  }
  const ServerProfile* server = selected_server(state->servers);
  if ((target == DialogTarget::AuthorKey || target == DialogTarget::Catalog ||
       target == DialogTarget::CatalogKey) &&
      !server)
    return;
  state->dialog = target;
  state->dialog_server = server ? server_key(*server) : std::string{};
  state->status = target == DialogTarget::AuthorKey    ? "Choose a trusted author public key..."
                  : target == DialogTarget::Catalog    ? "Choose a signed catalog file..."
                  : target == DialogTarget::CatalogKey ? "Choose a catalog root public key..."
                  : target == DialogTarget::Client     ? "Choose a client executable..."
                                                       : "Choose a cache folder...";
  state->status_error = false;
  const std::string initial =
      target == DialogTarget::AuthorKey
          ? (server->author_keys.empty() ? std::string() : server->author_keys.front())
      : target == DialogTarget::Catalog    ? server->catalog
      : target == DialogTarget::CatalogKey ? server->catalog_key
      : target == DialogTarget::Client     ? state->settings.client_executable
                                           : state->settings.cache_path;
  if (target != DialogTarget::Cache) {
    SDL_ShowOpenFileDialog(dialog_callback, nullptr, window, nullptr, 0,
                           initial.empty() ? nullptr : initial.c_str(), false);
  } else {
    SDL_ShowOpenFolderDialog(dialog_callback, nullptr, window,
                             initial.empty() ? nullptr : initial.c_str(), false);
  }
}

void receive_dialog(UiState* state) {
  if (state->dialog == DialogTarget::None)
    return;
  std::string path;
  bool error = false;
  {
    std::lock_guard<std::mutex> lock(g_dialog_mutex);
    if (!g_dialog_ready)
      return;
    path = g_dialog_path;
    error = g_dialog_error;
    g_dialog_ready = false;
    g_dialog_path.clear();
  }
  const DialogTarget target = state->dialog;
  state->dialog = DialogTarget::None;
  if (error) {
    state->status = "The native file picker could not open.";
    state->status_error = true;
    return;
  }
  if (path.empty()) {
    state->status.clear();
    state->status_error = false;
    return;
  }
  if (target == DialogTarget::AuthorKey || target == DialogTarget::Catalog ||
      target == DialogTarget::CatalogKey) {
    if (auto* server = find_server(state->servers, state->dialog_server)) {
      if (target == DialogTarget::AuthorKey) {
        if (!add_author_key(server, path)) {
          state->status = "That public key is already trusted for " + server->name + ".";
          state->status_error = true;
        } else if (persist_servers(state)) {
          state->status = "Saved the public key for " + server->name + ".";
          state->status_error = false;
        }
        return;
      }
      if (target == DialogTarget::Catalog)
        server->catalog = path;
      else
        server->catalog_key = path;
      if (persist_servers(state)) {
        state->status = target == DialogTarget::Catalog
                            ? "Saved the signed catalog for " + server->name + "."
                            : "Saved the catalog root key for " + server->name + ".";
        state->status_error = false;
      }
    }
    return;
  }
  if (target == DialogTarget::Client)
    state->settings.client_executable = path;
  else
    state->settings.cache_path = path;
  save(state);
}

bool poll_login(UiState* state) {
  auto& profile = account::current();
  if (!profile.token.empty() && !profile.valid()) {
    profile = {};
    state->login_error = "Session expired. Sign in again.";
    state->activity_open = false;
    state->profile_open = true;
    return true;
  }
  if (state->login_task.valid()) {
    if (state->login_task.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      return false;
    auto result = state->login_task.get();
    if (!state->login)
      return true; // Cancelled while the request was running.
    if (!result.error.empty() || result.profile.valid()) {
      state->login_error = result.error;
      profile = std::move(result.profile);
      state->login.reset();
    } else {
      const bool first = state->login->code.empty();
      state->next_poll = SDL_GetTicks() + 1000ULL * result.interval;
      state->login = std::move(result);
      if (first)
        SDL_OpenURL(state->login->verification_uri.c_str());
    }
    return true;
  }
  if (state->login && !state->login->device.empty() &&
      state->login->deadline <= std::time(nullptr)) {
    state->cancel_login();
    state->login_error = "Code expired. Sign in again.";
    return true;
  }
  if (state->login && SDL_GetTicks() >= state->next_poll) {
    state->login_task = std::async(std::launch::async, [login = *state->login]() mutable {
      login.step();
      return login;
    });
  }
  return false;
}

void handle_action(UiState* state, Action action, SDL_Window* window) {
  if (action == Action::None) {
    if (state->focus != Field::None)
      commit_field(state);
    return;
  }
  if (action == Action::Activity) {
    if (commit_field(state))
      state->activity_open = !state->activity_open;
    return;
  }
  if (action == Action::Profile) {
    if (commit_field(state))
      state->profile_open = !state->profile_open;
    return;
  }
  if (action == Action::SignIn) {
    if (state->operation || !commit_field(state))
      return;
    state->login_error.clear();
    if (state->login) {
      state->cancel_login();
    } else if (account::current().valid()) {
      account::current() = {};
    } else if (!state->login_task.valid()) {
      auto id = account::application_id();
      if (id.empty())
        id = state->settings.microsoft_client_id;
      if (id.empty()) {
        state->login_error = "Online sign-in isn't set up in this build.";
        state->status_error = true;
        state->status = "Set PLUSMC_MICROSOFT_CLIENT_ID to the registered PlusMC app ID, then "
                        "reopen the launcher.";
        return;
      }
      state->status.clear();
      state->status_error = false;
      state->login.emplace();
      state->login->client = id;
      state->next_poll = 0;
    }
    return;
  }
  if (action == Action::EditName) {
    if (state->login) {
      if (!state->login->code.empty())
        SDL_OpenURL(state->login->verification_uri.c_str());
      return;
    }
    if (account::current().valid())
      return;
    state->login_error.clear();
    if (state->focus == Field::OfflineName)
      commit_field(state);
    else
      begin_field(state, Field::OfflineName);
    return;
  }
  if (action == Action::NavHome) {
    navigate(state, View::Home);
    return;
  }
  if (action == Action::NavContent) {
    navigate(state, View::Content);
    return;
  }
  if (action == Action::NavSettings) {
    navigate(state, View::Settings);
    return;
  }
  if (action == Action::InspectSigners) {
    state->signers_open = true;
    return;
  }
  if (action == Action::AuthorKey) {
    open_dialog(state, window, DialogTarget::AuthorKey);
    return;
  }
  if (action == Action::ClearAuthorKeys) {
    auto* server = selected_server(state->servers);
    if (!server || server->author_keys.empty())
      return;
    server->author_keys.clear();
    if (persist_servers(state)) {
      state->status = "Removed all trusted author keys for " + server->name + ".";
      state->status_error = false;
    }
    return;
  }
  if (action == Action::Catalog) {
    open_dialog(state, window, DialogTarget::Catalog);
    return;
  }
  if (action == Action::CatalogKey) {
    open_dialog(state, window, DialogTarget::CatalogKey);
    return;
  }
  if (action == Action::ApproveTrustChange) {
    auto* server = selected_server(state->servers);
    if (!server || !approval_pending_for(*state, server) || state->operation)
      return;
    const OperationKind kind = state->approval_kind;
    state->approval_pending = false;
    state->approval_server.clear();
    state->approval_reason.clear();
    state->approval_signers.clear();
    start_operation(state, kind, server, false, true);
    return;
  }
  if (action == Action::CancelTrustChange) {
    state->approval_pending = false;
    state->approval_server.clear();
    state->approval_reason.clear();
    state->approval_signers.clear();
    state->status = "Trust change cancelled.";
    state->status_error = false;
    return;
  }
  if (action == Action::LaunchClient) {
    start_operation(state, OperationKind::Client, nullptr);
    return;
  }
  if (action == Action::Check) {
    start_operation(state, OperationKind::Probe, selected_server(state->servers));
    return;
  }
  if (action == Action::Install) {
    start_operation(state, OperationKind::Install, selected_server(state->servers));
    return;
  }
  if (action == Action::Rollback || action == Action::RemovePack) {
    auto* server = selected_server(state->servers);
    if (!server)
      return;
    const auto revisions = server_revisions(*state, *server);
    if (revisions.empty())
      return;
    if (action == Action::Rollback &&
        (revisions.size() < 2 ||
         std::none_of(revisions.begin(), revisions.end(), [](const auto& r) { return r.active; })))
      return;
    start_operation(
        state, action == Action::Rollback ? OperationKind::Rollback : OperationKind::RemovePack,
        server);
    return;
  }
  if (action == Action::ThemeDefault || action == Action::ThemeShallow) {
    if (!commit_field(state))
      return;
    state->settings.theme = action == Action::ThemeShallow ? Theme::ShallowBlue : Theme::Default;
    save(state);
    return;
  }
  if (state->view != View::Settings)
    return;
  int accent_index = 0;
  if (accent_action(action, &accent_index)) {
    static constexpr const char* presets[] = {"#e58a61", "#d9a441", "#88a86a", "#6fc6d8",
                                              "#b49ad9"};
    if (!commit_field(state))
      return;
    state->settings.accent = presets[accent_index];
    save(state);
    return;
  }
  if (action == Action::AccentReset) {
    if (state->settings.accent.empty())
      return;
    if (!commit_field(state))
      return;
    state->settings.accent.clear();
    save(state);
    return;
  }
  switch (action) {
  case Action::ClientPath:
    begin_field(state, Field::ClientPath);
    break;
  case Action::OfflineName:
    begin_field(state, Field::OfflineName);
    break;
  case Action::CachePath:
    begin_field(state, Field::CachePath);
    break;
  case Action::AccentHex:
    begin_field(state, Field::AccentHex);
    break;
  case Action::ClientBrowse:
    open_dialog(state, window, DialogTarget::Client);
    break;
  case Action::CacheBrowse:
    open_dialog(state, window, DialogTarget::Cache);
    break;
  default:
    break;
  }
}

void handle_text_input(UiState* state, std::string_view input) {
  if (state->focus == Field::None)
    return;
  if (state->focus == Field::AccentHex) {
    for (const char ch : input) {
      if (state->accent_buffer.size() >= 7)
        break;
      if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F') ||
          (ch == '#' && state->accent_buffer.empty())) {
        state->accent_buffer.push_back(ch);
      }
    }
    if (state->accent_buffer.empty()) {
      state->settings.accent.clear();
      save(state);
      return;
    }
    const std::string normalized = normalize_accent(state->accent_buffer);
    if (!normalized.empty()) {
      state->settings.accent = normalized;
      save(state);
    } else {
      state->status = "Accent needs six hex digits.";
      state->status_error = true;
    }
    return;
  }
  std::string* value = focused_text(state);
  if (value != nullptr) {
    if (state->focus == Field::OfflineName && value->size() + input.size() > 16)
      return;
    value->append(input);
    save(state);
  }
}

void handle_backspace(UiState* state) {
  if (state->focus == Field::None)
    return;
  std::string* value = focused_text(state);
  if (value == nullptr || value->empty())
    return;
  value->pop_back();
  if (state->focus != Field::AccentHex) {
    save(state);
    return;
  }
  if (state->accent_buffer.empty()) {
    state->settings.accent.clear();
    save(state);
    return;
  }
  const std::string normalized = normalize_accent(state->accent_buffer);
  if (!normalized.empty()) {
    state->settings.accent = normalized;
    save(state);
  } else {
    state->status = "Accent needs six hex digits.";
    state->status_error = true;
  }
}

void handle_key(UiState* state, const SDL_KeyboardEvent& key) {
  if (state->signers_open) {
    if (key.key == SDLK_ESCAPE || key.key == SDLK_RETURN || key.key == SDLK_KP_ENTER)
      state->signers_open = false;
    return;
  }
  if (state->activity_open) {
    if (key.key == SDLK_ESCAPE || key.key == SDLK_RETURN)
      state->activity_open = false;
    return;
  }
  if (state->profile_open) {
    if (key.key == SDLK_ESCAPE || key.key == SDLK_RETURN || key.key == SDLK_KP_ENTER) {
      commit_field(state);
      if (key.key == SDLK_ESCAPE)
        state->cancel_login();
      state->profile_open = state->login.has_value();
    } else if (key.key == SDLK_BACKSPACE)
      handle_backspace(state);
    return;
  }
  switch (key.key) {
  case SDLK_ESCAPE:
    if (state->focus != Field::None)
      cancel_field(state);
    else if (state->view != View::Home)
      navigate(state, View::Home);
    else
      state->quit = true;
    break;
  case SDLK_RETURN:
  case SDLK_KP_ENTER:
    if (state->focus != Field::None)
      commit_field(state, true);
    else if (state->view == View::Home && !key.repeat)
      handle_action(state, Action::LaunchClient, nullptr);
    break;
  case SDLK_TAB:
    if (state->view == View::Settings) {
      if (state->focus != Field::None) {
        const Field current = state->focus;
        const bool backwards = (key.mod & SDL_KMOD_SHIFT) != 0;
        if (commit_field(state))
          begin_field(state, next_field(current, backwards));
      } else {
        begin_field(state, Field::ClientPath);
      }
    }
    break;
  case SDLK_BACKSPACE:
    handle_backspace(state);
    break;
  default:
    break;
  }
}

void handle_mouse_motion(UiState* state, int width, int height, float x, float y) {
  state->hovered = Action::None;
  if (state->activity_open)
    return;
  if (state->profile_open) {
    const auto layout = make_layout(width, height);
    if (layout.signin.contains(x, y))
      state->hovered = Action::SignIn;
    if (layout.edit_name.contains(x, y))
      state->hovered = Action::EditName;
    return;
  }
  const Action nav = nav_at(make_layout(width, height), x, y);
  if (nav != Action::None) {
    state->hovered = nav;
    return;
  }
  if (state->view == View::Settings) {
    const Layout layout = make_layout(width, height);
    state->hovered = hit_test(layout, x, y);
    return;
  }
  WorkLayout work = make_work_layout(state->view, width, height);
  state->hovered = work_hit(work, state->view, x, y,
                            state->view == View::Content &&
                                approval_pending_for(*state, selected_server(state->servers)));
}

void handle_mouse_down(UiState* state, int width, int height, float x, float y) {
  if (state->signers_open) {
    state->signers_open = false;
    return;
  }
  if (state->activity_open) {
    state->activity_open = false;
    return;
  }
  if (state->profile_open) {
    const auto layout = make_layout(width, height);
    if (layout.signin.contains(x, y))
      handle_action(state, Action::SignIn, nullptr);
    else if (layout.edit_name.contains(x, y))
      handle_action(state, Action::EditName, nullptr);
    else if (!state->login) {
      commit_field(state);
      state->profile_open = false;
    }
    return;
  }
  const Action nav = nav_at(make_layout(width, height), x, y);
  if (nav != Action::None) {
    handle_action(state, nav, nullptr);
    return;
  }
  if (state->view == View::Settings) {
    const Layout layout = make_layout(width, height);
    handle_action(state, hit_test(layout, x, y), state->window);
    return;
  }
  WorkLayout work = make_work_layout(state->view, width, height);
  if (state->view == View::Content && !selected_server(state->servers))
    return;
  const Action action = work_hit(work, state->view, x, y,
                                 state->view == View::Content &&
                                     approval_pending_for(*state, selected_server(state->servers)));
  if (action == Action::Install) {
    const auto* server = selected_server(state->servers);
    if (!server || server->pack_sha256.empty() ||
        server->pack_sha256 ==
            active_revision(server_profile_path(state->settings.cache_path, *server)))
      return;
  }
  handle_action(state, action, state->window);
}

bool write_ppm(SDL_Surface* surface, const std::string& path, std::string* error) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    *error = "cannot write " + path;
    return false;
  }
  out << "P6\n" << surface->w << " " << surface->h << "\n255\n";
  for (int y = 0; y < surface->h; ++y) {
    for (int x = 0; x < surface->w; ++x) {
      std::uint8_t r = 0, g = 0, b = 0, a = 0;
      if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, &a)) {
        *error = std::string("cannot read pixel: ") + SDL_GetError();
        return false;
      }
      const char rgb[3] = {static_cast<char>(r), static_cast<char>(g), static_cast<char>(b)};
      out.write(rgb, 3);
    }
  }
  if (!out) {
    *error = "write failed for " + path;
    return false;
  }
  return true;
}

} // namespace

struct ServerSession::Impl {
  UiState engine;
  ServerStore saved;
  ServerStore refresh_snapshot;
  bool loaded = false;
  bool offer = false;
  bool joining = false;
  size_t next = 0;
  bool refreshing = false;
  bool refresh_dirty = false;

  bool commit_refresh(std::string* error) {
    if (!refresh_dirty) {
      if (!refreshing)
        engine.defer_server_persist = false;
      return true;
    }
    if (!save_servers(engine.servers_path, saved, error))
      return false;
    refresh_dirty = false;
    refresh_snapshot = {};
    if (!refreshing)
      engine.defer_server_persist = false;
    return true;
  }
};

ServerSession::ServerSession(const std::filesystem::path& settings)
    : impl(std::make_unique<Impl>()) {
  auto& s = impl->engine;
  s.settings_path = settings.empty() ? default_settings_path() : settings;
  s.servers_path =
      settings.empty() ? default_servers_path() : settings.parent_path() / "servers.toml";
  s.program_path = self_executable_path();
  s.view = View::Content;
}
ServerSession::~ServerSession() {
  if (impl && impl->refresh_dirty) {
    std::string ignored;
    impl->commit_refresh(&ignored);
  }
}

bool ServerSession::commit(std::string& error) {
  if (impl->refreshing || busy()) {
    error = "A server operation is still running.";
    return false;
  }
  return impl->commit_refresh(&error);
}

bool ServerSession::reload(std::string& error) {
  auto& s = impl->engine;
  impl->loaded = load_settings(s.settings_path, &s.settings, &error) &&
                 load_servers(s.servers_path, &impl->saved, &error);
  impl->offer = false;
  impl->refreshing = false;
  impl->refresh_dirty = false;
  impl->refresh_snapshot = {};
  s.defer_server_persist = false;
  if (!impl->loaded)
    impl->engine.status = error;
  return impl->loaded;
}

const ServerStore& ServerSession::list() const {
  return impl->saved;
}

bool ServerSession::save(ServerStore updated, std::string& error) {
  if (!impl->loaded) {
    error = "Cannot save. Fix the settings or server list and refresh.";
    return false;
  }
  if (busy() || !save_servers(impl->engine.servers_path, updated, &error))
    return false;
  impl->saved = std::move(updated);
  impl->refresh_dirty = false;
  impl->refresh_snapshot = {};
  impl->engine.defer_server_persist = false;
  return true;
}

void ServerSession::connect(const ServerProfile& server, bool direct) {
  if (busy() || !impl->loaded)
    return;
  auto& s = impl->engine;
  std::string commit_error;
  if (!impl->commit_refresh(&commit_error)) {
    s.status = commit_error;
    s.status_error = true;
    return;
  }
  impl->offer = false;
  impl->joining = true;
  s.temporary_server = direct;
  s.servers = direct ? ServerStore{{server}, server_key(server)} : impl->saved;
  s.servers.selected = server_key(server);
  start_operation(&s, OperationKind::Play, find_server(s.servers, s.servers.selected));
}

bool ServerSession::probing() const {
  const auto& op = impl->engine.operation;
  return impl->refreshing || impl->refresh_dirty || (op && op->kind == OperationKind::Probe);
}

void ServerSession::cancel_probe() {
  auto& s = impl->engine;
  const bool had_refresh = impl->refreshing || impl->refresh_dirty;
  if (!had_refresh && !(s.operation && s.operation->kind == OperationKind::Probe))
    return;
  if (s.operation) {
    SDL_KillProcess(s.operation->process, true);
    s.operation.reset();
    s.operation_label.clear();
  }
  if (had_refresh) {
    // Discard every staged probe result; the committed store and on-disk file
    // stay exactly as they were before Refresh was pressed.
    impl->saved = impl->refresh_snapshot;
    s.servers = impl->saved;
    impl->refresh_snapshot = {};
    impl->refresh_dirty = false;
    impl->refreshing = false;
    impl->next = 0;
    s.defer_server_persist = false;
    s.status.clear();
    s.status_error = false;
  }
  impl->joining = impl->refreshing = false;
}

void ServerSession::refresh() {
  if (busy() || !impl->loaded)
    return;
  auto& s = impl->engine;
  std::string commit_error;
  if (!impl->commit_refresh(&commit_error)) {
    s.status = commit_error;
    s.status_error = true;
    return;
  }
  s.temporary_server = false;
  s.servers = impl->saved;
  impl->joining = impl->offer = false;
  impl->next = 0;
  impl->refresh_dirty = false;
  impl->refresh_snapshot = impl->saved;
  impl->refreshing = !impl->saved.servers.empty();
  s.defer_server_persist = impl->refreshing;
}

bool ServerSession::busy() const {
  return impl->refreshing || impl->engine.operation != nullptr;
}

std::string ServerSession::poll() {
  auto& s = impl->engine;
  const bool probing = s.operation && s.operation->kind == OperationKind::Probe;
  if (s.operation) {
    poll_operation(&s);
    if (s.operation)
      return s.operation_label;
    if (impl->refreshing) {
      impl->saved = s.servers;
      impl->refresh_dirty = true;
    } else if (!s.temporary_server && !s.defer_server_persist) {
      impl->saved = s.servers;
    }
  }
  if (impl->refreshing) {
    if (impl->next < s.servers.servers.size()) {
      start_operation(&s, OperationKind::Probe, &s.servers.servers[impl->next++]);
      if (s.operation)
        return s.operation_label;
    }
    impl->refreshing = false;
    return s.status_error ? s.status : std::string{};
  }
  if (impl->joining && probing && !s.status_error) {
    auto* server = selected_server(s.servers);
    if (server && !server->pack_sha256.empty()) {
      impl->offer = !server->pack_required;
      if (impl->offer)
        return "This server offers optional mods.";
      return s.temporary_server
                 ? "Mods required. Save this server, then open Browse in the launcher."
                 : "Mods required. Close the game and open Browse in the launcher.";
    }
  }
  return s.status;
}

bool ServerSession::optional_offer() const {
  return impl->offer;
}
void ServerSession::join_without_pack() {
  auto& s = impl->engine;
  if (!impl->offer || busy())
    return;
  std::string commit_error;
  if (!impl->commit_refresh(&commit_error)) {
    s.status = commit_error;
    s.status_error = true;
    return;
  }
  impl->offer = false;
  auto* server = selected_server(s.servers);
  if (server && !server->pack_required)
    start_operation(&s, OperationKind::Play, server, true);
}

int run_launcher(const LauncherOptions& requested, std::string* error) {
  LauncherOptions options = requested;
  if ((options.width < 900 || options.height < 700)) {
    if (error != nullptr)
      *error = "the launcher needs at least a 900x700 window";
    return 2;
  }

  UiState state;
  state.settings_path =
      options.settings_path.empty() ? default_settings_path() : options.settings_path;
  state.servers_path = options.settings_path.empty()
                           ? default_servers_path()
                           : state.settings_path.parent_path() / "servers.toml";
  state.program_path = self_executable_path();
  if (state.program_path.empty() && !options.program_path.empty()) {
    std::error_code path_error;
    const std::filesystem::path absolute =
        std::filesystem::absolute(options.program_path, path_error);
    state.program_path = path_error ? options.program_path : absolute;
  }
  std::string load_error;
  if (!load_settings(state.settings_path, &state.settings, &load_error)) {
    state.status = load_error;
    state.status_error = true;
    state.settings = default_settings();
  }
  std::string server_error;
  if (!load_servers(state.servers_path, &state.servers, &server_error)) {
    state.status = server_error;
    state.status_error = true;
    state.servers = default_server_store();
  }
  if (options.initial_view == "content")
    state.view = View::Content;
  else if (options.initial_view == "settings")
    state.view = View::Settings;
  state.profile_open = options.initial_view == "profile";
  state.activity_open = options.initial_view == "activity";
  std::error_code servers_exists_error;
  if (!std::filesystem::exists(state.servers_path, servers_exists_error) && !servers_exists_error) {
    std::string save_error;
    if (!save_servers(state.servers_path, state.servers, &save_error) && state.status.empty()) {
      state.status = save_error;
      state.status_error = true;
    }
  }

  if (!SDL_Init(SDL_INIT_VIDEO)) {
    if (error != nullptr)
      *error = std::string("cannot initialise SDL video: ") + SDL_GetError();
    return 1;
  }

  SDL_Surface* surface = SDL_CreateSurface(options.width, options.height, SDL_PIXELFORMAT_ARGB8888);
  if (surface == nullptr) {
    if (error != nullptr)
      *error = std::string("cannot create the launcher surface: ") + SDL_GetError();
    SDL_Quit();
    return 1;
  }
  SDL_Renderer* renderer = SDL_CreateSoftwareRenderer(surface);
  if (renderer == nullptr) {
    if (error != nullptr)
      *error = std::string("cannot create the software renderer: ") + SDL_GetError();
    SDL_DestroySurface(surface);
    SDL_Quit();
    return 1;
  }

  SDL_Window* window = nullptr;
  if (options.open_window) {
    window = SDL_CreateWindow("PlusMC", options.width, options.height, 0);
    if (window == nullptr) {
      if (error != nullptr)
        *error = std::string("cannot open the launcher window: ") + SDL_GetError();
      SDL_DestroyRenderer(renderer);
      SDL_DestroySurface(surface);
      SDL_Quit();
      return 1;
    }
    set_window_icon(window);
  }
  state.window = window;
  if (window)
    SDL_StartTextInput(window);

  if (!text_renderer().init(renderer))
    std::fprintf(stderr, "plusmc-launcher: native text face unavailable; using the pixel face\n");

  const Layout layout = make_layout(options.width, options.height);
  int frames = 0;
  const bool smoke = !options.screenshot.empty();
  bool quit = false;
  while (!quit) {
    const bool busy = state.operation || state.dialog != DialogTarget::None;
    poll_operation(&state);
    if (state.raise_window && window) {
      SDL_ShowWindow(window);
      SDL_RaiseWindow(window);
      state.raise_window = false;
    }
    receive_dialog(&state);

    bool redraw = poll_login(&state) || frames == 0 ||
                  (busy && !state.operation && state.dialog == DialogTarget::None) ||
                  options.frames > 0;
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      redraw = true;
      if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        quit = true;
        break;
      }
      if (state.operation && state.operation->kind == OperationKind::Client)
        continue;
      int ww = options.width, wh = options.height;
      if (window)
        SDL_GetWindowSize(window, &ww, &wh);
      const float sx = float(options.width) / std::max(1, ww);
      const float sy = float(options.height) / std::max(1, wh);
      if (event.type == SDL_EVENT_MOUSE_MOTION) {
        handle_mouse_motion(&state, options.width, options.height, event.motion.x * sx,
                            event.motion.y * sy);
      } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                 event.button.button == SDL_BUTTON_LEFT) {
        handle_mouse_down(&state, options.width, options.height, event.button.x * sx,
                          event.button.y * sy);
      } else if (event.type == SDL_EVENT_TEXT_INPUT) {
        handle_text_input(&state, event.text.text);
      } else if (event.type == SDL_EVENT_KEY_DOWN) {
        handle_key(&state, event.key);
      }
      if (state.quit)
        break;
    }
    if (state.quit || quit)
      break;
    if (!redraw) {
      SDL_Delay(16);
      continue;
    }

    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0xFF);
    SDL_RenderClear(renderer);
    draw_ui(renderer, layout, state);
    SDL_RenderPresent(renderer);
    ++frames;

    if (window != nullptr) {
      SDL_Surface* screen = SDL_GetWindowSurface(window);
      if (screen != nullptr) {
        SDL_BlitSurfaceScaled(surface, nullptr, screen, nullptr, SDL_SCALEMODE_LINEAR);
        SDL_UpdateWindowSurface(window);
      }
      SDL_Delay(16);
    }

    if (smoke)
      break;
    if (options.frames > 0 && frames >= options.frames)
      break;
  }

  state.cancel_login();
  state.operation.reset(); // Release SDL process handles before SDL_Quit.
  if (!smoke && !state.status_error && state.status.empty())
    save(&state);

  bool ok = true;
  if (smoke) {
    std::string write_error;
    if (!write_ppm(surface, options.screenshot, &write_error)) {
      if (error != nullptr)
        *error = std::move(write_error);
      ok = false;
    } else {
      std::printf("plusmc-launcher: rendered %dx%d with %s\n", options.width, options.height,
                  SDL_GetCurrentVideoDriver());
    }
  }

  if (window != nullptr) {
    SDL_StopTextInput(window);
    SDL_DestroyWindow(window);
  }
  text_renderer().shutdown();
  SDL_DestroyRenderer(renderer);
  SDL_DestroySurface(surface);
  SDL_Quit();
  return ok ? 0 : 1;
}

} // namespace mc::launcher
