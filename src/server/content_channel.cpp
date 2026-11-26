// SPDX-License-Identifier: GPL-3.0-or-later

#include "server/content_channel.h"

#include <algorithm>
#include <cstddef>

#include "content/content_pack.h"

namespace mc::server::content {
namespace {

using Bytes = std::vector<std::uint8_t>;

// [string kind][varint index][varint total][bytes chunk]
void chunked(Bytes* out, std::string_view kind, std::uint32_t index, std::uint32_t total,
             const std::uint8_t* data, std::size_t size) {
  mc::net::Writer w;
  w.string(std::string(kind));
  w.varint(index);
  w.varint(total);
  w.varint(static_cast<std::uint32_t>(size));
  w.bytes(data, size);
  *out = std::move(w).take();
}

// Splits `data` into kChunkBytes pieces. An empty payload still produces one
// (empty) chunk so an index exists for every `total`.
std::uint32_t chunk_count(std::size_t size) {
  const auto chunks = (size + kChunkBytes - 1) / kChunkBytes;
  return static_cast<std::uint32_t>(std::max<std::size_t>(1, chunks));
}

void push_chunked(std::vector<Bytes>* out, std::string_view kind, const std::uint8_t* data,
                  std::size_t size) {
  const std::uint32_t total = chunk_count(size);
  for (std::uint32_t i = 0; i < total; ++i) {
    const std::size_t offset = static_cast<std::size_t>(i) * kChunkBytes;
    const std::size_t take = std::min<std::size_t>(kChunkBytes, size - offset);
    Bytes message;
    chunked(&message, kind, i, total, data + offset, take);
    out->push_back(std::move(message));
  }
}

Bytes error_message(std::string_view reason) {
  Bytes message;
  const auto* data = reinterpret_cast<const std::uint8_t*>(reason.data());
  chunked(&message, "error", 0, 1, data, reason.size());
  return message;
}

} // namespace

bool handle_request(const mc::content::ContentPack* pack, const std::string& channel,
                    mc::net::Reader& reader, Budget* budget,
                    std::vector<std::vector<std::uint8_t>>* out) {
  if (channel != kChannel)
    return false;

  if (++budget->requests > kMaxRequestsPerSession) {
    out->push_back(error_message("request budget exhausted"));
    return true;
  }

  std::string action;
  if (!reader.string(&action)) {
    out->push_back(error_message("malformed request"));
    return true;
  }

  // The kill switch is the pack itself: a server started without one serves
  // nothing here, and says so instead of pretending the channel does not exist.
  if (pack == nullptr || !pack->ready()) {
    out->push_back(error_message("the content channel is not enabled on this server"));
    return true;
  }

  if (action == "manifest") {
    const std::string& json = pack->manifest_json();
    push_chunked(out, "manifest", reinterpret_cast<const std::uint8_t*>(json.data()),
                 json.size());
    return true;
  }

  if (action == "asset") {
    std::string hash;
    if (!reader.string(&hash)) {
      out->push_back(error_message("malformed request"));
      return true;
    }
    // Only a hash the manifest verified resolves; there is no path here to
    // traverse and no server-local file name to guess.
    const mc::content::ContentAsset* asset = pack->asset_by_hash(hash);
    if (asset == nullptr) {
      out->push_back(error_message("unknown asset"));
      return true;
    }
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!pack->read_asset(*asset, &bytes, &error)) {
      out->push_back(error_message(error));
      return true;
    }
    if (budget->bytes + bytes.size() > kMaxBytesPerSession) {
      out->push_back(error_message("session byte budget exhausted"));
      return true;
    }
    budget->bytes += bytes.size();
    push_chunked(out, "asset", bytes.data(), bytes.size());
    return true;
  }

  // The action is attacker-controlled and is not echoed: the length is enough
  // to diagnose a client that speaks a newer protocol.
  out->push_back(error_message("unknown action (" + std::to_string(action.size()) + " bytes)"));
  return true;
}

} // namespace mc::server::content
