// SPDX-License-Identifier: GPL-3.0-or-later
#include "bridge/plugin_loader.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <queue>
#include <set>
#include <string_view>
#include <unordered_map>

#include "modapi/zip_archive.h"

namespace mc::bridge {

namespace {

std::string trim(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])))
    ++begin;
  std::size_t end = text.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
    --end;
  return std::string(text.substr(begin, end - begin));
}

std::string lower_ascii(std::string_view text) {
  std::string out(text);
  for (char& c : out)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// A scalar may be bare, 'single' or "double" quoted. Quotes are stripped; the
// rest is taken literally, which is what a manifest's values are.
std::string unquote(std::string value) {
  if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                            (value.front() == '\'' && value.back() == '\'')))
    return value.substr(1, value.size() - 2);
  return value;
}

// `[a, b]` / `a, b` / `a` -- the inline list forms a manifest uses. A quoted
// item keeps its commas, so the split respects quotes.
std::vector<std::string> split_list(const std::string& value) {
  std::vector<std::string> out;
  std::string item;
  bool quoted = false;
  char quote = 0;
  const std::string inner = (value.size() >= 2 && value.front() == '[' && value.back() == ']')
                                ? value.substr(1, value.size() - 2)
                                : value;
  for (std::size_t i = 0; i < inner.size(); ++i) {
    const char c = inner[i];
    if (quoted) {
      if (c == quote)
        quoted = false;
      else
        item.push_back(c);
      continue;
    }
    if (c == '"' || c == '\'') {
      quoted = true;
      quote = c;
      continue;
    }
    if (c == ',') {
      const std::string trimmed = trim(item);
      if (!trimmed.empty())
        out.push_back(trimmed);
      item.clear();
      continue;
    }
    item.push_back(c);
  }
  const std::string trimmed = trim(item);
  if (!trimmed.empty())
    out.push_back(trimmed);
  return out;
}

// Strip a trailing ` # comment`, but only outside quotes.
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

struct Frame {
  std::size_t indent = 0;
  std::string key;
};

std::string join_path(const std::vector<Frame>& stack) {
  std::string path;
  for (const Frame& frame : stack) {
    if (!path.empty())
      path.push_back('.');
    path += frame.key;
  }
  return path;
}

// Which list a block (`- item`) line belongs to, by the key path above it.
enum class ListTarget { Load, Soft, LoadBefore, Libraries, Authors, Ignored };

ListTarget list_target(const std::string& path) {
  if (path == "depend" || path == "dependencies.server.required" ||
      path == "dependencies.bootstrap.required")
    return ListTarget::Load;
  if (path == "softdepend" || path == "dependencies.server.optional" ||
      path == "dependencies.bootstrap.optional")
    return ListTarget::Soft;
  if (path == "loadbefore")
    return ListTarget::LoadBefore;
  if (path == "libraries" || path == "libs")
    return ListTarget::Libraries;
  if (path == "authors" || path == "author")
    return ListTarget::Authors;
  return ListTarget::Ignored;
}

void append_to(std::vector<std::string>* list, const std::string& item) {
  // A manifest that repeats a dependency should not load it twice.
  if (std::find(list->begin(), list->end(), item) == list->end())
    list->push_back(item);
}

bool attach_list(PluginManifest* out, ListTarget target, const std::string& item) {
  if (item.empty())
    return false;
  switch (target) {
  case ListTarget::Load:
    append_to(&out->depend, item);
    return true;
  case ListTarget::Soft:
    append_to(&out->softdepend, item);
    return true;
  case ListTarget::LoadBefore:
    append_to(&out->loadbefore, item);
    return true;
  case ListTarget::Libraries:
    append_to(&out->libraries, item);
    return true;
  case ListTarget::Authors:
    append_to(&out->authors, item);
    return true;
  case ListTarget::Ignored:
    return true;
  }
  return true;
}

} // namespace

bool valid_library_coordinate(const std::string& coordinate) {
  std::size_t parts = 0;
  std::size_t begin = 0;
  for (std::size_t i = 0; i <= coordinate.size(); ++i) {
    if (i == coordinate.size() || coordinate[i] == ':') {
      if (trim(coordinate.substr(begin, i - begin)).empty())
        return false;
      ++parts;
      begin = i + 1;
    }
  }
  return parts >= 3 && parts <= 4;
}

bool parse_manifest(const std::string& text, bool paper, PluginManifest* out,
                    std::string* error) {
  *out = PluginManifest{};
  out->paper = paper;
  std::vector<Frame> stack;
  bool paper_dependency_active = false;
  std::size_t paper_dependency_indent = 0;
  std::size_t paper_dependency_line = 0;
  PluginManifest::PaperDependency paper_dependency;
  const auto finish_paper_dependency = [&]() -> bool {
    if (!paper_dependency_active)
      return true;
    if (paper_dependency.name.empty()) {
      *error = "line " + std::to_string(paper_dependency_line) +
               ": Paper dependency entry has no name";
      return false;
    }
    out->paper_dependencies.push_back(std::move(paper_dependency));
    paper_dependency = PluginManifest::PaperDependency{};
    paper_dependency_active = false;
    return true;
  };
  int line_number = 0;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t end = text.find('\n', start);
    std::string line =
        text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    ++line_number;
    start = end == std::string::npos ? text.size() + 1 : end + 1;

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

    // Paper's current descriptor schema represents server/bootstrap
    // dependencies as sequence objects, for example:
    //   dependencies:
    //     server:
    //       - name: Example
    //         required: true
    //         load: BEFORE
    // The legacy required/optional list form below is still accepted.
    if (paper_dependency_active && indent <= paper_dependency_indent) {
      if (!finish_paper_dependency())
        return false;
    } else if (paper_dependency_active && content.rfind("- ", 0) != 0 &&
               content != "-") {
      const std::size_t colon = content.find(':');
      if (colon != std::string::npos) {
        const std::string field = lower_ascii(trim(content.substr(0, colon)));
        const std::string value = unquote(trim(content.substr(colon + 1)));
        if (field == "name") {
          paper_dependency.name = value;
          continue;
        }
        if (field == "required") {
          const std::string boolean = lower_ascii(value);
          if (boolean == "true")
            paper_dependency.required = true;
          else if (boolean == "false")
            paper_dependency.required = false;
          else {
            *error = "line " + std::to_string(line_number) +
                     ": Paper dependency required must be true or false";
            return false;
          }
          continue;
        }
        if (field == "load") {
          const std::string order = lower_ascii(value);
          if (order == "before")
            paper_dependency.load_order = PluginManifest::PaperDependency::LoadOrder::Before;
          else if (order == "after")
            paper_dependency.load_order = PluginManifest::PaperDependency::LoadOrder::After;
          else if (order == "omit")
            paper_dependency.load_order = PluginManifest::PaperDependency::LoadOrder::Omit;
          else {
            *error = "line " + std::to_string(line_number) +
                     ": Paper dependency load must be BEFORE, AFTER or OMIT";
            return false;
          }
          continue;
        }
        // Other Paper dependency fields (such as join-classpath) do not
        // affect discovery or ordering and are intentionally ignored.
        continue;
      }
    }

    // A block-list item belongs to the innermost open key.
    if (content == "-" || content.rfind("- ", 0) == 0) {
      if (stack.empty()) {
        *error = "line " + std::to_string(line_number) + ": list item outside a key";
        return false;
      }
      std::string item = unquote(trim(content.substr(1)));
      const std::string path = join_path(stack);
      if (paper && (path == "dependencies.server" ||
                    path == "dependencies.bootstrap")) {
        const std::size_t colon = item.find(':');
        if (colon == std::string::npos ||
            lower_ascii(trim(item.substr(0, colon))) != "name") {
          *error = "line " + std::to_string(line_number) +
                   ": Paper dependency entry must start with 'name: value'";
          return false;
        }
        paper_dependency_active = true;
        paper_dependency_indent = indent;
        paper_dependency_line = static_cast<std::size_t>(line_number);
        paper_dependency = PluginManifest::PaperDependency{};
        paper_dependency.name = unquote(trim(item.substr(colon + 1)));
        continue;
      }
      attach_list(out, list_target(join_path(stack)), item);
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
    while (!stack.empty() && stack.back().indent >= indent)
      stack.pop_back();

    const std::string lowered = lower_ascii(key);
    if (value.empty()) {
      stack.push_back(Frame{indent, lowered});
      continue;
    }

    std::string path = join_path(stack);
    if (!path.empty())
      path.push_back('.');
    path += lowered;

    // Inline list keys are lists in both manifest shapes.
    if (lowered == "depend" || lowered == "softdepend" || lowered == "loadbefore" ||
        lowered == "libraries" || lowered == "libs" || lowered == "authors" ||
        lowered == "required" || lowered == "optional") {
      const ListTarget target = list_target(path);
      for (const std::string& item : split_list(value))
        attach_list(out, target, item);
      continue;
    }
    if (lowered == "author") {
      append_to(&out->authors, unquote(value));
      continue;
    }
    if (lowered == "name")
      out->name = unquote(value);
    else if (lowered == "version")
      out->version = unquote(value);
    else if (lowered == "main")
      out->main = unquote(value);
    else if (lowered == "api-version")
      out->api_version = unquote(value);
    else if (lowered == "description")
      out->description = unquote(value);
    else if (lowered == "load") {
      const std::string mode = lower_ascii(unquote(value));
      // Bukkit's two values; anything else is recorded as given so the host can
      // report it rather than silently treating it as POSTWORLD.
      out->load = mode.empty() ? out->load : mode;
    }
    // `commands`, `permissions`, `loader`, `bootstrapper` and the rest of the
    // manifest are not part of the load order and are deliberately ignored.
  }
  if (!finish_paper_dependency())
    return false;
  if (out->name.empty()) {
    *error = (paper ? "paper-plugin.yml" : "plugin.yml") + std::string(" has no name");
    return false;
  }
  return true;
}

bool read_manifest(const std::filesystem::path& jar, PluginManifest* out, std::string* error) {
  mc::modapi::detail::ZipArchive archive;
  if (!archive.open(jar, error))
    return false;
  const mc::modapi::detail::ZipEntry* entry = archive.find("plugin.yml");
  const char* manifest_name = "plugin.yml";
  bool paper = false;
  if (entry == nullptr) {
    entry = archive.find("paper-plugin.yml");
    manifest_name = "paper-plugin.yml";
    paper = true;
  }
  if (entry == nullptr) {
    *error = "no plugin.yml or paper-plugin.yml";
    return false;
  }
  if (entry->uncompressed_size > kMaxManifestBytes) {
    *error = std::string(manifest_name) + " is larger than " +
             std::to_string(kMaxManifestBytes) + " bytes";
    return false;
  }
  std::vector<uint8_t> bytes;
  if (!archive.read(*entry, &bytes, error)) {
    *error = std::string(manifest_name) + ": " + *error;
    return false;
  }
  const std::string text(bytes.begin(), bytes.end());
  if (!parse_manifest(text, paper, out, error)) {
    *error = std::string(manifest_name) + ": " + *error;
    return false;
  }
  out->jar = jar;
  out->manifest_name = manifest_name;
  out->paper = paper;
  return true;
}

std::vector<PluginManifest> discover(const std::filesystem::path& dir,
                                     std::vector<Refusal>* refused,
                                     std::vector<std::string>* warnings) {
  std::vector<PluginManifest> out;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) {
    if (warnings != nullptr)
      warnings->push_back(dir.string() + " is not a directory");
    return out;
  }
  std::vector<std::filesystem::path> jars;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec)
      break;
    if (!entry.is_regular_file(ec))
      continue;
    const std::string name = lower_ascii(entry.path().filename().string());
    if (name.size() < 4 || name.compare(name.size() - 4, 4, ".jar") != 0)
      continue;
    jars.push_back(entry.path());
  }
  if (ec && warnings != nullptr)
    warnings->push_back(dir.string() + ": " + ec.message());
  // Deterministic discovery: the file names decide, not the directory order.
  std::sort(jars.begin(), jars.end(),
            [](const std::filesystem::path& a, const std::filesystem::path& b) {
              return a.filename().string() < b.filename().string();
            });
  for (const std::filesystem::path& jar : jars) {
    PluginManifest manifest;
    std::string error;
    if (!read_manifest(jar, &manifest, &error)) {
      if (refused != nullptr)
        refused->push_back(Refusal{jar, std::string(), error});
      continue;
    }
    out.push_back(std::move(manifest));
  }
  return out;
}

LoadPlan plan(const std::vector<PluginManifest>& plugins) {
  LoadPlan result;
  const std::size_t count = plugins.size();
  std::vector<bool> refused(count, false);
  std::vector<std::string> reasons(count);
  std::unordered_map<std::string, std::size_t> by_name;

  for (std::size_t i = 0; i < count; ++i) {
    const std::string key = lower_ascii(plugins[i].name);
    const auto existing = by_name.find(key);
    if (existing != by_name.end()) {
      refused[i] = true;
      reasons[i] = "duplicate plugin name '" + plugins[i].name + "' (also declared by " +
                   plugins[existing->second].jar.filename().string() + ")";
      continue;
    }
    by_name.emplace(key, i);
  }

  const auto lookup = [&](const std::string& name) -> std::size_t {
    const auto found = by_name.find(lower_ascii(name));
    return found == by_name.end() ? count : found->second;
  };
  const auto for_each_dependency = [&](std::size_t index, auto&& visit) {
    for (const std::string& name : plugins[index].depend)
      visit(name, true, PluginManifest::PaperDependency::LoadOrder::After);
    for (const PluginManifest::PaperDependency& dependency :
         plugins[index].paper_dependencies)
      visit(dependency.name, dependency.required, dependency.load_order);
  };

  // Hard requirements first: a chain of absent or refused dependencies must
  // refuse the whole chain, not only its last link.
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t i = 0; i < count; ++i) {
      if (refused[i])
        continue;
      bool dependency_failed = false;
      for_each_dependency(i, [&](const std::string& dep, bool required,
                                 PluginManifest::PaperDependency::LoadOrder) {
        if (!required || dependency_failed)
          return;
        const std::size_t at = lookup(dep);
        if (at == i) {
          refused[i] = true;
          reasons[i] = "requires '" + dep + "', which is itself";
          changed = true;
          dependency_failed = true;
          return;
        }
        if (at == count) {
          refused[i] = true;
          reasons[i] = "requires '" + dep + "', which is not installed";
          changed = true;
          dependency_failed = true;
          return;
        }
        if (refused[at]) {
          refused[i] = true;
          reasons[i] = "requires '" + dep + "', which was refused";
          changed = true;
          dependency_failed = true;
        }
      });
    }
  }

  const auto name_of = [&](std::size_t i) -> const std::string& { return plugins[i].name; };

  // A hard-dependency cycle cannot be ordered at all: every member is refused
  // and the report names the cycle so the operator can cut one edge.
  {
    std::vector<std::vector<std::size_t>> hard(count);
    std::vector<std::size_t> indegree(count, 0);
    for (std::size_t i = 0; i < count; ++i) {
      if (refused[i])
        continue;
      for_each_dependency(i, [&](const std::string& dep, bool required,
                                 PluginManifest::PaperDependency::LoadOrder load_order) {
        if (!required || load_order == PluginManifest::PaperDependency::LoadOrder::Omit)
          return;
        const std::size_t at = lookup(dep);
        if (at < count && !refused[at] && at != i) {
          const std::size_t before =
              load_order == PluginManifest::PaperDependency::LoadOrder::Before ? i : at;
          const std::size_t after = before == i ? at : i;
          hard[before].push_back(after);
          ++indegree[after];
        }
      });
    }
    std::vector<std::size_t> ready;
    for (std::size_t i = 0; i < count; ++i)
      if (!refused[i] && indegree[i] == 0)
        ready.push_back(i);
    std::vector<bool> ordered(count, false);
    while (!ready.empty()) {
      const std::size_t at = ready.back();
      ready.pop_back();
      ordered[at] = true;
      for (std::size_t next : hard[at])
        if (--indegree[next] == 0)
          ready.push_back(next);
    }
    std::vector<std::size_t> stuck;
    for (std::size_t i = 0; i < count; ++i)
      if (!refused[i] && !ordered[i])
        stuck.push_back(i);
    if (!stuck.empty()) {
      // Find a concrete directed cycle. Required BEFORE dependencies reverse
      // the usual edge direction, so walk graph edges rather than manifest
      // dependency names.
      std::vector<std::size_t> path;
      std::vector<int> visit_state(count, 0);
      std::vector<std::size_t> cycle_nodes;
      std::function<bool(std::size_t)> find_cycle = [&](std::size_t current) {
        visit_state[current] = 1;
        path.push_back(current);
        for (const std::size_t next : hard[current]) {
          if (refused[next])
            continue;
          if (visit_state[next] == 1) {
            const auto begin = std::find(path.begin(), path.end(), next);
            cycle_nodes.assign(begin, path.end());
            cycle_nodes.push_back(next);
            return true;
          }
          if (visit_state[next] == 0 && find_cycle(next))
            return true;
        }
        path.pop_back();
        visit_state[current] = 2;
        return false;
      };
      for (const std::size_t candidate : stuck) {
        if (visit_state[candidate] == 0 && find_cycle(candidate))
          break;
      }
      std::string cycle;
      if (!cycle_nodes.empty()) {
        for (const std::size_t node : cycle_nodes) {
          if (!cycle.empty())
            cycle += " -> ";
          cycle += name_of(node);
        }
      }
      if (cycle.empty())
        cycle = name_of(stuck.front());
      std::vector<bool> cycle_member(count, false);
      for (std::size_t i = 0; i + 1 < cycle_nodes.size(); ++i)
        cycle_member[cycle_nodes[i]] = true;
      if (cycle_nodes.empty())
        cycle_member[stuck.front()] = true;
      for (std::size_t i = 0; i < count; ++i) {
        if (!cycle_member[i])
          continue;
        refused[i] = true;
        reasons[i] = "part of a dependency cycle: " + cycle;
      }
      // Anything that required a cycle member is now refused too.
      changed = true;
      while (changed) {
        changed = false;
        for (std::size_t i = 0; i < count; ++i) {
          if (refused[i])
            continue;
          bool dependency_failed = false;
          for_each_dependency(i, [&](const std::string& dep, bool required,
                                     PluginManifest::PaperDependency::LoadOrder) {
            if (!required || dependency_failed)
              return;
            const std::size_t at = lookup(dep);
            if (at < count && refused[at]) {
              refused[i] = true;
              reasons[i] = "requires '" + dep + "', which was refused";
              changed = true;
              dependency_failed = true;
            }
          });
        }
      }
    }
  }

  // Now the full ordering graph: hard edges, then ordering-only edges.
  std::vector<std::vector<std::size_t>> edges(count);
  std::vector<std::size_t> indegree(count, 0);
  std::vector<std::set<std::size_t>> unique(count);
  const auto add_edge = [&](std::size_t before, std::size_t after) {
    if (before == after)
      return;
    if (!unique[before].insert(after).second)
      return;
    edges[before].push_back(after);
    ++indegree[after];
  };
  for (std::size_t i = 0; i < count; ++i) {
    if (refused[i])
      continue;
    for (const std::string& dep : plugins[i].depend) {
      const std::size_t at = lookup(dep);
      if (at < count && !refused[at])
        add_edge(at, i);
    }
    for (const std::string& dep : plugins[i].softdepend) {
      const std::size_t at = lookup(dep);
      if (at < count && !refused[at])
        add_edge(at, i);
    }
    for (const std::string& before : plugins[i].loadbefore) {
      const std::size_t at = lookup(before);
      if (at < count && !refused[at])
        add_edge(i, at);
    }
    for (const PluginManifest::PaperDependency& dependency :
         plugins[i].paper_dependencies) {
      const std::size_t at = lookup(dependency.name);
      if (at == count || refused[at] ||
          dependency.load_order == PluginManifest::PaperDependency::LoadOrder::Omit)
        continue;
      if (dependency.load_order == PluginManifest::PaperDependency::LoadOrder::Before)
        add_edge(i, at);
      else
        add_edge(at, i);
    }
  }

  using Entry = std::pair<std::string, std::size_t>;
  std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> ready;
  for (std::size_t i = 0; i < count; ++i)
    if (!refused[i] && indegree[i] == 0)
      ready.push(Entry(lower_ascii(plugins[i].name), i));
  std::vector<bool> ordered(count, false);
  while (!ready.empty()) {
    const std::size_t at = ready.top().second;
    ready.pop();
    if (ordered[at])
      continue;
    ordered[at] = true;
    result.order.push_back(plugins[at].name);
    for (std::size_t next : edges[at])
      if (--indegree[next] == 0)
        ready.push(Entry(lower_ascii(plugins[next].name), next));
  }

  // What is left can only be a softdepend/loadbefore cycle: cut it
  // deterministically by name and say so, rather than refusing a plugin whose
  // requirements are satisfiable.
  std::vector<std::size_t> leftover;
  for (std::size_t i = 0; i < count; ++i)
    if (!refused[i] && !ordered[i])
      leftover.push_back(i);
  if (!leftover.empty()) {
    std::sort(leftover.begin(), leftover.end(), [&](std::size_t a, std::size_t b) {
      return lower_ascii(plugins[a].name) < lower_ascii(plugins[b].name);
    });
    std::string names;
    for (std::size_t i : leftover) {
      if (!names.empty())
        names += ", ";
      names += plugins[i].name;
      result.order.push_back(plugins[i].name);
    }
    result.warnings.push_back("soft dependency cycle broken by name order among: " + names);
  }

  for (std::size_t i = 0; i < count; ++i) {
    if (refused[i])
      result.refused.push_back(Refusal{plugins[i].jar, plugins[i].name, reasons[i]});
  }

  // Libraries travel with their plugin; the host resolves them before the
  // plugin's class loader exists, so a malformed coordinate is worth a warning
  // now rather than a failure at JVM time.
  for (std::size_t i = 0; i < count; ++i) {
    if (refused[i])
      continue;
    for (const std::string& coordinate : plugins[i].libraries) {
      if (!valid_library_coordinate(coordinate)) {
        result.warnings.push_back("plugin '" + plugins[i].name + "' declares library '" +
                                  coordinate + "', which is not group:artifact:version");
        continue;
      }
      result.libraries.emplace_back(plugins[i].name, coordinate);
    }
  }
  return result;
}

std::string report_text(const LoadPlan& result) {
  std::string out = "order: ";
  if (result.order.empty()) {
    out += "(none)";
  } else {
    for (std::size_t i = 0; i < result.order.size(); ++i) {
      if (i != 0)
        out += ", ";
      out += result.order[i];
    }
  }
  out += "\n";
  for (const Refusal& refusal : result.refused) {
    out += "refused: ";
    out += refusal.name.empty() ? refusal.jar.filename().string() : refusal.name;
    if (!refusal.name.empty())
      out += " (" + refusal.jar.filename().string() + ")";
    out += ": " + refusal.reason + "\n";
  }
  for (const auto& [plugin, coordinate] : result.libraries)
    out += "library: " + plugin + ": " + coordinate + "\n";
  for (const std::string& warning : result.warnings)
    out += "warning: " + warning + "\n";
  return out;
}

} // namespace mc::bridge
