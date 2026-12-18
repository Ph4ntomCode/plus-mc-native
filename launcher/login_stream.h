// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "account.h"
#include "net/cipher_stream.h"
#include "protocol/ids.h"
#include <vector>

namespace mc::account {
// Preserve the same transport reference through Login, Configuration and Play.
class LoginStream final : public net::Stream {
public:
  explicit LoginStream(net::Stream& raw) : raw_(raw) {}
  bool enable(const std::vector<uint8_t>& packet, int threshold, std::string* error,
              const Request& request = https);
  bool read_exact(uint8_t* out, size_t n) override {
    return io().read_exact(out, n);
  }
  bool write_all(const uint8_t* data, size_t n) override {
    return io().write_all(data, n);
  }
  bool wait_readable(int ms) override {
    return io().wait_readable(ms);
  }

private:
  net::Stream& io() {
    return cipher_ ? *cipher_ : raw_;
  }
  net::Stream& raw_;
  std::unique_ptr<net::CipherStream> cipher_;
};
} // namespace mc::account
