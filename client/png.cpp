// SPDX-License-Identifier: GPL-3.0-or-later

#include "png.h"

#include <zlib.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace mc::client {
namespace {

std::uint32_t be32(const std::uint8_t* p) {
  return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

bool fail(std::string* error, const char* reason) {
  if (error != nullptr)
    *error = reason;
  return false;
}

} // namespace

bool decode_png(const std::uint8_t* data, std::size_t size, Image* out, std::string* error) {
  static const std::uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (size < 8 || std::memcmp(data, kSignature, sizeof(kSignature)) != 0)
    return fail(error, "not a PNG");

  int width = 0, height = 0, depth = 0, colour = 0;
  std::vector<std::uint8_t> palette, transparency, idat;
  std::size_t pos = 8;
  while (pos + 8 <= size) {
    const std::uint32_t length = be32(data + pos);
    const char* type = reinterpret_cast<const char*>(data + pos + 4);
    pos += 8;
    if (length > size - pos)
      return fail(error, "truncated PNG chunk");
    const std::uint8_t* chunk = data + pos;
    if (std::memcmp(type, "IHDR", 4) == 0) {
      if (length < 13)
        return fail(error, "short PNG header");
      width = static_cast<int>(be32(chunk));
      height = static_cast<int>(be32(chunk + 4));
      depth = chunk[8];
      colour = chunk[9];
      if (chunk[10] != 0 || chunk[11] != 0 || chunk[12] != 0)
        return fail(error, "compressed or interlaced PNG is not supported");
    } else if (std::memcmp(type, "PLTE", 4) == 0) {
      palette.assign(chunk, chunk + length);
    } else if (std::memcmp(type, "tRNS", 4) == 0) {
      transparency.assign(chunk, chunk + length);
    } else if (std::memcmp(type, "IDAT", 4) == 0) {
      idat.insert(idat.end(), chunk, chunk + length);
    } else if (std::memcmp(type, "IEND", 4) == 0) {
      break;
    }
    pos += length + 4; // payload + CRC
  }

  if (width <= 0 || height <= 0 || width > 8192 || height > 8192)
    return fail(error, "PNG has an unusable size");
  int channels = 0;
  switch (colour) {
  case 0:
    channels = 1;
    break; // greyscale
  case 2:
    channels = 3;
    break; // RGB
  case 3:
    channels = 1;
    break; // palette
  case 4:
    channels = 2;
    break; // grey + alpha
  case 6:
    channels = 4;
    break; // RGBA
  default:
    return fail(error, "unsupported PNG colour type");
  }
  if (depth != 1 && depth != 2 && depth != 4 && depth != 8)
    return fail(error, "unsupported PNG bit depth");
  // Sub-byte samples are used by palette images and by greyscale masks (26.3's
  // 1-bit scroller_background.png, for example).
  if (colour != 3 && colour != 0 && depth != 8)
    return fail(error, "unsupported PNG bit depth for its colour type");
  if (colour == 3 && palette.size() < 3)
    return fail(error, "palette PNG without a palette");

  const std::size_t bits = static_cast<std::size_t>(width) * channels * depth;
  const std::size_t stride = (bits + 7) / 8;
  const std::size_t raw_size = (stride + 1) * static_cast<std::size_t>(height);
  std::vector<std::uint8_t> raw(raw_size);
  uLongf produced = static_cast<uLongf>(raw_size);
  if (idat.empty() ||
      uncompress(raw.data(), &produced, idat.data(), static_cast<uLong>(idat.size())) != Z_OK ||
      produced != raw_size)
    return fail(error, "cannot inflate PNG data");

  // Bytes per pixel for the filter: one for sub-byte images, otherwise the
  // sample width. (Not the same as `bits`, which is the whole scanline.)
  const std::size_t bpp = std::max<std::size_t>(1, static_cast<std::size_t>(channels) * depth / 8);
  for (int y = 0; y < height; ++y) {
    std::uint8_t* row = raw.data() + (stride + 1) * static_cast<std::size_t>(y);
    const std::uint8_t filter = row[0];
    std::uint8_t* line = row + 1;
    const std::uint8_t* prev =
        y > 0 ? raw.data() + (stride + 1) * static_cast<std::size_t>(y - 1) + 1 : nullptr;
    for (std::size_t i = 0; i < stride; ++i) {
      const int a = i >= bpp ? line[i - bpp] : 0;
      const int b = prev != nullptr ? prev[i] : 0;
      const int c = (prev != nullptr && i >= bpp) ? prev[i - bpp] : 0;
      int value = line[i];
      switch (filter) {
      case 0:
        break;
      case 1:
        value += a;
        break;
      case 2:
        value += b;
        break;
      case 3:
        value += (a + b) / 2;
        break;
      case 4: {
        const int p = a + b - c;
        const int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
        value += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
        break;
      }
      default:
        return fail(error, "unsupported PNG filter");
      }
      line[i] = static_cast<std::uint8_t>(value & 0xFF);
    }
  }

  Image image;
  image.width = width;
  image.height = height;
  image.rgba.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
  const int max_sample = (1 << depth) - 1;
  for (int y = 0; y < height; ++y) {
    const std::uint8_t* line = raw.data() + (stride + 1) * static_cast<std::size_t>(y) + 1;
    for (int x = 0; x < width; ++x) {
      std::uint8_t* pixel = &image.rgba[(static_cast<std::size_t>(y) * width + x) * 4];
      // Sub-byte samples only exist for palette and greyscale images.
      const auto sample = [&](int index) {
        const int bit = index * depth;
        const int shift = 8 - depth - (bit % 8);
        return (line[bit / 8] >> shift) & max_sample;
      };
      if (colour == 3) {
        const int index = depth == 8 ? line[x] : sample(x);
        if (index * 3 + 2 >= static_cast<int>(palette.size()))
          return fail(error, "PNG palette index out of range");
        pixel[0] = palette[static_cast<std::size_t>(index) * 3];
        pixel[1] = palette[static_cast<std::size_t>(index) * 3 + 1];
        pixel[2] = palette[static_cast<std::size_t>(index) * 3 + 2];
        pixel[3] = index < static_cast<int>(transparency.size())
                       ? transparency[static_cast<std::size_t>(index)]
                       : 0xFF;
      } else if (colour == 0) {
        const int value = depth == 8 ? line[x] : sample(x) * 255 / max_sample;
        pixel[0] = pixel[1] = pixel[2] = static_cast<std::uint8_t>(value);
        pixel[3] = 0xFF;
      } else if (colour == 4) {
        pixel[0] = pixel[1] = pixel[2] = line[x * 2];
        pixel[3] = line[x * 2 + 1];
      } else if (colour == 2) {
        pixel[0] = line[x * 3];
        pixel[1] = line[x * 3 + 1];
        pixel[2] = line[x * 3 + 2];
        pixel[3] = 0xFF;
      } else {
        pixel[0] = line[x * 4];
        pixel[1] = line[x * 4 + 1];
        pixel[2] = line[x * 4 + 2];
        pixel[3] = line[x * 4 + 3];
      }
    }
  }
  *out = std::move(image);
  return true;
}

} // namespace mc::client
