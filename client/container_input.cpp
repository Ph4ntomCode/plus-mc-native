// SPDX-License-Identifier: GPL-3.0-or-later
#include "container_input.h"

#include <cmath>

#include <SDL3/SDL.h>

namespace mc::client {

bool ContainerInputController::handle(const SDL_Event& event, const ContainerWindow& window,
                                      const GuiTextures* gui, int render_width, int render_height,
                                      int gui_scale, float sx, float sy) {
  if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE) {
    if (deps_.close)
      deps_.close();
    deps_.hover = -1;
    return true;
  }
  if (event.type == SDL_EVENT_KEY_DOWN && event.key.key >= SDLK_1 && event.key.key <= SDLK_9 &&
      deps_.hover >= 0) {
    if (deps_.click)
      deps_.click(deps_.hover, static_cast<int>(event.key.key - SDLK_1), kClickSwap);
    return true;
  }
  if (event.type == SDL_EVENT_MOUSE_MOTION) {
    deps_.cursor_x = static_cast<int>(std::lround(event.motion.x * sx));
    deps_.cursor_y = static_cast<int>(std::lround(event.motion.y * sy));
    deps_.hover = container_screen_slot_at_frame(window, gui, deps_.cursor_x, deps_.cursor_y,
                                                 render_width, render_height, gui_scale);
    return true;
  }
  if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
      (event.button.button == SDL_BUTTON_LEFT || event.button.button == SDL_BUTTON_RIGHT)) {
    deps_.cursor_x = static_cast<int>(std::lround(event.button.x * sx));
    deps_.cursor_y = static_cast<int>(std::lround(event.button.y * sy));
    deps_.hover = container_screen_slot_at_frame(window, gui, deps_.cursor_x, deps_.cursor_y,
                                                 render_width, render_height, gui_scale);
    const int button = event.button.button == SDL_BUTTON_RIGHT ? 1 : 0;
    const bool quick_move = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
    if (deps_.click) {
      if (deps_.hover >= 0) {
        deps_.click(deps_.hover, button, quick_move ? kClickQuickMove : kClickPickup);
      } else {
        deps_.click(-1, button, kClickPickup);
      }
    }
    return true;
  }
  if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
    if (deps_.release_mouse)
      deps_.release_mouse();
    return true;
  }
  return true;
}

} // namespace mc::client
