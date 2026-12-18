// SPDX-License-Identifier: GPL-3.0-or-later
#include "modapi/abi_sync.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace mc::modapi {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxAbiBytes = 1024 * 1024;
constexpr std::size_t kMaxAbiLines = 4000;

std::string trim(std::string value) {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])))
    ++begin;
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])))
    --end;
  return value.substr(begin, end - begin);
}

bool starts_with(const std::string& value, const std::string& prefix) {
  return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

std::string strip_comment(const std::string& line) {
  bool in_string = false;
  char quote = 0;
  for (std::size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (in_string) {
      if (c == '\\' && i + 1 < line.size())
        ++i;
      else if (c == quote)
        in_string = false;
      continue;
    }
    if (c == '"' || c == '\'') {
      in_string = true;
      quote = c;
      continue;
    }
    if (c == '/' && i + 1 < line.size() && line[i + 1] == '/')
      return line.substr(0, i);
  }
  return line;
}

bool read_bounded(const fs::path& path, std::string* out, std::string* error) {
  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  if (!ec && size > kMaxAbiBytes) {
    *error = path.string() + " is larger than " + std::to_string(kMaxAbiBytes) + " bytes";
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
  std::ostringstream buffer;
  char block[8192];
  std::size_t total = 0;
  while (in.read(block, sizeof(block)) || in.gcount() > 0) {
    const auto count = static_cast<std::size_t>(in.gcount());
    total += count;
    if (total > kMaxAbiBytes) {
      *error = path.string() + " is larger than " + std::to_string(kMaxAbiBytes) + " bytes";
      return false;
    }
    buffer.write(block, static_cast<std::streamsize>(count));
  }
  *out = buffer.str();
  return true;
}

std::string normalize_line_endings(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
      continue;
    out += text[i];
  }
  return out;
}

std::string map_type(const std::string& raw, std::string* error) {
  const std::string type = trim(raw);
  if (type.empty()) {
    *error = "empty Rust type";
    return {};
  }
  if (starts_with(type, "*mut ")) {
    std::string inner = map_type(type.substr(5), error);
    if (inner.empty())
      return {};
    return inner + "*";
  }
  if (starts_with(type, "*const ")) {
    std::string inner = map_type(type.substr(7), error);
    if (inner.empty())
      return {};
    return "const " + inner + "*";
  }
  if (type == "u8")
    return "uint8_t";
  if (type == "u16")
    return "uint16_t";
  if (type == "u32")
    return "uint32_t";
  if (type == "u64")
    return "uint64_t";
  if (type == "i8")
    return "int8_t";
  if (type == "i16")
    return "int16_t";
  if (type == "i32")
    return "int32_t";
  if (type == "i64")
    return "int64_t";
  if (type == "f32")
    return "float";
  if (type == "f64")
    return "double";
  if (type == "c_void" || type == "core::ffi::c_void")
    return "void";
  if (type == "c_char" || type == "core::ffi::c_char")
    return "char";
  // User-defined aliases such as `pmc_client_event_fn` and struct names pass
  // through after shape validation.
  std::size_t i = 0;
  if (i < type.size() && (std::isalpha(static_cast<unsigned char>(type[i])) || type[i] == '_')) {
    while (i < type.size() &&
           (std::isalnum(static_cast<unsigned char>(type[i])) || type[i] == '_' || type[i] == ':'))
      ++i;
    if (i == type.size())
      return type;
  }
  *error = "unsupported Rust type '" + type + "'";
  return {};
}

struct StructDef {
  std::string name;
  bool opaque = false;
  std::vector<std::pair<std::string, std::string>> fields; // C type, C name
};

struct TypedefDef {
  std::string name;
  std::string return_type;
  std::vector<std::string> arguments;
};

struct ConstantDef {
  std::string name;
  std::string text;
  std::string type;
};

bool split_arguments(const std::string& text, std::vector<std::string>* types, std::string* error) {
  const std::string trimmed = trim(text);
  if (trimmed.empty())
    return true;
  std::size_t start = 0;
  int depth = 0;
  for (std::size_t i = 0; i <= trimmed.size(); ++i) {
    const char c = i < trimmed.size() ? trimmed[i] : ',';
    if (c == '<' || c == '(' || c == '[')
      ++depth;
    else if (c == '>' || c == ')' || c == ']')
      --depth;
    if (c != ',' || depth != 0)
      continue;
    const std::string piece = trim(trimmed.substr(start, i - start));
    start = i + 1;
    if (piece.empty()) {
      *error = "empty function pointer argument";
      return false;
    }
    std::string type = piece;
    const std::size_t colon = piece.find(':');
    if (colon != std::string::npos)
      type = piece.substr(colon + 1);
    std::string mapped = map_type(type, error);
    if (mapped.empty())
      return false;
    types->push_back(std::move(mapped));
  }
  return true;
}

bool parse_typedef(const std::string& rest, const fs::path& path, int line_number, TypedefDef* out,
                   std::string* error) {
  const std::size_t equals = rest.find('=');
  if (equals == std::string::npos) {
    *error = path.string() + ":" + std::to_string(line_number) + ": typedef has no '='";
    return false;
  }
  out->name = trim(rest.substr(0, equals));
  const std::string value = trim(rest.substr(equals + 1));
  const std::size_t marker = value.find("fn(");
  if (!starts_with(value, "Option<unsafe extern \"C\" fn(") || marker == std::string::npos) {
    *error = path.string() + ":" + std::to_string(line_number) +
             ": typedef must be Option<unsafe extern \"C\" fn(...)>";
    return false;
  }
  const std::size_t open = value.find('(', marker);
  int depth = 0;
  std::size_t close = std::string::npos;
  for (std::size_t i = open; i < value.size(); ++i) {
    if (value[i] == '(')
      ++depth;
    else if (value[i] == ')') {
      --depth;
      if (depth == 0) {
        close = i;
        break;
      }
    }
  }
  if (open == std::string::npos || close == std::string::npos) {
    *error = path.string() + ":" + std::to_string(line_number) + ": unterminated function pointer";
    return false;
  }
  if (!split_arguments(value.substr(open + 1, close - open - 1), &out->arguments, error)) {
    *error = path.string() + ":" + std::to_string(line_number) + ": " + *error;
    return false;
  }
  std::string trailing = trim(value.substr(close + 1));
  if (!trailing.empty() && trailing.back() == ';')
    trailing.pop_back();
  trailing = trim(trailing);
  if (trailing.empty() || trailing == ">") {
    out->return_type = "void";
  } else if (starts_with(trailing, "->")) {
    std::string ret = trim(trailing.substr(2));
    if (!ret.empty() && ret.back() == '>')
      ret.pop_back();
    ret = trim(ret);
    out->return_type = map_type(ret, error);
    if (out->return_type.empty())
      return false;
  } else {
    *error = path.string() + ":" + std::to_string(line_number) +
             ": unexpected text after function pointer arguments: " + trailing;
    return false;
  }
  return true;
}

std::string constant_value(const std::string& value, const std::string& type) {
  std::string out = value;
  if (type == "u32" || type == "u64" || type == "u16" || type == "u8") {
    if (!out.empty() &&
        std::all_of(out.begin(), out.end(), [](unsigned char c) { return std::isdigit(c); }))
      out += "u";
  }
  return out;
}

} // namespace

fs::path default_source_root() {
  if (const char* env = std::getenv("PLUSMC_ROOT"))
    if (env[0] != '\0')
      return fs::path(env);
#ifdef PLUSMC_SOURCE_DIR
  {
    const fs::path configured(PLUSMC_SOURCE_DIR);
    std::error_code ec;
    if (fs::is_regular_file(configured / "sdk" / "abi" / "client_abi.rs", ec))
      return configured;
  }
#endif
  std::error_code ec;
  fs::path current = fs::current_path(ec);
  if (!ec) {
    for (;;) {
      if (fs::is_regular_file(current / "sdk" / "abi" / "client_abi.rs", ec))
        return current;
      const fs::path parent = current.parent_path();
      if (parent == current || parent.empty())
        break;
      current = parent;
    }
  }
  return fs::current_path(ec);
}

bool generate_client_abi_header(const fs::path& source, std::string* output, std::string* error) {
  if (output == nullptr || error == nullptr)
    return false;
  output->clear();
  std::string text;
  if (!read_bounded(source, &text, error))
    return false;

  std::vector<ConstantDef> constants;
  std::vector<TypedefDef> typedefs;
  std::vector<StructDef> structs;
  std::set<std::string> names;
  std::string pending_error;

  std::istringstream stream(text);
  std::string raw;
  int line_number = 0;
  int open_struct = -1;
  int open_line = 0;
  while (std::getline(stream, raw)) {
    ++line_number;
    if (static_cast<std::size_t>(line_number) > kMaxAbiLines) {
      *error = source.string() + ": more than " + std::to_string(kMaxAbiLines) + " lines";
      return false;
    }
    if (!raw.empty() && raw.back() == '\r')
      raw.pop_back();
    const std::string line = trim(strip_comment(raw));
    if (line.empty())
      continue;
    if (starts_with(line, "use ") || starts_with(line, "#[repr(") || starts_with(line, "#![") ||
        starts_with(line, "#[allow("))
      continue;

    if (open_struct >= 0) {
      if (line == "}" || line == "};") {
        open_struct = -1;
        continue;
      }
      std::string field = line;
      if (!field.empty() && (field.back() == ',' || field.back() == ';'))
        field.pop_back();
      field = trim(field);
      if (starts_with(field, "pub "))
        field = trim(field.substr(4));
      const std::size_t colon = field.find(':');
      if (colon == std::string::npos) {
        *error = source.string() + ":" + std::to_string(line_number) +
                 ": expected a struct field, got: " + line;
        return false;
      }
      const std::string name = trim(field.substr(0, colon));
      const std::string type = trim(field.substr(colon + 1));
      if (name.empty()) {
        *error = source.string() + ":" + std::to_string(line_number) + ": empty field name";
        return false;
      }
      StructDef& definition = structs[static_cast<std::size_t>(open_struct)];
      if (name == "_private") {
        if (type != "[u8; 0]") {
          *error = source.string() + ":" + std::to_string(line_number) +
                   ": opaque structs must use _private: [u8; 0]";
          return false;
        }
        definition.opaque = true;
        definition.fields.clear();
        continue;
      }
      if (definition.opaque) {
        *error = source.string() + ":" + std::to_string(line_number) +
                 ": opaque struct may not carry other fields";
        return false;
      }
      std::string mapped = map_type(type, &pending_error);
      if (mapped.empty()) {
        *error = source.string() + ":" + std::to_string(line_number) + ": " + pending_error;
        return false;
      }
      definition.fields.emplace_back(std::move(mapped), name);
      continue;
    }

    if (starts_with(line, "pub const ")) {
      std::string rest = trim(line.substr(10));
      if (!rest.empty() && rest.back() == ';')
        rest.pop_back();
      const std::size_t colon = rest.find(':');
      const std::size_t equals = rest.find('=');
      if (colon == std::string::npos || equals == std::string::npos) {
        *error = source.string() + ":" + std::to_string(line_number) + ": malformed constant";
        return false;
      }
      ConstantDef constant;
      constant.name = trim(rest.substr(0, colon));
      constant.type = trim(rest.substr(colon + 1, equals - colon - 1));
      constant.text = trim(rest.substr(equals + 1));
      if (constant.name.empty() || constant.text.empty()) {
        *error = source.string() + ":" + std::to_string(line_number) + ": malformed constant";
        return false;
      }
      if (constant.type != "u32" && constant.type != "i32" && constant.type != "u64" &&
          constant.type != "i64") {
        *error = source.string() + ":" + std::to_string(line_number) +
                 ": unsupported constant type " + constant.type;
        return false;
      }
      if (!names.insert(constant.name).second) {
        *error = source.string() + ":" + std::to_string(line_number) + ": duplicate name " +
                 constant.name;
        return false;
      }
      constants.push_back(std::move(constant));
      continue;
    }

    if (starts_with(line, "pub type ")) {
      std::string rest = trim(line.substr(9));
      if (!rest.empty() && rest.back() == ';')
        rest.pop_back();
      TypedefDef definition;
      if (!parse_typedef(rest, source, line_number, &definition, error))
        return false;
      if (definition.name.empty()) {
        *error = source.string() + ":" + std::to_string(line_number) + ": empty typedef name";
        return false;
      }
      if (!names.insert(definition.name).second) {
        *error = source.string() + ":" + std::to_string(line_number) + ": duplicate name " +
                 definition.name;
        return false;
      }
      typedefs.push_back(std::move(definition));
      continue;
    }

    if (starts_with(line, "pub struct ")) {
      std::string rest = trim(line.substr(11));
      const std::size_t brace = rest.find('{');
      if (brace == std::string::npos) {
        *error = source.string() + ":" + std::to_string(line_number) +
                 ": struct must open '{' on its declaration line";
        return false;
      }
      StructDef definition;
      definition.name = trim(rest.substr(0, brace));
      if (definition.name.empty() ||
          !std::all_of(definition.name.begin(), definition.name.end(),
                       [](unsigned char c) { return std::isalnum(c) || c == '_'; })) {
        *error = source.string() + ":" + std::to_string(line_number) + ": invalid struct name";
        return false;
      }
      if (!names.insert(definition.name).second) {
        *error = source.string() + ":" + std::to_string(line_number) + ": duplicate name " +
                 definition.name;
        return false;
      }
      structs.push_back(std::move(definition));
      open_struct = static_cast<int>(structs.size() - 1);
      open_line = line_number;
      if (rest.find('}') != std::string::npos) {
        *error = source.string() + ":" + std::to_string(line_number) +
                 ": single-line struct definitions are not supported";
        return false;
      }
      continue;
    }

    *error =
        source.string() + ":" + std::to_string(line_number) + ": unsupported declaration: " + line;
    return false;
  }
  if (open_struct >= 0) {
    *error = source.string() + ":" + std::to_string(open_line) + ": unterminated struct " +
             structs[static_cast<std::size_t>(open_struct)].name;
    return false;
  }
  if (constants.empty() || typedefs.empty() || structs.empty()) {
    *error = source.string() + ": client ABI has no constants, function pointers or structs";
    return false;
  }
  bool has_version = false;
  bool has_module = false;
  for (const ConstantDef& constant : constants)
    if (constant.name == "PMC_CLIENT_ABI_VERSION")
      has_version = true;
  for (const StructDef& definition : structs)
    if (definition.name == "pmc_client_module")
      has_module = true;
  if (!has_version || !has_module) {
    *error =
        source.string() + ": client ABI must define PMC_CLIENT_ABI_VERSION and pmc_client_module";
    return false;
  }

  std::ostringstream out;
  out << "// Generated from sdk/abi/client_abi.rs by `plusmc-mod sync-headers`.\n"
      << "// Do not edit by hand.\n"
      << "#ifndef PLUSMC_GENERATED_CLIENT_ABI_H\n"
      << "#define PLUSMC_GENERATED_CLIENT_ABI_H\n\n"
      << "#include <stdint.h>\n\n"
      << "#if defined(_WIN32)\n"
      << "#define PMC_CLIENT_EXPORT __declspec(dllexport)\n"
      << "#elif defined(__GNUC__) || defined(__clang__)\n"
      << "#define PMC_CLIENT_EXPORT __attribute__((visibility(\"default\")))\n"
      << "#else\n"
      << "#define PMC_CLIENT_EXPORT\n"
      << "#endif\n\n";
  for (const ConstantDef& constant : constants)
    out << "#define " << constant.name << " " << constant_value(constant.text, constant.type)
        << "\n";
  out << "\n";
  for (const StructDef& definition : structs)
    out << "typedef struct " << definition.name << " " << definition.name << ";\n";
  out << "\n";
  for (const TypedefDef& definition : typedefs) {
    const std::string prefix = "typedef " + definition.return_type + " (*" + definition.name + ")(";
    if (definition.arguments.empty()) {
      out << prefix << "void);\n";
      continue;
    }
    out << prefix;
    std::size_t column = prefix.size();
    for (std::size_t i = 0; i < definition.arguments.size(); ++i) {
      const std::string& argument = definition.arguments[i];
      const std::string suffix = i + 1 == definition.arguments.size() ? ");" : ",";
      const std::string piece = (i == 0 ? "" : " ") + argument + suffix;
      if (i != 0 && column + piece.size() > 100) {
        out << "\n" << std::string(prefix.size(), ' ') << argument << suffix;
        column = prefix.size() + argument.size() + suffix.size();
      } else {
        out << piece;
        column += piece.size();
      }
    }
    out << "\n";
  }
  out << "\n";
  for (const StructDef& definition : structs) {
    if (definition.opaque)
      continue;
    out << "struct " << definition.name << " {\n";
    for (const auto& field : definition.fields)
      out << "  " << field.first << " " << field.second << ";\n";
    out << "};\n\n";
  }
  out << "#ifdef __cplusplus\n"
      << "extern \"C\" {\n"
      << "#endif\n"
      << "PMC_CLIENT_EXPORT const pmc_client_module* pmc_client_mod_entry(void);\n"
      << "#ifdef __cplusplus\n"
      << "}\n"
      << "#endif\n\n"
      << "#endif\n";
  *output = out.str();
  return true;
}

bool write_text_file_atomic(const fs::path& path, const std::string& content, std::string* error) {
  std::error_code ec;
  if (path.has_parent_path()) {
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
      if (error)
        *error = "cannot create " + path.parent_path().string() + ": " + ec.message();
      return false;
    }
  }
#if defined(_WIN32)
  const auto serial = static_cast<unsigned long>(_getpid());
#else
  const auto serial = static_cast<unsigned long>(::getpid());
#endif
  const fs::path temporary =
      path.parent_path() / (path.filename().string() + ".tmp-" + std::to_string(serial));
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error)
        *error = "cannot write " + temporary.string();
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
      if (error)
        *error = "write failed: " + temporary.string();
      fs::remove(temporary, ec);
      return false;
    }
  }
  fs::rename(temporary, path, ec);
  if (ec) {
    std::error_code ignored;
    fs::remove(path, ignored);
    ec.clear();
    fs::rename(temporary, path, ec);
    if (ec) {
      fs::remove(temporary, ignored);
      if (error)
        *error = "cannot replace " + path.string() + ": " + ec.message();
      return false;
    }
  }
  return true;
}

bool sync_client_abi_files(const fs::path& abi, const fs::path& header, bool check,
                           AbiSyncResult* result) {
  AbiSyncResult local;
  local.source = abi;
  local.header = header;
  std::string generated;
  std::string error;
  if (!generate_client_abi_header(abi, &generated, &error)) {
    local.error = error;
    if (result)
      *result = local;
    return false;
  }
  std::string existing;
  if (!read_bounded(header, &existing, &error) && fs::exists(header)) {
    local.error = error;
    if (result)
      *result = local;
    return false;
  }
  existing = normalize_line_endings(existing);
  if (check) {
    if (existing != generated) {
      local.error =
          "header out of date: " + header.string() + "\n  regenerate with: plusmc-mod sync-headers";
      if (result)
        *result = local;
      return false;
    }
    local.ok = true;
    local.changed = false;
    if (result)
      *result = local;
    return true;
  }
  if (existing == generated) {
    local.ok = true;
    local.changed = false;
    if (result)
      *result = local;
    return true;
  }
  if (!write_text_file_atomic(header, generated, &error)) {
    local.error = error;
    if (result)
      *result = local;
    return false;
  }
  local.ok = true;
  local.changed = true;
  if (result)
    *result = local;
  return true;
}

bool sync_client_abi_headers(const fs::path& root, bool check, AbiSyncResult* result) {
  const fs::path abi = root / "sdk" / "abi" / "client_abi.rs";
  const fs::path header = root / "sdk" / "include" / "plusmc" / "generated" / "client_abi.h";
  return sync_client_abi_files(abi, header, check, result);
}

} // namespace mc::modapi
