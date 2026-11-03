// SPDX-License-Identifier: GPL-3.0-or-later
//
// The catalog walks a directory, analyzes each JAR, maps its references and
// records one entry per archive. A jar that cannot be read is a finding in the
// index rather than a reason to abandon the whole scan; only a directory that
// cannot be walked, or one with no jars at all, fails the command.

#include "converter/catalog.h"

#include <algorithm>
#include <cstdio>
#include <system_error>
#include <utility>
#include <vector>

#include "converter/api_map.h"
#include "converter/report_json.h"

namespace mc::converter {
namespace {

std::string lowered(std::string value) {
  for (char& c : value) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  }
  return value;
}

std::size_t count_status(const MappingReport& report, MapStatus status) {
  std::size_t count = 0;
  for (const ClassMapping& mapping : report.classes) {
    if (mapping.status == status)
      ++count;
  }
  for (const MemberMapping& mapping : report.members) {
    if (mapping.status == status)
      ++count;
  }
  return count;
}

std::size_t reference_total(const CatalogEntry& entry) {
  return entry.mapped + entry.partial + entry.gap;
}

// The same (mapped + partial) / total ratio as `map --json`, so a catalog
// cannot report a different coverage than the report it came from.
double coverage_ratio(const CatalogEntry& entry) {
  const std::size_t total = reference_total(entry);
  return total == 0 ? 0.0 : static_cast<double>(entry.mapped + entry.partial) / total;
}

std::string coverage_text(const CatalogEntry& entry) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.3f", coverage_ratio(entry));
  return text;
}

struct Summary {
  std::size_t jars = 0;
  std::size_t analyzed = 0;
  std::size_t portable = 0;
  std::size_t partial = 0;
  std::size_t refused = 0;
  std::size_t unreadable = 0;
  std::size_t green = 0;
  std::size_t yellow = 0;
  std::size_t red = 0;
};

Summary summarize(const Catalog& catalog) {
  Summary summary;
  for (const CatalogEntry& entry : catalog.entries) {
    ++summary.jars;
    if (entry.status == "portable")
      ++summary.portable;
    else if (entry.status == "partial")
      ++summary.partial;
    else if (entry.status == "refused")
      ++summary.refused;
    else if (entry.status == "unreadable")
      ++summary.unreadable;
    if (!entry.has_score)
      continue;
    ++summary.analyzed;
    if (entry.score == Score::Green)
      ++summary.green;
    else if (entry.score == Score::Yellow)
      ++summary.yellow;
    else
      ++summary.red;
  }
  return summary;
}

// The ranking's status order: a jar a port can scaffold with no API decision
// first, then one that needs work, then the jars `port` would refuse, then the
// archives nobody can read.
int status_rank(const std::string& status) {
  if (status == "portable")
    return 0;
  if (status == "partial")
    return 1;
  if (status == "refused")
    return 2;
  return 3;
}

// Markdown table content: a pipe would split the cell and angle brackets would
// become HTML on a published page. Everything else passes through.
std::string md_text(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (const char c : value) {
    switch (c) {
    case '&':
      out += "&amp;";
      break;
    case '|':
      out += "\\|";
      break;
    case '<':
      out += "&lt;";
      break;
    case '>':
      out += "&gt;";
      break;
    case '\n':
    case '\r':
    case '\t':
      out += ' ';
      break;
    default:
      out.push_back(c);
      break;
    }
  }
  return out;
}

std::string md_code(const std::string& value) {
  std::string text = md_text(value);
  for (char& c : text)
    if (c == '`')
      c = '\'';
  return "`" + text + "`";
}

std::string percent_text(const CatalogEntry& entry) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.0f%%", coverage_ratio(entry) * 100.0);
  return text;
}

std::string markdown_why(const CatalogEntry& entry) {
  if (entry.status == "portable")
    return "every reference has a native symbol";
  return entry.reason.empty() ? "not analyzed" : entry.reason;
}

} // namespace

Catalog build_catalog(const std::filesystem::path& directory) {
  Catalog catalog;
  std::error_code status_error;
  if (!std::filesystem::is_directory(directory, status_error)) {
    // A missing path is still "not a directory" from the caller's point of
    // view; only a real access failure deserves the operating system's words.
    if (status_error && status_error != std::errc::no_such_file_or_directory)
      catalog.error =
          "cannot inspect " + directory.generic_string() + ": " + status_error.message();
    else
      catalog.error = "not a directory: " + directory.generic_string();
    return catalog;
  }

  std::error_code absolute_error;
  catalog.directory =
      std::filesystem::absolute(directory, absolute_error).lexically_normal().generic_string();
  if (absolute_error)
    catalog.directory = directory.lexically_normal().generic_string();

  std::vector<std::pair<std::string, std::filesystem::path>> jars;
  std::error_code walk_error;
  std::filesystem::recursive_directory_iterator iterator(
      directory, std::filesystem::directory_options::skip_permission_denied, walk_error);
  if (walk_error) {
    catalog.error = "cannot read " + catalog.directory + ": " + walk_error.message();
    return catalog;
  }
  const std::filesystem::recursive_directory_iterator end;
  for (; iterator != end; iterator.increment(walk_error)) {
    if (walk_error)
      break;
    std::error_code type_error;
    if (!iterator->is_regular_file(type_error) || type_error)
      continue;
    if (lowered(iterator->path().extension().string()) != ".jar")
      continue;
    jars.emplace_back(iterator->path().lexically_relative(directory).generic_string(),
                      iterator->path());
  }
  if (walk_error)
    catalog.notes.push_back("the directory walk stopped early: " + walk_error.message());
  if (jars.empty()) {
    catalog.error = "no .jar files under " + catalog.directory;
    return catalog;
  }

  std::sort(jars.begin(), jars.end(),
            [](const auto& left, const auto& right) { return left.first < right.first; });

  for (const auto& [relative, path] : jars) {
    CatalogEntry entry;
    entry.file = relative;
    const Analysis analysis = analyze_jar(path);
    if (!analysis.ok) {
      entry.status = "unreadable";
      entry.reason = analysis.error;
      catalog.entries.push_back(std::move(entry));
      continue;
    }

    entry.has_score = true;
    entry.score = analysis.score;
    entry.name = analysis.manifest.name;
    entry.version = analysis.manifest.version;
    entry.api_version = analysis.manifest.api_version;

    const MappingReport mapping = map_analysis(analysis);
    if (!mapping.ok) {
      entry.has_score = false;
      entry.status = "unreadable";
      entry.reason = mapping.error;
      catalog.entries.push_back(std::move(entry));
      continue;
    }

    entry.classes = mapping.classes.size();
    entry.members = mapping.members.size();
    entry.mapped = count_status(mapping, MapStatus::Mapped);
    entry.partial = count_status(mapping, MapStatus::Partial);
    entry.gap = count_status(mapping, MapStatus::Gap);

    if (!analysis.has_manifest || entry.name.empty()) {
      entry.status = "refused";
      entry.reason =
          analysis.has_manifest ? "the manifest has no name" : "no plugin.yml or paper-plugin.yml";
    } else if (entry.partial == 0 && entry.gap == 0) {
      entry.status = "portable";
    } else {
      entry.status = "partial";
      entry.reason = std::to_string(entry.gap) + " gap and " + std::to_string(entry.partial) +
                     " partial reference(s)";
    }
    catalog.entries.push_back(std::move(entry));
  }

  const Summary summary = summarize(catalog);
  if (summary.unreadable != 0) {
    catalog.notes.push_back(std::to_string(summary.unreadable) +
                            " archive(s) could not be read and carry no score");
  }
  if (summary.refused != 0) {
    catalog.notes.push_back(std::to_string(summary.refused) +
                            " jar(s) would be refused by port (no usable manifest)");
  }
  catalog.ok = true;
  return catalog;
}

std::string catalog_text(const Catalog& catalog) {
  std::string out = "+MC converter catalog\n";
  out += "directory: " + catalog.directory + "\n";
  if (!catalog.ok)
    return out + "error: " + catalog.error + "\n";

  const Summary summary = summarize(catalog);
  out += "jars: " + std::to_string(summary.jars) + " (" + std::to_string(summary.portable) +
         " portable, " + std::to_string(summary.partial) + " partial, " +
         std::to_string(summary.refused) + " refused, " + std::to_string(summary.unreadable) +
         " unreadable)\n";
  out += "scores: " + std::to_string(summary.green) + " green, " + std::to_string(summary.yellow) +
         " yellow, " + std::to_string(summary.red) + " red (" + std::to_string(summary.analyzed) +
         " analyzed)\n";

  for (const CatalogEntry& entry : catalog.entries) {
    out += "  " + entry.status + "  " + entry.file;
    if (!entry.name.empty())
      out += "  " + entry.name + " " + entry.version;
    if (entry.status == "portable" || entry.status == "partial") {
      out += "  (api-version " +
             (entry.api_version.empty() ? std::string("none") : entry.api_version) + "; " +
             std::to_string(entry.mapped) + " of " + std::to_string(reference_total(entry)) +
             " mapped";
      if (entry.partial != 0 || entry.gap != 0) {
        out += ", " + std::to_string(entry.partial) + " partial, " + std::to_string(entry.gap) +
               " gap";
      }
      out += ")";
    } else if (!entry.reason.empty()) {
      out += "  (" + entry.reason + ")";
    }
    out += "\n";
  }
  for (const std::string& note : catalog.notes)
    out += "note: " + note + "\n";
  return out;
}

std::string catalog_json(const Catalog& catalog) {
  std::string out = "{\"tool\":\"plusmc-convert\",\"schema\":1,\"mode\":\"catalog\",\"ok\":";
  out += catalog.ok ? "true" : "false";
  if (!catalog.ok) {
    out += ",\"error\":";
    out += detail::json_quote(catalog.error);
    return out + "}\n";
  }

  out += ",\"abi\":1,\"directory\":";
  out += detail::json_quote(catalog.directory);
  const Summary summary = summarize(catalog);
  out += ",\"summary\":{\"jars\":" + std::to_string(summary.jars);
  out += ",\"analyzed\":" + std::to_string(summary.analyzed);
  out += ",\"portable\":" + std::to_string(summary.portable);
  out += ",\"partial\":" + std::to_string(summary.partial);
  out += ",\"refused\":" + std::to_string(summary.refused);
  out += ",\"unreadable\":" + std::to_string(summary.unreadable);
  out += ",\"green\":" + std::to_string(summary.green);
  out += ",\"yellow\":" + std::to_string(summary.yellow);
  out += ",\"red\":" + std::to_string(summary.red);
  out += "},\"entries\":[";
  for (std::size_t i = 0; i < catalog.entries.size(); ++i) {
    if (i != 0)
      out += ",";
    const CatalogEntry& entry = catalog.entries[i];
    out += "{\"file\":";
    out += detail::json_quote(entry.file);
    out += ",\"name\":";
    out += detail::json_quote(entry.name);
    out += ",\"version\":";
    out += detail::json_quote(entry.version);
    out += ",\"api_version\":";
    out += detail::json_quote(entry.api_version);
    out += ",\"status\":";
    out += detail::json_quote(entry.status);
    out += ",\"score\":";
    out += entry.has_score ? detail::json_quote(score_name(entry.score)) : "null";
    out += ",\"classes\":" + std::to_string(entry.classes);
    out += ",\"members\":" + std::to_string(entry.members);
    out += ",\"mapped\":" + std::to_string(entry.mapped);
    out += ",\"partial_refs\":" + std::to_string(entry.partial);
    out += ",\"gap\":" + std::to_string(entry.gap);
    out += ",\"coverage\":" + coverage_text(entry);
    out += ",\"reason\":";
    out += detail::json_quote(entry.reason);
    out += "}";
  }
  out += "],\"notes\":";
  detail::json_list(&out, catalog.notes);
  out += "}\n";
  return out;
}

std::string catalog_markdown(const Catalog& catalog, std::size_t top) {
  std::string out = "# +MC Verified catalog\n\n";
  out += "API-surface report for `" + catalog.directory + "` from +MC Converter (ABI 1).\n\n";
  if (!catalog.ok) {
    out += "The scan failed: " + md_text(catalog.error) + "\n";
    return out;
  }

  if (top == 0)
    top = 1;
  const Summary summary = summarize(catalog);
  out += "| Field | Value |\n| --- | --- |\n";
  out += "| jars | " + std::to_string(summary.jars) + " (" + std::to_string(summary.portable) +
         " portable, " + std::to_string(summary.partial) + " partial, " +
         std::to_string(summary.refused) + " refused, " + std::to_string(summary.unreadable) +
         " unreadable) |\n";
  out += "| scores | " + std::to_string(summary.green) + " green, " +
         std::to_string(summary.yellow) + " yellow, " + std::to_string(summary.red) + " red (" +
         std::to_string(summary.analyzed) + " analyzed) |\n\n";

  std::vector<const CatalogEntry*> ranked;
  ranked.reserve(catalog.entries.size());
  for (const CatalogEntry& entry : catalog.entries)
    ranked.push_back(&entry);
  std::stable_sort(ranked.begin(), ranked.end(),
                   [](const CatalogEntry* left, const CatalogEntry* right) {
                     const int left_rank = status_rank(left->status);
                     const int right_rank = status_rank(right->status);
                     if (left_rank != right_rank)
                       return left_rank < right_rank;
                     const double left_coverage = coverage_ratio(*left);
                     const double right_coverage = coverage_ratio(*right);
                     if (left_coverage != right_coverage)
                       return left_coverage > right_coverage;
                     return left->file < right->file;
                   });

  const std::size_t shown = std::min(top, ranked.size());
  out += "## Ranked ports\n\n";
  out += "| # | Jar | Plugin | Status | Coverage | Score | Why |\n";
  out += "| --- | --- | --- | --- | --- | --- | --- |\n";
  for (std::size_t i = 0; i < shown; ++i) {
    const CatalogEntry& entry = *ranked[i];
    out += "| " + std::to_string(i + 1) + " | " + md_code(entry.file) + " | ";
    out +=
        entry.name.empty() ? std::string("-") : md_text(entry.name) + " " + md_text(entry.version);
    out += " | " + md_text(entry.status) + " | ";
    // A refused or unreadable jar has no meaningful reference coverage: the
    // numbers are empty or absent, so the cell says so instead of printing 0%.
    const bool has_coverage = entry.status == "portable" || entry.status == "partial";
    out += has_coverage ? percent_text(entry) : std::string("-");
    out += " | ";
    out += entry.has_score ? std::string(score_name(entry.score)) : std::string("-");
    out += " | " + md_text(markdown_why(entry)) + " |\n";
  }
  out += "\n";
  if (shown < ranked.size()) {
    out += "Showing the first " + std::to_string(shown) + " of " + std::to_string(ranked.size()) +
           " entries; `--top` controls the cap.\n\n";
  }

  out += "## What this is not\n\n";
  out += "- **Not a portability proof.** `portable` means every reference the jar names has a\n";
  out += "  native symbol, not that the plugin has been run against this engine.\n";
  out += "- **Not a finished port.** Generated handlers start from defaults; commands,\n";
  out += "  permissions, scheduling and configuration remain hand work.\n";
  out += "- **Coverage is the mapper's table.** A mapped call can still behave differently.\n\n";
  out += "## Notes\n\n";
  if (catalog.notes.empty()) {
    out += "- none\n";
  } else {
    for (const std::string& note : catalog.notes)
      out += "- " + md_text(note) + "\n";
  }
  return out;
}

} // namespace mc::converter
