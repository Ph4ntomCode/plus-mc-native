// SPDX-License-Identifier: GPL-3.0-or-later
#include "login_stream.h"
#include "net/byte_buffer.h"
#include "protocol/framing.h"
#include "server/online_auth.h"
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

namespace mc::account {
bool LoginStream::enable(const std::vector<uint8_t>& packet, int threshold, std::string* error,
                         const Request& request) {
  *error = "Invalid server encryption request.";
  net::Reader reader(packet);
  uint32_t size = 0;
  uint8_t authenticate = 0;
  std::string server_id;
  std::vector<uint8_t> der, nonce, secret(16);
  if (cipher_ || packet.size() > 8192 || !reader.string(&server_id) || server_id.size() > 20 ||
      !reader.varint(&size) || size > 4096 || !size || !reader.bytes(size, &der) ||
      !reader.varint(&size) || !size || size > 64 || !reader.bytes(size, &nonce) ||
      !reader.u8(&authenticate) || authenticate > 1 || reader.remaining(1))
    return false;
  if (authenticate && !current().valid()) {
    *error = "This server requires an online profile. Sign in with Microsoft first.";
    return false;
  }
  const unsigned char* cursor = der.data();
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(d2i_PUBKEY(nullptr, &cursor, der.size()),
                                                          EVP_PKEY_free);
  if (!key || cursor != der.data() + der.size() || EVP_PKEY_base_id(key.get()) != EVP_PKEY_RSA ||
      EVP_PKEY_bits(key.get()) < 1024 || EVP_PKEY_bits(key.get()) > 4096 ||
      !server::mc_random_bytes(secret.data(), secret.size()))
    return false;
  net::Writer response;
  response.varint(protocol::checked_packet_id(
      protocol::serverbound_template_id(protocol::State::Login, "key")));
  for (auto* input : {&secret, &nonce}) {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
        EVP_PKEY_CTX_new(key.get(), nullptr), EVP_PKEY_CTX_free);
    size_t n = EVP_PKEY_size(key.get());
    std::vector<uint8_t> out(n);
    if (!ctx || EVP_PKEY_encrypt_init(ctx.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_padding(ctx.get(), RSA_PKCS1_PADDING) <= 0 ||
        EVP_PKEY_encrypt(ctx.get(), out.data(), &n, input->data(), input->size()) <= 0)
      return false;
    response.varint(n);
    response.bytes(out.data(), n);
  }
  if (authenticate &&
      !join(current(), server::mc_auth_hex_digest(server_id, secret, der), request)) {
    *error = "Minecraft could not authorize this join. Sign in again and retry.";
    return false;
  }
  if (!protocol::write_frame(raw_, threshold, std::move(response).take())) {
    *error = "Could not complete encrypted login.";
    return false;
  }
  cipher_ = std::make_unique<net::CipherStream>(raw_, secret.data());
  error->clear();
  return true;
}
} // namespace mc::account
