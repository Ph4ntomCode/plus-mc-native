// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "inventory.h"
#include "local_world.h"
#include "menu.h"
#include "png.h"
#include <SDL3/SDL.h>

namespace mc::client {
class Singleplayer {
public:
  Singleplayer(MenuState&, SDL_Window*, int width, int height, const std::string& settings);
  ~Singleplayer();
  void open();
  void resize(int w, int h);
  bool event(const SDL_Event& e);
  std::optional<LocalSave> launch;
  void overlay(SDL_Renderer*, const MenuResources*, const LocalWorld&, const PlayerState&,
               int chunks);
  bool play_event(const SDL_Event&, LocalWorld&, PlayerState&, ChunkStore&);
  bool paused() const {
    return panel != Play;
  }
  PlayerInventory inventory;
  bool leave = false;

private:
  MenuState& menu;
  SDL_Window* window;
  int width, height;
  std::filesystem::path directory;
  std::vector<LocalSave> saves;
  void refresh();
  bool activate(int);
  void focus(int);
  enum Panel { Play, Pause, Biomes } panel = Play;
  int selected = 0, first = 0;
  std::string query;
  void show(Panel);
  std::vector<Destination> matches() const;
  RectPx row(int) const;
  void ensure_pause_icons(SDL_Renderer*, const MenuAssets&);
  Image pause_icon_images[3];
  bool pause_icon_images_loaded = false;
  SDL_Texture* pause_icons[3] = {nullptr, nullptr, nullptr};
  SDL_Renderer* pause_icon_renderer = nullptr;
  bool pause_icons_loaded = false;
  int pause_focus = 0;
  int pause_icon_focus = 0;
  bool pause_focus_visible = false;
  int pause_hover_action = -1;
  float pause_mouse_x = 0.0f, pause_mouse_y = 0.0f;
  std::string pause_status;
};
} // namespace mc::client
