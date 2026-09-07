// SPDX-License-Identifier: GPL-3.0-or-later
//
// Read-only NBT (Named Binary Tag) parser for world data (26.2 Anvil chunk
// NBT). NBT is big-endian throughout; strings are UTF-8 with a u16 length;
// lists carry a one-byte element type; compound fields are name/tag pairs
// terminated by a zero tag.
//
// The parser is hardened the same way as the protocol framing: every read is
// bounds-checked, allocation sizes are capped, and malformed input yields
// std::nullopt instead of undefined behavior. Parsing produces a lightweight
// tree that the Anvil chunk loader and the wire encoder query directly.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mc::world::nbt {

// Tag ids as they appear on the wire (NBT format is stable since forever).
enum class Tag : uint8_t {
  End = 0,
  Byte = 1,
  Short = 2,
  Int = 3,
  Long = 4,
  Float = 5,
  Double = 6,
  ByteArray = 7,
  String = 8,
  List = 9,
  Compound = 10,
  IntArray = 11,
  LongArray = 12,
};

// Parsed NBT value. Only the member matching `type` is meaningful; the others
// are left defaulted. Compounds keep insertion order (field order is
// semantically irrelevant to consumers but preserved for fidelity).
struct Value {
  Tag type = Tag::End;
  int64_t i = 0;                  // Byte / Short / Int / Long
  double d = 0;                   // Float / Double
  std::string s;                  // String
  std::vector<int8_t> bytes;      // ByteArray
  std::vector<int32_t> ints;      // IntArray
  std::vector<int64_t> longs;     // LongArray
  Tag list_type = Tag::End;       // List (element type)
  std::vector<Value> items;       // List elements
  std::vector<std::pair<std::string, Value>> fields;  // Compound (ordered)
};

// Returns the child compound field named `key`, or nullptr when `v` is not a
// compound or has no such field.
const Value* child(const Value& v, std::string_view key);

// Typed accessors. Each returns std::nullopt when `v` has the wrong type.
std::optional<int64_t> as_int(const Value& v);        // byte/short/int/long
std::optional<double> as_float(const Value& v);       // float/double
std::optional<std::string_view> as_string(const Value& v);
const std::vector<int8_t>* as_bytes(const Value& v);  // ByteArray
const std::vector<int32_t>* as_ints(const Value& v);  // IntArray
const std::vector<int64_t>* as_longs(const Value& v); // LongArray

// Parses one named root compound from `data` (the entire payload, starting at
// the root's tag byte). Chunk NBT roots carry an empty name. Returns nullopt
// on truncation, an unknown tag, or an implausible length claim. The returned
// Value is the root compound itself.
std::optional<Value> parse(const uint8_t* data, size_t len);

} // namespace mc::world::nbt
