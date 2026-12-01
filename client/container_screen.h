// SPDX-License-Identifier: GPL-3.0-or-later
//
// The container screens (Phase 14C, `docs/PHASE14.md` §2k) — a chest's, a
// furnace's or another block menu's window drawn over the world.
//
// 14C-3 taught the client to keep the player menu; this slice keeps the window
// the server opens over it. `open_screen` names the window and its menu, the
// content packet fills it with the container's own slots followed by the
// player's 36, and this file draws them: a titled panel, the window's own grid
// (27 slots for a chest, 3 for a furnace) and the player's main inventory and
// hotbar below it, every stack's icon from the same prepared-cache atlas the
// terrain and the hotbar use.
//
// The drawing is a pure function of the buffer, the size, the window and the
// atlas — no SDL, no clock — so a test can call it on a hand-built window and
// compare the pixels.

#pragma once

#include <cstdint>
#include <string>

#include "atlas.h"
#include "inventory.h"

namespace mc::client {

struct ContainerScreenStats {
  bool drawn = false;
  int own_slots = 0;    // the window's own slots (27 for a single chest)
  int player_slots = 0; // the player's 36 slots the window carries after them
  int slots = 0;        // slot frames actually drawn
  int items = 0;        // slots that held a stack
  int icons = 0;        // stacks that drew a block texture
  int data_slots = 0;      // data slots the window holds (the furnace's four)
  int flame_pixels = 0;    // the furnace band's flame, filled
  int progress_pixels = 0; // the furnace band's cooking meter, filled
  long long pixels = 0;    // pixels written
  std::string title;
};

// Draws the open window's screen centred in a `width` x `height` frame.
// `atlas` may be invalid: the frames and counts are still drawn, the icons are
// not. A window that is not open draws nothing.
void draw_container_screen(std::uint32_t* pixels, int width, int height,
                           const ContainerWindow& window, const BlockAtlas& atlas,
                           ContainerScreenStats* out);

} // namespace mc::client
