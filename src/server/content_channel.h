// SPDX-License-Identifier: GPL-3.0-or-later
//
// The session content channel (`plusmc:content/v1`) — Phase 12's client-facing
// half that a server can serve without any executable payload on the wire.
//
// Request  (serverbound plugin message, after the channel string):
//   [string action][string argument]
//     action "manifest" -> argument is ignored
//     action "asset"    -> argument is a lowercase hex SHA-256 from the manifest
//
// Response (clientbound plugin message, after the same channel string):
//   [string kind][varint index][varint total][bytes chunk]
//     kind "manifest": the manifest JSON, split into `total` chunks
//     kind "asset":    the asset's bytes, split into `total` chunks
//     kind "error":    a human-readable reason in one chunk
//
// Nothing larger than one plugin message is assumed: the server chunks at
// `kChunkBytes`, and the client reassembles before parsing or verifying. Every
// asset response is the exact bytes whose SHA-256 the manifest declares, and a
// request may only name a hash the manifest already verified.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "net/byte_buffer.h"

namespace mc::content {
class ContentPack;
}

namespace mc::server::content {

inline constexpr std::string_view kChannel = "plusmc:content/v1";

// A vanilla plugin message carries at most 32767 bytes including the channel
// string; 30000 keeps a chunk comfortably inside that with room for the header.
inline constexpr std::uint32_t kChunkBytes = 30000;

// Per-session limits. A client that asks for more is answered with an error
// instead of being served, so one connection cannot spend an unbounded amount of
// bandwidth or hash work on the server.
inline constexpr std::size_t kMaxRequestsPerSession = 4096;
inline constexpr std::uint64_t kMaxBytesPerSession = 128ull * 1024 * 1024;

struct Budget {
  std::size_t requests = 0;
  std::uint64_t bytes = 0;
};

// Handles one serverbound plugin message. Returns false when the channel is not
// this one (the caller then leaves the packet alone); true when the request was
// ours, with zero or more messages queued in `out`.
bool handle_request(const mc::content::ContentPack* pack, const std::string& channel,
                    mc::net::Reader& reader, Budget* budget,
                    std::vector<std::vector<std::uint8_t>>* out);

} // namespace mc::server::content
