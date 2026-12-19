// SPDX-License-Identifier: GPL-3.0-or-later
#include "multiplayer.h"

#include <algorithm>
#include <charconv>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace mc::client {
namespace {
std::string address(const launcher::ServerProfile& server) {
  auto text = server.host.find(':') == std::string::npos ? server.host : "[" + server.host + "]";
  if (server.port != 25565)
    text += ":" + std::to_string(server.port);
  return text;
}

bool parse_address(std::string_view text, launcher::ServerProfile& server) {
  auto host = text;
  auto colon = text.find(':');
  if (text.starts_with('[') || colon != text.rfind(':')) {
    if (text.starts_with('[')) {
      const auto end = text.find(']');
      if (end == text.npos)
        return false;
      host = text.substr(1, end - 1);
      colon = end + 1;
      if (colon == text.size())
        colon = text.npos;
      else if (text[colon] != ':')
        return false;
    } else
      colon = text.npos;
    in6_addr ip{};
    if (inet_pton(AF_INET6, std::string(host).c_str(), &ip) != 1)
      return false;
  } else {
    host = text.substr(0, colon);
    if (host.empty() || host.size() > 253 || host.front() == '-' || host.front() == '.' ||
        host.find("..") != host.npos ||
        host.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") != host.npos)
      return false;
  }
  if (colon != text.npos) {
    auto end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data() + colon + 1, end, server.port);
    if (ec != std::errc{} || ptr != end || !server.port)
      return false;
  }
  server.host = host;
  return true;
}
} // namespace

Multiplayer::Multiplayer(MenuState& menu, SDL_Window* window, int width, int height,
                         const std::filesystem::path& settings)
    : menu(menu), window(window), width(width), height(height), session(settings) {}

void Multiplayer::open() {
  const auto clock = menu.animation_seconds;
  menu = {};
  menu.animation_seconds = clock;
  menu.screen = MenuScreen::Multiplayer;
  if (session.reload(menu.status))
    sync();
}

void Multiplayer::sync() {
  menu.servers.clear();
  for (const auto& s : session.list().servers) {
    menu.servers.push_back({s.name, address(s),
                            s.last_status == "offline"      ? "Offline"
                            : s.last_status == "unknown"    ? ""
                            : s.last_status == "no-content" ? "Online"
                            : s.pack_required               ? "Mods required"
                                                            : "Optional mods"});
  }
  const int rows = menu_layout(width, height, menu.screen).visible_rows;
  menu.scroll = std::clamp(menu.scroll, 0, std::max(0, int(menu.servers.size()) - rows));
}

bool Multiplayer::select(int index) {
  if (index < 0 || index >= int(menu.servers.size()))
    return false;
  auto saved = session.list();
  auto key = server_key(saved.servers[index]);
  if (saved.selected != key) {
    saved.selected = key;
    if (!session.save(std::move(saved), menu.status))
      return false;
  } else if (!session.commit(menu.status)) {
    return false;
  }
  menu.server = index;
  menu.selected = -1;
  menu.status.clear();
  const int rows = menu_layout(width, height, menu.screen).visible_rows;
  menu.scroll = std::max(0, std::min(index, std::max(menu.scroll, index - rows + 1)));
  return true;
}

void Multiplayer::dialog(ServerDialog next) {
  menu.selected = menu.hovered = -1;
  menu.status.clear();
  menu.dialog = next;
  menu.field = -1;
  menu.name.clear();
  menu.address.clear();
  if (next == ServerDialog::Edit || next == ServerDialog::Delete) {
    const auto& row = menu.servers[menu.server];
    menu.name = row.name;
    menu.address = row.address;
  }
  if (next == ServerDialog::Add || next == ServerDialog::Edit)
    menu.field = 0;
  if (next == ServerDialog::Direct)
    menu.field = 1;
  if (window) {
    if (menu.field >= 0)
      SDL_StartTextInput(window);
    else
      SDL_StopTextInput(window);
  }
}

void Multiplayer::confirm() {
  if (menu.dialog == ServerDialog::Optional) {
    dialog(ServerDialog::None);
    session.join_without_pack();
    poll();
    return;
  }
  auto saved = session.list();
  int index = menu.server;
  if (menu.dialog == ServerDialog::Delete) {
    saved.servers.erase(saved.servers.begin() + index);
    saved.selected = saved.servers.empty() ? "" : server_key(saved.servers.front());
    index = -1;
  } else {
    launcher::ServerProfile server;
    if (!parse_address(menu.address, server)) {
      menu.status = "Enter a server address and an optional port (1-65535).";
      return;
    }
    server.name = menu.name.empty() ? server.host : menu.name;
    if (menu.dialog == ServerDialog::Direct) {
      dialog(ServerDialog::None);
      session.connect(server, true);
      poll();
      return;
    }
    const auto key = server_key(server);
    if (menu.dialog == ServerDialog::Edit && key == server_key(saved.servers[index])) {
      saved.servers[index].name = server.name; // Only a rename retains key and pack metadata.
    } else if (find_server(saved, key)) {
      menu.status = "That server is already on your list.";
      return;
    } else if (menu.dialog == ServerDialog::Edit) {
      saved.servers[index] = std::move(server);
    } else {
      index = int(saved.servers.size());
      saved.servers.push_back(std::move(server));
    }
    saved.selected = key;
  }
  if (!session.save(std::move(saved), menu.status))
    return;
  dialog(ServerDialog::None);
  sync();
  menu.server = index;
  if (index >= 0)
    select(index);
}

void Multiplayer::poll() {
  menu.status = session.poll();
  menu.busy = session.busy();
  menu.probing = session.probing();
  if (!menu.busy) {
    sync();
    if (session.optional_offer())
      dialog(ServerDialog::Optional);
  }
}

bool Multiplayer::activate(int button) {
  if (!menu_button_enabled(menu, button))
    return false;
  if (menu.dialog != ServerDialog::None) {
    if (button == 0)
      confirm();
    else
      dialog(ServerDialog::None);
    return false;
  }
  switch (button) {
  case 0:
    session.connect(session.list().servers[menu.server], false);
    poll();
    break;
  case 1:
    dialog(ServerDialog::Direct);
    break;
  case 2:
    dialog(ServerDialog::Add);
    break;
  case 3:
    dialog(ServerDialog::Edit);
    break;
  case 4:
    dialog(ServerDialog::Delete);
    break;
  case 5:
    menu.status.clear();
    if (session.reload(menu.status)) {
      menu.server = -1;
      sync();
      session.refresh();
      if (session.busy())
        poll();
    }
    break;
  case 6:
    session.cancel_probe();
    return true;
  }
  return false;
}

bool Multiplayer::event(const SDL_Event& e) {
  const auto layout = menu_layout(width, height, menu.screen, menu.dialog);
  if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_MOTION) {
    const bool motion = e.type == SDL_EVENT_MOUSE_MOTION;
    if (!motion && e.button.button != SDL_BUTTON_LEFT)
      return false;
    int w = width, h = height;
    if (window)
      SDL_GetWindowSize(window, &w, &h);
    float x = (motion ? e.motion.x : e.button.x) * width / std::max(w, 1);
    float y = (motion ? e.motion.y : e.button.y) * height / std::max(h, 1);
    menu.hovered = menu_button_at(layout, x, y);
    if (motion)
      return false;
    if (menu.hovered >= 0)
      return activate(menu.hovered);
    if (!menu.busy && layout.list.contains(x, y)) {
      int index = menu.scroll + int((y - layout.list.y) / (36 * layout.scale));
      if (select(index) && e.button.clicks >= 2)
        return activate(0);
    } else if (menu.field >= 0) {
      for (int i = menu.dialog == ServerDialog::Direct ? 1 : 0; i < 2; ++i)
        if (layout.fields[i].contains(x, y))
          menu.field = i;
    }
  } else if (e.type == SDL_EVENT_MOUSE_WHEEL && menu.dialog == ServerDialog::None) {
    const int delta = e.wheel.y > 0   ? std::max(1, int(e.wheel.y))
                      : e.wheel.y < 0 ? std::min(-1, int(e.wheel.y))
                                      : 0;
    menu.scroll = std::clamp(menu.scroll - delta, 0,
                             std::max(0, int(menu.servers.size()) - layout.visible_rows));
  } else if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) {
    return activate(menu.dialog == ServerDialog::None ? 6 : 1);
  } else if (menu.busy)
    return false;
  else if (menu.field >= 0) {
    auto& value = menu.field ? menu.address : menu.name;
    const auto append = [&](std::string_view text) {
      for (unsigned char c : text)
        if (c >= 32 && c < 127 && value.size() < (menu.field ? 260u : 64u))
          value += char(c);
    };
    if (e.type == SDL_EVENT_TEXT_INPUT)
      append(e.text.text);
    if (e.type != SDL_EVENT_KEY_DOWN)
      return false;
    const bool shortcut = e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI);
    if (shortcut && e.key.key == SDLK_V) {
      auto* clipboard = SDL_GetClipboardText();
      if (clipboard)
        append(clipboard);
      SDL_free(clipboard);
    } else if (e.key.key == SDLK_BACKSPACE && !value.empty()) {
      if (shortcut)
        value.clear();
      else
        value.pop_back();
    } else if (e.key.key == SDLK_TAB && menu.dialog != ServerDialog::Direct)
      menu.field ^= 1;
    else if (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) {
      if (!menu.field)
        menu.field = 1;
      else
        return activate(0);
    }
  } else if (e.type == SDL_EVENT_KEY_DOWN) {
    const auto key = e.key.key;
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE)
      return activate(menu.selected >= 0 ? menu.selected : 0);
    if (key == SDLK_TAB || key == SDLK_LEFT || key == SDLK_RIGHT) {
      const int step = key == SDLK_LEFT || (e.key.mod & SDL_KMOD_SHIFT) ? -1 : 1;
      int i = menu.selected < 0 && step < 0 ? 0 : menu.selected;
      do {
        i = (i + step + layout.count) % layout.count;
      } while (!menu_button_enabled(menu, i));
      menu.selected = i;
    } else if (menu.dialog == ServerDialog::None) {
      if (key == SDLK_DOWN)
        select(menu.server + 1);
      if (key == SDLK_UP)
        select(menu.server - 1);
      if (key == SDLK_F5)
        return activate(5);
    }
  }
  return false;
}
} // namespace mc::client
