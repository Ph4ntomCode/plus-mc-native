// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mc::plugins::config {
constexpr std::size_t kMaxBytes = 1024 * 1024;
constexpr std::size_t kMaxDepth = 32;
constexpr std::size_t kMaxNodes = 16384;
struct Value {
  enum class Type { kString, kInteger, kBoolean, kNumber, kNull, kArray, kObject };
  Type type = Type::kNull;
  std::shared_ptr<const std::string> text;
  int64_t integer = 0;
  bool boolean = false;
  double number = 0;
  std::vector<Value> array;
  std::map<std::string, Value> object;
};
bool valid_utf8(const std::string& text);
bool parse_json(const std::string& text, Value* out, std::string* error);
bool parse_toml(const std::string& text, Value* out, std::string* error,
                std::size_t* error_line = nullptr);
std::string json(const Value& value);
bool toml(const Value& value, std::string* out, std::string* error);
// Strict RFC6901 escapes; array indexes are canonical decimal indexes. Set
// creates an object member only at the final token; parents must exist.
const Value* pointer(const Value& root, const std::string& path);
bool set_pointer(Value* root, const std::string& path, Value value);
} // namespace mc::plugins::config
