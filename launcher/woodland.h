// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "fox.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace mc::launcher {
// An original 320 x 216 pixel landscape. Compose at native pixel resolution
// so the tree outlines, light shafts and fox stay aligned at every UI size.
class Woodland {
public:
  using Colour = mc::client::Rgb8;
  static constexpr int width = 320, height = 216;
  std::array<Colour, width * height> pixels{};

  explicit Woodland(bool night, bool home = false) {
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < width; ++x) {
        const float d = std::hypot(float(x - 196), float(y - 81));
        at(x, y) = d < 15 ? rgb(0xfff8cb) : blend(rgb(0xffecac), rgb(0xe68655), (d - 25) / 110);
      }
    // Thin, misty stands of trees behind the clearing.
    for (int layer = 0; layer < 3; ++layer) {
      const auto shade = rgb(std::array{0xf6ae65, 0xd47a4d, 0x985049}[layer]);
      for (int x = -12; x < width; x += 5 + roll(9)) {
        const int base = 120 + layer * 8 - std::abs(x - 191) / 6 + roll(6);
        const int top = base - 14 - roll(31) - std::abs(x - 191) / 3;
        rect(x, top, 1 + layer, base - top, shade);
        for (int y = top; y < base - 6; y += 3 + roll(4)) {
          const int span = 1 + (y - top) / 6;
          for (int i = 0; i <= span; ++i) {
            rect(x - i, y + i / 2, 2 * i + 1 + roll(3), 1 + roll(3), shade);
          }
        }
      }
      for (int x = 0; x < width; ++x) {
        const int y =
            113 + layer * 11 - std::abs(x - 184) / 7 + int(3 * std::sin(x * .06 + layer)) + roll(3);
        rect(x, y, 1, height - y, shade);
      }
    }
    // Shafts filter through gaps in the canopy and fade into the understory.
    for (int y = 0; y < 135; ++y) {
      for (int x = 0; x < width; ++x) {
        const int u = x + y * 2 / 3;
        if ((u > 162 && u < 176) || (u > 184 && u < 189) || (u > 209 && u < 241) ||
            (u > 245 && u < 251) || (u > 264 && u < 275))
          at(x, y) = blend(at(x, y), rgb(0xffefab), .36f * y / 135);
      }
    }
    for (int x : {21, 74, 106, 245, 279, 311})
      tree(x, 4 + roll(5), 132 + roll(10), false);
    // The meandering strip of light on the forest floor.
    for (int y = 124; y < height; ++y) {
      const int centre = 177 + int(16 * std::sin((y - 116) * .14));
      const int half = 3 + (y - 124) * 2 / 3;
      rect(0, y, width, 1, blend(rgb(0xb96241), rgb(0x332336), (y - 124) / 34.f));
      rect(centre - half, y, 2 * half, 1, blend(rgb(0xffcd72), rgb(0x663649), (y - 124) / 43.f));
      for (int i = 0; i < 23; ++i) {
        const int x = roll(width);
        rect(x, y, 2 + roll(10), 1, blend(at(x, y), roll(2) ? rgb(0xffca68) : rgb(0x442139), .38f));
      }
    }
    for (int x : {46, 89, 261, 302})
      tree(x, 9 + roll(8), 147 + roll(9), true);
    for (int x = -16; x < 352; x += 13) {
      const int y = 25 + std::abs(x - 184) / 6 + roll(12);
      foliage(x, y, 22, 0xb24732, 0xea7532);
      foliage(x, y - 10, 24, 0x63283b, 0xa83e32);
      foliage(x, y - 23, 23, 0x361f33, 0x652639);
    }
    for (int x : {3, 315})
      tree(x, 24, 175, true);
    for (int x = -5; x < width; x += 9) {
      int y = 164 - std::abs(x - 163) / 6 + roll(6);
      foliage(x, y, 10, 0x59253a, 0xad4532);
      foliage(x, y + 5, 12, 0x301d31, 0x672a3c);
      rect(x - 8, y + 10, 20, 90, rgb(0x241b2b));
    }
    // A fallen log with moss and bracket mushrooms. The fox sleeps on top.
    rect(62, 134, 62, 12, rgb(0x382036));
    rect(64, 134, 59, 3, rgb(0x8a433a));
    rect(65, 133, 55, 2, rgb(0xf09540));
    for (int i = 0; i < 45; ++i)
      rect(63 + roll(52), 137 + roll(9), 1 + roll(9), 1, rgb(0x552834));
    for (int x : {66, 72, 103, 111, 117}) {
      rect(x, 130 + roll(3), 1, 4, rgb(0xffb04e));
      rect(x + 1, 131, 1, 2, rgb(0xffce65));
    }
    for (int j = 0; j < 16; ++j)
      for (int i = 0; i < 16; ++i)
        if (const int c = kFox[j][i] - '0')
          rect(74 + 2 * i, 103 + 2 * j, 2, 2, kFoxColours[c - 1]);
    for (int i = 0; i < 104; ++i) {
      const int x = roll(width), y = 48 + roll(106);
      if (x < 72 || x > 108 || y < 104)
        rect(x, y, 1 + roll(2), 1, roll(4) ? rgb(0xffad4a) : rgb(0xffef9c));
    }
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        auto& c = at(x, y);
        if (night) {
          const float t = (c.r * .36f + c.g * .53f + c.b * .11f) / 255;
          c = t > .55f ? blend(rgb(0x476f87), rgb(0xe4f7ea), (t - .55f) * 2.3f)
                       : blend(rgb(0x0c101f), rgb(0x476f87), t * 1.8f);
        }
        const float fade = std::max((48 - y) / 50.f, (y - 137) / 58.f);
        c = blend(c, night ? rgb(0x0c101a) : rgb(0x17141c), fade);
        if (home) {
          const float left = std::clamp((128 - x) / 80.f, 0.f, 1.f);
          const float top = std::clamp(std::min((y - 13) / 30.f, (110 - y) / 23.f), 0.f, 1.f);
          c = blend(c, rgb(0x110e18), .65f * left * top);
        }
      }
    }
  }

private:
  unsigned seed_ = 461;
  int roll(int n) {
    seed_ = 1664525u * seed_ + 1013904223u;
    return (seed_ >> 8) % n;
  }
  Colour& at(int x, int y) {
    return pixels[y * width + x];
  }
  static Colour rgb(unsigned c) {
    return {uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)};
  }
  static Colour blend(Colour a, Colour b, float t) {
    t = std::clamp(t, 0.f, 1.f);
    return {uint8_t(a.r + (b.r - a.r) * t), uint8_t(a.g + (b.g - a.g) * t),
            uint8_t(a.b + (b.b - a.b) * t)};
  }
  void rect(int x, int y, int w, int h, Colour c) {
    for (int j = std::max(0, y); j < std::min(y + h, height); ++j)
      for (int i = std::max(0, x); i < std::min(x + w, width); ++i)
        at(i, j) = c;
  }
  void foliage(int x, int y, int size, unsigned dark, unsigned light) {
    for (int i = 0; i < size * 4; ++i) {
      int dx = roll(2 * size) - size, dy = roll(size) - size / 2;
      if (dx * dx + 4 * dy * dy > size * size)
        continue;
      auto c = blend(rgb(dark), rgb(light), float(roll(4)) / 3);
      rect(x + dx, y + dy, 2 + roll(6), 2 + roll(4), c);
      rect(x + dx - 1, y + dy + 1, 4, 2, c);
    }
  }
  void tree(int x, int w, int y, bool near) {
    const int side = x < 170 ? 1 : -1;
    const auto bark = rgb(near ? 0x392036 : 0x853943);
    const auto edge = rgb(near ? 0x834036 : 0xce6442);
    for (int j = 0; j < y; ++j) {
      const int root = std::max(0, j - y + 16);
      const int left = x - w / 2 - root / 2 + side * ((y - j) / 22);
      rect(left, j, w + root, 1, bark);
      rect(left + (side == 1 ? w + root - 2 : 0), j, 2, 1, edge);
      if (roll(4) == 0)
        rect(left + roll(w), j, 1, 3 + roll(11), blend(bark, edge, .45f));
    }
    for (int j = 48; j < y - 25; j += 18 + roll(15)) {
      const int dir = roll(2) ? 1 : -1, reach = 12 + roll(18);
      for (int i = 0; i < reach; ++i)
        rect(x + side * ((y - j) / 22) + dir * i, j - i / 2 - i * i / (3 * reach), 3,
             1 + (reach - i) / 5, bark);
      foliage(x + dir * reach, j - reach * 5 / 6, 14, near ? 0x732535 : 0xb84b31,
              near ? 0xd5542d : 0xf79135);
    }
  }
};
} // namespace mc::launcher
