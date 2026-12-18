// SPDX-License-Identifier: GPL-3.0-or-later

#include "assets.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#include <zlib.h>

#include "asset_cache.h"
#include "json.hpp"
#include "sha1.h"

namespace mc::client {
namespace {

namespace fs = std::filesystem;

// The cache paths the title screen and its submenus read. They are the jar's own
// names, so the manifest can be compared with the store's index by hand.
constexpr const char* kTextures = "assets/minecraft/textures/";
constexpr const char* kGui = "assets/minecraft/textures/gui/";
constexpr std::uint64_t kMaxReadBytes = 96ull << 20;

struct Needed {
  std::string path;
  Image* image;
};

void measure_font(FontAtlas* font) {
  const Image& image = font->image;
  const int cell_w = image.width / 16;
  const int cell_h = image.height / 16;
  for (int c = 0; c < 128; ++c)
    font->advance[c] = 1;
  for (int c = 32; c < 127; ++c) {
    const int col = c % 16;
    const int row = c / 16;
    int right = -1;
    for (int gx = cell_w - 1; gx >= 0 && right < 0; --gx) {
      for (int gy = 0; gy < cell_h; ++gy) {
        const int x = col * cell_w + gx;
        const int y = row * cell_h + gy;
        if (x >= image.width || y >= image.height)
          continue;
        if (image.rgba[(static_cast<std::size_t>(y) * image.width + x) * 4 + 3] != 0) {
          right = gx;
          break;
        }
      }
    }
    // Vanilla's bitmap provider measures the ink and adds one pixel of spacing;
    // measured against the 26.3 reference this reproduces "Singleplayer" at 62
    // logical pixels exactly. The space glyph is empty, so it comes from the
    // space provider's advance instead.
    font->advance[c] = c == ' ' ? 4 : right + 2;
  }
}

std::string pick_splash(const std::string& text, const FontAtlas& font) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= text.size()) {
    std::size_t end = text.find('\n', start);
    if (end == std::string::npos)
      end = text.size();
    std::string line = text.substr(start, end - start);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (!line.empty())
      lines.push_back(std::move(line));
    start = end + 1;
  }
  if (lines.empty())
    return {};
  // Vanilla picks one at random per load; a fixed pick keeps `--menu-smoke`
  // byte-identical across runs. Of the fixed choices, the line closest to the
  // splash's design width is the one that stays readable at vanilla's own
  // scale formula (a very long line shrinks it to an unreadable smear).
  std::size_t pick = 0;
  int closest = -1;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    // The title renders from the game's ASCII sheet, so a line whose letters
    // are not in it would come out as garbage; the game's own non-Latin fonts
    // are not part of the menu atlas.
    if (std::any_of(lines[i].begin(), lines[i].end(),
                    [](char ch) { return static_cast<unsigned char>(ch) >= 128; }))
      continue;
    int width = 0;
    for (const char ch : lines[i]) {
      const unsigned char code = static_cast<unsigned char>(ch);
      width += font.advance[code];
    }
    const int delta = width > 110 ? width - 110 : 110 - width;
    if (closest < 0 || delta < closest) {
      closest = delta;
      pick = i;
    }
  }
  return lines[pick];
}

// ---------------------------------------------------------------------------
// Small readers for the installed game's index, fonts and languages. Every byte
// stays in memory; only the metadata references are kept.
// ---------------------------------------------------------------------------

int hex_value(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

void append_utf8(std::string* out, std::uint32_t cp) {
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::uint32_t utf8_decode(std::string_view text, std::size_t* pos) {
  if (*pos >= text.size())
    return 0;
  const unsigned char b0 = static_cast<unsigned char>(text[(*pos)++]);
  if (b0 < 0x80)
    return b0;
  int extra = 0;
  std::uint32_t cp = 0;
  if ((b0 & 0xE0) == 0xC0) {
    extra = 1;
    cp = b0 & 0x1F;
  } else if ((b0 & 0xF0) == 0xE0) {
    extra = 2;
    cp = b0 & 0x0F;
  } else if ((b0 & 0xF8) == 0xF0) {
    extra = 3;
    cp = b0 & 0x07;
  } else {
    return 0xFFFD;
  }
  for (int i = 0; i < extra; ++i) {
    if (*pos >= text.size())
      return 0xFFFD;
    const unsigned char b = static_cast<unsigned char>(text[(*pos)++]);
    if ((b & 0xC0) != 0x80)
      return 0xFFFD;
    cp = (cp << 6) | (b & 0x3F);
  }
  return cp;
}

bool read_file_bytes(const fs::path& path, std::string* out,
                     std::uint64_t max_bytes = kMaxReadBytes) {
  std::error_code ec;
  const std::uintmax_t size = fs::file_size(path, ec);
  if (ec || size > max_bytes)
    return false;
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  out->assign(static_cast<std::size_t>(size), '\0');
  if (size > 0) {
    in.read(out->data(), static_cast<std::streamsize>(size));
    if (in.gcount() != static_cast<std::streamsize>(size))
      return false;
  }
  return true;
}

// Decodes one JSON string whose opening quote is at `quote`.
bool json_string_at(const std::string& text, std::size_t quote, std::string* out) {
  std::string value;
  std::size_t i = quote + 1;
  while (i < text.size()) {
    const char c = text[i++];
    if (c == '"') {
      *out = std::move(value);
      return true;
    }
    if (c != '\\') {
      value.push_back(c);
      continue;
    }
    if (i >= text.size())
      return false;
    const char e = text[i++];
    switch (e) {
      case '"': value.push_back('"'); break;
      case '\\': value.push_back('\\'); break;
      case '/': value.push_back('/'); break;
      case 'b': value.push_back('\b'); break;
      case 'f': value.push_back('\f'); break;
      case 'n': value.push_back('\n'); break;
      case 'r': value.push_back('\r'); break;
      case 't': value.push_back('\t'); break;
      case 'u': {
        if (i + 4 > text.size())
          return false;
        std::uint32_t cp = 0;
        for (int k = 0; k < 4; ++k) {
          const int d = hex_value(text[i++]);
          if (d < 0)
            return false;
          cp = (cp << 4) | static_cast<std::uint32_t>(d);
        }
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= text.size() && text[i] == '\\' &&
            text[i + 1] == 'u') {
          const std::size_t save = i;
          i += 2;
          std::uint32_t lo = 0;
          bool ok = true;
          for (int k = 0; k < 4; ++k) {
            const int d = hex_value(text[i++]);
            if (d < 0) {
              ok = false;
              break;
            }
            lo = (lo << 4) | static_cast<std::uint32_t>(d);
          }
          if (ok && lo >= 0xDC00 && lo <= 0xDFFF)
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          else
            i = save;
        }
        append_utf8(&value, cp);
        break;
      }
      default:
        return false;
    }
  }
  return false;
}

// Reads one top-level string field without parsing the whole file: language
// catalogues are hundreds of kilobytes each and only two fields are needed.
bool find_json_string_field(const std::string& text, std::string_view key, std::string* out) {
  const std::string needle = "\"" + std::string(key) + "\"";
  std::size_t from = 0;
  while (true) {
    const std::size_t at = text.find(needle, from);
    if (at == std::string::npos)
      return false;
    from = at + 1;
    if (at > 0) {
      const char prev = text[at - 1];
      if (prev != '{' && prev != ',' && prev != ' ' && prev != '\n' && prev != '\t' &&
          prev != '\r')
        continue;
    }
    std::size_t i = at + needle.size();
    while (i < text.size() &&
           (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r'))
      ++i;
    if (i >= text.size() || text[i] != ':')
      continue;
    ++i;
    while (i < text.size() &&
           (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r'))
      ++i;
    if (i >= text.size() || text[i] != '"')
      continue;
    std::string value;
    if (json_string_at(text, i, &value)) {
      *out = std::move(value);
      return true;
    }
    return false;
  }
}

bool valid_digest(const std::string& hash) {
  return hash.size() == 40 &&
         hash.find_first_not_of("0123456789abcdef") == std::string::npos;
}

struct IndexObject {
  std::string hash;
  std::uint64_t size = 0;
};

bool read_index_objects(const AssetCacheManifest& manifest,
                        std::unordered_map<std::string, IndexObject>* out,
                        std::string* error) {
  if (manifest.source_store.empty() || manifest.asset_index.empty() ||
      manifest.asset_index.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
          std::string::npos) {
    if (error != nullptr)
      *error = "the installed asset index is not available";
    return false;
  }
  const fs::path index =
      fs::path(manifest.source_store) / "indexes" / (manifest.asset_index + ".json");
  std::string text;
  if (!read_file_bytes(index, &text, 64ull << 20)) {
    if (error != nullptr)
      *error = "cannot read the installed asset index";
    return false;
  }
  pj::J doc;
  try {
    doc = pj::J::parse(text);
  } catch (const std::exception&) {
    if (error != nullptr)
      *error = "the installed asset index is not valid JSON";
    return false;
  }
  const pj::J* all = doc.find("objects");
  if (all == nullptr || !all->is_object()) {
    if (error != nullptr)
      *error = "the installed asset index has no objects";
    return false;
  }
  out->clear();
  for (const auto& kv : all->object_items()) {
    if (!kv.second.is_object())
      continue;
    const pj::J* hash = kv.second.find("hash");
    const pj::J* size = kv.second.find("size");
    if (hash == nullptr || !hash->is_string() || !valid_digest(hash->as_string()) ||
        size == nullptr || !size->is_number() || size->as_int() < 0)
      continue;
    (*out)[kv.first] =
        IndexObject{hash->as_string(), static_cast<std::uint64_t>(size->as_int())};
  }
  return true;
}

bool read_index_object(const AssetCacheManifest& manifest, const IndexObject& object,
                       std::string* bytes, std::string* error, std::uint64_t max_bytes) {
  if (!valid_digest(object.hash) || object.size > max_bytes) {
    if (error != nullptr)
      *error = "installed object metadata is invalid";
    return false;
  }
  const fs::path path = fs::path(manifest.source_store) / "objects" /
                        object.hash.substr(0, 2) / object.hash;
  std::string data;
  if (!read_file_bytes(path, &data, max_bytes)) {
    if (error != nullptr)
      *error = "installed object " + object.hash + " is missing";
    return false;
  }
  if (data.size() != object.size || sha1_hex(data.data(), data.size()) != object.hash) {
    if (error != nullptr)
      *error = "installed object " + object.hash + " failed verification";
    return false;
  }
  *bytes = std::move(data);
  return true;
}

bool read_manifest_text(const AssetCacheManifest& manifest, const std::string& path,
                        std::string* out, std::string* error) {
  const AssetCacheFile* entry = find_asset_cache_file(manifest, path);
  if (entry == nullptr) {
    if (error != nullptr)
      *error = "asset cache has no " + path;
    return false;
  }
  return read_installed_asset(manifest, *entry, out, error);
}

// ---------------------------------------------------------------------------
// The rest of the game's default font chain: the space provider and the
// non-ASCII bitmap providers named by font/include/default.json, plus GNU
// Unifont from the unifont.zip the asset index lists.
// ---------------------------------------------------------------------------

// "minecraft:font/accented.png" is stored at
// assets/minecraft/textures/font/accented.png.
std::string font_texture_path(std::string_view id) {
  const std::size_t colon = id.find(':');
  const std::string ns = colon == std::string_view::npos ? "minecraft"
                                                         : std::string(id.substr(0, colon));
  const std::string path =
      std::string(colon == std::string_view::npos ? id : id.substr(colon + 1));
  return "assets/" + ns + "/textures/" + path;
}

void add_bitmap_provider(MenuAssets* assets, const pj::J& provider) {
  const pj::J* file = provider.find("file");
  const pj::J* chars = provider.find("chars");
  if (file == nullptr || !file->is_string() || chars == nullptr || !chars->is_array())
    return;
  const std::string path = font_texture_path(file->as_string());
  if (path == std::string(kTextures) + "font/ascii.png")
    return; // The pixel-exact ASCII sheet has its own texture and measurement.
  std::string bytes, error;
  if (!read_manifest_text(assets->manifest, path, &bytes, &error))
    return;
  FontSheet sheet;
  if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
                  &sheet.image, &error) ||
      sheet.image.width <= 0 || sheet.image.height <= 0)
    return;
  int cell_h = 8;
  if (const pj::J* height = provider.find("height"); height != nullptr && height->is_number())
    cell_h = static_cast<int>(height->as_int());
  int ascent = 0;
  if (const pj::J* value = provider.find("ascent"); value != nullptr && value->is_number())
    ascent = static_cast<int>(value->as_int());
  const int cell_w = sheet.image.width / 16;
  if (cell_w <= 0 || cell_h <= 0)
    return;
  const int sheet_index = static_cast<int>(assets->font_sheets.size());
  const auto& rows = chars->array_items();
  const int row_count =
      std::min(static_cast<int>(rows.size()), sheet.image.height / cell_h);
  bool added = false;
  for (int row = 0; row < row_count; ++row) {
    if (!rows[row].is_string())
      continue;
    const std::string& line = rows[row].as_string();
    std::size_t pos = 0;
    int col = 0;
    while (pos < line.size() && col < 16) {
      const std::uint32_t cp = utf8_decode(line, &pos);
      const int c = col++;
      if (cp == 0 || cp > 0x10FFFF || cp < 128)
        continue;
      if (assets->font_glyphs.find(cp) != assets->font_glyphs.end())
        continue; // First provider in the chain wins, as in the game.
      const int sx = c * cell_w;
      const int sy = row * cell_h;
      int right = -1;
      for (int gx = cell_w - 1; gx >= 0 && right < 0; --gx) {
        for (int gy = 0; gy < cell_h; ++gy) {
          if (sheet.image.rgba[(static_cast<std::size_t>(sy + gy) * sheet.image.width +
                                sx + gx) * 4 + 3] != 0) {
            right = gx;
            break;
          }
        }
      }
      FontGlyph glyph;
      glyph.sheet = sheet_index;
      glyph.sx = sx;
      glyph.sy = sy;
      glyph.sw = cell_w;
      glyph.sh = cell_h;
      glyph.advance = right < 0 ? 1 : right + 2;
      glyph.dx = 0;
      glyph.dy = 7 - ascent; // The ASCII baseline sits 7 pixels from the top.
      assets->font_glyphs.emplace(cp, glyph);
      added = true;
    }
  }
  if (added)
    assets->font_sheets.push_back(std::move(sheet));
}

bool inflate_raw(const char* data, std::size_t size, std::size_t raw_size,
                 std::string* out) {
  if (raw_size > (96ull << 20) || size > 0xFFFFFFFFull)
    return false;
  out->assign(raw_size, '\0');
  z_stream stream{};
  if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
    return false;
  stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data));
  stream.avail_in = static_cast<uInt>(size);
  stream.next_out = reinterpret_cast<Bytef*>(out->data());
  stream.avail_out = static_cast<uInt>(out->size());
  const int status = inflate(&stream, Z_FINISH);
  const std::size_t produced = stream.total_out;
  inflateEnd(&stream);
  if (status != Z_STREAM_END)
    return false;
  out->resize(produced);
  return true;
}

std::uint32_t read_le16(const std::string& bytes, std::size_t at) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + 1])) << 8);
}

std::uint32_t read_le32(const std::string& bytes, std::size_t at) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + 1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + 2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + 3])) << 24);
}

// Finds the first .hex entry in a zip and inflates it. The central directory
// carries the real sizes, so the reader does not depend on local-header flags.
bool zip_extract_hex(const std::string& zip, std::string* out_name, std::string* out_data) {
  if (zip.size() < 22)
    return false;
  std::size_t eocd = std::string::npos;
  const std::size_t scan_from = zip.size() > 65557 ? zip.size() - 65557 : 0;
  for (std::size_t i = zip.size() - 22;; --i) {
    if (read_le32(zip, i) == 0x06054b50u) {
      eocd = i;
      break;
    }
    if (i == scan_from)
      break;
  }
  if (eocd == std::string::npos)
    return false;
  const std::uint32_t entries = read_le16(zip, eocd + 10);
  const std::uint32_t cd_offset = read_le32(zip, eocd + 16);
  if (cd_offset >= zip.size())
    return false;
  std::size_t p = cd_offset;
  for (std::uint32_t i = 0; i < entries; ++i) {
    if (p + 46 > zip.size() || read_le32(zip, p) != 0x02014b50u)
      return false;
    const std::uint32_t method = read_le16(zip, p + 10);
    const std::uint32_t comp_size = read_le32(zip, p + 20);
    const std::uint32_t uncomp_size = read_le32(zip, p + 24);
    const std::uint32_t name_len = read_le16(zip, p + 28);
    const std::uint32_t extra_len = read_le16(zip, p + 30);
    const std::uint32_t comment_len = read_le16(zip, p + 32);
    const std::uint32_t local_offset = read_le32(zip, p + 42);
    if (p + 46 + name_len + extra_len + comment_len > zip.size())
      return false;
    const std::string name = zip.substr(p + 46, name_len);
    p += 46 + name_len + extra_len + comment_len;
    if (name.size() < 4 || name.compare(name.size() - 4, 4, ".hex") != 0)
      continue;
    if (static_cast<std::size_t>(local_offset) + 30 > zip.size() ||
        read_le32(zip, local_offset) != 0x04034b50u)
      return false;
    const std::uint32_t local_name = read_le16(zip, local_offset + 26);
    const std::uint32_t local_extra = read_le16(zip, local_offset + 28);
    const std::size_t start =
        static_cast<std::size_t>(local_offset) + 30 + local_name + local_extra;
    if (start + comp_size > zip.size())
      return false;
    if (method == 0) {
      if (comp_size != uncomp_size)
        return false;
      out_data->assign(zip.data() + start, comp_size);
    } else if (method == 8) {
      if (!inflate_raw(zip.data() + start, comp_size, uncomp_size, out_data))
        return false;
    } else {
      return false;
    }
    *out_name = name;
    return true;
  }
  return false;
}

bool parse_unifont(const std::string& hex, std::unordered_map<std::uint32_t, UniGlyph>* out) {
  out->clear();
  out->reserve(131072);
  std::size_t start = 0;
  while (start < hex.size()) {
    std::size_t end = hex.find('\n', start);
    if (end == std::string::npos)
      end = hex.size();
    std::size_t begin = start;
    std::size_t finish = end;
    if (finish > begin && hex[finish - 1] == '\r')
      --finish;
    while (begin < finish && (hex[begin] == ' ' || hex[begin] == '\t'))
      ++begin;
    while (finish > begin && (hex[finish - 1] == ' ' || hex[finish - 1] == '\t'))
      --finish;
    if (finish > begin) {
      const std::size_t colon = hex.find(':', begin);
      if (colon != std::string::npos && colon < finish && colon > begin &&
          colon - begin <= 6) {
        std::uint32_t cp = 0;
        bool ok = true;
        for (std::size_t k = begin; k < colon; ++k) {
          const int d = hex_value(hex[k]);
          if (d < 0) {
            ok = false;
            break;
          }
          cp = (cp << 4) | static_cast<std::uint32_t>(d);
        }
        const std::size_t data_start = colon + 1;
        const std::size_t data_len = finish > data_start ? finish - data_start : 0;
        // One hex digit row of four pixels over sixteen rows: line length is
        // 16 * width / 4 = 4 * width.
        if (ok && cp <= 0x10FFFF && data_len >= 32 && data_len % 16 == 0 &&
            data_len <= 512) {
          const int width = static_cast<int>(data_len / 4);
          if (width == 8 || width == 16 || width == 24 || width == 32) {
            const int row_chars = width / 4;
            std::uint32_t raw[16] = {};
            bool valid = true;
            for (int r = 0; r < 16 && valid; ++r) {
              std::uint32_t bits = 0;
              for (int k = 0; k < row_chars; ++k) {
                const int d = hex_value(hex[data_start + r * row_chars + k]);
                if (d < 0) {
                  valid = false;
                  break;
                }
                bits = (bits << 4) | static_cast<std::uint32_t>(d);
              }
              raw[r] = bits;
            }
            if (valid) {
              int left = -1, right = -1;
              for (int col = 0; col < width; ++col) {
                const std::uint32_t mask = 1u << (width - 1 - col);
                bool ink = false;
                for (int r = 0; r < 16 && !ink; ++r)
                  ink = (raw[r] & mask) != 0;
                if (ink) {
                  if (left < 0)
                    left = col;
                  right = col;
                }
              }
              if (left >= 0) {
                UniGlyph glyph;
                const int glyph_w = right - left + 1;
                const int shift = width - 1 - right;
                const std::uint32_t keep =
                    glyph_w >= 32 ? 0xFFFFFFFFu : ((1u << glyph_w) - 1u);
                for (int r = 0; r < 16; ++r)
                  glyph.rows[r] = (raw[r] >> shift) & keep;
                glyph.left = static_cast<std::uint8_t>(left);
                glyph.width = static_cast<std::uint8_t>(glyph_w);
                (*out)[cp] = glyph;
              }
            }
          }
        }
      }
    }
    start = end + 1;
  }
  return !out->empty();
}

bool load_unifont(MenuAssets* assets) {
  if (assets->unifont_loaded)
    return true;
  std::unordered_map<std::string, IndexObject> objects;
  std::string error;
  if (!read_index_objects(assets->manifest, &objects, &error))
    return false;
  const auto it = objects.find("minecraft/font/unifont.zip");
  if (it == objects.end())
    return false;
  std::string zip;
  if (!read_index_object(assets->manifest, it->second, &zip, &error, 16ull << 20))
    return false;
  std::string name, hex;
  if (!zip_extract_hex(zip, &name, &hex))
    return false;
  if (!parse_unifont(hex, &assets->unifont))
    return false;
  assets->unifont_loaded = true;
  return true;
}

void load_extra_fonts(MenuAssets* assets) {
  pj::J doc;
  std::string text, error;
  if (read_manifest_text(assets->manifest, "assets/minecraft/font/include/space.json", &text,
                         &error)) {
    try {
      doc = pj::J::parse(text);
    } catch (const std::exception&) {
      doc = pj::J();
    }
    const pj::J* providers = doc.is_object() ? doc.find("providers") : nullptr;
    if (providers != nullptr && providers->is_array()) {
      for (const pj::J& provider : providers->array_items()) {
        if (!provider.is_object())
          continue;
        const pj::J* type = provider.find("type");
        if (type == nullptr || !type->is_string() || type->as_string() != "space")
          continue;
        const pj::J* advances = provider.find("advances");
        if (advances == nullptr || !advances->is_object())
          continue;
        for (const auto& kv : advances->object_items()) {
          if (!kv.second.is_number() || kv.first.empty())
            continue;
          std::size_t pos = 0;
          const std::uint32_t cp = utf8_decode(kv.first, &pos);
          if (pos != kv.first.size() || cp == 0)
            continue;
          assets->font_advances[cp] = static_cast<int>(kv.second.as_int());
        }
      }
    }
  }
  if (!read_manifest_text(assets->manifest, "assets/minecraft/font/include/default.json", &text,
                          &error))
    return;
  try {
    doc = pj::J::parse(text);
  } catch (const std::exception&) {
    return;
  }
  const pj::J* providers = doc.is_object() ? doc.find("providers") : nullptr;
  if (providers == nullptr || !providers->is_array())
    return;
  for (const pj::J& provider : providers->array_items()) {
    if (!provider.is_object())
      continue;
    const pj::J* type = provider.find("type");
    if (type == nullptr || !type->is_string() || type->as_string() != "bitmap")
      continue;
    add_bitmap_provider(assets, provider);
  }
}

bool language_meta(const std::string& json, std::string* name, std::string* region) {
  find_json_string_field(json, "language.name", name);
  find_json_string_field(json, "language.region", region);
  return !name->empty();
}

} // namespace

bool load_menu_assets(const std::string& where, const std::string& cache_root,
                      MenuAssets* out) {
  MenuAssets assets;
  assets.panorama_speed = install_panorama_speed(resolve_install_root(where));
  const std::string root = cache_root.empty() ? default_asset_cache_root() : cache_root;

  float panorama_speed = assets.panorama_speed;
  std::string last_error;
  // Reads and hash-validates every file the menu draws from `dir`. Returns false
  // with `last_error` naming the first file that is missing or does not match
  // its manifest digest; the menu then has nothing to draw.
  const auto load_from = [&](const std::string& dir) {
    auto& manifest = assets.manifest;
    if (!read_asset_cache(dir, where, &manifest, &last_error))
      return false;
    const Needed needed[] = {
        {std::string(kGui) + "title/minecraft.png", &assets.wordmark},
        {std::string(kGui) + "title/edition.png", &assets.edition},
        {std::string(kGui) + "sprites/widget/button.png", &assets.button},
        {std::string(kGui) + "sprites/widget/button_highlighted.png",
         &assets.button_highlighted},
        {std::string(kGui) + "sprites/widget/button_disabled.png",
         &assets.button_disabled},
        {std::string(kGui) + "sprites/widget/text_field.png", &assets.text_field},
        {std::string(kGui) + "menu_list_background.png", &assets.list_background},
        {std::string(kGui) + "header_separator.png", &assets.header_separator},
        {std::string(kGui) + "footer_separator.png", &assets.footer_separator},
        {std::string(kGui) + "sprites/icon/trial_available.png", &assets.realms_badge},
        {std::string(kGui) + "sprites/icon/news.png", &assets.news_icon},
        {std::string(kGui) + "sprites/friends/friends.png", &assets.friends_icon},
        {std::string(kGui) + "sprites/icon/language.png", &assets.language_icon},
        {std::string(kGui) + "sprites/icon/accessibility.png",
         &assets.accessibility_icon},
        {std::string(kTextures) + "font/ascii.png", &assets.font.image},
    };
    for (const Needed& item : needed) {
      const AssetCacheFile* entry = find_asset_cache_file(manifest, item.path);
      if (entry == nullptr) {
        last_error = "asset cache has no " + item.path;
        return false;
      }
      std::string bytes;
      if (!read_installed_asset(manifest, *entry, &bytes, &last_error))
        return false;
      std::string error;
      if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
                      item.image, &error)) {
        last_error = item.path + ": " + error;
        return false;
      }
    }
    // Newer 26.3 option widgets. They are read from the same verified cache
    // when present; a synthetic fixture without them falls back to the button
    // and text-field textures above.
    const Needed optional[] = {
        {std::string(kGui) + "sprites/widget/slider.png", &assets.slider},
        {std::string(kGui) + "sprites/widget/slider_highlighted.png",
         &assets.slider_highlighted},
        {std::string(kGui) + "sprites/widget/slider_handle.png", &assets.slider_handle},
        {std::string(kGui) + "sprites/widget/slider_handle_highlighted.png",
         &assets.slider_handle_highlighted},
        {std::string(kGui) + "sprites/widget/text_field_highlighted.png",
         &assets.text_field_highlighted},
        {std::string(kGui) + "sprites/widget/scroller.png", &assets.scroller},
        {std::string(kGui) + "sprites/widget/scroller_background.png",
         &assets.scroller_background},
    };
    for (const Needed& item : optional) {
      const AssetCacheFile* entry = find_asset_cache_file(manifest, item.path);
      if (entry == nullptr)
        continue;
      std::string bytes;
      if (!read_installed_asset(manifest, *entry, &bytes, &last_error))
        return false;
      std::string error;
      Image decoded;
      if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
                      &decoded, &error)) {
        // A widget sprite this version cannot decode is skipped so the rest
        // of the menu still loads; required textures above stay strict.
        continue;
      }
      *item.image = std::move(decoded);
    }
    for (int i = 0; i < 6; ++i) {
      const std::string path = std::string(kGui) + "title/background/panorama_" +
                               std::to_string(i) + ".png";
      const AssetCacheFile* entry = find_asset_cache_file(manifest, path);
      if (entry == nullptr) {
        last_error = "asset cache has no " + path;
        return false;
      }
      std::string bytes;
      if (!read_installed_asset(manifest, *entry, &bytes, &last_error))
        return false;
      std::string error;
      if (!decode_png(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(),
                      &assets.panorama[i], &error) || assets.panorama[i].width <= 1 ||
          assets.panorama[i].height <= 1) {
        if (error.empty()) error = "missing installed panorama";
        last_error = path + ": " + error;
        return false;
      }
    }
    const std::string splash_path = "assets/minecraft/texts/splashes.txt";
    if (const AssetCacheFile* entry = find_asset_cache_file(manifest, splash_path)) {
      std::string bytes;
      if (!read_installed_asset(manifest, *entry, &bytes, &last_error))
        return false;
      assets.splash = pick_splash(bytes, assets.font);
    }
    measure_font(&assets.font);
    load_extra_fonts(&assets);
    assets.vanilla = true;
    assets.cache_dir = dir;
    assets.source = manifest.source_jar + " (version " + manifest.version;
    if (!manifest.asset_index.empty())
      assets.source += ", index " + manifest.asset_index;
    assets.source += ")";
    return true;
  };

  std::string dir = find_asset_cache(root, "");
  bool loaded = !dir.empty() && load_from(dir);
  if (dir.empty() || last_error == "Minecraft installation changed" ||
      last_error.find("unsupported cache format") != std::string::npos) {
    PrepareAssetsOptions options;
    options.minecraft_dir = where;
    options.cache_dir = root;
    PrepareAssetsSummary summary;
    if (prepare_asset_cache(options, &summary)) {
      dir = summary.cache_dir;
      loaded = load_from(dir);
    } else if (!last_error.empty()) {
      last_error += "; ";
      last_error += summary.error;
    } else {
      last_error = summary.error;
    }
  }
  if (!loaded) {
    if (last_error.empty())
      last_error = "no asset cache";
    assets.error = last_error +
                   " — run `plusmc-client --prepare-assets` with your Minecraft install";
    assets.panorama_speed = panorama_speed;
    *out = std::move(assets);
    return false;
  }
  load_menu_language(&assets, "en_us", nullptr);
  assets.panorama_speed = panorama_speed;
  *out = std::move(assets);
  return true;
}

bool load_menu_languages(MenuAssets* assets, std::string* error) {
  if (assets == nullptr)
    return false;
  if (error != nullptr)
    error->clear();
  if (assets->languages_loaded)
    return true;
  std::vector<LanguageInfo> list;
  std::string en_name = "English";
  std::string en_region = "United States";
  std::string en_json;
  if (assets->manifest.source) {
    std::string ignored;
    if (read_manifest_text(assets->manifest, "assets/minecraft/lang/en_us.json", &en_json,
                           &ignored)) {
      std::string name, region;
      if (language_meta(en_json, &name, &region)) {
        en_name = name;
        if (!region.empty())
          en_region = region;
      }
    }
  } else {
    const auto name = assets->en_strings.find("language.name");
    if (name != assets->en_strings.end() && !name->second.empty())
      en_name = name->second;
    const auto region = assets->en_strings.find("language.region");
    if (region != assets->en_strings.end() && !region->second.empty())
      en_region = region->second;
  }
  list.push_back(LanguageInfo{"en_us", en_name, en_region});

  std::unordered_map<std::string, IndexObject> objects;
  std::string ignored;
  if (read_index_objects(assets->manifest, &objects, &ignored)) {
    const std::string prefix = "minecraft/lang/";
    for (const auto& kv : objects) {
      const std::string& name = kv.first;
      if (name.size() <= prefix.size() + 5 || name.compare(0, prefix.size(), prefix) != 0 ||
          name.compare(name.size() - 5, 5, ".json") != 0)
        continue;
      const std::string code =
          name.substr(prefix.size(), name.size() - prefix.size() - 5);
      if (code.empty() || code == "en_us")
        continue;
      bool safe = true;
      for (const char c : code)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
          safe = false;
          break;
        }
      if (!safe)
        continue;
      std::string bytes;
      if (!read_index_object(assets->manifest, kv.second, &bytes, &ignored, 8ull << 20))
        continue;
      std::string lang_name, region;
      if (!language_meta(bytes, &lang_name, &region))
        continue;
      list.push_back(LanguageInfo{code, lang_name, region});
    }
  }
  const auto lower_byte = [](char c) {
    return static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)));
  };
  std::sort(list.begin(), list.end(), [&](const LanguageInfo& a, const LanguageInfo& b) {
    const std::size_t n = std::min(a.name.size(), b.name.size());
    for (std::size_t i = 0; i < n; ++i) {
      const unsigned char ca = lower_byte(a.name[i]);
      const unsigned char cb = lower_byte(b.name[i]);
      if (ca != cb)
        return ca < cb;
    }
    if (a.name.size() != b.name.size())
      return a.name.size() < b.name.size();
    return a.code < b.code;
  });
  assets->languages = std::move(list);
  assets->languages_loaded = true;
  load_unifont(assets);
  return true;
}

bool load_menu_language(MenuAssets* assets, const std::string& code, std::string* error) {
  if (assets == nullptr)
    return false;
  if (error != nullptr)
    error->clear();
  bool safe = !code.empty() && code.size() <= 32;
  for (const char c : code)
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
      safe = false;
      break;
    }
  if (!safe) {
    if (error != nullptr)
      *error = "invalid language code";
    return false;
  }
  std::string bytes, ignored;
  if (code == "en_us") {
    if (!assets->manifest.source ||
        !read_manifest_text(assets->manifest, "assets/minecraft/lang/en_us.json", &bytes,
                            &ignored)) {
      if (error != nullptr)
        *error = "the installed English language file is not available";
      return false;
    }
  } else {
    std::unordered_map<std::string, IndexObject> objects;
    if (!read_index_objects(assets->manifest, &objects, &ignored)) {
      if (error != nullptr)
        *error = ignored;
      return false;
    }
    const auto it = objects.find("minecraft/lang/" + code + ".json");
    if (it == objects.end()) {
      if (error != nullptr)
        *error = "language " + code + " is not installed";
      return false;
    }
    if (!read_index_object(assets->manifest, it->second, &bytes, &ignored, 8ull << 20)) {
      if (error != nullptr)
        *error = ignored;
      return false;
    }
  }
  pj::J doc;
  try {
    doc = pj::J::parse(bytes);
  } catch (const std::exception&) {
    if (error != nullptr)
      *error = "language " + code + " is not valid JSON";
    return false;
  }
  if (!doc.is_object()) {
    if (error != nullptr)
      *error = "language " + code + " is not a string table";
    return false;
  }
  std::unordered_map<std::string, std::string> strings;
  strings.reserve(doc.object_items().size());
  for (const auto& kv : doc.object_items())
    if (kv.second.is_string())
      strings[kv.first] = kv.second.as_string();
  if (code != "en_us") {
    const auto name = strings.find("language.name");
    if (name == strings.end() || name->second.empty()) {
      if (error != nullptr)
        *error = "language " + code + " has no name";
      return false;
    }
    load_unifont(assets);
  }
  if (code == "en_us")
    assets->en_strings = strings;
  assets->strings = std::move(strings);
  assets->language_code = code;
  return true;
}


} // namespace mc::client
