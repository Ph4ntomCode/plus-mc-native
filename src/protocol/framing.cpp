// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/framing.h"

#include <zlib.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "net/byte_buffer.h"

namespace mc::protocol {

namespace {

// Reads a VarInt from the connection, byte by byte. On success returns the
// value and the number of bytes it occupied on the wire.
struct VarIntResult {
  uint32_t value = 0;
  int bytes = 0;
};
std::optional<VarIntResult> read_varint(mc::net::Connection& conn) {
  VarIntResult r;
  for (int i = 0; i < 5; ++i) {
    uint8_t byte = 0;
    if (!conn.read_exact(&byte, 1))
      return std::nullopt;
    ++r.bytes;
    r.value |= static_cast<uint32_t>(byte & 0x7F) << (7 * i);
    if ((byte & 0x80) == 0)
      return r;
  }
  return std::nullopt; // VarInt over 5 bytes
}

bool inflate_all(const uint8_t* src, size_t src_len, size_t expected, std::vector<uint8_t>* out) {
  if (expected == 0 || expected > kMaxFrameSize)
    return false;
  z_stream zs{};
  if (inflateInit(&zs) != Z_OK)
    return false; // zlib wrapper (RFC 1950)
  out->resize(expected);
  zs.next_in = const_cast<Bytef*>(src);
  zs.avail_in = static_cast<uInt>(src_len);
  zs.next_out = out->data();
  zs.avail_out = static_cast<uInt>(expected);
  int rc = inflate(&zs, Z_FINISH);
  bool ok = (rc == Z_STREAM_END) && zs.total_out == expected && zs.avail_in == 0;
  inflateEnd(&zs);
  return ok;
}

} // namespace

std::optional<std::vector<uint8_t>> read_frame(mc::net::Connection& conn, int threshold) {
  auto length = read_varint(conn);
  if (!length || length->value == 0 || length->value > kMaxFrameSize + 5)
    return std::nullopt;

  if (threshold < 0) {
    // Plain frame: [length][packet data].
    if (length->value > kMaxFrameSize)
      return std::nullopt;
    std::vector<uint8_t> payload(length->value);
    if (!conn.read_exact(payload.data(), payload.size()))
      return std::nullopt;
    return payload;
  }

  // Compressed frame: [length][dataLength][data]; `length` counts the bytes of
  // dataLength plus the data that follows it.
  auto data_length = read_varint(conn);
  if (!data_length)
    return std::nullopt;
  const size_t data_size = length->value - static_cast<size_t>(data_length->bytes);
  if (data_size > kMaxFrameSize)
    return std::nullopt;

  std::vector<uint8_t> data(data_size);
  if (!conn.read_exact(data.data(), data.size()))
    return std::nullopt;

  if (data_length->value == 0) {
    // Under-threshold packet, transmitted raw.
    return data;
  }
  // Compressed packet: dataLength is the uncompressed size.
  std::vector<uint8_t> payload;
  if (!inflate_all(data.data(), data.size(), data_length->value, &payload))
    return std::nullopt;
  return payload;
}

bool write_frame(mc::net::Connection& conn, int threshold, const std::vector<uint8_t>& payload) {
  std::vector<uint8_t> frame;
  if (threshold < 0) {
    // Plain framing (compression disabled): [length][packet data].
    mc::net::encode_varint(static_cast<uint32_t>(payload.size()), frame);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return conn.write_all(frame.data(), frame.size());
  }

  // Compression enabled: EVERY frame uses [dataLength][data], where under-
  // threshold packets carry dataLength = 0 followed by the raw packet.
  std::vector<uint8_t> body;
  if (payload.size() < static_cast<size_t>(threshold)) {
    mc::net::encode_varint(0, body);
    body.insert(body.end(), payload.begin(), payload.end());
  } else {
    uLongf bound = compressBound(static_cast<uLong>(payload.size()));
    std::vector<uint8_t> compressed(bound);
    uLongf produced = bound;
    int rc = compress2(compressed.data(), &produced, payload.data(),
                       static_cast<uLong>(payload.size()), Z_DEFAULT_COMPRESSION);
    if (rc != Z_OK)
      return false;
    compressed.resize(produced);
    mc::net::encode_varint(static_cast<uint32_t>(payload.size()), body); // dataLength
    body.insert(body.end(), compressed.begin(), compressed.end());
  }
  mc::net::encode_varint(static_cast<uint32_t>(body.size()), frame); // frame length
  frame.insert(frame.end(), body.begin(), body.end());
  return conn.write_all(frame.data(), frame.size());
}

} // namespace mc::protocol
