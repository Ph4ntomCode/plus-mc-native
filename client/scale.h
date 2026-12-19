// SPDX-License-Identifier: GPL-3.0-or-later
//
// Bilinear resample of a 32-bit pixel buffer (three colour bytes and an alpha
// byte, in memory order) to any size, shared by the menu's panorama layers and
// the window blit. The colour bytes keep their source order, or the first and
// third swap when `swap_red_blue` is set (an ARGB8888 frame into an
// ABGR8888/XBGR8888 window surface); alpha is always written opaque. Rows are
// spread over the cores. Positions use 16.16 fixed point, weights are 8-bit,
// and the arithmetic is integer; an SSE2 path for x86_64 and a scalar path for
// other builds produce the same pixels.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace mc::client {

// Calls `fn(first, last)` on row bands, one per core (up to eight).
inline void parallel_rows(int height, const std::function<void(int, int)>& fn) {
  const unsigned cores = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
  const int band = (height + static_cast<int>(cores) - 1) / static_cast<int>(cores);
  if (cores <= 1 || height < 64) {
    fn(0, height);
    return;
  }
  std::vector<std::thread> workers;
  workers.reserve(cores - 1);
  for (unsigned i = 1; i < cores; ++i) {
    const int first = static_cast<int>(i) * band;
    if (first >= height)
      break;
    workers.emplace_back([&fn, first, band, height]() {
      fn(first, std::min(height, first + band));
    });
  }
  fn(0, std::min(height, band));
  for (std::thread& worker : workers)
    worker.join();
}

// Scales a 32-bit buffer from sw x sh to dw x dh. `swap_red_blue` exchanges
// the first and third bytes; alpha is always written opaque. `dim` applies the
// submenu's 0xC0101010 wash to the RGB channels. Row pitches are in bytes.
inline void scale_bilinear(const std::uint8_t* src, int sw, int sh, std::size_t src_pitch,
                           std::uint8_t* dst, int dw, int dh, std::size_t dst_pitch,
                           bool swap_red_blue, bool dim) {
  if (sw < 1 || sh < 1 || dw < 1 || dh < 1)
    return;
  if (sw == dw && sh == dh) {
    // Exact-size copy: just swap channels, apply the wash and set alpha,
    // without building interpolation tables or running the bilinear loop.
    parallel_rows(dh, [&](int first, int last) {
      for (int y = first; y < last; ++y) {
        const std::uint8_t* in = src + static_cast<std::size_t>(y) * src_pitch;
        std::uint8_t* out = dst + static_cast<std::size_t>(y) * dst_pitch;
        for (int x = 0; x < dw; ++x, in += 4, out += 4) {
          int r = swap_red_blue ? in[2] : in[0];
          int g = in[1];
          int b = swap_red_blue ? in[0] : in[2];
          if (dim) {
            r = (r * 63 + 16 * 192 + 127) / 255;
            g = (g * 63 + 16 * 192 + 127) / 255;
            b = (b * 63 + 16 * 192 + 127) / 255;
          }
          out[0] = static_cast<std::uint8_t>(r);
          out[1] = static_cast<std::uint8_t>(g);
          out[2] = static_cast<std::uint8_t>(b);
          out[3] = 0xFF;
        }
      }
    });
    return;
  }
  std::vector<int> x0s(dw), x1s(dw), xfracs(dw), y0s(dh), y1s(dh), yfracs(dh);
  const auto build = [](int sn, int dn, std::vector<int>* i0, std::vector<int>* i1,
                        std::vector<int>* frac) {
    const long long max_pos = static_cast<long long>(sn - 1) << 16;
    for (int d = 0; d < dn; ++d) {
      long long pos = ((2LL * d + 1) * sn * 32768LL) / dn - 32768LL;
      if (pos < 0)
        pos = 0;
      if (pos > max_pos)
        pos = max_pos;
      const int idx = static_cast<int>(pos >> 16);
      (*i0)[d] = idx;
      (*i1)[d] = std::min(idx + 1, sn - 1);
      (*frac)[d] = static_cast<int>(((pos & 0xFFFF) + 128) >> 8); // 0..256
    }
  };
  build(sw, dw, &x0s, &x1s, &xfracs);
  build(sh, dh, &y0s, &y1s, &yfracs);
#if defined(__SSE2__)
  std::vector<__m128i> weights(dw);
  for (int x = 0; x < dw; ++x) {
    const short f = static_cast<short>(xfracs[x]);
    const short g = static_cast<short>(256 - xfracs[x]);
    weights[x] = _mm_set_epi16(f, f, f, f, g, g, g, g);
  }
  const __m128i zero = _mm_setzero_si128();
  const __m128i round = _mm_set1_epi16(128);
  const __m128i c63 = _mm_set1_epi16(63);
  const __m128i c3199 = _mm_set1_epi16(3199);
  const __m128i one = _mm_set1_epi16(1);
  parallel_rows(dh, [&](int first, int last) {
    for (int y = first; y < last; ++y) {
      const int fy = yfracs[y];
      const __m128i wy0 = _mm_set1_epi16(static_cast<short>(256 - fy));
      const __m128i wy1 = _mm_set1_epi16(static_cast<short>(fy));
      const std::uint8_t* row0 = src + static_cast<std::size_t>(y0s[y]) * src_pitch;
      const std::uint8_t* row1 = src + static_cast<std::size_t>(y1s[y]) * src_pitch;
      std::uint8_t* out = dst + static_cast<std::size_t>(y) * dst_pitch;
      for (int x = 0; x < dw; ++x) {
        const int x0 = x0s[x];
        const int x1 = x1s[x];
        // The two taps: adjacent when upscaling, equal at the last column, or
        // further apart if a frame is ever scaled down.
        std::uint32_t tv0, tv1, bv0, bv1;
        std::memcpy(&tv0, row0 + x0 * 4, 4);
        std::memcpy(&tv1, row0 + x1 * 4, 4);
        std::memcpy(&bv0, row1 + x0 * 4, 4);
        std::memcpy(&bv1, row1 + x1 * 4, 4);
        __m128i t0 = _mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(tv0)),
                                        _mm_cvtsi32_si128(static_cast<int>(tv1)));
        __m128i b0 = _mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(bv0)),
                                        _mm_cvtsi32_si128(static_cast<int>(bv1)));
        t0 = _mm_unpacklo_epi8(t0, zero);
        b0 = _mm_unpacklo_epi8(b0, zero);
        // Horizontal taps: mullo gives both weights per channel and adding
        // the two 64-bit halves sums them, each channel staying in 16 bits.
        const __m128i w = weights[x];
        __m128i top = _mm_mullo_epi16(t0, w);
        __m128i bot = _mm_mullo_epi16(b0, w);
        top = _mm_add_epi32(top, _mm_srli_si128(top, 8));
        bot = _mm_add_epi32(bot, _mm_srli_si128(bot, 8));
        top = _mm_srli_epi16(_mm_add_epi16(top, round), 8);
        bot = _mm_srli_epi16(_mm_add_epi16(bot, round), 8);
        // Vertical blend, then the optional dim wash (x / 255 for x < 65536).
        __m128i v = _mm_add_epi16(_mm_mullo_epi16(top, wy0), _mm_mullo_epi16(bot, wy1));
        v = _mm_srli_epi16(_mm_add_epi16(v, round), 8);
        if (dim) {
          __m128i d = _mm_add_epi16(_mm_mullo_epi16(v, c63), c3199);
          d = _mm_add_epi16(d, _mm_srli_epi16(d, 8));
          v = _mm_srli_epi16(_mm_add_epi16(d, one), 8);
        }
        v = _mm_insert_epi16(v, 0xFF, 3);
        if (swap_red_blue)
          v = _mm_shufflelo_epi16(v, _MM_SHUFFLE(3, 0, 1, 2));
        const __m128i packed = _mm_packus_epi16(v, v);
        const std::uint32_t px = static_cast<std::uint32_t>(_mm_cvtsi128_si32(packed));
        std::memcpy(out + x * 4, &px, 4);
      }
    }
  });
#else
  parallel_rows(dh, [&](int first, int last) {
    const auto lerp = [](int a, int b, int f) { return (a * (256 - f) + b * f + 128) >> 8; };
    for (int y = first; y < last; ++y) {
      const int fy = yfracs[y];
      const std::uint8_t* row0 = src + static_cast<std::size_t>(y0s[y]) * src_pitch;
      const std::uint8_t* row1 = src + static_cast<std::size_t>(y1s[y]) * src_pitch;
      std::uint8_t* out = dst + static_cast<std::size_t>(y) * dst_pitch;
      for (int x = 0; x < dw; ++x) {
        const int fx = xfracs[x];
        const std::uint8_t* p00 = row0 + x0s[x] * 4;
        const std::uint8_t* p01 = row0 + x1s[x] * 4;
        const std::uint8_t* p10 = row1 + x0s[x] * 4;
        const std::uint8_t* p11 = row1 + x1s[x] * 4;
        int ch[3];
        for (int c = 0; c < 3; ++c) {
          const int top = lerp(p00[c], p01[c], fx);
          const int bot = lerp(p10[c], p11[c], fx);
          int value = lerp(top, bot, fy);
          if (dim)
            value = (value * 63 + 16 * 192 + 127) / 255;
          ch[c] = value;
        }
        out[x * 4 + 0] = static_cast<std::uint8_t>(swap_red_blue ? ch[2] : ch[0]);
        out[x * 4 + 1] = static_cast<std::uint8_t>(ch[1]);
        out[x * 4 + 2] = static_cast<std::uint8_t>(swap_red_blue ? ch[0] : ch[2]);
        out[x * 4 + 3] = 0xFF;
      }
    }
  });
#endif
}

} // namespace mc::client
