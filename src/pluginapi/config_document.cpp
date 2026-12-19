// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/config_document.h"
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>

namespace mc::plugins::config {
bool valid_utf8(const std::string& s) {
  for (std::size_t i = 0; i < s.size();) {
    const auto c = static_cast<unsigned char>(s[i++]);
    if (c == 0)
      return false;
    if (c < 0x80)
      continue;
    unsigned n = 0;
    uint32_t cp = 0, minimum = 0;
    if (c >= 0xc2 && c <= 0xdf) {
      n = 1;
      cp = c & 31;
      minimum = 0x80;
    } else if (c >= 0xe0 && c <= 0xef) {
      n = 2;
      cp = c & 15;
      minimum = 0x800;
    } else if (c >= 0xf0 && c <= 0xf4) {
      n = 3;
      cp = c & 7;
      minimum = 0x10000;
    } else
      return false;
    if (i + n > s.size())
      return false;
    while (n--) {
      auto d = static_cast<unsigned char>(s[i++]);
      if ((d & 0xc0) != 0x80)
        return false;
      cp = (cp << 6) | (d & 63);
    }
    if (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
      return false;
  }
  return true;
}
namespace {
void utf8(std::string& s, uint32_t cp) {
  if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
    throw std::runtime_error("invalid Unicode scalar");
  if (cp < 0x80)
    s += char(cp);
  else if (cp < 0x800) {
    s += char(0xc0 | (cp >> 6));
    s += char(0x80 | (cp & 63));
  } else if (cp < 0x10000) {
    s += char(0xe0 | (cp >> 12));
    s += char(0x80 | ((cp >> 6) & 63));
    s += char(0x80 | (cp & 63));
  } else {
    s += char(0xf0 | (cp >> 18));
    s += char(0x80 | ((cp >> 12) & 63));
    s += char(0x80 | ((cp >> 6) & 63));
    s += char(0x80 | (cp & 63));
  }
}
bool bare(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '-' || c == '.';
}
struct Parser {
  const std::string& s;
  std::size_t p = 0;
  bool toml = false;
  std::size_t nodes = 0;
  [[noreturn]] void fail(const char* why) {
    throw std::runtime_error(std::string(why) + " at byte " + std::to_string(p));
  }
  void ws(bool lines = true) {
    while (p < s.size()) {
      if (s[p] == ' ' || s[p] == '\t' || (lines && (s[p] == '\r' || s[p] == '\n')))
        ++p;
      else if (toml && lines && s[p] == '#') {
        while (p < s.size() && s[p] != '\n')
          ++p;
      } else
        break;
    }
  }
  bool take(char c) {
    if (p < s.size() && s[p] == c) {
      ++p;
      return true;
    }
    return false;
  }
  uint32_t hex(unsigned n) {
    uint32_t v = 0;
    while (n--) {
      if (p == s.size())
        fail("short Unicode escape");
      char c = s[p++];
      v <<= 4;
      if (c >= '0' && c <= '9')
        v += c - '0';
      else if (c >= 'a' && c <= 'f')
        v += c - 'a' + 10;
      else if (c >= 'A' && c <= 'F')
        v += c - 'A' + 10;
      else
        fail("invalid Unicode escape");
    }
    return v;
  }
  std::string string() {
    if (p == s.size() || (s[p] != '"' && !(toml && s[p] == '\'')))
      fail("expected quoted string");
    char quote = s[p++];
    std::string out;
    while (p < s.size()) {
      unsigned char c = s[p++];
      if (c == quote)
        return out;
      if (c < 0x20 || (toml && c == 0x7f))
        fail("control character in string");
      if (c != '\\' || quote == '\'') {
        out += char(c);
        continue;
      }
      if (p == s.size())
        fail("unfinished string escape");
      char e = s[p++];
      switch (e) {
      case '"':
      case '\\':
        out += e;
        break;
      case '/':
        if (toml)
          fail("invalid TOML escape");
        out += e;
        break;
      case 'b':
        out += '\b';
        break;
      case 'f':
        out += '\f';
        break;
      case 'n':
        out += '\n';
        break;
      case 'r':
        out += '\r';
        break;
      case 't':
        out += '\t';
        break;
      case 'u': {
        uint32_t cp = hex(4);
        if (cp >= 0xd800 && cp <= 0xdbff) {
          if (toml || p + 2 > s.size() || s[p] != '\\' || s[p + 1] != 'u')
            fail("unpaired surrogate");
          p += 2;
          auto low = hex(4);
          if (low < 0xdc00 || low > 0xdfff)
            fail("unpaired surrogate");
          cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
        }
        utf8(out, cp);
        break;
      }
      case 'U':
        if (!toml)
          fail("invalid JSON escape");
        utf8(out, hex(8));
        break;
      default:
        fail("invalid string escape");
      }
    }
    fail("unterminated string");
  }
  std::string key() {
    if (p < s.size() && (s[p] == '"' || s[p] == '\''))
      return string();
    auto start = p;
    while (p < s.size() && bare(s[p]))
      ++p;
    if (start == p)
      fail("expected key");
    return s.substr(start, p - start);
  }
  Value number(const std::string& token) {
    std::size_t i = 0;
    if (i < token.size() && (token[i] == '-' || (toml && token[i] == '+')))
      ++i;
    auto start = i;
    while (i < token.size() && token[i] >= '0' && token[i] <= '9')
      ++i;
    if (start == i || (i - start > 1 && token[start] == '0'))
      fail("invalid number");
    bool floating = false;
    if (i < token.size() && token[i] == '.') {
      floating = true;
      auto begin = ++i;
      while (i < token.size() && token[i] >= '0' && token[i] <= '9')
        ++i;
      if (i == begin)
        fail("invalid fraction");
    }
    if (i < token.size() && (token[i] == 'e' || token[i] == 'E')) {
      floating = true;
      ++i;
      if (i < token.size() && (token[i] == '+' || token[i] == '-'))
        ++i;
      auto begin = i;
      while (i < token.size() && token[i] >= '0' && token[i] <= '9')
        ++i;
      if (i == begin)
        fail("invalid exponent");
    }
    if (i != token.size())
      fail("invalid number");
    Value v;
    if (!floating) {
      auto begin = token.data();
      if (*begin == '+')
        ++begin;
      auto result = std::from_chars(begin, token.data() + token.size(), v.integer);
      if (result.ec != std::errc() || result.ptr != token.data() + token.size())
        fail("integer overflow");
      v.type = Value::Type::kInteger;
    } else {
      std::istringstream in(token);
      in.imbue(std::locale::classic());
      in >> v.number;
      if (!in || !std::isfinite(v.number))
        fail("nonfinite or out of range number");
      v.type = Value::Type::kNumber;
    }
    return v;
  }
  Value value(std::size_t depth = 0) {
    if (++nodes > kMaxNodes)
      fail("configuration node limit exceeded");
    if (depth > kMaxDepth)
      fail("configuration depth limit exceeded");
    ws();
    if (p == s.size())
      fail("expected value");
    Value v;
    if (s[p] == '"' || (toml && s[p] == '\'')) {
      v.type = Value::Type::kString;
      v.text = std::make_shared<const std::string>(string());
      return v;
    }
    if (take('{')) {
      const auto opening = p;
      v.type = Value::Type::kObject;
      ws();
      if (take('}')) {
        if (toml && s.find_first_of("\r\n", opening) < p)
          fail("multiline inline table");
        return v;
      }
      for (;;) {
        auto name = toml ? key() : string();
        ws();
        if (!take(toml ? '=' : ':'))
          fail("expected object separator");
        auto child = value(depth + 1);
        if (!v.object.emplace(name, std::move(child)).second)
          fail("duplicate key");
        ws();
        if (take('}')) {
          if (toml && s.find_first_of("\r\n", opening) < p)
            fail("multiline inline table");
          return v;
        }
        if (!take(','))
          fail("expected comma");
        ws();
      }
    }
    if (take('[')) {
      v.type = Value::Type::kArray;
      ws();
      if (take(']'))
        return v;
      for (;;) {
        v.array.push_back(value(depth + 1));
        ws();
        if (take(']'))
          return v;
        if (!take(','))
          fail("expected comma");
        ws();
        if (toml && take(']'))
          return v;
      }
    }
    auto start = p;
    while (p < s.size() && s[p] != ' ' && s[p] != '\t' && s[p] != '\r' && s[p] != '\n' &&
           s[p] != ',' && s[p] != ']' && s[p] != '}' && !(toml && s[p] == '#'))
      ++p;
    auto token = s.substr(start, p - start);
    if (token == "true" || token == "false") {
      v.type = Value::Type::kBoolean;
      v.boolean = token == "true";
      return v;
    }
    if (!toml && token == "null")
      return v;
    if (toml && !token.empty() && token.find_first_of("+-0123456789") != 0)
      fail("value must be a quoted string, boolean, number, array or inline table");
    return number(token);
  }
};
std::string quoted(const std::string& s) {
  std::string out = "\"";
  const char* digits = "0123456789abcdef";
  for (unsigned char c : s) {
    const char* escaped = c == '\b'   ? "\\b"
                          : c == '\t' ? "\\t"
                          : c == '\n' ? "\\n"
                          : c == '\f' ? "\\f"
                          : c == '\r' ? "\\r"
                                      : nullptr;
    if (escaped) {
      out += escaped;
    } else if (c == '"' || c == '\\') {
      out += '\\';
      out += char(c);
    } else if (c < 0x20 || c == 0x7f) {
      out += "\\u00";
      out += digits[c >> 4];
      out += digits[c & 15];
    } else
      out += char(c);
  }
  return out + '"';
}
std::string encoded(const Value& v, bool t) {
  switch (v.type) {
  case Value::Type::kString:
    return quoted(v.text ? *v.text : std::string());
  case Value::Type::kInteger:
    return std::to_string(v.integer);
  case Value::Type::kBoolean:
    return v.boolean ? "true" : "false";
  case Value::Type::kNull:
    if (t)
      throw std::runtime_error("TOML cannot represent null; use config.json");
    return "null";
  case Value::Type::kNumber: {
    if (!std::isfinite(v.number))
      throw std::runtime_error("nonfinite number");
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << v.number;
    auto s = out.str();
    if (s.find_first_of(".eE") == std::string::npos)
      s += ".0";
    return s;
  }
  case Value::Type::kArray: {
    std::string out = "[";
    for (const auto& child : v.array) {
      if (out.size() > 1)
        out += ",";
      out += encoded(child, t);
    }
    return out + "]";
  }
  case Value::Type::kObject: {
    std::string out = "{";
    for (const auto& entry : v.object) {
      if (out.size() > 1)
        out += ",";
      out += quoted(entry.first) + (t ? " = " : ":") + encoded(entry.second, t);
    }
    return out + "}";
  }
  }
  return {};
}
bool tokens(const std::string& path, std::vector<std::string>* out) {
  if (path.empty())
    return true;
  if (path[0] != '/' || path.size() > kMaxBytes || !valid_utf8(path))
    return false;
  for (std::size_t start = 1;;) {
    auto end = path.find('/', start);
    auto part = path.substr(start, end == std::string::npos ? end : end - start);
    std::string token;
    for (std::size_t i = 0; i < part.size(); ++i) {
      if (part[i] != '~')
        token += part[i];
      else {
        if (++i == part.size() || (part[i] != '0' && part[i] != '1'))
          return false;
        token += part[i] == '0' ? '~' : '/';
      }
    }
    out->push_back(std::move(token));
    if (out->size() > kMaxDepth)
      return false;
    if (end == std::string::npos)
      return true;
    start = end + 1;
  }
}
bool index(const std::string& s, std::size_t* n) {
  if (s.empty() || (s.size() > 1 && s[0] == '0'))
    return false;
  auto r = std::from_chars(s.data(), s.data() + s.size(), *n);
  return r.ec == std::errc() && r.ptr == s.data() + s.size();
}
Value* child(Value* v, const std::string& key) {
  if (v->type == Value::Type::kObject) {
    auto i = v->object.find(key);
    return i == v->object.end() ? nullptr : &i->second;
  }
  std::size_t n;
  if (v->type == Value::Type::kArray && index(key, &n) && n < v->array.size())
    return &v->array[n];
  return nullptr;
}
} // namespace
bool parse_json(const std::string& text, Value* out, std::string* error) {
  try {
    if (text.size() > kMaxBytes || !valid_utf8(text))
      throw std::runtime_error("configuration exceeds byte limit or contains invalid UTF-8/NUL");
    Parser p{text};
    auto v = p.value();
    p.ws();
    if (p.p != text.size())
      p.fail("trailing input");
    *out = std::move(v);
    return true;
  } catch (const std::exception& e) {
    *error = e.what();
    return false;
  }
}
bool parse_toml(const std::string& text, Value* out, std::string* error, std::size_t* error_line) {
  Parser p{text, 0, true};
  if (error_line)
    *error_line = 0;
  try {
    if (text.size() > kMaxBytes || !valid_utf8(text))
      throw std::runtime_error("configuration exceeds byte limit or contains invalid UTF-8/NUL");
    Value root;
    root.type = Value::Type::kObject;
    Value* table = &root;
    std::set<std::vector<std::string>> declared;
    std::set<const Value*> sealed;
    while (true) {
      p.ws();
      if (p.p == text.size())
        break;
      if (p.take('[')) {
        std::vector<std::string> path;
        p.ws(false);
        for (;;) {
          const auto key_start = p.p;
          auto name = p.key(); // Split bare dotted section names, quoted dots stay literal.
          bool quoted_key = text[key_start] == '"' || text[key_start] == '\'';
          if (!quoted_key) {
            std::size_t start = 0;
            for (;;) {
              auto end = name.find('.', start);
              auto part = name.substr(start, end == std::string::npos ? end : end - start);
              if (part.empty())
                p.fail("empty table component");
              path.push_back(part);
              if (end == std::string::npos)
                break;
              start = end + 1;
            }
          } else
            path.push_back(name);
          p.ws(false);
          if (p.take(']'))
            break;
          if (!p.take('.'))
            p.fail("expected table terminator");
          p.ws(false);
        }
        if (path.size() > kMaxDepth || !declared.insert(path).second)
          p.fail("duplicate or too deep table");
        table = &root;
        for (const auto& key : path) {
          auto found = table->object.find(key);
          if (found == table->object.end()) {
            Value v;
            v.type = Value::Type::kObject;
            found = table->object.emplace(key, std::move(v)).first;
          } else if (found->second.type != Value::Type::kObject)
            p.fail("table conflicts with value");
          if (sealed.count(&found->second))
            p.fail("cannot extend inline table");
          table = &found->second;
        }
      } else {
        auto key = p.key();
        p.ws(false);
        if (!p.take('='))
          p.fail("expected key = value");
        p.ws(false);
        if (p.p == text.size() || text[p.p] == '\n' || text[p.p] == '\r' || text[p.p] == '#')
          p.fail("value is empty");
        auto v = p.value();
        auto inserted = table->object.emplace(key, std::move(v));
        if (!inserted.second)
          p.fail("duplicate key");
        if (inserted.first->second.type == Value::Type::kObject)
          sealed.insert(&inserted.first->second);
      }
      p.ws(false);
      if (p.p < text.size() && text[p.p] == '#')
        while (p.p < text.size() && text[p.p] != '\n')
          ++p.p;
      if (p.p < text.size() && text[p.p] != '\n' && text[p.p] != '\r')
        p.fail("trailing TOML input");
    }
    // Reparse canonical JSON to enforce total nesting across table sections.
    Value checked;
    if (!parse_json(json(root), &checked, error))
      return false;
    *out = std::move(root);
    return true;
  } catch (const std::exception& e) {
    if (error_line && p.p > 0) {
      *error_line = 1;
      for (std::size_t i = 0; i < p.p; ++i)
        if (text[i] == '\n' || (text[i] == '\r' && (i + 1 == text.size() || text[i + 1] != '\n')))
          ++*error_line;
    }
    *error = e.what();
    return false;
  }
}
std::string json(const Value& value) {
  return encoded(value, false);
}
bool toml(const Value& value, std::string* out, std::string* error) {
  try {
    if (value.type != Value::Type::kObject)
      throw std::runtime_error("configuration root must be an object");
    std::string result = "# +MC plugin config; rewritten by config_set_* (comments are lost).\n";
    for (const auto& entry : value.object) {
      bool safe = !entry.first.empty();
      for (char c : entry.first)
        safe = safe && bare(c);
      result +=
          (safe ? entry.first : quoted(entry.first)) + " = " + encoded(entry.second, true) + "\n";
    }
    if (result.size() > kMaxBytes)
      throw std::runtime_error("configuration byte limit exceeded");
    *out = std::move(result);
    return true;
  } catch (const std::exception& e) {
    *error = e.what();
    return false;
  }
}
const Value* pointer(const Value& root, const std::string& path) {
  std::vector<std::string> parts;
  if (!tokens(path, &parts))
    return nullptr;
  auto* v = const_cast<Value*>(&root);
  for (const auto& part : parts) {
    v = child(v, part);
    if (!v)
      break;
  }
  return v;
}
bool set_pointer(Value* root, const std::string& path, Value value) {
  std::vector<std::string> parts;
  if (!tokens(path, &parts))
    return false;
  if (parts.empty()) {
    if (value.type != Value::Type::kObject)
      return false;
    *root = std::move(value);
    return true;
  }
  Value* v = root;
  for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
    v = child(v, parts[i]);
    if (!v)
      return false;
  }
  if (v->type == Value::Type::kObject) {
    v->object[parts.back()] = std::move(value);
    return true;
  }
  auto* target = child(v, parts.back());
  if (!target)
    return false;
  *target = std::move(value);
  return true;
}
} // namespace mc::plugins::config
