// SPDX-License-Identifier: GPL-3.0-or-later

#include "content/content_pack.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

#include "content/hash.h"
#include "json.hpp"

namespace mc::content {
namespace {

using pj::J;

std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
  std::ifstream f(path, std::ios::binary);
  return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
}

bool refuse(ContentPackReport* report, std::string reason) {
  report->ready = false;
  report->status = "refused";
  report->reason = std::move(reason);
  return false;
}

const J* member(const J& object, const char* key) {
  for (const auto& [name, value] : object.object_items())
    if (name == key)
      return &value;
  return nullptr;
}

// An id is a content name, not a path: bounded, printable, no separators that
// could be joined onto the store root, no parent-directory segments, and nothing
// that would need escaping in the manifest JSON the client receives.
bool valid_text(const std::string& text, std::size_t max_len) {
  if (text.empty() || text.size() > max_len)
    return false;
  if (text.find("..") != std::string::npos || text.find('\\') != std::string::npos ||
      text.find(':') != std::string::npos)
    return false;
  for (const char c : text) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7F || c == '"' || c == '\'')
      return false;
  }
  return true;
}

bool unsigned_number(const J& value, std::uint64_t* out) {
  if (value.type() != J::Type::Number)
    return false;
  const double number = value.as_number();
  if (!(number >= 0.0) || number != std::floor(number) || number > 9007199254740992.0)
    return false;
  *out = static_cast<std::uint64_t>(number);
  return true;
}

std::string lowercase(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

} // namespace

bool ContentPack::load(const std::filesystem::path& dir, ContentPackReport* report) {
  *report = ContentPackReport{};
  report->status = "refused";
  root_ = dir;
  assets_.clear();
  manifest_json_.clear();
  ready_ = false;

  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec))
    return refuse(report, "'" + dir.string() + "' is not a directory");
  const auto manifest_path = dir / "content.json";
  std::ifstream in(manifest_path, std::ios::binary);
  if (!in)
    return refuse(report, "'" + manifest_path.string() + "' is missing");
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

  J doc;
  try {
    doc = J::parse(text);
  } catch (const std::exception&) {
    return refuse(report, "content.json does not parse");
  }
  if (!doc.is_object())
    return refuse(report, "content.json is not an object");

  const J* version_value = member(doc, "version");
  std::uint64_t version = 0;
  if (version_value == nullptr || !unsigned_number(*version_value, &version))
    return refuse(report, "content.json has no integer 'version'");
  if (version != static_cast<std::uint64_t>(kContentManifestVersion))
    return refuse(report, "unsupported manifest version " + std::to_string(version));

  const J* name_value = member(doc, "name");
  if (name_value == nullptr || name_value->type() != J::Type::String)
    return refuse(report, "content.json has no 'name'");
  const std::string name = name_value->as_string();
  if (!valid_text(name, 128))
    return refuse(report, "content.json's 'name' is empty or not a plain name");

  const J* list = member(doc, "assets");
  if (list == nullptr || !list->is_array())
    return refuse(report, "'assets' is not an array");
  if (list->array_items().empty())
    return refuse(report, "'assets' is empty");
  if (list->array_items().size() > kMaxContentAssets)
    return refuse(report, "'assets' has more than " + std::to_string(kMaxContentAssets) +
                              " entries");

  std::map<std::string, ContentAsset> by_id;
  std::set<std::string> hashes;
  std::uint64_t total = 0;
  for (const J& entry : list->array_items()) {
    if (!entry.is_object())
      return refuse(report, "an asset entry is not an object");
    const J* id_value = member(entry, "id");
    const J* hash_value = member(entry, "sha256");
    const J* size_value = member(entry, "size");
    ContentAsset asset;
    if (id_value == nullptr || id_value->type() != J::Type::String || hash_value == nullptr ||
        hash_value->type() != J::Type::String || size_value == nullptr ||
        !unsigned_number(*size_value, &asset.size))
      return refuse(report, "an asset entry lacks a string id/sha256 or an unsigned size");
    asset.id = id_value->as_string();
    asset.sha256 = lowercase(hash_value->as_string());
    if (!valid_text(asset.id, 256))
      return refuse(report, "'" + asset.id + "' is not a valid asset id");
    if (!is_sha256_hex(asset.sha256))
      return refuse(report, "asset '" + asset.id + "' has no valid sha256");
    if (asset.size == 0 || asset.size > kMaxContentAssetBytes)
      return refuse(report, "asset '" + asset.id + "' is empty or over " +
                                std::to_string(kMaxContentAssetBytes) + " bytes");
    if (total + asset.size > kMaxContentPackBytes)
      return refuse(report, "the pack's assets exceed " + std::to_string(kMaxContentPackBytes) +
                                " bytes in total");
    if (by_id.count(asset.id) != 0)
      return refuse(report, "asset id '" + asset.id + "' is declared twice");
    if (!hashes.insert(asset.sha256).second)
      return refuse(report, "asset hash " + asset.sha256 + " is declared twice");
    total += asset.size;
    by_id.emplace(asset.id, std::move(asset));
  }

  // Verify every file before anything is served. The file name is the hash, so
  // this is also the only place a path is built at all.
  for (const auto& [id, asset] : by_id) {
    const auto file = dir / "assets" / asset.sha256;
    std::error_code file_ec;
    if (!std::filesystem::is_regular_file(file, file_ec))
      return refuse(report, "asset '" + id + "' is missing from assets/");
    const auto bytes = read_file(file);
    if (bytes.size() != asset.size)
      return refuse(report, "asset '" + id + "' is " + std::to_string(bytes.size()) +
                                " bytes, the manifest says " + std::to_string(asset.size));
    if (sha256_hex(bytes) != asset.sha256)
      return refuse(report, "asset '" + id + "' does not match its sha256");
  }

  assets_.reserve(by_id.size());
  for (auto& [id, asset] : by_id)
    assets_.push_back(std::move(asset));
  name_ = name;
  version_ = static_cast<int>(version);
  total_bytes_ = total;

  // The manifest the client receives is built here, not copied from the file:
  // ids, hashes and sizes only, sorted by id, with no path and no server detail.
  // Ids and the name cannot contain `"` or `\`, so plain quoting is enough.
  std::string json = "{\"version\":" + std::to_string(version_) + ",\"name\":\"" + name_ +
                     "\",\"assets\":[";
  for (std::size_t i = 0; i < assets_.size(); ++i) {
    if (i != 0)
      json += ',';
    json += "{\"id\":\"" + assets_[i].id + "\",\"sha256\":\"" + assets_[i].sha256 +
            "\",\"size\":" + std::to_string(assets_[i].size) + "}";
  }
  json += "]}";
  manifest_json_ = std::move(json);

  ready_ = true;
  report->ready = true;
  report->status = "ready";
  report->name = name_;
  report->version = version_;
  report->asset_count = assets_.size();
  report->total_bytes = total_bytes_;
  return true;
}

const ContentAsset* ContentPack::asset_by_hash(std::string_view hash) const {
  const std::string key(hash);
  for (const auto& asset : assets_)
    if (asset.sha256 == key)
      return &asset;
  return nullptr;
}

bool ContentPack::read_asset(const ContentAsset& asset, std::vector<std::uint8_t>* out,
                             std::string* error) const {
  if (!ready_) {
    *error = "no content pack is loaded";
    return false;
  }
  if (!is_sha256_hex(asset.sha256)) {
    *error = "asset has no valid sha256";
    return false;
  }
  const auto file = root_ / "assets" / asset.sha256;
  auto bytes = read_file(file);
  if (bytes.size() != asset.size) {
    *error = "asset '" + asset.id + "' changed on disk (size)";
    return false;
  }
  if (sha256_hex(bytes) != asset.sha256) {
    *error = "asset '" + asset.id + "' changed on disk (sha256)";
    return false;
  }
  out->assign(std::make_move_iterator(bytes.begin()), std::make_move_iterator(bytes.end()));
  return true;
}

} // namespace mc::content
