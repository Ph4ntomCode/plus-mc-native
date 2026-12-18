// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>

#include <SDL3/SDL.h>

#include "container_screen.h"
#include "gui_textures.h"

namespace mc::client {

// Container click kinds shared by the window input controller and tests.
inline constexpr int kClickPickup = 0;
inline constexpr int kClickQuickMove = 1;
inline constexpr int kClickSwap = 2;

// Shared container input dispatch for the native client: hover tracking,
// left/right clicks (pickup, quick-move on Shift), number-key swaps and
// Escape closing. One instance is driven from the window event loop for both
// the singleplayer (LocalWorld) and multiplayer (LiveSession) paths, with
// the close/click behaviour supplied by the caller.
class ContainerInputController {
 public:
  struct Deps {
    int& hover;
    int& cursor_x;
    int& cursor_y;
    std::function<void()> close;
    std::function<void()> release_mouse;
    std::function<void(int slot, int button, int click_type)> click;
  };

  explicit ContainerInputController(Deps deps) : deps_(std::move(deps)) {}

  // Handles one SDL event for an open container. Returns true when the event
  // was consumed by the container screen.
  bool handle(const SDL_Event& event, const ContainerWindow& window, const GuiTextures* gui,
              int render_width, int render_height, int gui_scale, float sx, float sy);

 private:
  Deps deps_;
};

}  // namespace mc::client
