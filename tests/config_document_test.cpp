// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/config_document.h"
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace mc::plugins::config;
namespace {
void require(bool ok, const std::string& why) {
  if (!ok) {
    std::cerr << "FAIL: " << why << '\n';
    std::exit(1);
  }
}
} // namespace
int main() {
  Value root;
  std::string why;
  const std::string document =
      R"({"integer":9223372036854775807,"minimum":-9223372036854775808,"a/b":{"~value":[true,1.25,null,"\ud83d\ude00"]},"x.y":7})";
  require(parse_json(document, &root, &why), why);
  require(pointer(root, "/integer")->integer == std::numeric_limits<int64_t>::max(),
          "exact max int64");
  require(pointer(root, "/minimum")->integer == std::numeric_limits<int64_t>::min(),
          "exact min int64");
  require(pointer(root, "/a~1b/~0value/1")->number == 1.25, "pointer escapes and decimal");
  require(pointer(root, "/a~1b/~0value/2")->type == Value::Type::kNull, "null");
  require(!pointer(root, "/a~1b/~0value/01") && !pointer(root, "/a~2b") && !pointer(root, "a/b"),
          "strict pointer grammar");
  Value roundtrip;
  require(parse_json(json(root), &roundtrip, &why), why);
  require(json(roundtrip) == json(root), "canonical JSON stable");
  for (const auto& input :
       {"{\"x\":1,\"x\":2}", "01", "+1", "1.", "1e", "1e999", "9223372036854775808", "[1,]",
        "{\"x\":true,}", "\"\\ud800\"", "\"\\udc00\"", "true false", "nan"})
    require(!parse_json(input, &roundtrip, &why), std::string("accepted invalid JSON: ") + input);
  require(!parse_json(std::string("\"") + char(0xc0) + char(0x80) + "\"", &roundtrip, &why),
          "overlong UTF8 rejected");
  require(!parse_json(std::string("\"") + '\n' + "\"", &roundtrip, &why), "raw control rejected");
  require(!parse_json(std::string(kMaxBytes + 1, ' '), &roundtrip, &why), "byte bound");
  require(!parse_json(std::string(34, '[') + "1" + std::string(34, ']'), &roundtrip, &why),
          "depth bound");
  std::string too_many = "[0";
  for (std::size_t i = 0; i < kMaxNodes; ++i)
    too_many += ",0";
  too_many += "]";
  require(!parse_json(too_many, &roundtrip, &why), "node bound");
  require(parse_json(std::string(1, '"') + char(0x7f) + '"', &roundtrip, &why), "JSON accepts DEL");
  require(parse_json(R"({"nul":"a\u0000b","\u0000key":true})", &roundtrip, &why), why);
  require(*pointer(roundtrip, "/nul")->text == std::string("a\0b", 3), "decoded NUL retained");
  require(json(roundtrip) == R"({"\u0000key":true,"nul":"a\u0000b"})", "NUL canonical escape");
  require(!parse_json(std::string("\"a\0b\"", 5), &roundtrip, &why), "raw NUL rejected");
  const std::string toml_input =
      "legacy.dot = 42\n[database.settings]\nworkers = 3\nratio = 1.5\nnames = [\"one\", "
      "'two',]\noptions = { active = true, nested = { value = -4 } } # comment\n";
  require(parse_toml(toml_input, &root, &why), why);
  require(pointer(root, "/legacy.dot")->integer == 42, "legacy literal dot key");
  require(pointer(root, "/database/settings/names/1")->text &&
              *pointer(root, "/database/settings/names/1")->text == "two",
          "nested TOML array");
  std::string serialized;
  require(toml(root, &serialized, &why), why);
  require(parse_toml(serialized, &roundtrip, &why), why);
  require(json(root) == json(roundtrip), "nested TOML serialization");
  require(parse_toml("[\"quoted.dot\"]\nx = 1\n", &roundtrip, &why), why);
  require(pointer(roundtrip, "/quoted.dot/x")->integer == 1, "quoted table name");
  for (const auto& input : {"x=1\nx=2", "[a]\nx=1\n[a]\nx=2", "x=nan", "x=null", "x=1 rubbish",
                            "x={a=1,a=2}", "[a..b]\nx=1", "x=\"unterminated", "x=[1,,2]"})
    require(!parse_toml(input, &roundtrip, &why), std::string("accepted invalid TOML: ") + input);
  Value replacement;
  std::size_t error_line = 0;
  require(!parse_toml("[settings]\r\nname = 'ok'\r\ncount = # absent\r\n", &roundtrip, &why,
                      &error_line) &&
              error_line == 3 && why.find("value is empty") == 0,
          "TOML diagnostic names the offending line in a CRLF document");
  for (const auto& input : {"x=\n1", "x=01", "x={a=1}\n[x]\nb=2", "x={a=1,\nb=2}", "x={\n}"})
    require(!parse_toml(input, &roundtrip, &why), "invalid TOML structure rejected");
  require(parse_json("{\"new\":[1,2]}", &replacement, &why), why);
  require(set_pointer(&root, "/added", replacement), "create final member");
  require(!set_pointer(&root, "/missing/child", replacement), "parents must exist");
  require(!set_pointer(&root, "/added/new/2", replacement), "array append refused");
  Value null;
  require(set_pointer(&root, "/added/new/1", null), "replace array member");
  require(!toml(root, &serialized, &why), "TOML null must fail before persistence");
  std::cout
      << "PASS: bounded strict JSON/TOML, exact numbers, pointer access and format round trips\n";
}
