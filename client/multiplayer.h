// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "../launcher/app.h"
#include "menu.h"
#include <SDL3/SDL.h>

namespace mc::client {
// Shares the title screen's renderer, input loop and GUI scale.
class Multiplayer {
public:
  Multiplayer(MenuState& menu, SDL_Window* window, int width, int height,
              const std::filesystem::path& settings);
  void open();
  void resize(int w, int h) {
    width = w;
    height = h;
  }
  void poll();
  bool event(const SDL_Event& event); // true returns to Title
  bool probe_cancelled() const {
    return probe_cancelled_;
  }

private:
  MenuState& menu;
  SDL_Window* window;
  int width, height;
  launcher::ServerSession session;
  bool probe_cancelled_ = false;
  void sync();
  bool select(int index);
  void dialog(ServerDialog next);
  void confirm();
  bool activate(int button);
};
} // namespace mc::client
