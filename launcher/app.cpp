// SPDX-License-Identifier: GPL-3.0-or-later
//
// The native launcher shell. This first slice is the Settings screen from the
// committed design: the same warm Default / cool Shallow Blue palettes, the
// same inline label-and-control rows, and real native pickers for the client
// and cache paths.
//
// The shell deliberately has no custom title bar. A native window should keep
// the platform's own controls; the design's traffic-light mock belongs to the
// browser prototype, not here.

#include "app.h"

#include "json.hpp"
#include "pixel_font.h"
#include "servers.h"
#include "settings.h"
#include "text.h"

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
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define popen _popen
#define pclose _pclose
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/wait.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef PLUSMC_VERSION_STRING
#define PLUSMC_VERSION_STRING "0.1.0"
#endif

namespace mc::launcher {
namespace {

using mc::client::Rgb8;

constexpr int kSidebarWidth = 196;
constexpr int kTopbarHeight = 54;
constexpr int kContentPadding = 30;
constexpr int kControlWidth = 360;
constexpr int kRowHeight = 34;
constexpr int kMaxRailServers = 7;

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
  const float luma = (0.2126f * p.accent.r + 0.7152f * p.accent.g + 0.0722f * p.accent.b) /
                     255.0f;
  p.accent_hi = mix(p.accent, Rgb8{0xff, 0xff, 0xff}, 0.16f);
  p.accent_ink = luma > 0.62f ? Rgb8{0x08, 0x0f, 0x12} : Rgb8{0xff, 0xf8, 0xf3};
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
  const SDL_FRect rect{static_cast<float>(r.x), static_cast<float>(r.y),
                       static_cast<float>(r.w), static_cast<float>(r.h)};
  SDL_RenderFillRect(renderer, &rect);
}

void line(SDL_Renderer* renderer, int x1, int y1, int x2, int y2, Rgb8 colour) {
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
  SDL_RenderLine(renderer, static_cast<float>(x1), static_cast<float>(y1),
                 static_cast<float>(x2), static_cast<float>(y2));
}

// A software-renderer rounded rectangle. Drawing rows rather than relying on a
// geometry shader keeps the result identical in the window and the PPM smoke
// image.
void round_fill(SDL_Renderer* renderer, Rect r, Rgb8 colour, int radius) {
  if (r.w <= 0 || r.h <= 0)
    return;
  radius = std::clamp(radius, 0, std::min(r.w, r.h) / 2);
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
  for (int y = 0; y < r.h; ++y) {
    int inset = 0;
    if (y < radius) {
      const float dy = static_cast<float>(radius - y) - 0.5f;
      inset = static_cast<int>(std::ceil(
          static_cast<float>(radius) - std::sqrt(std::max(0.0f, static_cast<float>(radius * radius) - dy * dy))));
    } else if (y >= r.h - radius) {
      const float dy = static_cast<float>(y - (r.h - radius)) + 0.5f;
      inset = static_cast<int>(std::ceil(
          static_cast<float>(radius) - std::sqrt(std::max(0.0f, static_cast<float>(radius * radius) - dy * dy))));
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
    const int span =
        static_cast<int>(std::sqrt(std::max(0, radius * radius - dy * dy)));
    SDL_RenderLine(renderer, static_cast<float>(cx - span), static_cast<float>(cy + dy),
                   static_cast<float>(cx + span), static_cast<float>(cy + dy));
  }
}

void circle_frame(SDL_Renderer* renderer, int cx, int cy, int radius, Rgb8 colour) {
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, 0xFF);
  for (int dy = -radius; dy <= radius; ++dy) {
    const int span =
        static_cast<int>(std::sqrt(std::max(0, radius * radius - dy * dy)));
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
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::toupper(ch));
  });
  return value;
}

void text(SDL_Renderer* renderer, std::string_view value, int x, int y, int scale,
          Rgb8 colour) {
  text_renderer().draw(renderer, value, x, y, scale, colour);
}

void text_centred(SDL_Renderer* renderer, std::string_view value, Rect r, int scale,
                  Rgb8 colour) {
  const int x = r.x + (r.w - string_width(value, scale)) / 2;
  const int y = r.y + (r.h - string_height(scale)) / 2;
  text(renderer, value, x, y, scale, colour);
}

void text_left(SDL_Renderer* renderer, std::string_view value, Rect r, int scale,
               Rgb8 colour) {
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
  Servers,
  Content,
  Settings,
};

enum class Modal {
  None,
  AddServer,
  RemoveServer,
};

enum class OperationKind {
  Probe,
  Install,
  Play,
  Rollback,
  RemovePack,
};

enum class Action {
  None,
  NavHome,
  NavServers,
  NavContent,
  NavSettings,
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
  AddServer,
  RemoveServer,
  AddCancel,
  AddSubmit,
  RemoveCancel,
  RemoveConfirm,
  ServerRow,
  Play,
  Check,
  Manage,
  Install,
  Rollback,
  RemovePack,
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
  Cache,
};

struct Operation {
  OperationKind kind = OperationKind::Probe;
  std::string server_key;
  std::string label;
  std::string command;
  std::thread thread;
  std::mutex mutex;
  bool done = false;
  int exit_code = -1;
  std::string output;
};

struct UiState {
  Settings settings;
  ServerStore servers;
  std::filesystem::path settings_path;
  std::filesystem::path servers_path;
  std::filesystem::path program_path;
  View view = View::Home;
  Modal modal = Modal::None;
  std::string status;
  bool status_error = false;
  Field focus = Field::None;
  std::string accent_buffer;
  std::string accent_backup;
  Action hovered = Action::None;
  std::string hovered_server;
  std::string add_name;
  std::string add_host = "127.0.0.1";
  std::string add_port = "25565";
  int add_focus = 0;
  std::string modal_error;
  std::string pending_remove;
  std::shared_ptr<Operation> operation;
  std::string operation_label;
  DialogTarget dialog = DialogTarget::None;
  bool quit = false;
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
  Rect sidebar;
  Rect topbar;
  Rect nav[4];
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

struct ServerRowRect {
  Rect rect;
  std::string key;
};

struct WorkLayout {
  Rect rail;
  Rect rail_add;
  Rect rail_footer;
  std::vector<ServerRowRect> rail_rows;
  Rect scene;
  Rect status;
  Rect play;
  Rect check;
  Rect pack;
  Rect pack_action;
  Rect manage;
  Rect lower;
  Rect page_add;
  Rect page_remove;
  std::vector<ServerRowRect> table_rows;
  Rect table_add;
  Rect card;
  Rect revisions;
  Rect content_check;
  Rect content_install;
  Rect content_play;
  Rect content_rollback;
  Rect content_remove;
};

struct ModalLayout {
  Rect card;
  Rect name;
  Rect host;
  Rect port;
  Rect cancel;
  Rect submit;
};

WorkLayout make_work_layout(View view, int width, int height) {
  WorkLayout l;
  const int x = kSidebarWidth + kContentPadding;
  const int right = width - kContentPadding;
  const int top = kTopbarHeight + 28;
  const int table_top = top + 68;
  if (view == View::Home) {
    l.rail = Rect{x, top, 238, height - top - 48};
    l.rail_add = Rect{l.rail.x + l.rail.w - 34, l.rail.y + 14, 22, 22};
    l.rail_footer = Rect{l.rail.x + 8, l.rail.y + l.rail.h - 86, l.rail.w - 16, 38};
    int row_y = l.rail.y + 46;
    for (int i = 0; i < kMaxRailServers; ++i) {
      l.rail_rows.push_back(ServerRowRect{Rect{l.rail.x + 8, row_y, l.rail.w - 16, 52}, {}});
      row_y += 58;
    }
    const int detail_x = l.rail.x + l.rail.w + 20;
    l.scene = Rect{detail_x, top, right - detail_x, 230};
    l.status = Rect{detail_x, l.scene.y + l.scene.h + 12, right - detail_x, 60};
    l.play = Rect{l.scene.x + l.scene.w - 128, l.scene.y + l.scene.h - 46, 108, 34};
    l.check = Rect{l.play.x - 118, l.play.y, 106, 34};
    l.pack = Rect{detail_x, l.status.y + l.status.h + 12, right - detail_x, 82};
    l.pack_action = Rect{l.pack.x + l.pack.w - 112, l.pack.y + 25, 96, 32};
    l.manage = Rect{l.pack_action.x - 88, l.pack.y + 25, 76, 32};
    l.lower = Rect{detail_x, l.pack.y + l.pack.h + 12, right - detail_x,
                   height - (l.pack.y + l.pack.h + 12) - 44};
  } else if (view == View::Servers) {
    l.page_add = Rect{right - 126, top, 126, 36};
    l.page_remove = Rect{l.page_add.x - 92, top, 82, 36};
    int row_y = table_top + 36;
    const int rows_available = std::max(1, (height - row_y - 70) / 60);
    for (int i = 0; i < rows_available; ++i) {
      l.table_rows.push_back(ServerRowRect{Rect{x, row_y, right - x, 58}, {}});
      row_y += 60;
    }
    l.table_add = Rect{x, row_y + 6, right - x, 54};
  } else if (view == View::Content) {
    const int content_width = right - x;
    const int card_width = std::min(540, std::max(360, content_width * 62 / 100));
    l.card = Rect{x, top + 66, card_width, 340};
    l.revisions = Rect{l.card.x + l.card.w + 18, top + 66,
                       right - (l.card.x + l.card.w + 18), 340};
    l.content_check = Rect{l.card.x + 20, l.card.y + l.card.h - 48, 100, 32};
    l.content_install = Rect{l.content_check.x + 108, l.content_check.y, 132, 32};
    l.content_play = Rect{l.content_install.x + 140, l.content_check.y, 84, 32};
    l.content_rollback = Rect{l.revisions.x + 18, l.revisions.y + l.revisions.h - 82, 106, 30};
    l.content_remove = Rect{l.content_rollback.x + 114, l.content_rollback.y, 94, 30};
  }
  return l;
}

ModalLayout make_modal_layout(int width, int height) {
  ModalLayout l;
  l.card = Rect{(width - 456) / 2, (height - 330) / 2, 456, 330};
  const int field_x = l.card.x + 24;
  const int field_w = l.card.w - 48;
  l.name = Rect{field_x, l.card.y + 84, field_w, 36};
  l.host = Rect{field_x, l.card.y + 140, field_w - 112, 36};
  l.port = Rect{field_x + field_w - 100, l.host.y, 100, 36};
  l.cancel = Rect{l.card.x + l.card.w - 224, l.card.y + l.card.h - 54, 96, 34};
  l.submit = Rect{l.card.x + l.card.w - 120, l.cancel.y, 96, 34};
  return l;
}

Layout make_layout(int width, int height) {
  Layout l;
  l.width = width;
  l.height = height;
  l.sidebar = Rect{0, 0, kSidebarWidth, height};
  l.topbar = Rect{kSidebarWidth, 0, width - kSidebarWidth, kTopbarHeight};
  l.content_x = kSidebarWidth + kContentPadding;
  l.content_right = std::min(width - kContentPadding, l.content_x + 860);
  if (l.content_right < l.content_x + 540)
    l.content_right = width - kContentPadding;
  l.control_x = std::max(l.content_x + 220, l.content_right - kControlWidth);
  l.title_y = kTopbarHeight + 28;
  l.appearance_y = l.title_y + 70;
  l.theme_y = l.appearance_y + 26;
  l.accent_y = l.theme_y + 114;
  l.client_y = l.accent_y + 84;
  l.storage_y = l.client_y + 150;

  for (int i = 0; i < 4; ++i)
    l.nav[i] = Rect{10, 104 + i * 38, kSidebarWidth - 20, 32};

  l.theme[0] = Rect{l.control_x, l.theme_y, 176, 82};
  l.theme[1] = Rect{l.control_x + 184, l.theme_y, 176, 82};

  for (int i = 0; i < 5; ++i)
    l.swatch[i] = Rect{l.control_x + i * 24, l.accent_y + 7, 18, 18};
  l.accent_hex = Rect{l.control_x + 128, l.accent_y, 104, kRowHeight};
  l.accent_reset = Rect{l.control_x + 242, l.accent_y, 68, kRowHeight};

  l.client_input = Rect{l.control_x, l.client_y + 28, 264, kRowHeight};
  l.client_browse = Rect{l.control_x + 264, l.client_y + 28, 96, kRowHeight};
  l.name_input = Rect{l.control_x, l.client_y + 74, 190, kRowHeight};
  l.cache_input = Rect{l.control_x, l.storage_y + 28, 264, kRowHeight};
  l.cache_browse = Rect{l.control_x + 264, l.storage_y + 28, 96, kRowHeight};
  l.footer = Rect{l.content_x, height - 32, l.content_right - l.content_x, 16};
  return l;
}

Action nav_at(int width, int height, float x, float y) {
  (void)width;
  (void)height;
  for (int i = 0; i < 4; ++i) {
    const Rect row{10, 104 + i * 38, kSidebarWidth - 20, 32};
    if (row.contains(x, y))
      return static_cast<Action>(static_cast<int>(Action::NavHome) + i);
  }
  return Action::None;
}

std::string server_row_at(const std::vector<ServerRowRect>& rows, float x, float y) {
  for (const ServerRowRect& row : rows)
    if (row.rect.contains(x, y))
      return row.key;
  return {};
}

Action work_hit(const WorkLayout& l, View view, float x, float y,
                std::string* server_key) {
  if (view == View::Home) {
    server_key->assign(server_row_at(l.rail_rows, x, y));
    if (!server_key->empty())
      return Action::ServerRow;
    if (l.rail_add.contains(x, y) || l.rail_footer.contains(x, y))
      return Action::AddServer;
    if (l.play.contains(x, y))
      return Action::Play;
    if (l.check.contains(x, y))
      return Action::Check;
    if (l.pack_action.contains(x, y))
      return Action::Install;
    if (l.manage.contains(x, y))
      return Action::Manage;
  } else if (view == View::Servers) {
    if (l.page_add.contains(x, y) || l.table_add.contains(x, y))
      return Action::AddServer;
    if (l.page_remove.contains(x, y))
      return Action::RemoveServer;
    server_key->assign(server_row_at(l.table_rows, x, y));
    if (!server_key->empty())
      return Action::ServerRow;
  } else if (view == View::Content) {
    if (l.content_check.contains(x, y))
      return Action::Check;
    if (l.content_install.contains(x, y))
      return Action::Install;
    if (l.content_play.contains(x, y))
      return Action::Play;
    if (l.content_rollback.contains(x, y))
      return Action::Rollback;
    if (l.content_remove.contains(x, y))
      return Action::RemovePack;
  }
  return Action::None;
}

Action hit_test(const Layout& l, float x, float y) {
  if (l.nav[0].contains(x, y))
    return Action::NavHome;
  if (l.nav[1].contains(x, y))
    return Action::NavServers;
  if (l.nav[2].contains(x, y))
    return Action::NavContent;
  if (l.nav[3].contains(x, y))
    return Action::NavSettings;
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

void draw_nav_icon(SDL_Renderer* renderer, Action action, int x, int y, Rgb8 colour) {
  // Small line icons, drawn with the same rectangles as the rest of the shell
  // so no icon font or bitmap asset is needed.
  switch (action) {
    case Action::NavHome:
      line(renderer, x + 1, y + 6, x + 7, y + 1, colour);
      line(renderer, x + 7, y + 1, x + 13, y + 6, colour);
      line(renderer, x + 1, y + 6, x + 1, y + 13, colour);
      line(renderer, x + 13, y + 6, x + 13, y + 13, colour);
      line(renderer, x + 1, y + 13, x + 13, y + 13, colour);
      break;
    case Action::NavServers:
      for (int i = 0; i < 3; ++i) {
        line(renderer, x + 1, y + 2 + i * 4, x + 13, y + 2 + i * 4, colour);
        fill(renderer, Rect{x + 4, y + 5 + i * 4, 2, 2}, colour);
      }
      break;
    case Action::NavContent:
      line(renderer, x + 2, y + 3, x + 12, y + 3, colour);
      line(renderer, x + 2, y + 3, x + 2, y + 13, colour);
      line(renderer, x + 12, y + 3, x + 12, y + 13, colour);
      line(renderer, x + 2, y + 13, x + 12, y + 13, colour);
      line(renderer, x + 8, y + 3, x + 8, y + 13, colour);
      break;
    case Action::NavSettings:
      for (int i = 0; i < 3; ++i) {
        const int yy = y + 3 + i * 4;
        line(renderer, x + 1, yy, x + 13, yy, colour);
        fill(renderer, Rect{x + (i == 1 ? 3 : 8), yy - 1, 3, 3}, colour);
      }
      break;
    default:
      break;
  }
}

void draw_theme_preview(SDL_Renderer* renderer, Rect r, const Palette& p) {
  if (r.w <= 0 || r.h <= 0)
    return;
  for (int y = 0; y < r.h; ++y) {
    const float t = r.h <= 1 ? 0.0f : static_cast<float>(y) / (r.h - 1);
    Rgb8 colour;
    if (t < 0.34f)
      colour = mix(p.sky0, p.sky1, t / 0.34f);
    else if (t < 0.70f)
      colour = mix(p.sky1, p.sky2, (t - 0.34f) / 0.36f);
    else
      colour = mix(p.sky2, p.sky3, (t - 0.70f) / 0.30f);
    line(renderer, r.x, r.y + y, r.x + r.w - 1, r.y + y, colour);
  }

  // The design's rail, sun, stepped ridges and one lit cabin window.
  fill(renderer, Rect{r.x, r.y, 18, r.h}, mix(p.sky0, p.bg, 0.70f));
  line(renderer, r.x + 18, r.y, r.x + 18, r.y + r.h - 1, mix(p.line, p.sky2, 0.35f));
  circle_fill(renderer, r.x + r.w - 44, r.y + 20, 8, p.scene_sun);

  const int back_y = r.y + r.h - 20;
  for (int i = 0; i < 4; ++i) {
    const int yy = back_y + i * 4;
    const int inset = i * 10;
    fill(renderer, Rect{r.x + 20 + inset, yy, r.w - 24 - inset * 2, 4},
         mix(p.ridge_back, p.sky2, 0.16f));
  }
  const int mid_y = r.y + r.h - 16;
  fill(renderer, Rect{r.x + 20, mid_y, r.w - 24, 5}, p.ridge_mid);
  fill(renderer, Rect{r.x + r.w / 2 - 18, mid_y - 7, 30, 7}, p.ridge_mid);
  fill(renderer, Rect{r.x + 20, r.y + r.h - 8, r.w - 24, 8}, p.ridge_front);

  const int cabin_x = r.x + 54;
  const int cabin_y = r.y + r.h - 17;
  fill(renderer, Rect{cabin_x, cabin_y, 14, 9}, p.cabin);
  line(renderer, cabin_x - 2, cabin_y, cabin_x + 7, cabin_y - 5, p.cabin);
  line(renderer, cabin_x + 7, cabin_y - 5, cabin_x + 16, cabin_y, p.cabin);
  fill(renderer, Rect{cabin_x + 4, cabin_y + 3, 3, 3}, p.cabin_window);
}

void draw_theme_card(SDL_Renderer* renderer, Rect r, Theme theme, bool selected,
                     bool hovered, const Palette& p) {
  const Rgb8 outer = selected ? p.accent : (hovered ? p.line2 : p.line);
  round_frame(renderer, r, outer, p.panel, 8);
  const Rect preview = inset(r, 5);
  const Rect shot{preview.x, preview.y, preview.w, 48};
  // Clip the preview by drawing it inside the card's bounds; its own bottom
  // ridge sits one pixel above the label.
  draw_theme_preview(renderer, shot, make_palette(theme, {}));
  const Rect meta{preview.x, preview.y + 50, preview.w, 22};
  text_left(renderer, theme == Theme::Default ? "Default" : "Shallow Blue", meta, 2, p.text);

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

void draw_sidebar(SDL_Renderer* renderer, const Layout& l, const UiState& state,
                  const Palette& p, Action hovered) {
  fill(renderer, l.sidebar, p.app);
  line(renderer, kSidebarWidth - 1, 0, kSidebarWidth - 1, l.height, p.line);

  const Rect mark{16, 18, 26, 26};
  round_fill(renderer, mark, p.accent, 7);
  line(renderer, 24, 31, 34, 31, p.accent_ink);
  line(renderer, 29, 26, 29, 36, p.accent_ink);
  text(renderer, "+MC", 50, 17, 3, p.text);
  text(renderer, "LAUNCHER", 50, 42, 1, p.quiet);

  const char* labels[] = {"Home", "Servers", "Content", "Settings"};
  const Action actions[] = {Action::NavHome, Action::NavServers, Action::NavContent,
                            Action::NavSettings};
  const View views[] = {View::Home, View::Servers, View::Content, View::Settings};
  for (int i = 0; i < 4; ++i) {
    const Rect row = l.nav[i];
    const bool active = views[i] == state.view;
    if (active)
      round_fill(renderer, row, p.selected, 6);
    else if (hovered == actions[i])
      round_fill(renderer, row, p.hover, 6);
    if (active)
      fill(renderer, Rect{row.x, row.y + 8, 2, row.h - 16}, p.accent);
    draw_nav_icon(renderer, actions[i], row.x + 14, row.y + 9, active ? p.accent : p.quiet);
    text_left(renderer, labels[i], Rect{row.x + 36, row.y, row.w - 36, row.h}, 2,
              active ? p.text : p.muted);
    if (i == 1) {
      const std::string count = std::to_string(state.servers.servers.size());
      text(renderer, count, row.x + row.w - 12 - string_width(count, 1),
           row.y + (row.h - string_height(1)) / 2, 1, p.quiet);
    }
  }

  const int footer_y = l.height - 82;
  line(renderer, 16, footer_y - 12, kSidebarWidth - 16, footer_y - 12, p.line);
  const Rect avatar{16, footer_y, 30, 30};
  round_fill(renderer, avatar, p.selected, 8);
  const std::string initial = state.settings.offline_name.empty()
                                  ? "A"
                                  : state.settings.offline_name.substr(0, 1);
  text_centred(renderer, initial, avatar, 2, p.accent);
  const std::string name = fit_text(state.settings.offline_name.empty() ? "Alex"
                                                                      : state.settings.offline_name,
                                    140, 2);
  text(renderer, name, 56, footer_y + 1, 2, p.text);
  text(renderer, "Offline profile", 56, footer_y + 18, 1, p.quiet);
  text(renderer, std::string("v") + PLUSMC_VERSION_STRING + "  native", 16, l.height - 27,
       1, p.quiet);
}

void draw_topbar(SDL_Renderer* renderer, const Layout& l, const UiState& state,
                 const Palette& p) {
  fill(renderer, l.topbar, p.app);
  line(renderer, l.topbar.x, kTopbarHeight - 1, l.topbar.x + l.topbar.w, kTopbarHeight - 1,
       p.line);
  const ServerProfile* server = selected_server(state.servers);
  std::string section;
  std::string detail;
  switch (state.view) {
    case View::Home:
      section = "Home";
      detail = server != nullptr ? server->name : "Your servers";
      break;
    case View::Servers:
      section = "Servers";
      detail = "Your worlds";
      break;
    case View::Content:
      section = "Content";
      detail = server != nullptr ? server->name : "No server selected";
      break;
    case View::Settings:
      section = "Settings";
      detail = "Preferences";
      break;
  }
  detail = fit_text(detail, l.topbar.w - string_width(section, 2) - 90, 2);
  const int section_width = string_width(section, 2);
  const int chevron_width = string_width(">", 2);
  text(renderer, section, l.content_x, 19, 2, p.muted);
  text(renderer, ">", l.content_x + section_width + 12, 19, 2, p.quiet);
  text(renderer, detail, l.content_x + section_width + chevron_width + 24, 19, 2, p.text);
}

void draw_section_title(SDL_Renderer* renderer, std::string_view title, int x, int y,
                        const Palette& p) {
  text(renderer, title, x, y, 3, p.text);
}

void draw_divider(SDL_Renderer* renderer, int x, int y, int width, const Palette& p) {
  line(renderer, x, y, x + width, y, p.line);
}

std::string trim_copy(std::string_view value) {
  std::size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0)
    ++begin;
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
    --end;
  return std::string(value.substr(begin, end - begin));
}

std::string short_hash(std::string_view hash) {
  return hash.size() <= 12 ? std::string(hash) : std::string(hash.substr(0, 12));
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

std::string status_label(const ServerProfile& server) {
  if (server.last_status == "online" || server.last_status == "no-content")
    return "Online";
  if (server.last_status == "offline")
    return "Offline";
  return "Not checked";
}

Rgb8 status_colour(const ServerProfile& server, const Palette& p) {
  if (server.last_status == "online" || server.last_status == "no-content")
    return p.accent;
  if (server.last_status == "offline")
    return p.warning;
  return p.quiet;
}

std::string content_label(const UiState& state, const ServerProfile& server) {
  const std::string active = active_revision(server_profile_path(state.settings.cache_path, server));
  if (!server.pack_id.empty()) {
    std::string label = server.pack_id;
    if (!server.pack_version.empty())
      label += " " + server.pack_version;
    if (!active.empty() && !server.pack_sha256.empty() && active != server.pack_sha256)
      label += " · update ready";
    return label;
  }
  if (!active.empty())
    return "Revision " + short_hash(active);
  return "Vanilla";
}

std::string content_short(const UiState& state, const ServerProfile& server) {
  const std::string active = active_revision(server_profile_path(state.settings.cache_path, server));
  if (active.empty() && !server.pack_sha256.empty())
    return "Pack available";
  if (!active.empty() && !server.pack_sha256.empty() && active != server.pack_sha256)
    return "Update ready";
  if (!active.empty())
    return "Active revision";
  return "Vanilla";
}

std::string server_address(const ServerProfile& server) {
  return server.host + ":" + std::to_string(server.port);
}

void fill_alpha(SDL_Renderer* renderer, Rect r, Rgb8 colour, std::uint8_t alpha) {
  if (r.w <= 0 || r.h <= 0)
    return;
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
  SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, alpha);
  const SDL_FRect rect{static_cast<float>(r.x), static_cast<float>(r.y),
                       static_cast<float>(r.w), static_cast<float>(r.h)};
  SDL_RenderFillRect(renderer, &rect);
  SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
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
    inner = enabled ? p.accent : p.panel3;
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

void draw_server_cover(SDL_Renderer* renderer, Rect r, const ServerProfile& server,
                       const Palette& p) {
  round_fill(renderer, r, p.panel3, 7);
  fill(renderer, Rect{r.x + 4, r.y + r.h - 10, r.w - 8, 6}, mix(p.ridge_mid, p.panel3, 0.45f));
  fill(renderer, Rect{r.x + 4, r.y + r.h - 6, r.w - 8, 2}, p.accent);
  const std::string initial = server.name.empty() ? "?" : server.name.substr(0, 1);
  text_centred(renderer, initial, Rect{r.x, r.y - 1, r.w, r.h - 5}, 2, p.text);
}

void draw_server_row(SDL_Renderer* renderer, Rect row, const ServerProfile& server,
                     bool selected, bool hovered, const Palette& p) {
  if (selected)
    round_fill(renderer, row, p.selected, 7);
  else if (hovered)
    round_fill(renderer, row, p.hover, 7);
  if (selected)
    fill(renderer, Rect{row.x, row.y + 9, 2, row.h - 18}, p.accent);
  draw_server_cover(renderer, Rect{row.x + 10, row.y + 10, 32, 32}, server, p);
  const int text_x = row.x + 52;
  const int text_w = row.w - 76;
  text(renderer, fit_text(server.name, text_w, 2), text_x, row.y + 9, 2,
       selected ? p.text : p.muted);
  text(renderer, fit_text(status_label(server), text_w, 1), text_x, row.y + 31, 1, p.quiet);
  circle_fill(renderer, row.x + row.w - 14, row.y + 14, 3, status_colour(server, p));
}

void draw_landscape(SDL_Renderer* renderer, Rect r, const Palette& p) {
  if (r.w <= 0 || r.h <= 0)
    return;
  for (int y = 0; y < r.h; ++y) {
    const float t = r.h <= 1 ? 0.0f : static_cast<float>(y) / (r.h - 1);
    Rgb8 colour;
    if (t < 0.30f)
      colour = mix(p.sky0, p.sky1, t / 0.30f);
    else if (t < 0.65f)
      colour = mix(p.sky1, p.sky2, (t - 0.30f) / 0.35f);
    else
      colour = mix(p.sky2, p.sky3, (t - 0.65f) / 0.35f);
    line(renderer, r.x, r.y + y, r.x + r.w - 1, r.y + y, colour);
  }

  const int sun_x = r.x + static_cast<int>(r.w * 0.74f);
  const int sun_y = r.y + static_cast<int>(r.h * 0.35f);
  const int sun_r = std::max(12, r.w / 22);
  circle_fill(renderer, sun_x, sun_y, sun_r + 4, mix(p.sky2, p.scene_sun, 0.28f));
  circle_fill(renderer, sun_x, sun_y, sun_r, p.scene_sun);
  fill(renderer, Rect{sun_x - sun_r - 6, sun_y, sun_r * 2 + 12, 1}, mix(p.sky2, p.sky3, 0.5f));

  // Three stepped ridges and a tiny cabin give the surface one authored scene
  // without pulling in external art.
  const int horizon = r.y + static_cast<int>(r.h * 0.72f);
  for (int i = 0; i < 8; ++i) {
    const int inset = i * 4;
    fill(renderer, Rect{r.x + 24 + inset, horizon - 10 + i * 2,
                        r.w - 48 - inset * 2, 3},
         mix(p.ridge_back, p.sky2, 0.25f));
  }
  fill(renderer, Rect{r.x, horizon + 8, r.w, 5}, p.ridge_mid);
  fill(renderer, Rect{r.x + r.w / 2 - r.w / 14, horizon + 2, r.w / 9, 8}, p.ridge_mid);
  fill(renderer, Rect{r.x, horizon + 16, r.w, r.h - (horizon + 16 - r.y)}, p.ridge_front);
  const int cabin_x = r.x + 42;
  const int cabin_y = horizon + 8;
  fill(renderer, Rect{cabin_x, cabin_y, 25, 18}, p.cabin);
  line(renderer, cabin_x - 4, cabin_y, cabin_x + 12, cabin_y - 9, p.cabin);
  line(renderer, cabin_x + 12, cabin_y - 9, cabin_x + 30, cabin_y, p.cabin);
  fill(renderer, Rect{cabin_x + 8, cabin_y + 6, 6, 6}, p.cabin_window);

  // A soft readable foot for the server name and address.
  const int foot = std::min(122, r.h / 2);
  for (int y = 0; y < foot; ++y) {
    const float t = static_cast<float>(y) / std::max(1, foot - 1);
    fill_alpha(renderer, Rect{r.x, r.y + r.h - foot + y, r.w, 1}, p.sky0,
               static_cast<std::uint8_t>(std::lround(210.0f * t)));
  }
}

void draw_scene(SDL_Renderer* renderer, Rect scene, const ServerProfile& server,
                const Palette& p) {
  draw_landscape(renderer, scene, p);
  const int title_y = scene.y + scene.h - 104;
  text(renderer, fit_text(server.name, scene.w - 44, 4), scene.x + 22, title_y, 4, p.text);
  text(renderer, server_address(server), scene.x + 22, title_y + 34, 2, p.muted);
  const std::string status = status_label(server);
  const int pill_w = string_width(status, 1) + 30;
  const Rect pill{scene.x + 22, scene.y + 18, pill_w, 22};
  round_fill(renderer, pill, mix(p.panel, p.accent, 0.32f), 11);
  circle_fill(renderer, pill.x + 12, pill.y + 11, 3, status_colour(server, p));
  text_left(renderer, status, Rect{pill.x + 20, pill.y, pill.w - 24, pill.h}, 1, p.text);
}

void draw_empty_scene(SDL_Renderer* renderer, Rect scene, const Palette& p) {
  fill(renderer, scene, p.panel);
  round_frame(renderer, scene, p.line, p.panel, 8);
  text_centred(renderer, "No server selected", scene, 3, p.muted);
  text_centred(renderer, "Add a server to probe its content and launch the client.",
               Rect{scene.x + 20, scene.y + 34, scene.w - 40, 28}, 1, p.quiet);
}

void draw_status_strip(SDL_Renderer* renderer, Rect r, const UiState& state,
                       const ServerProfile& server, const Palette& p) {
  round_frame(renderer, r, p.line, p.panel, 7);
  const int col_w = r.w / 4;
  const char* labels[] = {"Status", "Protocol", "Content", "Last played"};
  std::string values[] = {status_label(server), "777", content_short(state, server),
                          relative_time(server.last_played_at)};
  for (int i = 0; i < 4; ++i) {
    if (i > 0)
      line(renderer, r.x + col_w * i, r.y + 12, r.x + col_w * i, r.y + r.h - 12, p.line);
    const int x = r.x + col_w * i + 14;
    text(renderer, labels[i], x, r.y + 11, 1, p.quiet);
    text(renderer, fit_text(values[i], col_w - 24, 1), x, r.y + 28, 1,
         i == 0 ? status_colour(server, p) : p.text);
  }
}

void draw_pack_strip(SDL_Renderer* renderer, Rect r, const WorkLayout& l,
                     const UiState& state, const ServerProfile& server, Action hovered,
                     const Palette& p) {
  round_frame(renderer, r, p.line, p.panel, 7);
  const std::string active = active_revision(server_profile_path(state.settings.cache_path, server));
  const bool needs_install = active.empty() ||
                             (!server.pack_sha256.empty() && active != server.pack_sha256);
  const Rect icon{r.x + 16, r.y + 20, 42, 42};
  round_fill(renderer, icon, p.panel2, 7);
  fill(renderer, Rect{icon.x + 8, icon.y + 11, 26, 2}, p.accent);
  fill(renderer, Rect{icon.x + 8, icon.y + 17, 17, 2}, p.line2);
  fill(renderer, Rect{icon.x + 8, icon.y + 23, 22, 2}, p.line2);
  text(renderer, "Content pack", r.x + 72, r.y + 14, 1, p.quiet);
  const int text_width = std::max(48, l.manage.x - (r.x + 72) - 12);
  const std::string pack = server.pack_id.empty()
                               ? "Vanilla profile"
                               : server.pack_id + (text_width > 150 && !server.pack_version.empty()
                                                      ? " " + server.pack_version
                                                      : std::string{});
  text(renderer, fit_text(pack, text_width, 2), r.x + 72, r.y + 30, 2, p.text);
  std::string detail;
  if (!active.empty())
    detail = "Revision " + short_hash(active) + " active";
  else if (!server.pack_sha256.empty())
    detail = "Not installed";
  else
    detail = "No pack advertised";
  text(renderer, fit_text(detail, text_width, 1), r.x + 72, r.y + 54, 1, p.muted);
  draw_button(renderer, l.manage, "Manage", ButtonStyle::Quiet, true,
              hovered == Action::Manage, p);
  draw_button(renderer, l.pack_action, needs_install && !server.pack_sha256.empty() ? "Install" : "Check",
              ButtonStyle::Secondary, true, hovered == Action::Install, p);
}

void draw_home(SDL_Renderer* renderer, const WorkLayout& l, const UiState& state,
               Action hovered, const Palette& p) {
  if (l.rail.w <= 0)
    return;
  text(renderer, "Servers", l.rail.x + 10, l.rail.y + 10, 2, p.muted);
  round_frame(renderer, l.rail_add, hovered == Action::AddServer ? p.line2 : p.line,
              hovered == Action::AddServer ? p.panel3 : p.panel, 5);
  line(renderer, l.rail_add.x + 6, l.rail_add.y + 10, l.rail_add.x + 15,
       l.rail_add.y + 10, hovered == Action::AddServer ? p.text : p.muted);
  line(renderer, l.rail_add.x + 10, l.rail_add.y + 6, l.rail_add.x + 10,
       l.rail_add.y + 15, hovered == Action::AddServer ? p.text : p.muted);
  const ServerProfile* selected = selected_server(state.servers);
  int row_index = 0;
  for (const ServerProfile& server : state.servers.servers) {
    if (row_index >= kMaxRailServers)
      break;
    const ServerRowRect& hit = l.rail_rows[row_index++];
    draw_server_row(renderer, hit.rect, server, selected != nullptr && server_key(server) == server_key(*selected),
                    state.hovered_server == server_key(server), p);
  }
  if (state.servers.servers.empty()) {
    text(renderer, "No servers yet", l.rail.x + 14, l.rail.y + 54, 1, p.quiet);
    text(renderer, "Add one below.", l.rail.x + 14, l.rail.y + 72, 1, p.quiet);
  }
  round_frame(renderer, l.rail_footer, hovered == Action::AddServer ? p.line2 : p.line,
              p.panel, 6);
  text_left(renderer, "+  Add server", Rect{l.rail_footer.x + 10, l.rail_footer.y, l.rail_footer.w - 16, l.rail_footer.h},
            2, hovered == Action::AddServer ? p.text : p.muted);
  const int count = static_cast<int>(state.servers.servers.size());
  text(renderer, std::to_string(count) + (count == 1 ? " profile" : " profiles"),
       l.rail.x + 10, l.rail.y + l.rail.h - 16, 1, p.quiet);

  if (selected == nullptr) {
    draw_empty_scene(renderer, l.scene, p);
    draw_button(renderer, l.play, "Add server", ButtonStyle::Primary, true,
                hovered == Action::AddServer, p);
    return;
  }
  draw_scene(renderer, l.scene, *selected, p);
  draw_button(renderer, l.check, "Check", ButtonStyle::Secondary, true,
              hovered == Action::Check, p);
  draw_button(renderer, l.play, "Play", ButtonStyle::Primary, true, hovered == Action::Play, p);
  draw_status_strip(renderer, l.status, state, *selected, p);
  draw_pack_strip(renderer, l.pack, l, state, *selected, hovered, p);

  round_frame(renderer, l.lower, p.line, p.panel, 7);
  text(renderer, "Recent activity", l.lower.x + 16, l.lower.y + 14, 2, p.text);
  const std::string event = selected->last_event.empty() ? "No launcher activity yet."
                                                          : selected->last_event;
  text(renderer, fit_text(event, l.lower.w - 32, 1), l.lower.x + 16, l.lower.y + 42, 1,
       selected->last_error.empty() ? p.muted : p.warning);
  if (!selected->last_error.empty())
    text(renderer, fit_text(selected->last_error, l.lower.w - 32, 1), l.lower.x + 16,
         l.lower.y + 58, 1, p.warning);
  const std::string profile = "Profile  " + server_address(*selected);
  text(renderer, fit_text(profile, l.lower.w - 32, 1), l.lower.x + 16, l.lower.y + 84, 1,
       p.quiet);
  const std::string cache = "Cache  " + display_path(state.settings.cache_path);
  text(renderer, fit_text(cache, l.lower.w - 32, 1), l.lower.x + 16, l.lower.y + 102, 1,
       p.quiet);
  if (state.operation)
    text(renderer, fit_text(state.operation_label, l.lower.w - 32, 1), l.lower.x + 16,
         l.lower.y + l.lower.h - 22, 1, p.accent);
}

void draw_servers(SDL_Renderer* renderer, const WorkLayout& l, const UiState& state,
                  Action hovered, const Palette& p) {
  const int x = kSidebarWidth + kContentPadding;
  text(renderer, "Servers", x, kTopbarHeight + 28, 4, p.text);
  text(renderer, "One profile per address. Check a server to probe its content.", x,
       kTopbarHeight + 66, 2, p.muted);
  draw_button(renderer, l.page_add, "+  Add server", ButtonStyle::Primary, true,
              hovered == Action::AddServer, p);
  draw_button(renderer, l.page_remove, "Remove", ButtonStyle::Quiet,
              selected_server(state.servers) != nullptr, hovered == Action::RemoveServer, p);

  const Rect header{x, l.table_rows.front().rect.y - 36, l.page_add.x + l.page_add.w - x, 34};
  fill(renderer, header, p.panel);
  line(renderer, header.x, header.y + header.h - 1, header.x + header.w, header.y + header.h - 1,
       p.line);
  const int col_name = x + 16;
  const int col_address = x + static_cast<int>(header.w * 0.35f);
  const int col_content = x + static_cast<int>(header.w * 0.57f);
  const int col_played = x + static_cast<int>(header.w * 0.77f);
  text(renderer, "Server", col_name, header.y + 11, 1, p.quiet);
  text(renderer, "Address", col_address, header.y + 11, 1, p.quiet);
  text(renderer, "Content", col_content, header.y + 11, 1, p.quiet);
  text(renderer, "Last played", col_played, header.y + 11, 1, p.quiet);

  const ServerProfile* selected = selected_server(state.servers);
  int index = 0;
  for (const ServerProfile& server : state.servers.servers) {
    if (index >= static_cast<int>(l.table_rows.size()))
      break;
    const Rect row = l.table_rows[index++].rect;
    const bool is_selected = selected != nullptr && server_key(server) == server_key(*selected);
    if (is_selected)
      fill(renderer, row, p.selected);
    else if (state.hovered_server == server_key(server))
      fill(renderer, row, p.hover);
    if (is_selected)
      fill(renderer, Rect{row.x, row.y + 8, 2, row.h - 16}, p.accent);
    draw_server_cover(renderer, Rect{row.x + 16, row.y + 12, 32, 32}, server, p);
    text(renderer, fit_text(server.name, col_address - col_name - 54, 2), col_name + 44,
         row.y + 11, 2, p.text);
    text(renderer, status_label(server), col_name + 44, row.y + 33, 1,
         status_colour(server, p));
    text(renderer, fit_text(server_address(server), col_content - col_address - 16, 1),
         col_address, row.y + 20, 1, p.muted);
    const std::string content = server.pack_id.empty() ? content_label(state, server) : server.pack_id;
    const std::string detail = server.pack_id.empty()
                                   ? std::string{}
                                   : (content_short(state, server) == "Pack available"
                                          ? "not installed"
                                          : content_short(state, server));
    text(renderer, fit_text(content, col_played - col_content - 16, 1), col_content,
         row.y + (detail.empty() ? 20 : 11), 1, p.muted);
    if (!detail.empty())
      text(renderer, fit_text(detail, col_played - col_content - 16, 1), col_content,
           row.y + 29, 1, p.quiet);
    text(renderer, fit_text(relative_time(server.last_played_at), header.w - (col_played - x) - 20, 1),
         col_played, row.y + 20, 1, p.muted);
    line(renderer, row.x, row.y + row.h - 1, row.x + row.w, row.y + row.h - 1, p.line);
  }
  if (state.servers.servers.empty()) {
    text(renderer, "No server profiles yet.", x + 16, l.table_rows.front().rect.y + 22, 1,
         p.quiet);
  }
  round_frame(renderer, l.table_add, hovered == Action::AddServer ? p.line2 : p.line, p.panel, 7);
  text_left(renderer, "+  Add server",
            Rect{l.table_add.x + 16, l.table_add.y, l.table_add.w - 20, l.table_add.h}, 1,
            hovered == Action::AddServer ? p.text : p.muted);
}

std::vector<RevisionInfo> server_revisions(const UiState& state, const ServerProfile& server) {
  return installed_revisions(server_profile_path(state.settings.cache_path, server));
}

void draw_content(SDL_Renderer* renderer, const WorkLayout& l, const UiState& state,
                  Action hovered, const Palette& p) {
  const int x = kSidebarWidth + kContentPadding;
  const ServerProfile* server = selected_server(state.servers);
  text(renderer, "Content", x, kTopbarHeight + 28, 4, p.text);
  text(renderer, server == nullptr ? "Select a server first."
                                  : "Verified revisions for " + server->name + " · " + server_address(*server),
       x, kTopbarHeight + 66, 2, p.muted);

  round_frame(renderer, l.card, p.line, p.panel, 8);
  text(renderer, "Content pack", l.card.x + 20, l.card.y + 18, 2, p.text);
  if (server == nullptr) {
    text(renderer, "No server selected.", l.card.x + 20, l.card.y + 62, 2, p.quiet);
    return;
  }
  const std::string active = active_revision(server_profile_path(state.settings.cache_path, *server));
  const std::string pack_name = server->pack_id.empty() ? "Vanilla profile"
                                                        : server->pack_id + " " + server->pack_version;
  text(renderer, fit_text(pack_name, l.card.w - 40, 3), l.card.x + 20, l.card.y + 50, 3, p.text);
  std::string state_text;
  if (active.empty())
    state_text = server->pack_id.empty() ? "No content pack advertised" : "Not installed";
  else if (!server->pack_sha256.empty() && active != server->pack_sha256)
    state_text = "Update available · " + short_hash(server->pack_sha256);
  else
    state_text = "Active revision " + short_hash(active);
  text(renderer, fit_text(state_text, l.card.w - 40, 1), l.card.x + 20, l.card.y + 92, 1,
       server->last_error.empty() ? p.accent : p.warning);
  line(renderer, l.card.x + 20, l.card.y + 120, l.card.x + l.card.w - 20, l.card.y + 120, p.line);
  const char* labels[] = {"Active revision", "Advertised revision", "Policy", "Profile"};
  const std::string values[] = {
      active.empty() ? "Vanilla (no active pack)" : short_hash(active),
      server->pack_sha256.empty() ? "Nothing advertised" : short_hash(server->pack_sha256),
      server->pack_id.empty() ? "No pack" : (server->pack_required ? "Required" : "Optional"),
      server_address(*server)};
  for (int i = 0; i < 4; ++i) {
    const int y = l.card.y + 136 + i * 26;
    text(renderer, labels[i], l.card.x + 20, y, 1, p.quiet);
    text(renderer, fit_text(values[i], l.card.w - 180, 1), l.card.x + 160, y, 1,
         i == 0 && active.empty() ? p.muted : p.text);
  }
  draw_button(renderer, l.content_check, "Check", ButtonStyle::Secondary, true,
              hovered == Action::Check, p);
  draw_button(renderer, l.content_install, server->pack_id.empty() ? "Check" : "Install / Update",
              ButtonStyle::Secondary, true, hovered == Action::Install, p);
  draw_button(renderer, l.content_play, "Play", ButtonStyle::Primary, true,
              hovered == Action::Play, p);

  round_frame(renderer, l.revisions, p.line, p.panel, 8);
  text(renderer, "Installed revisions", l.revisions.x + 18, l.revisions.y + 18, 2, p.text);
  text(renderer, fit_text("Newest first · active after a clean exit", l.revisions.w - 36, 1),
       l.revisions.x + 18, l.revisions.y + 42, 1, p.quiet);
  const std::vector<RevisionInfo> revisions = server_revisions(state, *server);
  if (revisions.empty()) {
    text(renderer, "No verified revisions yet.", l.revisions.x + 18, l.revisions.y + 78, 1,
         p.quiet);
  } else {
    int index = 0;
    for (auto it = revisions.rbegin(); it != revisions.rend() && index < 5; ++it, ++index) {
      const int y = l.revisions.y + 70 + index * 42;
      if (it->active) {
        round_fill(renderer, Rect{l.revisions.x + 12, y - 4, l.revisions.w - 24, 34}, p.selected, 5);
        fill(renderer, Rect{l.revisions.x + 12, y + 3, 2, 20}, p.accent);
      }
      text(renderer, short_hash(it->sha256), l.revisions.x + 24, y + 2, 1, p.text);
      text(renderer, it->active ? "active now" : relative_time(it->modified_at),
           l.revisions.x + 24, y + 18, 1, it->active ? p.accent : p.quiet);
    }
  }
  draw_button(renderer, l.content_rollback, "Roll back", ButtonStyle::Quiet, !revisions.empty(),
              hovered == Action::Rollback, p);
  draw_button(renderer, l.content_remove, "Remove", ButtonStyle::Quiet, !revisions.empty(),
              hovered == Action::RemovePack, p);
  if (state.operation)
    text(renderer, fit_text(state.operation_label, l.card.w - 40, 1), l.card.x + 20,
         l.card.y + l.card.h - 66, 1, p.accent);
}

void draw_settings(SDL_Renderer* renderer, const Layout& l, const UiState& state,
                   Action hovered, const Palette& p) {
  const int x = l.content_x;
  text(renderer, "Settings", x, l.title_y, 4, p.text);
  text(renderer, "Manage your local client, profile, and cache.", x, l.title_y + 38, 2,
       p.muted);

  draw_section_title(renderer, "Appearance", x, l.appearance_y, p);
  text_left(renderer, "Theme", Rect{x, l.theme_y, l.control_x - x - 20, 40}, 2, p.text);
  draw_theme_card(renderer, l.theme[0], Theme::Default,
                  state.settings.theme == Theme::Default, hovered == Action::ThemeDefault, p);
  draw_theme_card(renderer, l.theme[1], Theme::ShallowBlue,
                  state.settings.theme == Theme::ShallowBlue,
                  hovered == Action::ThemeShallow, p);

  text_left(renderer, "Accent", Rect{x, l.accent_y, l.control_x - x - 20, kRowHeight}, 2,
            p.text);
  const std::string accent = effective_accent(state.settings);
  static constexpr const char* kPresets[] = {"#e58a61", "#d9a441", "#88a86a", "#6fc6d8",
                                             "#b49ad9"};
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
  draw_text_field(renderer, l.accent_hex,
                  upper_hex(accent_focused ? state.accent_buffer : accent), accent_focused, p);
  if (!state.settings.accent.empty()) {
    const bool reset_hovered = hovered == Action::AccentReset;
    round_frame(renderer, l.accent_reset, reset_hovered ? p.line2 : p.line,
                reset_hovered ? p.panel3 : p.panel, 6);
    text_centred(renderer, "Reset", l.accent_reset, 2, p.muted);
  }

  draw_divider(renderer, x, l.client_y - 18, l.content_right - x, p);
  draw_section_title(renderer, "Client", x, l.client_y, p);
  text_left(renderer, "Client executable",
            Rect{x, l.client_y + 28, l.control_x - x - 20, kRowHeight}, 2, p.text);
  draw_path_field(renderer, l.client_input, l.client_browse,
                  state.focus == Field::ClientPath
                      ? std::string_view(state.settings.client_executable)
                      : std::string_view(display_path(state.settings.client_executable)),
                  state.focus == Field::ClientPath, hovered == Action::ClientBrowse, p);
  text_left(renderer, "Offline name", Rect{x, l.client_y + 74, l.control_x - x - 20, kRowHeight},
            2, p.text);
  draw_text_field(renderer, l.name_input, state.settings.offline_name,
                  state.focus == Field::OfflineName, p);

  draw_divider(renderer, x, l.storage_y - 18, l.content_right - x, p);
  draw_section_title(renderer, "Storage", x, l.storage_y, p);
  text_left(renderer, "Cache location",
            Rect{x, l.storage_y + 28, l.control_x - x - 20, kRowHeight}, 2, p.text);
  draw_path_field(renderer, l.cache_input, l.cache_browse,
                  state.focus == Field::CachePath
                      ? std::string_view(state.settings.cache_path)
                      : std::string_view(display_path(state.settings.cache_path)),
                  state.focus == Field::CachePath, hovered == Action::CacheBrowse, p);
  text(renderer, "Changes save automatically.", x, l.height - 56, 1, p.quiet);
}

void draw_modal(SDL_Renderer* renderer, int width, int height, const UiState& state,
                const Palette& p) {
  if (state.modal == Modal::None)
    return;
  fill_alpha(renderer, Rect{0, 0, width, height}, p.bg, 190);
  if (state.modal == Modal::AddServer) {
    const ModalLayout m = make_modal_layout(width, height);
    round_frame(renderer, m.card, p.line2, p.panel, 10);
    text(renderer, "Add a server", m.card.x + 24, m.card.y + 22, 3, p.text);
    text(renderer, "Probe its content after adding.", m.card.x + 24, m.card.y + 52, 1,
         p.muted);
    text(renderer, "Name", m.card.x + 24, m.card.y + 68, 1, p.quiet);
    text(renderer, "Host", m.name.x, m.host.y - 16, 1, p.quiet);
    text(renderer, "Port", m.port.x, m.port.y - 16, 1, p.quiet);
    draw_text_field(renderer, m.name, state.add_name, state.add_focus == 0, p);
    draw_text_field(renderer, m.host, state.add_host, state.add_focus == 1, p);
    draw_text_field(renderer, m.port, state.add_port, state.add_focus == 2, p);
    text(renderer, "The server profile is stored locally; the cache is shared with the client.",
         m.card.x + 24, m.host.y + 46, 1, p.quiet);
    if (!state.modal_error.empty())
      text(renderer, fit_text(state.modal_error, m.card.w - 48, 1), m.card.x + 24,
           m.card.y + 204, 1, p.warning);
    draw_button(renderer, m.cancel, "Cancel", ButtonStyle::Quiet, true, false, p);
    draw_button(renderer, m.submit, "Add server", ButtonStyle::Primary, true, false, p);
  } else if (state.modal == Modal::RemoveServer) {
    const Rect card{(width - 420) / 2, (height - 190) / 2, 420, 190};
    round_frame(renderer, card, p.line2, p.panel, 10);
    text(renderer, "Remove server?", card.x + 22, card.y + 20, 3, p.text);
    const ServerProfile* server = find_server(state.servers, state.pending_remove);
    text(renderer, server != nullptr ? server->name : "This server", card.x + 22,
         card.y + 55, 2, p.text);
    text(renderer, "The profile metadata is removed. Installed revisions stay in the cache.",
         card.x + 22, card.y + 84, 1, p.muted);
    const Rect cancel{card.x + card.w - 208, card.y + card.h - 50, 88, 32};
    const Rect confirm{card.x + card.w - 112, cancel.y, 90, 32};
    draw_button(renderer, cancel, "Cancel", ButtonStyle::Quiet, true, false, p);
    draw_button(renderer, confirm, "Remove", ButtonStyle::Primary, true, false, p);
  }
}

void draw_status_footer(SDL_Renderer* renderer, const Layout& l, const UiState& state,
                        const Palette& p) {
  const std::string left = state.operation ? state.operation_label
                                           : (state.status.empty() ? "" : state.status);
  if (!left.empty()) {
    text(renderer, fit_text(left, l.content_right - l.content_x - 220, 1), l.content_x,
         l.height - 28, 1, state.status_error ? p.warning : p.quiet);
  }
  std::string right;
  if (state.view == View::Settings)
    right = display_path(state.settings_path.string());
  else if (const ServerProfile* server = selected_server(state.servers))
    right = server_address(*server);
  if (!right.empty()) {
    const std::string shown = fit_text(right, 240, 1);
    text(renderer, shown, l.content_right - string_width(shown, 1), l.height - 28, 1, p.quiet);
  }
}

void draw_ui(SDL_Renderer* renderer, const Layout& l, const UiState& state) {
  const Palette p = make_palette(state.settings.theme, effective_accent(state.settings));
  fill(renderer, Rect{0, 0, l.width, l.height}, p.bg);
  fill(renderer, Rect{kSidebarWidth, 0, l.width - kSidebarWidth, l.height}, p.app);
  draw_sidebar(renderer, l, state, p, state.hovered);
  draw_topbar(renderer, l, state, p);
  const WorkLayout work = make_work_layout(state.view, l.width, l.height);
  switch (state.view) {
    case View::Home:
      draw_home(renderer, work, state, state.hovered, p);
      break;
    case View::Servers:
      draw_servers(renderer, work, state, state.hovered, p);
      break;
    case View::Content:
      draw_content(renderer, work, state, state.hovered, p);
      break;
    case View::Settings:
      draw_settings(renderer, l, state, state.hovered, p);
      break;
  }
  draw_status_footer(renderer, l, state, p);
  draw_modal(renderer, l.width, l.height, state, p);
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
  return {};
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

std::string shell_quote(std::string_view value) {
  std::string out = "'";
  for (const char ch : value) {
    if (ch == '\'')
      out += "'\\''";
    else
      out.push_back(ch);
  }
  out.push_back('\'');
  return out;
}

std::string resolve_tool(const UiState& state, std::string_view configured) {
  const std::filesystem::path candidate(configured);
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
  std::string name = trim_copy(state.settings.offline_name);
  if (name.empty())
    name = "Alex";
  if (name.size() > 16)
    name.resize(16);
  return name;
}

std::string core_join_command(const UiState& state, const ServerProfile& server) {
  const std::string cache = state.settings.cache_path.empty()
                                ? default_cache_path().string()
                                : state.settings.cache_path;
  return shell_quote(resolve_tool(state, "plusmc-launch")) + " --host " +
         shell_quote(server.host) + " --port " + std::to_string(server.port) +
         " --name " + shell_quote(core_player_name(state)) + " --cache " +
         shell_quote(cache);
}

struct CommandResult {
  int exit_code = -1;
  std::string output;
};

CommandResult run_command(const std::string& command) {
  CommandResult result;
  FILE* pipe = popen((command + " 2>&1").c_str(), "r");
  if (pipe == nullptr) {
    result.output = "cannot start the launcher engine";
    return result;
  }
  char buffer[4096];
  while (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
    result.output.append(buffer);
    if (result.output.size() > 512 * 1024)
      result.output.erase(0, result.output.size() - 256 * 1024);
  }
  const int status = pclose(pipe);
#if defined(_WIN32)
  result.exit_code = status;
#else
  if (status == -1)
    result.exit_code = -1;
  else if (WIFEXITED(status))
    result.exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status))
    result.exit_code = 128 + WTERMSIG(status);
  else
    result.exit_code = 1;
#endif
  return result;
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
  return result.exit_code == 127 ? "the launcher engine was not found"
                                 : "the launcher engine reported exit code " +
                                       std::to_string(result.exit_code);
}

void start_operation(UiState* state, OperationKind kind, ServerProfile* server) {
  if (state->operation) {
    state->status = "Wait for the current operation to finish.";
    state->status_error = false;
    return;
  }
  if (server == nullptr) {
    state->status = "Add or select a server first.";
    state->status_error = true;
    return;
  }
  std::string command = core_join_command(*state, *server);
  std::string label;
  switch (kind) {
    case OperationKind::Probe:
      command += " --json --timeout 5000";
      label = "Checking " + server->name + "...";
      break;
    case OperationKind::Install:
      command += " --accept --json";
      label = "Installing content for " + server->name + "...";
      break;
    case OperationKind::Play: {
      const std::string client = resolve_tool(*state, state->settings.client_executable);
      command += " --accept --json --launch " + shell_quote(client) + " --launch-arg --window";
      label = "Playing " + server->name + "...";
      break;
    }
    case OperationKind::Rollback:
      command += " --rollback --json";
      label = "Rolling back " + server->name + "...";
      break;
    case OperationKind::RemovePack:
      command += " --remove --json";
      label = "Removing the active revision...";
      break;
  }

  auto operation = std::make_shared<Operation>();
  operation->kind = kind;
  operation->server_key = server_key(*server);
  operation->label = label;
  operation->command = command;
  state->operation = operation;
  state->operation_label = label;
  state->status.clear();
  state->status_error = false;
  operation->thread = std::thread([operation, command]() {
    const CommandResult result = run_command(command);
    std::lock_guard<std::mutex> lock(operation->mutex);
    operation->output = result.output;
    operation->exit_code = result.exit_code;
    operation->done = true;
  });
  operation->thread.detach();
}

void finish_operation(UiState* state) {
  if (!state->operation)
    return;
  Operation& operation = *state->operation;
  {
    std::lock_guard<std::mutex> lock(operation.mutex);
    if (!operation.done)
      return;
  }
  std::string output;
  int exit_code = -1;
  {
    std::lock_guard<std::mutex> lock(operation.mutex);
    output = operation.output;
    exit_code = operation.exit_code;
  }
  const OperationKind kind = operation.kind;
  const std::string key = operation.server_key;
  state->operation.reset();
  state->operation_label.clear();
  CommandResult result{exit_code, output};
  const std::optional<pj::J> report = parse_report(output);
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
      server->last_event = "Content check found a verified pack.";
      const pj::J* packs = report->find("packs");
      if (packs != nullptr && packs->is_array() && !packs->array_items().empty()) {
        const pj::J& pack = packs->array_items().front();
        server->pack_id = report_string(pack, "id");
        server->pack_version = report_string(pack, "version");
        server->pack_sha256 = report_string(pack, "sha256");
      }
      server->pack_required = report_bool(*report, "required");
      state->status = server->pack_id.empty() ? "Content check completed." : "Content pack is available.";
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
      if (!report_string(*report, "active").empty())
        server->pack_sha256 = report_string(*report, "active");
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
      state->status = server->last_error;
      state->status_error = true;
    }
  } else if (kind == OperationKind::Play) {
    const bool launched = report && report_bool(*report, "launched");
    if (launched) {
      const int client_exit = report->find("exit_code") != nullptr && report->find("exit_code")->is_number()
                                  ? static_cast<int>(report->find("exit_code")->as_int())
                                  : exit_code;
      server->last_status = "online";
      server->last_error.clear();
      server->last_played_at = static_cast<std::int64_t>(std::time(nullptr));
      server->last_event = client_exit == 0 ? "Client session ended cleanly." : "Client session ended with code " + std::to_string(client_exit) + ".";
      state->status = client_exit == 0 ? "Client closed cleanly." : "Client exited with code " + std::to_string(client_exit) + ".";
      state->status_error = false;
    } else {
      server->last_error = report_error(result, report);
      server->last_event = "Launch failed.";
      state->status = server->last_error;
      state->status_error = true;
    }
  } else if (kind == OperationKind::Rollback) {
    if (report && report_bool(*report, "ok")) {
      server->last_event = "Rolled back to the previous active revision.";
      server->last_error.clear();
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
      state->status = "The active revision was removed.";
      state->status_error = false;
    } else {
      server->last_error = report_error(result, report);
      state->status = server->last_error;
      state->status_error = true;
    }
  }
  persist_servers(state);
}

void poll_operation(UiState* state) {
  finish_operation(state);
}

void open_add_modal(UiState* state) {
  if (!commit_field(state))
    return;
  state->modal = Modal::AddServer;
  state->add_name.clear();
  state->add_host = "127.0.0.1";
  state->add_port = "25565";
  state->add_focus = 0;
  state->modal_error.clear();
  state->status.clear();
  state->status_error = false;
}

void submit_add(UiState* state) {
  const std::string name = trim_copy(state->add_name);
  const std::string host = trim_copy(state->add_host);
  const std::string port_text = trim_copy(state->add_port);
  if (host.empty()) {
    state->modal_error = "A host is required.";
    return;
  }
  int port = 0;
  for (const char ch : port_text) {
    if (ch < '0' || ch > '9') {
      state->modal_error = "The port must be a number from 1 to 65535.";
      return;
    }
    port = port * 10 + (ch - '0');
    if (port > 65535) {
      state->modal_error = "The port must be a number from 1 to 65535.";
      return;
    }
  }
  if (port <= 0) {
    state->modal_error = "The port must be a number from 1 to 65535.";
    return;
  }
  ServerProfile server;
  server.name = name.empty() ? host : name;
  server.host = host;
  server.port = static_cast<std::uint16_t>(port);
  server.description = "Added in the launcher";
  if (find_server(state->servers, server_key(server)) != nullptr) {
    state->modal_error = "That address is already in the server list.";
    return;
  }
  state->servers.servers.push_back(server);
  state->servers.selected = server_key(server);
  state->modal = Modal::None;
  state->view = View::Home;
  persist_servers(state);
  server = *find_server(state->servers, state->servers.selected);
  state->status = "Added " + server.name + ". Checking its content...";
  state->status_error = false;
  start_operation(state, OperationKind::Probe, find_server(state->servers, state->servers.selected));
}

void open_remove_modal(UiState* state) {
  const ServerProfile* server = selected_server(state->servers);
  if (server == nullptr) {
    state->status = "There is no server to remove.";
    state->status_error = false;
    return;
  }
  state->pending_remove = server_key(*server);
  state->modal = Modal::RemoveServer;
  state->status.clear();
  state->status_error = false;
}

void confirm_remove(UiState* state) {
  if (state->pending_remove.empty())
    return;
  const auto begin = state->servers.servers.begin();
  state->servers.servers.erase(
      std::remove_if(begin, state->servers.servers.end(),
                     [&](const ServerProfile& server) {
                       return server_key(server) == state->pending_remove;
                     }),
      state->servers.servers.end());
  state->servers.selected = state->servers.servers.empty()
                                ? std::string{}
                                : server_key(state->servers.servers.front());
  state->pending_remove.clear();
  state->modal = Modal::None;
  persist_servers(state);
  state->status = "Server removed. Cached revisions were kept.";
  state->status_error = false;
}

void navigate(UiState* state, View view) {
  if (state->focus != Field::None && !commit_field(state))
    return;
  state->view = view;
  state->status.clear();
  state->status_error = false;
}

void modal_click(UiState* state, int width, int height, float x, float y) {
  if (state->modal == Modal::AddServer) {
    const ModalLayout m = make_modal_layout(width, height);
    if (m.cancel.contains(x, y)) {
      state->modal = Modal::None;
      state->modal_error.clear();
    } else if (m.submit.contains(x, y)) {
      submit_add(state);
    } else if (m.name.contains(x, y)) {
      state->add_focus = 0;
    } else if (m.host.contains(x, y)) {
      state->add_focus = 1;
    } else if (m.port.contains(x, y)) {
      state->add_focus = 2;
    }
    return;
  }
  if (state->modal == Modal::RemoveServer) {
    const Rect card{(width - 420) / 2, (height - 190) / 2, 420, 190};
    const Rect cancel{card.x + card.w - 208, card.y + card.h - 50, 88, 32};
    const Rect confirm{card.x + card.w - 112, cancel.y, 90, 32};
    if (cancel.contains(x, y)) {
      state->modal = Modal::None;
      state->pending_remove.clear();
    } else if (confirm.contains(x, y)) {
      confirm_remove(state);
    }
  }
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
  state->dialog = target;
  state->status = target == DialogTarget::Client ? "Choose a client executable..."
                                                 : "Choose a cache folder...";
  state->status_error = false;
  const std::string initial =
      target == DialogTarget::Client ? state->settings.client_executable
                                     : state->settings.cache_path;
  if (target == DialogTarget::Client) {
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
  if (target == DialogTarget::Client)
    state->settings.client_executable = path;
  else
    state->settings.cache_path = path;
  save(state);
}

void handle_action(UiState* state, Action action, SDL_Window* window) {
  if (action == Action::None) {
    if (state->focus != Field::None)
      commit_field(state);
    return;
  }
  if (action == Action::NavHome) {
    navigate(state, View::Home);
    return;
  }
  if (action == Action::NavServers) {
    navigate(state, View::Servers);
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
  if (action == Action::AddServer) {
    open_add_modal(state);
    return;
  }
  if (action == Action::AddCancel) {
    state->modal = Modal::None;
    state->modal_error.clear();
    return;
  }
  if (action == Action::AddSubmit) {
    submit_add(state);
    return;
  }
  if (action == Action::RemoveServer) {
    open_remove_modal(state);
    return;
  }
  if (action == Action::RemoveCancel) {
    state->modal = Modal::None;
    state->pending_remove.clear();
    return;
  }
  if (action == Action::RemoveConfirm) {
    confirm_remove(state);
    return;
  }
  if (action == Action::Manage) {
    navigate(state, View::Content);
    return;
  }
  if (action == Action::Play) {
    ServerProfile* server = selected_server(state->servers);
    if (server == nullptr) {
      open_add_modal(state);
      return;
    }
    start_operation(state, OperationKind::Play, server);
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
  if (action == Action::Rollback) {
    start_operation(state, OperationKind::Rollback, selected_server(state->servers));
    return;
  }
  if (action == Action::RemovePack) {
    start_operation(state, OperationKind::RemovePack, selected_server(state->servers));
    return;
  }
  if (state->view != View::Settings)
    return;
  if (action == Action::ThemeDefault || action == Action::ThemeShallow) {
    if (!commit_field(state))
      return;
    state->settings.theme =
        action == Action::ThemeShallow ? Theme::ShallowBlue : Theme::Default;
    save(state);
    return;
  }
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
  if (state->modal == Modal::AddServer) {
    std::string* value = state->add_focus == 0 ? &state->add_name
                           : state->add_focus == 1 ? &state->add_host
                                                   : &state->add_port;
    const std::size_t limit = state->add_focus == 2 ? 5 : 160;
    for (const char ch : input) {
      if (value->size() >= limit)
        break;
      if (state->add_focus == 2 && (ch < '0' || ch > '9'))
        continue;
      value->push_back(ch);
    }
    state->modal_error.clear();
    return;
  }
  if (state->focus == Field::None)
    return;
  if (state->focus == Field::AccentHex) {
    for (const char ch : input) {
      if (state->accent_buffer.size() >= 7)
        break;
      if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
          (ch >= 'A' && ch <= 'F') ||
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
    value->append(input);
    save(state);
  }
}

void handle_backspace(UiState* state) {
  if (state->modal == Modal::AddServer) {
    std::string* value = state->add_focus == 0 ? &state->add_name
                           : state->add_focus == 1 ? &state->add_host
                                                   : &state->add_port;
    if (!value->empty())
      value->pop_back();
    state->modal_error.clear();
    return;
  }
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
  if (state->modal == Modal::AddServer) {
    switch (key.key) {
      case SDLK_ESCAPE:
        state->modal = Modal::None;
        state->modal_error.clear();
        break;
      case SDLK_RETURN:
      case SDLK_KP_ENTER:
        submit_add(state);
        break;
      case SDLK_TAB: {
        const bool backwards = (key.mod & SDL_KMOD_SHIFT) != 0;
        state->add_focus = (state->add_focus + (backwards ? 2 : 1)) % 3;
        break;
      }
      case SDLK_BACKSPACE:
        handle_backspace(state);
        break;
      default:
        break;
    }
    return;
  }
  if (state->modal == Modal::RemoveServer) {
    if (key.key == SDLK_ESCAPE) {
      state->modal = Modal::None;
      state->pending_remove.clear();
    } else if (key.key == SDLK_RETURN || key.key == SDLK_KP_ENTER) {
      confirm_remove(state);
    }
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

void fill_work_keys(WorkLayout* work, const UiState& state) {
  for (std::size_t i = 0; i < state.servers.servers.size(); ++i) {
    const std::string key = server_key(state.servers.servers[i]);
    if (i < work->rail_rows.size())
      work->rail_rows[i].key = key;
    if (i < work->table_rows.size())
      work->table_rows[i].key = key;
  }
}

void handle_mouse_motion(UiState* state, int width, int height, float x, float y) {
  state->hovered = Action::None;
  state->hovered_server.clear();
  if (state->modal != Modal::None)
    return;
  const Action nav = nav_at(width, height, x, y);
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
  fill_work_keys(&work, *state);
  std::string key;
  const Action action = work_hit(work, state->view, x, y, &key);
  if (action == Action::ServerRow)
    state->hovered_server = key;
  else
    state->hovered = action;
}

void handle_mouse_down(UiState* state, int width, int height, float x, float y) {
  if (state->modal != Modal::None) {
    modal_click(state, width, height, x, y);
    return;
  }
  const Action nav = nav_at(width, height, x, y);
  if (nav != Action::None) {
    handle_action(state, nav, nullptr);
    return;
  }
  if (state->view == View::Settings) {
    const Layout layout = make_layout(width, height);
    handle_action(state, hit_test(layout, x, y), nullptr);
    return;
  }
  WorkLayout work = make_work_layout(state->view, width, height);
  fill_work_keys(&work, *state);
  std::string key;
  const Action action = work_hit(work, state->view, x, y, &key);
  if (action == Action::ServerRow) {
    if (!key.empty()) {
      state->servers.selected = key;
      persist_servers(state);
      if (state->view == View::Servers) {
        state->view = View::Home;
        state->status.clear();
        state->status_error = false;
      }
    }
    return;
  }
  if (action == Action::Play && selected_server(state->servers) == nullptr) {
    open_add_modal(state);
    return;
  }
  handle_action(state, action, nullptr);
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

int run_launcher(const LauncherOptions& options, std::string* error) {
  if (options.width < 900 || options.height < 700) {
    if (error != nullptr)
      *error = "the launcher needs at least a 900x700 window";
    return 2;
  }

  UiState state;
  state.settings_path = options.settings_path.empty() ? default_settings_path()
                                                     : options.settings_path;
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
  if (options.initial_view == "servers")
    state.view = View::Servers;
  else if (options.initial_view == "content")
    state.view = View::Content;
  else if (options.initial_view == "settings")
    state.view = View::Settings;
  if (options.open_add_server)
    open_add_modal(&state);
  std::error_code servers_exists_error;
  if (!std::filesystem::exists(state.servers_path, servers_exists_error) &&
      !servers_exists_error) {
    std::string save_error;
    if (!save_servers(state.servers_path, state.servers, &save_error) &&
        state.status.empty()) {
      state.status = save_error;
      state.status_error = true;
    }
  }

  if (!SDL_Init(SDL_INIT_VIDEO)) {
    if (error != nullptr)
      *error = std::string("cannot initialise SDL video: ") + SDL_GetError();
    return 1;
  }

  SDL_Surface* surface =
      SDL_CreateSurface(options.width, options.height, SDL_PIXELFORMAT_ARGB8888);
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
    window = SDL_CreateWindow("+MC launcher", options.width, options.height, 0);
    if (window == nullptr) {
      if (error != nullptr)
        *error = std::string("cannot open the launcher window: ") + SDL_GetError();
      SDL_DestroyRenderer(renderer);
      SDL_DestroySurface(surface);
      SDL_Quit();
      return 1;
    }
    SDL_StartTextInput(window);
  }

  if (!text_renderer().init(renderer))
    std::fprintf(stderr, "plusmc-launcher: native text face unavailable; using the pixel face\n");

  const Layout layout = make_layout(options.width, options.height);
  int frames = 0;
  const bool smoke = !options.screenshot.empty();
  bool quit = false;
  while (!quit) {
    poll_operation(&state);
    receive_dialog(&state);

    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      if (event.type == SDL_EVENT_QUIT) {
        quit = true;
      } else if (event.type == SDL_EVENT_MOUSE_MOTION) {
        handle_mouse_motion(&state, options.width, options.height, event.motion.x,
                            event.motion.y);
      } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                 event.button.button == SDL_BUTTON_LEFT) {
        handle_mouse_down(&state, options.width, options.height, event.button.x,
                          event.button.y);
      } else if (event.type == SDL_EVENT_TEXT_INPUT) {
        handle_text_input(&state, event.text.text);
      } else if (event.type == SDL_EVENT_KEY_DOWN) {
        handle_key(&state, event.key);
      }
    }
    if (state.quit)
      quit = true;

    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0xFF);
    SDL_RenderClear(renderer);
    draw_ui(renderer, layout, state);
    SDL_RenderPresent(renderer);
    ++frames;

    if (window != nullptr) {
      SDL_Surface* screen = SDL_GetWindowSurface(window);
      if (screen != nullptr) {
        SDL_BlitSurface(surface, nullptr, screen, nullptr);
        SDL_UpdateWindowSurface(window);
      }
      SDL_Delay(16);
    }

    if (smoke)
      break;
    if (options.frames > 0 && frames >= options.frames)
      break;
  }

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
