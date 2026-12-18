// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 10 slice 1: the JVM bridge's plugin front end.
//
// The bridge (docs/PLAN.md §9.4) hosts unmodified Paper/Bukkit `.jar` plugins in
// an embedded JVM. Before any JVM exists, a bridge still has to answer the
// questions the loader asks: which jars are in the plugins directory, what does
// each one declare, and in what order may they be enabled so that every hard
// dependency is already up and `loadbefore` is honoured?
//
// That is this file. It reads jars, never links or executes plugin code, and
// produces a load plan with a reason for every plugin it will not load. The
// manifest subset is the part the loader itself consumes: identity
// (`name`/`version`/`main`/`api-version`), the ordering keys (`depend`,
// `softdepend`, `loadbefore`, Paper's legacy lists and sequence-object
// dependencies) and `libraries`, whose coordinates the host resolves against a
// Maven repository before the plugin's class loader exists.
//
// Not here, deliberately: starting a JVM, resolving or downloading libraries,
// and the Bukkit event/command marshalling behind them. The optional JVM host is
// separate from this manifest-only front end; docs/PHASE10.md records its scope
// and the remaining API, library-resolution and plugin-execution work.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace mc::bridge {

// One plugin's declared manifest, as the loader reads it.
struct PluginManifest {
  std::filesystem::path jar;
  // Which file the values came from: "plugin.yml" (Bukkit) or
  // "paper-plugin.yml" (Paper's own shape, with a `dependencies:` block).
  std::string manifest_name = "plugin.yml";
  bool paper = false;
  std::string name;
  std::string version;
  std::string main;
  std::string api_version;
  std::string description;
  // `load: STARTUP|POSTWORLD`. Carried for the host; it does not order the
  // graph, because both classes are enabled in the same pass.
  std::string load = "POSTWORLD";
  std::vector<std::string> authors;
  // Hard requirements: the plugin is refused when one is absent.
  std::vector<std::string> depend;
  // Ordering-only requirements: load after them when present, never refuse.
  std::vector<std::string> softdepend;
  // Load this plugin before the named ones when they are present.
  std::vector<std::string> loadbefore;
  // Paper's object form (`dependencies.server: - name: ...`) carries a
  // required flag separately from its load direction, so preserve it until
  // dependency planning rather than flattening it into Bukkit's keys.
  struct PaperDependency {
    enum class LoadOrder { Before, After, Omit };
    std::string name;
    bool required = true;
    LoadOrder load_order = LoadOrder::After;
  };
  std::vector<PaperDependency> paper_dependencies;
  // Maven coordinates (`group:artifact:version[:classifier]`), in declared
  // order. Resolving them is the host's job and needs a repository.
  std::vector<std::string> libraries;
};

// A plugin the plan will not load, with a reason an operator can act on.
struct Refusal {
  std::filesystem::path jar;
  std::string name;
  std::string reason;
};

struct LoadPlan {
  // Manifest names in enable order.
  std::vector<std::string> order;
  std::vector<Refusal> refused;
  std::vector<std::string> warnings;
  // (plugin name, coordinate) for every library a loaded plugin declares.
  std::vector<std::pair<std::string, std::string>> libraries;
};

// 1 MiB: no real plugin manifest is close, and the bound is checked before the
// archive is inflated.
inline constexpr std::size_t kMaxManifestBytes = 1u << 20;

// Reads `plugin.yml`, falling back to `paper-plugin.yml`. Bounded: the entry is
// size-checked before it is inflated and the parser refuses a malformed line
// with its number rather than guessing.
bool read_manifest(const std::filesystem::path& jar, PluginManifest* out, std::string* error);

// The parser on its own, for its own negative tests. `paper` switches the
// `dependencies:` block on; the Bukkit keys are accepted either way.
bool parse_manifest(const std::string& text, bool paper, PluginManifest* out,
                    std::string* error);

// Every `*.jar` directly inside `dir`, sorted by file name so discovery is
// deterministic. A jar that cannot be read is refused here, with its reason;
// a missing or unreadable directory is a warning and an empty list.
std::vector<PluginManifest> discover(const std::filesystem::path& dir,
                                     std::vector<Refusal>* refused,
                                     std::vector<std::string>* warnings);

// The dependency-resolved enable order. Pure: it takes what `discover` produced
// and never touches the filesystem.
//
//  * a duplicate plugin name refuses the later jar (Bukkit refuses the second);
//  * a `depend` on an absent or refused plugin refuses the dependent, naming it;
//  * a hard-dependency cycle refuses every member and names the cycle;
//  * `softdepend` and `loadbefore` only order; a cycle among them is broken by
//    name order with a warning rather than refusing anything;
//  * ties are broken by case-insensitive name, so the order is reproducible.
LoadPlan plan(const std::vector<PluginManifest>& plugins);

// The plan as the operator-facing text `plusmc-bridge-plan` prints.
std::string report_text(const LoadPlan& plan);

// Maven coordinates are `group:artifact:version` with an optional classifier.
// The loader validates the shape (the host resolves it); this is the check.
bool valid_library_coordinate(const std::string& coordinate);

} // namespace mc::bridge
