// SPDX-License-Identifier: GPL-3.0-or-later
//
// SHA-1, for the prepared asset cache's file digests.
//
// The cache records one digest per file (`docs/NATIVE-CLIENT.md` §3: a versioned,
// hash-indexed cache) and the reader rejects an entry whose bytes no longer
// match, which is how a half-written or edited cache degrades to the generated
// art instead of drawing the wrong texture. SHA-1 is what the game's own asset
// index uses for the same purpose, so a digest in the manifest can be compared
// with the store's without a second algorithm.
//
// This is a plain implementation with no OpenSSL: the client must not pull a
// crypto library in just to hash its own cache, and the server's TLS stack is
// not linked into the client at all.

#pragma once

#include <cstddef>
#include <string>

namespace mc::client {

// Lower-case hex, 40 characters.
std::string sha1_hex(const void* data, std::size_t size);

// Convenience for a file already in memory.
inline std::string sha1_hex(const std::string& bytes) {
  return sha1_hex(bytes.data(), bytes.size());
}

} // namespace mc::client
