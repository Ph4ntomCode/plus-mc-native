// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/framing.h"

#include <zlib.h>

#include <algorithm>
#include <array>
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
std::optional<VarIntResult> read_varint(mc::net::Stream& stream) {
  VarIntResult r;
  for (int i = 0; i < 5; ++i) {
    uint8_t byte = 0;
    if (!stream.read_exact(&byte, 1))
      return std::nullopt;
    ++r.bytes;
    r.value |= static_cast<uint32_t>(byte & 0x7F) << (7 * i);
    if ((byte & 0x80) == 0)
      return r;
  }
  return std::nullopt; // VarInt over 5 bytes
}

// VarInt over a byte buffer, non-consuming. Returns the byte count on success.
int peek_varint(const std::vector<uint8_t>& buf, size_t pos, uint32_t* value) {
  uint32_t v = 0;
  for (int i = 0; i < 5; ++i) {
    if (pos + static_cast<size_t>(i) >= buf.size())
      return 0; // need more bytes
    const uint8_t byte = buf[pos + static_cast<size_t>(i)];
    v |= static_cast<uint32_t>(byte & 0x7F) << (7 * i);
    if ((byte & 0x80) == 0) {
      *value = v;
      return i + 1;
    }
  }
  return -1; // >5 bytes: invalid
}

bool inflate_all(const uint8_t* src, size_t src_len, size_t expected, std::vector<uint8_t>* out) {
  if (expected == 0 || expected > kMaxFrameSize)
    return false;
  z_stream zs{};
  if (inflateInit(&zs) != Z_OK)
    return false; // zlib wrapper (RFC 1950)
  // Inflate in bounded chunks and grow the output only as bytes are actually
  // produced. A stream that lies about `expected` (or is garbage) therefore
  // costs almost nothing, instead of a full up-to-8-MiB pre-allocation per
  // hostile frame.
  std::array<uint8_t, 16384> chunk{};
  zs.next_in = const_cast<Bytef*>(src);
  zs.avail_in = static_cast<uInt>(src_len);
  bool ok = false;
  for (;;) {
    zs.next_out = chunk.data();
    zs.avail_out = static_cast<uInt>(chunk.size());
    const int rc = inflate(&zs, Z_NO_FLUSH);
    const size_t produced = chunk.size() - zs.avail_out;
    if (produced > 0) {
      if (out->size() + produced > expected || out->size() + produced > kMaxFrameSize) {
        ok = false;
        break;
      }
      out->insert(out->end(), chunk.data(), chunk.data() + produced);
    }
    if (rc == Z_STREAM_END) {
      ok = (out->size() == expected) && (zs.avail_in == 0);
      break;
    }
    if (rc != Z_OK) {
      ok = false; // Z_BUF_ERROR / Z_DATA_ERROR / ...: corrupt or truncated
      break;
    }
    // rc == Z_OK: continue only while there is more input to feed; with no
    // input left the next call would return Z_BUF_ERROR and we fail above.
    if (zs.avail_in == 0 && zs.avail_out != 0)
      break; // no progress possible without more input: truncated stream
  }
  inflateEnd(&zs);
  return ok;
}

} // namespace

// Reads `n` bytes from the stream into `out`, but in bounded slices so the
// buffer grows only as data actually arrives. A frame length claim therefore
// cannot force an up-to-kMaxFrameSize allocation up front: a peer that claims
// a huge frame and sends nothing costs at most one slice.
bool read_exact_chunked(mc::net::Stream& stream, size_t n, std::vector<uint8_t>* out) {
  out->clear();
  out->reserve(std::min(n, kMaxFrameSize));
  std::array<uint8_t, 16384> chunk{};
  size_t need = n;
  while (need > 0) {
    const size_t take = std::min(need, chunk.size());
    if (!stream.read_exact(chunk.data(), take))
      return false;
    out->insert(out->end(), chunk.data(), chunk.data() + take);
    need -= take;
  }
  return true;
}

std::optional<std::vector<uint8_t>> read_frame(mc::net::Stream& stream, int threshold) {
  auto length = read_varint(stream);
  if (!length || length->value == 0 || length->value > kMaxFrameSize + 5)
    return std::nullopt;

  if (threshold < 0) {
    // Plain frame: [length][packet data].
    if (length->value > kMaxFrameSize)
      return std::nullopt;
    std::vector<uint8_t> payload;
    if (!read_exact_chunked(stream, length->value, &payload))
      return std::nullopt;
    return payload;
  }

  // Compressed frame: [length][dataLength][data]; `length` counts the bytes of
  // dataLength plus the data that follows it.
  auto data_length = read_varint(stream);
  if (!data_length)
    return std::nullopt;
  const size_t data_size = length->value - static_cast<size_t>(data_length->bytes);
  if (data_size > kMaxFrameSize)
    return std::nullopt;

  std::vector<uint8_t> data;
  if (!read_exact_chunked(stream, data_size, &data))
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

bool append_frame(std::vector<uint8_t>* out, const std::vector<uint8_t>& payload, int threshold) {
  if (threshold < 0) {
    // Plain framing (compression disabled): [length][packet data].
    mc::net::encode_varint(static_cast<uint32_t>(payload.size()), *out);
    out->insert(out->end(), payload.begin(), payload.end());
    return true;
  }

  // Compression enabled: EVERY frame uses [dataLength][data], where under-
  // threshold packets carry dataLength = 0 followed by the raw packet. That
  // branch is written straight into `out`: a fan-out that batches a tick's
  // packets for one connection pays one append and no temporary frame at all.
  if (payload.size() < static_cast<size_t>(threshold)) {
    mc::net::encode_varint(static_cast<uint32_t>(payload.size() + 1), *out); // frame length
    out->push_back(0);                                                       // dataLength
    out->insert(out->end(), payload.begin(), payload.end());
    return true;
  }
  uLongf bound = compressBound(static_cast<uLong>(payload.size()));
  std::vector<uint8_t> compressed(bound);
  uLongf produced = bound;
  int rc = compress2(compressed.data(), &produced, payload.data(),
                     static_cast<uLong>(payload.size()), Z_DEFAULT_COMPRESSION);
  if (rc != Z_OK)
    return false;
  compressed.resize(produced);
  std::vector<uint8_t> data_length; // dataLength = the uncompressed size
  mc::net::encode_varint(static_cast<uint32_t>(payload.size()), data_length);
  mc::net::encode_varint(static_cast<uint32_t>(data_length.size() + compressed.size()),
                         *out); // frame length
  out->insert(out->end(), data_length.begin(), data_length.end());
  out->insert(out->end(), compressed.begin(), compressed.end());
  return true;
}

std::vector<uint8_t> encode_frame(const std::vector<uint8_t>& payload, int threshold) {
  std::vector<uint8_t> frame;
  if (!append_frame(&frame, payload, threshold))
    return {}; // empty: callers that write it will fail the connection
  return frame;
}

bool write_frame(mc::net::Stream& stream, int threshold, const std::vector<uint8_t>& payload) {
  const std::vector<uint8_t> frame = encode_frame(payload, threshold);
  if (frame.empty() && !payload.empty())
    return false; // a compression failure is not a frame
  return stream.write_all(frame.data(), frame.size());
}

bool write_encoded_frame(mc::net::Stream& stream, const std::vector<uint8_t>& frame) {
  return stream.write_all(frame.data(), frame.size());
}

bool consume_frame(std::vector<uint8_t>& buf, int threshold, std::vector<uint8_t>* out) {
  uint32_t length = 0;
  const int length_bytes = peek_varint(buf, 0, &length);
  if (length_bytes == 0)
    return false; // partial length varint
  if (length_bytes < 0 || length == 0 || length > kMaxFrameSize + 5) {
    buf.clear(); // unrecoverable framing
    return false;
  }
  const size_t frame_bytes = static_cast<size_t>(length_bytes) + length;
  if (buf.size() < frame_bytes)
    return false; // partial frame

  const uint8_t* body = buf.data() + length_bytes;
  const size_t body_len = length;
  std::vector<uint8_t> payload;
  if (threshold < 0) {
    if (length > kMaxFrameSize) {
      buf.clear();
      return false;
    }
    payload.assign(body, body + body_len);
  } else {
    // Compressed framing: [dataLength][data]; the frame length counts the
    // bytes of the dataLength varint plus the data that follows it.
    uint32_t data_length = 0;
    const int dl_bytes = peek_varint(buf, static_cast<size_t>(length_bytes), &data_length);
    // The frame is already complete, so an incomplete dataLength varint here
    // means the stream is corrupt, not merely partial.
    if (dl_bytes <= 0 || static_cast<size_t>(dl_bytes) > body_len) {
      buf.clear();
      return false;
    }
    const size_t data_size = body_len - static_cast<size_t>(dl_bytes);
    if (data_size > kMaxFrameSize) {
      buf.clear();
      return false;
    }
    const uint8_t* data = body + dl_bytes;
    if (data_length == 0) {
      payload.assign(data, data + data_size);
    } else if (!inflate_all(data, data_size, data_length, &payload)) {
      buf.clear();
      return false;
    }
  }

  buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(frame_bytes));
  *out = std::move(payload);
  return true;
}

} // namespace mc::protocol
