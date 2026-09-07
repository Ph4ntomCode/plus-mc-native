// SPDX-License-Identifier: GPL-3.0-or-later
#include "world/nbt.h"

#include <algorithm>
#include <cstring>

namespace mc::world::nbt {

namespace {

// Anything above this is a corrupt length claim (defense in depth; real chunk
// NBT payloads are ~10 KiB and section light arrays are 2 KiB).
constexpr size_t kMaxArrayBytes = 16 * 1024 * 1024;
constexpr size_t kMaxStringBytes = 1024 * 1024;
constexpr size_t kMaxItems = 4 * 1024 * 1024;

// Bounds-checked cursor over the input payload.
class Reader {
public:
  Reader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

  bool ok() const { return pos_ <= len_; }
  size_t remaining() const { return len_ - pos_; }

  bool u8(uint8_t* out) {
    if (pos_ >= len_) return false;
    *out = data_[pos_++];
    return true;
  }

  template <typename T>
  bool take(T* out) {
    // NBT is big-endian: assemble byte-by-byte (host-endian independent).
    if (remaining() < sizeof(T)) return false;
    if constexpr (sizeof(T) == 1) {
      *out = data_[pos_];
    } else if constexpr (sizeof(T) == 2) {
      uint16_t v = static_cast<uint16_t>((data_[pos_] << 8) | data_[pos_ + 1]);
      std::memcpy(out, &v, sizeof(v));
    } else if constexpr (sizeof(T) == 4) {
      uint32_t v = 0;
      for (int i = 0; i < 4; ++i)
        v = (v << 8) | data_[pos_ + static_cast<size_t>(i)];
      std::memcpy(out, &v, sizeof(v));
    } else if constexpr (sizeof(T) == 8) {
      uint64_t v = 0;
      for (int i = 0; i < 8; ++i)
        v = (v << 8) | data_[pos_ + static_cast<size_t>(i)];
      std::memcpy(out, &v, sizeof(v));
    }
    pos_ += sizeof(T);
    return true;
  }

  bool bytes(size_t n, const uint8_t** out) {
    if (remaining() < n) return false;
    *out = data_ + pos_;
    pos_ += n;
    return true;
  }

private:
  const uint8_t* data_;
  size_t len_;
  size_t pos_ = 0;
};

bool read_string(Reader& r, std::string* out) {
  uint16_t len = 0;
  if (!r.take(&len)) return false;
  const uint8_t* p = nullptr;
  if (!r.bytes(len, &p)) return false;
  out->assign(reinterpret_cast<const char*>(p), len);
  return true;
}

// Reads one named payload (tag byte + name + value). Returns false on
// malformed input. The caller already consumed the tag byte when `named` is
// false is never used: roots and compound fields both read [tag][name] here.
bool read_value(Reader& r, Tag tag, Value* out) {
  out->type = tag;
  switch (tag) {
    case Tag::Byte: {
      uint8_t b = 0;
      if (!r.u8(&b)) return false;
      out->i = static_cast<int8_t>(b);
      return true;
    }
    case Tag::Short: {
      int16_t v = 0;
      if (!r.take(&v)) return false;
      out->i = v;
      return true;
    }
    case Tag::Int: {
      int32_t v = 0;
      if (!r.take(&v)) return false;
      out->i = v;
      return true;
    }
    case Tag::Long: {
      int64_t v = 0;
      if (!r.take(&v)) return false;
      out->i = v;
      return true;
    }
    case Tag::Float: {
      uint32_t bits = 0;
      if (!r.take(&bits)) return false;
      float f = 0;
      std::memcpy(&f, &bits, sizeof(f));
      out->d = f;
      return true;
    }
    case Tag::Double: {
      uint64_t bits = 0;
      if (!r.take(&bits)) return false;
      double d = 0;
      std::memcpy(&d, &bits, sizeof(d));
      out->d = d;
      return true;
    }
    case Tag::ByteArray: {
      int32_t n = 0;
      if (!r.take(&n) || n < 0) return false;
      const size_t count = static_cast<size_t>(n);
      if (count > kMaxArrayBytes) return false;
      const uint8_t* p = nullptr;
      if (!r.bytes(count, &p)) return false;
      out->bytes.assign(p, p + count);
      return true;
    }
    case Tag::IntArray: {
      int32_t n = 0;
      if (!r.take(&n) || n < 0) return false;
      const size_t count = static_cast<size_t>(n);
      if (count > kMaxItems || count > r.remaining() / 4) return false;
      out->ints.resize(count);
      for (auto& v : out->ints) {
        int32_t x = 0;
        if (!r.take(&x)) return false;
        v = x;
      }
      return true;
    }
    case Tag::LongArray: {
      int32_t n = 0;
      if (!r.take(&n) || n < 0) return false;
      const size_t count = static_cast<size_t>(n);
      if (count > kMaxItems || count > r.remaining() / 8) return false;
      out->longs.resize(count);
      for (auto& v : out->longs) {
        int64_t x = 0;
        if (!r.take(&x)) return false;
        v = x;
      }
      return true;
    }
    case Tag::String: {
      return read_string(r, &out->s);
    }
    case Tag::List: {
      uint8_t elem = 0;
      int32_t n = 0;
      if (!r.u8(&elem) || !r.take(&n) || n < 0) return false;
      const size_t count = static_cast<size_t>(n);
      if (count > kMaxItems) return false;
      if (elem == 0 && count != 0) return false;  // only End lists are empty
      out->list_type = static_cast<Tag>(elem);
      // Preflight: every element needs at least one byte (its tag when
      // compound, its payload otherwise) so a giant count can't pass here
      // and then fail element-by-element on a short buffer.
      if (elem != 0 && count > r.remaining()) return false;
      out->items.reserve(count);
      for (size_t i = 0; i < count; ++i) {
        Value item;
        if (!read_value(r, static_cast<Tag>(elem), &item)) return false;
        out->items.push_back(std::move(item));
      }
      return true;
    }
    case Tag::Compound: {
      for (;;) {
        uint8_t t = 0;
        if (!r.u8(&t)) return false;
        if (t == 0) return true;  // end tag
        if (t > static_cast<uint8_t>(Tag::LongArray)) return false;
        std::string name;
        if (!read_string(r, &name)) return false;
        Value field;
        if (!read_value(r, static_cast<Tag>(t), &field)) return false;
        out->fields.emplace_back(std::move(name), std::move(field));
      }
    }
    case Tag::End:
      return false;  // a bare end tag is never a payload
  }
  return false;
}

} // namespace

const Value* child(const Value& v, std::string_view key) {
  if (v.type != Tag::Compound) return nullptr;
  for (const auto& [name, field] : v.fields) {
    if (name == key) return &field;
  }
  return nullptr;
}

std::optional<int64_t> as_int(const Value& v) {
  switch (v.type) {
    case Tag::Byte:
    case Tag::Short:
    case Tag::Int:
    case Tag::Long:
      return v.i;
    default:
      return std::nullopt;
  }
}

std::optional<double> as_float(const Value& v) {
  if (v.type == Tag::Float || v.type == Tag::Double) return v.d;
  return std::nullopt;
}

std::optional<std::string_view> as_string(const Value& v) {
  if (v.type != Tag::String) return std::nullopt;
  return std::string_view(v.s);
}

const std::vector<int8_t>* as_bytes(const Value& v) {
  return v.type == Tag::ByteArray ? &v.bytes : nullptr;
}

const std::vector<int32_t>* as_ints(const Value& v) {
  return v.type == Tag::IntArray ? &v.ints : nullptr;
}

const std::vector<int64_t>* as_longs(const Value& v) {
  return v.type == Tag::LongArray ? &v.longs : nullptr;
}

std::optional<Value> parse(const uint8_t* data, size_t len) {
  if (data == nullptr || len < 2) return std::nullopt;  // tag + empty name
  Reader r(data, len);
  uint8_t t = 0;
  if (!r.u8(&t) || t != static_cast<uint8_t>(Tag::Compound)) return std::nullopt;
  std::string root_name;
  if (!read_string(r, &root_name)) return std::nullopt;  // usually empty
  Value root;
  if (!read_value(r, Tag::Compound, &root)) return std::nullopt;
  if (root.type != Tag::Compound) return std::nullopt;
  return root;
}

} // namespace mc::world::nbt
