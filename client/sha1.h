// SPDX-License-Identifier: GPL-3.0-or-later
//
// Match the SHA-1 digests in the installed launcher's profile and asset
// index. These checks detect changed files. They cannot establish ownership.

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
