// SPDX-License-Identifier: GPL-3.0-or-later
//
// SHA-256 for the content pipeline (docs/PHASE12.md). An asset's hash is its
// only identity on the wire and its only path on disk, so the hash function is
// shared rather than re-implemented per caller.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mc::content {

// Lowercase hex, 64 characters, or empty when the digest cannot be computed.
std::string sha256_hex(const uint8_t* data, std::size_t size);
std::string sha256_hex(const std::vector<uint8_t>& bytes);

// True for exactly 64 hexadecimal characters (either case). This is the gate a
// hash has to pass before it is used as a cache key or echoed back to a client.
bool is_sha256_hex(const std::string& value);

} // namespace mc::content
