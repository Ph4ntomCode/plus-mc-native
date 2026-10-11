// SPDX-License-Identifier: GPL-3.0-or-later
//
// The handful of `Mth` helpers the terrain algebra is built from, written the
// way `Mth` writes them rather than the way they would be written from scratch.
// That is not pedantry: several of these differ from the "obvious" version in
// ways the fixtures can see.
//
//   * `clampedLerp` clamps with comparisons, not with a branch-free
//     `min`/`max`, so NaN passes through instead of being pinned to an end.
//   * `map` does not clamp at all — only `clampedMap` does.
//   * `quantize` floors a division and multiplies back, in double, before
//     converting to int.
//   * `wg_lfloor` is `(long)Math.floor(x)`, which saturates for out-of-range
//     doubles rather than wrapping.
#pragma once

#include <cmath>
#include <cstdint>

namespace mc::world {

// `Mth.floor(double)` / `Mth.lfloor(double)`.
inline int32_t wg_floor(double value) { return static_cast<int32_t>(std::floor(value)); }
inline int64_t wg_lfloor(double value) { return static_cast<int64_t>(std::floor(value)); }

// `Math.floorDiv` / `Math.floorMod`, which round towards negative infinity.
inline int32_t wg_floor_div(int32_t a, int32_t b) {
  const int32_t quotient = a / b;
  return ((a % b) != 0 && ((a ^ b) < 0)) ? quotient - 1 : quotient;
}
inline int32_t wg_floor_mod(int32_t a, int32_t b) { return a - wg_floor_div(a, b) * b; }

// `Mth.clamp`.
inline double wg_clamp(double value, double min, double max) {
  if (value < min) return min;
  return value > max ? max : value;
}

// `Mth.lerp` and friends. The argument order is vanilla's (delta first).
inline double wg_lerp(double delta, double start, double end) {
  return start + delta * (end - start);
}
inline double wg_lerp2(double d1, double d2, double x00, double x10, double x01, double x11) {
  return wg_lerp(d2, wg_lerp(d1, x00, x10), wg_lerp(d1, x01, x11));
}
inline double wg_lerp3(double d1, double d2, double d3, double x000, double x100, double x010,
                       double x110, double x001, double x101, double x011, double x111) {
  return wg_lerp(d3, wg_lerp2(d1, d2, x000, x100, x010, x110),
                 wg_lerp2(d1, d2, x001, x101, x011, x111));
}

inline double wg_smoothstep(double x) { return x * x * x * (x * (x * 6.0 - 15.0) + 10.0); }

inline double wg_inverse_lerp(double value, double min, double max) {
  return (value - min) / (max - min);
}
inline double wg_clamped_lerp(double factor, double min, double max) {
  if (factor < 0.0) return min;
  if (factor > 1.0) return max;
  return wg_lerp(factor, min, max);
}
inline double wg_clamped_map(double value, double from_min, double from_max, double to_min,
                             double to_max) {
  return wg_clamped_lerp(wg_inverse_lerp(value, from_min, from_max), to_min, to_max);
}
inline double wg_map(double value, double from_min, double from_max, double to_min, double to_max) {
  return wg_lerp(wg_inverse_lerp(value, from_min, from_max), to_min, to_max);
}
inline int32_t wg_quantize(double value, int32_t resolution) {
  return wg_floor(value / static_cast<double>(resolution)) * resolution;
}

// Java's `Math.min` / `Math.max`, which let NaN through instead of picking an
// operand the way `std::min` would.
inline double wg_math_min(double a, double b) {
  if (a != a) return a;
  if (b != b) return b;
  return a < b ? a : b;
}
inline double wg_math_max(double a, double b) {
  if (a != a) return a;
  if (b != b) return b;
  return a > b ? a : b;
}

}  // namespace mc::world
