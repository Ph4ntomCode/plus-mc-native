// SPDX-License-Identifier: GPL-3.0-or-later
#include "net/cipher_stream.h"

#include <openssl/evp.h>

#include <cstdint>
#include <vector>

namespace mc::net {

struct CipherStream::Impl {
  Stream& raw;
  EVP_CIPHER_CTX* enc = nullptr;
  EVP_CIPHER_CTX* dec = nullptr;

  Impl(Stream& raw_, const uint8_t secret[16]) : raw(raw_) {
    enc = EVP_CIPHER_CTX_new();
    dec = EVP_CIPHER_CTX_new();
    if (!enc || !dec)
      return; // contexts stay null; every call then fails closed
    const EVP_CIPHER* cipher = EVP_aes_128_cfb8();
    // Key and IV are both the shared secret (vanilla behaviour).
    EVP_EncryptInit_ex(enc, cipher, nullptr, secret, secret);
    EVP_DecryptInit_ex(dec, cipher, nullptr, secret, secret);
  }
  ~Impl() {
    if (enc)
      EVP_CIPHER_CTX_free(enc);
    if (dec)
      EVP_CIPHER_CTX_free(dec);
  }
};

CipherStream::CipherStream(Stream& raw, const uint8_t secret[16])
    : impl_(std::make_unique<Impl>(raw, secret)) {}

CipherStream::~CipherStream() = default;

CipherStream::CipherStream(CipherStream&&) noexcept = default;
CipherStream& CipherStream::operator=(CipherStream&&) noexcept = default;

bool CipherStream::read_exact(uint8_t* out, size_t n) {
  if (!impl_ || !impl_->dec)
    return false;
  if (!impl_->raw.read_exact(out, n))
    return false;
  int produced = 0;
  if (EVP_DecryptUpdate(impl_->dec, out, &produced, out, static_cast<int>(n)) != 1)
    return false;
  return static_cast<size_t>(produced) == n;
}

bool CipherStream::write_all(const uint8_t* data, size_t n) {
  if (!impl_ || !impl_->enc)
    return false;
  std::vector<uint8_t> ciphertext(n + EVP_MAX_BLOCK_LENGTH);
  int produced = 0;
  if (EVP_EncryptUpdate(impl_->enc, ciphertext.data(), &produced, data, static_cast<int>(n)) != 1)
    return false;
  return impl_->raw.write_all(ciphertext.data(), static_cast<size_t>(produced));
}

} // namespace mc::net
