// SPDX-License-Identifier: GPL-3.0-or-later

#include "converter/jar_scan.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "converter/class_scan.h"
#include "converter/report_json.h"
#include "modapi/zip_archive.h"

namespace mc::converter {
namespace {

using mc::modapi::detail::ZipArchive;
using mc::modapi::detail::ZipEntry;

constexpr uint64_t kMaxManifestBytes = 256 * 1024;
constexpr uint64_t kMaxClassBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxClasses = 4096;
constexpr std::size_t kMaxListed = 20;

using detail::json_list;
using detail::json_quote;

bool starts_with(const std::string& text, const std::string& prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& text, const std::string& suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool contains(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

std::string trim(const std::string& text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0)
    ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0)
    --end;
  return text.substr(begin, end - begin);
}

std::string unquote(const std::string& text) {
  if (text.size() >= 2 && (text.front() == '\'' || text.front() == '"') &&
      text.back() == text.front()) {
    return text.substr(1, text.size() - 2);
  }
  return text;
}

std::vector<std::string> split_list(const std::string& text) {
  std::vector<std::string> values;
  std::string inner = text;
  if (inner.size() >= 2 && inner.front() == '[' && inner.back() == ']')
    inner = inner.substr(1, inner.size() - 2);
  std::size_t start = 0;
  while (start <= inner.size()) {
    const std::size_t comma = inner.find(',', start);
    const std::string item =
        trim(inner.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
    if (!item.empty())
      values.push_back(unquote(item));
    if (comma == std::string::npos)
      break;
    start = comma + 1;
  }
  return values;
}

void append_unique(std::vector<std::string>* values, const std::string& value) {
  if (std::find(values->begin(), values->end(), value) == values->end())
    values->push_back(value);
}

void sort_unique(std::vector<std::string>* values) {
  std::sort(values->begin(), values->end());
  values->erase(std::unique(values->begin(), values->end()), values->end());
}

std::string lower_ascii(const std::string& text) {
  std::string out(text);
  for (char& c : out)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// Strip a trailing ` # comment`, but only outside quotes: a URL or a quoted
// scalar may contain '#'.
std::string strip_comment(const std::string& line) {
  bool quoted = false;
  char quote = 0;
  for (std::size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (quoted) {
      if (c == quote)
        quoted = false;
      continue;
    }
    if (c == '"' || c == '\'') {
      quoted = true;
      quote = c;
      continue;
    }
    if (c == '#' && (i == 0 || std::isspace(static_cast<unsigned char>(line[i - 1]))))
      return line.substr(0, i);
  }
  return line;
}

// A manifest is a small YAML subset: top-level scalars, list values and the
// nested `commands:`/`permissions:` maps almost every real plugin declares.
// The reader tracks the open keys by indentation instead of accepting only
// `key: value` at column 0, which is what refused MiniMOTD's `- jmp`.
struct ManifestFrame {
  std::size_t indent = 0;
  std::string key;
};

// One `dependencies.server`/`dependencies.bootstrap` entry, in file order.
// Paper accepts both a map (`PluginName:` with nested `required:`/`load:`) and
// a block list (`- name: PluginName` with nested keys); both become the same
// pending entry here.
struct PendingDependency {
  std::string section;
  std::string name;
  bool required = true;
  bool list_item = false;
};

bool dependency_section(const std::string& path, std::string* section) {
  if (path == "dependencies.server") {
    *section = "server";
    return true;
  }
  if (path == "dependencies.bootstrap") {
    *section = "bootstrap";
    return true;
  }
  return false;
}

bool nested_dependency(const std::string& path, std::string* section,
                       std::string* name) {
  static const char* kServer = "dependencies.server.";
  static const char* kBootstrap = "dependencies.bootstrap.";
  for (const char* prefix : {kServer, kBootstrap}) {
    const std::string text(prefix);
    if (starts_with(path, text) && path.size() > text.size()) {
      *section = text == kServer ? "server" : "bootstrap";
      *name = path.substr(text.size());
      return true;
    }
  }
  return false;
}

PendingDependency* find_pending(std::vector<PendingDependency>& pending,
                                const std::string& section,
                                const std::string& name) {
  const std::string lowered = lower_ascii(name);
  for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
    if (it->section == section && lower_ascii(it->name) == lowered)
      return &*it;
  }
  return nullptr;
}

std::string frame_path(const std::vector<ManifestFrame>& stack) {
  std::string path;
  for (const ManifestFrame& frame : stack) {
    if (!path.empty())
      path.push_back('.');
    path += lower_ascii(frame.key);
  }
  return path;
}

// `|`, `>`, `|-`, `>-`, `|+` and `>+` start a multi-line scalar.
bool is_block_scalar(const std::string& value) {
  if (value.empty() || (value.front() != '|' && value.front() != '>'))
    return false;
  for (std::size_t i = 1; i < value.size(); ++i) {
    if (value[i] != '-' && value[i] != '+')
      return false;
  }
  return true;
}

bool is_supported_api(const std::string& name) {
  static const char* kSupported[] = {
      "org/bukkit/plugin/",    "org/bukkit/event/",         "org/bukkit/command/",
      "org/bukkit/scheduler/", "org/bukkit/configuration/", "org/bukkit/permissions/",
  };
  for (const char* prefix : kSupported) {
    if (starts_with(name, prefix))
      return true;
  }
  return false;
}

bool is_bukkit(const std::string& name) {
  return starts_with(name, "org/bukkit/") || starts_with(name, "io/papermc/") ||
         starts_with(name, "com/destroystokyo/paper/") ||
         starts_with(name, "com/mojang/brigadier/") || starts_with(name, "org/spigotmc/");
}

bool is_server_internal(const std::string& name) {
  // Brigadier is Paper's public command API, not a server internal: plugins
  // link `LiteralArgumentBuilder` and `CommandContext` through `paper-api`.
  if (starts_with(name, "com/mojang/brigadier/"))
    return false;
  return starts_with(name, "net/minecraft/") || starts_with(name, "org/bukkit/craftbukkit/") ||
         starts_with(name, "com/mojang/") || contains(name, "/nms/");
}

bool is_reflection_class(const std::string& name) {
  if (starts_with(name, "java/lang/reflect/") || starts_with(name, "java/lang/instrument/") ||
      starts_with(name, "sun/reflect/") || name == "sun/misc/Unsafe" ||
      starts_with(name, "org/objectweb/asm/"))
    return true;
  // `invokedynamic` plumbing: every lambda and every concatenated string names
  // `LambdaMetafactory` or `StringConcatFactory`. That is not reflection, and
  // counting it as such made almost every modern plugin score red.
  return name == "java/lang/invoke/MethodHandles" || name == "java/lang/invoke/MethodHandle" ||
         name == "java/lang/invoke/MethodHandles$Lookup" ||
         name == "java/lang/invoke/VarHandle";
}

bool is_platform(const std::string& name) {
  static const char* kPrefixes[] = {
      "java/", "javax/", "jdk/", "sun/", "kotlin/", "kotlinx/", "scala/", "org/jetbrains/",
  };
  for (const char* prefix : kPrefixes) {
    if (starts_with(name, prefix))
      return true;
  }
  return false;
}

bool is_reflection_member(const std::string& owner, const std::string& member) {
  if (owner == "java/lang/Class") {
    static const char* kMembers[] = {
        "forName",
        "getMethod",
        "getMethods",
        "getDeclaredMethod",
        "getField",
        "getFields",
        "getDeclaredField",
        "getConstructor",
        "getConstructors",
        "getDeclaredConstructor",
        "getDeclaredConstructors",
        "newInstance",
    };
    for (const char* name : kMembers) {
      if (member == name)
        return true;
    }
  }
  if (owner == "java/lang/ClassLoader" &&
      (member == "defineClass" || member == "loadClass" || member == "getResourceAsStream"))
    return true;
  if (owner == "java/lang/System" && (member == "load" || member == "loadLibrary"))
    return true;
  return starts_with(owner, "java/lang/reflect/") || starts_with(owner, "org/objectweb/asm/");
}

void classify(const std::vector<std::string>& class_refs,
              const std::vector<std::string>& method_refs, Usage* usage) {
  for (const std::string& name : class_refs) {
    if (is_server_internal(name))
      append_unique(&usage->nms, name);
    else if (is_reflection_class(name))
      append_unique(&usage->reflection, name);
    else if (is_supported_api(name))
      append_unique(&usage->supported, name);
    else if (is_bukkit(name))
      append_unique(&usage->wider, name);
    else if (!is_platform(name))
      append_unique(&usage->unknown, name);
  }
  for (const std::string& reference : method_refs) {
    const std::size_t hash = reference.find('#');
    const std::size_t space = reference.find(' ', hash == std::string::npos ? 0 : hash);
    if (hash == std::string::npos || space == std::string::npos)
      continue;
    const std::string owner = reference.substr(0, hash);
    const std::string member = reference.substr(hash + 1, space - hash - 1);
    if (!is_reflection_member(owner, member))
      continue;
    const std::string hint = owner + "#" + member;
    append_unique(&usage->reflection_members, hint);
    if (is_reflection_class(owner))
      append_unique(&usage->reflection, owner);
  }
  sort_unique(&usage->supported);
  sort_unique(&usage->wider);
  sort_unique(&usage->nms);
  sort_unique(&usage->reflection);
  sort_unique(&usage->unknown);
  sort_unique(&usage->reflection_members);
}

std::string count_text(std::size_t count, const char* noun) {
  std::string name = noun;
  if (count != 1) {
    // "class" and "entry" are the two nouns this file uses whose plural is
    // not made by appending 's'.
    if (name.size() >= 5 && name.compare(name.size() - 5, 5, "class") == 0)
      name.replace(name.size() - 5, 5, "classes");
    else if (name.size() >= 5 && name.compare(name.size() - 5, 5, "entry") == 0)
      name.replace(name.size() - 5, 5, "entries");
    else
      name += "s";
  }
  return std::to_string(count) + " " + name;
}

void print_list(std::string* out, const char* title, const std::vector<std::string>& values) {
  if (values.empty())
    return;
  *out += std::string("  ") + title + ": " + std::to_string(values.size()) + "\n";
  const std::size_t shown = std::min(values.size(), kMaxListed);
  for (std::size_t i = 0; i < shown; ++i)
    *out += "    " + values[i] + "\n";
  if (values.size() > shown)
    *out += "    ... and " + std::to_string(values.size() - shown) + " more\n";
}

} // namespace

bool parse_manifest(const std::string& text, PluginManifest* out, std::string* error) {
  *out = PluginManifest{};
  std::vector<ManifestFrame> stack;
  std::vector<PendingDependency> pending;
  // A `|` or `>` scalar continues on the following, more-indented lines. Its
  // text is kept for `description`; everywhere else it is skipped, so a
  // multi-line message cannot be mistaken for keys.
  bool in_block_scalar = false;
  bool folded_scalar = false;
  std::size_t block_scalar_indent = 0;
  std::string block_scalar_path;
  std::string block_scalar_text;
  const auto finish_block_scalar = [&]() {
    if (!in_block_scalar)
      return;
    if (block_scalar_path == "description")
      out->description = block_scalar_text;
    in_block_scalar = false;
    block_scalar_text.clear();
    block_scalar_path.clear();
  };

  std::size_t start = 0;
  int line_number = 0;
  while (start <= text.size()) {
    const std::size_t end = text.find('\n', start);
    std::string line =
        text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    ++line_number;
    start = end == std::string::npos ? text.size() + 1 : end + 1;

    // Inside a block scalar every line is content, including `#` and `key:`.
    if (in_block_scalar) {
      std::size_t indent = 0;
      while (indent < line.size() && line[indent] == ' ')
        ++indent;
      if (trim(line).empty())
        continue;
      if (indent > block_scalar_indent) {
        if (!block_scalar_text.empty())
          block_scalar_text.push_back(folded_scalar ? ' ' : '\n');
        block_scalar_text += trim(line);
        continue;
      }
      finish_block_scalar();
    }

    line = strip_comment(line);
    if (trim(line).empty())
      continue;

    std::size_t indent = 0;
    while (indent < line.size() && line[indent] == ' ')
      ++indent;
    if (indent < line.size() && line[indent] == '\t') {
      *error = "line " + std::to_string(line_number) + ": tab indentation is not accepted";
      return false;
    }
    const std::string content = trim(line.substr(indent));
    if (content == "---" || content == "...") {
      *error =
          "line " + std::to_string(line_number) + ": multiple YAML documents are not accepted";
      return false;
    }
    if (content.front() == '&' || content.front() == '*' || content.front() == '!') {
      *error = "line " + std::to_string(line_number) +
               ": YAML anchors, aliases and tags are not accepted";
      return false;
    }

    // A block-list item belongs to the innermost open key.
    if (content == "-" || starts_with(content, "- ")) {
      if (stack.empty()) {
        *error = "line " + std::to_string(line_number) + ": list item outside a key";
        return false;
      }
      const std::string item = unquote(trim(content.substr(1)));
      if (item.empty())
        continue;
      if (item.front() == '&' || item.front() == '*' || item.front() == '!') {
        *error = "line " + std::to_string(line_number) +
                 ": YAML anchors, aliases and tags are not accepted";
        return false;
      }
      if (item.front() == '{') {
        *error = "line " + std::to_string(line_number) +
                 ": flow mappings are not accepted; use a block mapping";
        return false;
      }
      const std::string path = frame_path(stack);
      std::string section;
      if (dependency_section(path, &section)) {
        // Paper's list form: `- name: Required`, with `required:` and `load:`
        // on the following, more-indented lines.
        std::string name = item;
        const std::size_t colon = item.find(':');
        if (colon != std::string::npos &&
            lower_ascii(trim(item.substr(0, colon))) == "name")
          name = unquote(trim(item.substr(colon + 1)));
        if (!name.empty())
          pending.push_back(PendingDependency{section, name, true, true});
        continue;
      }
      if (path == "authors" || path == "author")
        append_unique(&out->authors, item);
      else if (path == "depend")
        append_unique(&out->depend, item);
      else if (path == "softdepend")
        append_unique(&out->softdepend, item);
      else if (path == "commands")
        append_unique(&out->commands, item);
      continue;
    }

    const std::size_t colon = content.find(':');
    if (colon == std::string::npos) {
      *error = "line " + std::to_string(line_number) + ": expected 'key: value'";
      return false;
    }
    const std::string key = trim(content.substr(0, colon));
    const std::string value = trim(content.substr(colon + 1));
    if (key.empty()) {
      *error = "line " + std::to_string(line_number) + ": empty key";
      return false;
    }
    if (!value.empty() && value.front() == '{') {
      *error = "line " + std::to_string(line_number) +
               ": flow mappings are not accepted; use a block mapping";
      return false;
    }
    if (!value.empty() && (value.front() == '&' || value.front() == '*' || value.front() == '!')) {
      *error = "line " + std::to_string(line_number) +
               ": YAML anchors, aliases and tags are not accepted";
      return false;
    }
    while (!stack.empty() && stack.back().indent >= indent)
      stack.pop_back();
    const std::string path = frame_path(stack);
    const std::string lowered = lower_ascii(key);

    // A `required:`/`load:` line under an already-open dependency entry. The
    // map form nests it under `dependencies.server.<name>`; the list form
    // keeps the path at `dependencies.server` and applies it to the last item.
    std::string dep_section;
    std::string dep_name;
    if (nested_dependency(path, &dep_section, &dep_name)) {
      if (PendingDependency* dep = find_pending(pending, dep_section, dep_name)) {
        if (lowered == "required")
          dep->required = lower_ascii(unquote(value)) != "false";
      }
      continue;
    }
    if (dependency_section(path, &dep_section) && !value.empty()) {
      if (!pending.empty() && pending.back().section == dep_section &&
          pending.back().list_item) {
        if (lowered == "required")
          pending.back().required = lower_ascii(unquote(value)) != "false";
      }
      continue;
    }

    if (value.empty()) {
      if (path == "commands")
        append_unique(&out->commands, key);
      else if (path == "permissions")
        append_unique(&out->permissions, key);
      else if (dependency_section(path, &dep_section))
        pending.push_back(PendingDependency{dep_section, key, true, false});
      stack.push_back(ManifestFrame{indent, key});
      continue;
    }
    if (is_block_scalar(value)) {
      in_block_scalar = true;
      folded_scalar = value.front() == '>';
      block_scalar_indent = indent;
      block_scalar_path = path.empty() ? lowered : path + "." + lowered;
      continue;
    }

    // Nested values are metadata (a command's description, a permission's
    // default): accepted and not scored.
    if (!path.empty())
      continue;

    if (lowered == "authors" || lowered == "author") {
      for (std::string item : split_list(value))
        append_unique(&out->authors, item);
    } else if (lowered == "depend") {
      for (std::string item : split_list(value))
        append_unique(&out->depend, item);
    } else if (lowered == "softdepend") {
      for (std::string item : split_list(value))
        append_unique(&out->softdepend, item);
    } else if (lowered == "commands") {
      for (std::string item : split_list(value))
        append_unique(&out->commands, item);
    } else if (lowered == "permissions") {
      for (std::string item : split_list(value))
        append_unique(&out->permissions, item);
    } else if (lowered == "name") {
      out->name = unquote(value);
    } else if (lowered == "version") {
      out->version = unquote(value);
    } else if (lowered == "main") {
      out->main = unquote(value);
    } else if (lowered == "bootstrapper") {
      out->bootstrapper = unquote(value);
    } else if (lowered == "loader") {
      out->loader = unquote(value);
    } else if (lowered == "api-version") {
      out->api_version = unquote(value);
    } else if (lowered == "description") {
      out->description = unquote(value);
    }
  }
  finish_block_scalar();
  // Dependency order follows the file. `required: false` is Bukkit's
  // `softdepend`; a required bootstrap dependency is as hard as a server one.
  for (const PendingDependency& dep : pending) {
    if (dep.name.empty())
      continue;
    if (dep.required)
      append_unique(&out->depend, dep.name);
    else
      append_unique(&out->softdepend, dep.name);
  }
  return true;
}

std::string score_name(Score score) {
  switch (score) {
  case Score::Green:
    return "green";
  case Score::Yellow:
    return "yellow";
  case Score::Red:
    return "red";
  }
  return "red";
}

Analysis analyze_jar(const std::filesystem::path& path) {
  Analysis analysis;
  analysis.package = path.string();
  ZipArchive zip;
  std::string error;
  if (!zip.open(path, &error)) {
    analysis.error = error;
    return analysis;
  }
  analysis.entries = zip.entries().size();

  // Paper's loader prefers `paper-plugin.yml`: MiniMOTD ships a `plugin.yml`
  // whose main is a stub that disables itself, and the real main is only in
  // the Paper manifest. Read the same file the server would load, and never
  // fall back to `plugin.yml` after a parse error in the preferred one.
  const ZipEntry* paper_entry = zip.find("paper-plugin.yml");
  const ZipEntry* manifest_entry = paper_entry != nullptr ? paper_entry : zip.find("plugin.yml");
  const char* manifest_name = paper_entry != nullptr ? "paper-plugin.yml" : "plugin.yml";
  if (manifest_entry != nullptr) {
    if (manifest_entry->uncompressed_size > kMaxManifestBytes) {
      analysis.error = std::string(manifest_name) + " is larger than the analyzer's limit";
      return analysis;
    }
    std::vector<uint8_t> bytes;
    if (!zip.read(*manifest_entry, &bytes, &error)) {
      analysis.error = std::string(manifest_name) + ": " + error;
      return analysis;
    }
    if (!parse_manifest(std::string(bytes.begin(), bytes.end()), &analysis.manifest, &error)) {
      analysis.error = std::string(manifest_name) + ": " + error;
      return analysis;
    }
    analysis.manifest.file = manifest_name;
    if (!analysis.manifest.main.empty() || !analysis.manifest.bootstrapper.empty())
      analysis.manifest.main_source = manifest_name;
    analysis.has_manifest = true;
  } else {
    analysis.notes.push_back("no plugin.yml or paper-plugin.yml");
  }

  std::vector<std::string> class_refs;
  std::vector<std::string> method_refs;
  std::vector<std::string> field_refs;
  std::vector<std::string> class_names;
  for (const ZipEntry& entry : zip.entries()) {
    if (!ends_with(entry.name, ".class") || entry.name == "module-info.class")
      continue;
    if (starts_with(entry.name, "META-INF/versions/")) {
      ++analysis.skipped_entries;
      continue;
    }
    if (analysis.classes.size() >= kMaxClasses) {
      analysis.error = "archive has more classes than the analyzer's limit";
      return analysis;
    }
    if (entry.uncompressed_size > kMaxClassBytes) {
      analysis.error = entry.name + " is larger than the analyzer's class limit";
      return analysis;
    }
    std::vector<uint8_t> bytes;
    if (!zip.read(entry, &bytes, &error)) {
      analysis.error = entry.name + ": " + error;
      return analysis;
    }
    ClassScan scan;
    if (!parse_class(bytes.data(), bytes.size(), &scan, &error)) {
      analysis.error = entry.name + ": " + error;
      return analysis;
    }
    analysis.classes.push_back(
        ClassReport{scan.name, scan.major, scan.method_count,
                    scan.class_refs.size() + scan.method_refs.size() + scan.field_refs.size()});
    class_names.push_back(scan.name);
    class_refs.insert(class_refs.end(), scan.class_refs.begin(), scan.class_refs.end());
    method_refs.insert(method_refs.end(), scan.method_refs.begin(), scan.method_refs.end());
    field_refs.insert(field_refs.end(), scan.field_refs.begin(), scan.field_refs.end());
  }
  if (analysis.classes.empty()) {
    analysis.error = "archive contains no class files";
    return analysis;
  }
  std::sort(
      analysis.classes.begin(), analysis.classes.end(),
      [](const ClassReport& left, const ClassReport& right) { return left.name < right.name; });
  sort_unique(&class_names);
  sort_unique(&class_refs);
  sort_unique(&method_refs);
  sort_unique(&field_refs);
  analysis.class_refs = class_refs;
  const auto parse_member = [](const std::string& text, MemberRef* out) {
    const std::size_t hash = text.find('#');
    const std::size_t space = hash == std::string::npos ? std::string::npos : text.find(' ', hash);
    if (hash == std::string::npos || space == std::string::npos)
      return false;
    out->owner = text.substr(0, hash);
    out->name = text.substr(hash + 1, space - hash - 1);
    out->descriptor = text.substr(space + 1);
    return true;
  };
  for (const std::string& text : method_refs) {
    MemberRef ref;
    if (parse_member(text, &ref))
      analysis.method_refs.push_back(std::move(ref));
  }
  for (const std::string& text : field_refs) {
    MemberRef ref;
    if (parse_member(text, &ref))
      analysis.field_refs.push_back(std::move(ref));
  }

  if (analysis.has_manifest) {
    if (analysis.manifest.main.empty() && analysis.manifest.bootstrapper.empty()) {
      analysis.notes.push_back("plugin manifest declares no main class");
    } else if (!analysis.manifest.main.empty()) {
      std::string main = analysis.manifest.main;
      std::replace(main.begin(), main.end(), '.', '/');
      if (!std::binary_search(class_names.begin(), class_names.end(), main))
        analysis.notes.push_back("declared main class " + analysis.manifest.main +
                                 " is not in the archive");
    }
  }

  classify(class_refs, method_refs, &analysis.usage);
  if (!analysis.usage.unknown.empty())
    analysis.notes.push_back(count_text(analysis.usage.unknown.size(), "bundled or library class") +
                             " outside the API and the platform");
  if (analysis.skipped_entries != 0)
    analysis.notes.push_back(count_text(analysis.skipped_entries, "multi-release entry") +
                             " skipped");

  if (!analysis.has_manifest) {
    analysis.score = Score::Red;
    analysis.reason = "no plugin manifest, so this is not a Bukkit plugin";
  } else if (!analysis.usage.nms.empty() && (!analysis.usage.reflection.empty() ||
                                           !analysis.usage.reflection_members.empty())) {
    analysis.score = Score::Red;
    analysis.reason = "uses " + count_text(analysis.usage.nms.size(), "server-internal class") +
                      " and reflection";
  } else if (!analysis.usage.nms.empty()) {
    analysis.score = Score::Red;
    analysis.reason = "uses " + count_text(analysis.usage.nms.size(), "server-internal class") +
                      " (NMS/CraftBukkit)";
  } else if (!analysis.usage.reflection.empty() || !analysis.usage.reflection_members.empty()) {
    analysis.score = Score::Red;
    analysis.reason = "uses reflection to reach classes or members the API does not expose";
  } else if (!analysis.usage.wider.empty()) {
    analysis.score = Score::Yellow;
    analysis.reason =
        "uses " + count_text(analysis.usage.wider.size(), "Bukkit/Paper class") +
        " outside the mechanically mapped plugin, event, command, scheduler and config set";
  } else {
    analysis.score = Score::Green;
    analysis.reason = "only the mapped plugin, event, command, scheduler and config surface (" +
                      count_text(analysis.usage.supported.size(), "class") + ")";
  }
  analysis.ok = true;
  return analysis;
}

std::string report_text(const Analysis& analysis) {
  std::string out = "+MC converter analyze\n";
  out += "package: " + analysis.package + "\n";
  if (!analysis.ok)
    return out + "error: " + analysis.error + "\n";
  if (analysis.has_manifest) {
    const PluginManifest& manifest = analysis.manifest;
    out += "manifest: " + manifest.file;
    if (!manifest.name.empty())
      out += " (name " + manifest.name + ")";
    if (!manifest.version.empty())
      out += ", version " + manifest.version;
    if (!manifest.api_version.empty())
      out += ", api-version " + manifest.api_version;
    out += "\n";
    if (!manifest.main.empty()) {
      out += "main: " + manifest.main + "\n";
      if (!manifest.main_source.empty())
        out += "main-source: " + manifest.main_source + "\n";
    }
    if (!manifest.bootstrapper.empty())
      out += "bootstrapper: " + manifest.bootstrapper + "\n";
    if (!manifest.loader.empty())
      out += "loader: " + manifest.loader + "\n";
    if (!manifest.authors.empty()) {
      out += "authors:";
      for (const std::string& author : manifest.authors)
        out += " " + author;
      out += "\n";
    }
    if (!manifest.depend.empty())
      out += "depend: " + std::to_string(manifest.depend.size()) + "\n";
    if (!manifest.commands.empty())
      out += "commands: " + std::to_string(manifest.commands.size()) + "\n";
    if (!manifest.permissions.empty())
      out += "permissions: " + std::to_string(manifest.permissions.size()) + "\n";
  } else {
    out += "manifest: none\n";
  }
  out += "classes: " + std::to_string(analysis.classes.size()) + "\n";
  const std::size_t shown = std::min(analysis.classes.size(), kMaxListed);
  for (std::size_t i = 0; i < shown; ++i) {
    const ClassReport& report = analysis.classes[i];
    out += "  " + report.name + " (major " + std::to_string(report.major) + ", " +
           std::to_string(report.methods) + " methods, " + std::to_string(report.references) +
           " refs)\n";
  }
  if (analysis.classes.size() > shown)
    out += "  ... and " + std::to_string(analysis.classes.size() - shown) + " more\n";
  out += "score: " + score_name(analysis.score) + "\n";
  out += "reason: " + analysis.reason + "\n";
  print_list(&out, "mapped API", analysis.usage.supported);
  print_list(&out, "needs mapping", analysis.usage.wider);
  print_list(&out, "server internals", analysis.usage.nms);
  print_list(&out, "reflection", analysis.usage.reflection);
  print_list(&out, "reflection members", analysis.usage.reflection_members);
  print_list(&out, "other references", analysis.usage.unknown);
  for (const std::string& note : analysis.notes)
    out += "note: " + note + "\n";
  return out;
}

std::string report_json(const Analysis& analysis) {
  std::string out = "{\"tool\":\"plusmc-convert\",\"schema\":1,\"package\":";
  out += json_quote(analysis.package);
  out += ",\"ok\":";
  out += analysis.ok ? "true" : "false";
  if (!analysis.ok) {
    out += ",\"error\":";
    out += json_quote(analysis.error);
    return out + "}\n";
  }
  const PluginManifest& manifest = analysis.manifest;
  out += ",\"manifest\":{\"file\":";
  out += json_quote(manifest.file);
  out += ",\"name\":";
  out += json_quote(manifest.name);
  out += ",\"version\":";
  out += json_quote(manifest.version);
  out += ",\"main\":";
  out += json_quote(manifest.main);
  out += ",\"main_source\":";
  out += json_quote(manifest.main_source);
  out += ",\"bootstrapper\":";
  out += json_quote(manifest.bootstrapper);
  out += ",\"loader\":";
  out += json_quote(manifest.loader);
  out += ",\"api_version\":";
  out += json_quote(manifest.api_version);
  out += ",\"description\":";
  out += json_quote(manifest.description);
  out += ",\"authors\":";
  json_list(&out, manifest.authors);
  out += ",\"depend\":";
  json_list(&out, manifest.depend);
  out += ",\"softdepend\":";
  json_list(&out, manifest.softdepend);
  out += ",\"commands\":";
  json_list(&out, manifest.commands);
  out += ",\"permissions\":";
  json_list(&out, manifest.permissions);
  out += "},\"classes\":[";
  const std::size_t class_cap = std::min<std::size_t>(analysis.classes.size(), 500);
  for (std::size_t i = 0; i < class_cap; ++i) {
    if (i != 0)
      out += ",";
    out += "{\"name\":";
    out += json_quote(analysis.classes[i].name);
    out += ",\"major\":";
    out += std::to_string(analysis.classes[i].major);
    out += ",\"methods\":";
    out += std::to_string(analysis.classes[i].methods);
    out += ",\"references\":";
    out += std::to_string(analysis.classes[i].references);
    out += "}";
  }
  out += "],\"score\":";
  out += json_quote(score_name(analysis.score));
  out += ",\"reason\":";
  out += json_quote(analysis.reason);
  out += ",\"usage\":{\"supported\":";
  json_list(&out, analysis.usage.supported);
  out += ",\"wider\":";
  json_list(&out, analysis.usage.wider);
  out += ",\"nms\":";
  json_list(&out, analysis.usage.nms);
  out += ",\"reflection\":";
  json_list(&out, analysis.usage.reflection);
  out += ",\"reflection_members\":";
  json_list(&out, analysis.usage.reflection_members);
  out += ",\"unknown\":";
  json_list(&out, analysis.usage.unknown);
  out += "},\"notes\":";
  json_list(&out, analysis.notes);
  out += "}\n";
  return out;
}

} // namespace mc::converter
