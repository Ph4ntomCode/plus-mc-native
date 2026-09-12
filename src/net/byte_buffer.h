// SPDX-License-Identifier: GPL-3.0-or-later
//
// Byte buffer codec for the Minecraft protocol. All multi-byte integers are
// big-endian. VarInt/VarLong follow the standard 7-bit continuation format.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mc::net {

// Encodes `value` as a VarInt. Returns the number of bytes written.
int encode_varint(uint32_t value, std::vector<uint8_t>& out);
// Encodes `value` as a VarLong. Returns the number of bytes written.
int encode_varlong(uint64_t value, std::vector<uint8_t>& out);

// Decodes a VarInt from `data` starting at `*pos`. On success advances `*pos`
// and returns true; on truncation or overflow returns false (pos untouched).
bool decode_varint(const std::vector<uint8_t>& data, size_t* pos, uint32_t* out);

// Growable writer. Appends length-prefixed strings (VarInt length + UTF-8).
class Writer {
public:
  void u8(uint8_t v) {
    buf_.push_back(v);
  }
  void u16(uint16_t v) {
    buf_.push_back(static_cast<uint8_t>(v >> 8));
    buf_.push_back(static_cast<uint8_t>(v));
  }
  void u32(uint32_t v) {
    buf_.push_back(static_cast<uint8_t>(v >> 24));
    buf_.push_back(static_cast<uint8_t>(v >> 16));
    buf_.push_back(static_cast<uint8_t>(v >> 8));
    buf_.push_back(static_cast<uint8_t>(v));
  }
  void i64(int64_t v) {
    u64(static_cast<uint64_t>(v));
  }
  void u64(uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8)
      buf_.push_back(static_cast<uint8_t>(v >> shift));
  }
  void f32(float v) {
    uint32_t bits;
    // Bit-copy float into a uint32_t (IEEE 754, big-endian on the wire).
    __builtin_memcpy(&bits, &v, sizeof(bits));
    u32(bits);
  }
  void f64(double v) {
    uint64_t bits;
    __builtin_memcpy(&bits, &v, sizeof(bits));
    u64(bits);
  }
  void varint(uint32_t v) {
    encode_varint(v, buf_);
  }
  void varlong(uint64_t v) {
    encode_varlong(v, buf_);
  }
  void string(const std::string& s) {
    varint(static_cast<uint32_t>(s.size()));
    buf_.insert(buf_.end(), s.begin(), s.end());
  }
  void bytes(const uint8_t* p, size_t n) {
    buf_.insert(buf_.end(), p, p + n);
  }
  void bytes(const std::vector<uint8_t>& v) {
    bytes(v.data(), v.size());
  }
  void reserve(size_t n) {
    buf_.reserve(n);
  }
  std::vector<uint8_t> take() && {
    return std::move(buf_);
  }

private:
  std::vector<uint8_t> buf_;
};

// Non-owning reader over a byte vector. Methods return false on truncation
// instead of throwing, so protocol code can close the connection cleanly.
class Reader {
public:
  explicit Reader(const std::vector<uint8_t>& data) : data_(data) {}

  bool remaining(size_t n) const {
    return pos_ + n <= data_.size();
  }
  size_t position() const {
    return pos_;
  }

  bool u8(uint8_t* out) {
    if (!remaining(1))
      return false;
    *out = data_[pos_++];
    return true;
  }
  bool u16(uint16_t* out) {
    if (!remaining(2))
      return false;
    *out = static_cast<uint16_t>((data_[pos_] << 8) | data_[pos_ + 1]);
    pos_ += 2;
    return true;
  }
  bool u32(uint32_t* out) {
    if (!remaining(4))
      return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
      v = (v << 8) | data_[pos_ + static_cast<size_t>(i)];
    *out = v;
    pos_ += 4;
    return true;
  }
  bool i64(int64_t* out) {
    uint64_t v = 0;
    if (!u64(&v))
      return false;
    *out = static_cast<int64_t>(v);
    return true;
  }
  bool f32(float* out) {
    uint32_t bits = 0;
    if (!u32(&bits))
      return false;
    __builtin_memcpy(out, &bits, sizeof(bits));
    return true;
  }
  bool f64(double* out) {
    uint64_t bits = 0;
    if (!u64(&bits))
      return false;
    __builtin_memcpy(out, &bits, sizeof(bits));
    return true;
  }
  // Reads the next `n` bytes into `out`. Returns false on truncation.
  bool bytes(uint32_t n, std::vector<uint8_t>* out) {
    if (!remaining(n))
      return false;
    out->assign(data_.begin() + static_cast<ptrdiff_t>(pos_),
                data_.begin() + static_cast<ptrdiff_t>(pos_ + n));
    pos_ += n;
    return true;
  }
  // Appends the remaining unread bytes to `out`. Always succeeds.
  void rest(std::vector<uint8_t>* out) const {
    out->insert(out->end(), data_.begin() + static_cast<ptrdiff_t>(pos_), data_.end());
  }
  bool u64(uint64_t* out) {
    if (!remaining(8))
      return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
      v = (v << 8) | data_[pos_ + static_cast<size_t>(i)];
    *out = v;
    pos_ += 8;
    return true;
  }
  bool varint(uint32_t* out) {
    return decode_varint(data_, &pos_, out);
  }
  bool string(std::string* out) {
    uint32_t len = 0;
    if (!varint(&len))
      return false;
    if (!remaining(len))
      return false;
    out->assign(reinterpret_cast<const char*>(data_.data() + pos_), len);
    pos_ += len;
    return true;
  }
  bool at_end() const {
    return pos_ == data_.size();
  }

private:
  const std::vector<uint8_t>& data_;
  size_t pos_ = 0;
};

} // namespace mc::net
