// SPDX-License-Identifier: GPL-3.0-or-later
//
// MD5 over a byte string. This is not a security primitive here; it is the
// digest two vanilla algorithms are *defined* by, and both consume the raw
// 16 bytes rather than a hex string:
//
//   * `UUID.nameUUIDFromBytes("OfflinePlayer:" + name)` — the offline-mode
//     player id (src/server/session.cpp).
//   * `RandomSupport.seedFromHashOf` — the per-name seed a worldgen noise
//     function is built from (src/world/worldgen_random.cpp).
//
// OpenSSL is already a hard dependency of the engine (RSA/AES for online mode,
// and the seed hash itself), so this is a thin wrapper rather than a second
// MD5 implementation to keep in step with the first.
#pragma once

#include <openssl/evp.h>

#include <cstdint>
#include <string_view>

namespace mc::core {

// Writes MD5(data) into `out` (16 bytes). Returns false only when OpenSSL
// cannot supply the digest at all — an internal/build error, never a property
// of `data`, so callers must not treat it as rejected input.
inline bool md5_digest(std::string_view data, uint8_t out[16]) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  if (ctx == nullptr)
    return false;
  const bool ok = EVP_DigestInit_ex(ctx, EVP_md5(), nullptr) == 1 &&
                  EVP_DigestUpdate(ctx, data.data(), data.size()) == 1 &&
                  EVP_DigestFinal_ex(ctx, digest, &len) == 1 && len >= 16;
  EVP_MD_CTX_free(ctx);
  if (!ok)
    return false;
  for (int i = 0; i < 16; ++i)
    out[i] = digest[i];
  return true;
}

} // namespace mc::core
