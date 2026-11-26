// SPDX-License-Identifier: GPL-3.0-or-later
//
// A small PNG decoder for the client's vanilla textures.
//
// The client reads its art from the player's own Minecraft install, and every
// GUI texture in that jar is a non-interlaced PNG: 1/4/8-bit palette (the font
// and the icons), 8-bit greyscale (the button sprites), grey+alpha (the
// accessibility icon) or RGBA (the logo and the panorama). That set is all this
// decoder accepts; anything else is reported rather than guessed at.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mc::client {

struct Image {
  int width = 0;
  int height = 0;
  // width * height * 4 bytes, non-premultiplied RGBA.
  std::vector<std::uint8_t> rgba;

  bool valid() const {
    return width > 0 && height > 0 &&
           rgba.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4;
  }
};

bool decode_png(const std::uint8_t* data, std::size_t size, Image* out, std::string* error);

} // namespace mc::client
