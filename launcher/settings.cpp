// SPDX-License-Identifier: GPL-3.0-or-later

#include "settings.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

namespace mc::launcher {
namespace {

std::string trim(std::string_view value) {
  std::size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value;
}

std::string home_directory() {
  const char* home = std::getenv("HOME");
#ifdef _WIN32
  if (home == nullptr || *home == '\0')
    home = std::getenv("USERPROFILE");
#endif
  if (home != nullptr && *home != '\0')
    return home;
  return ".";
}

std::string quote_value(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 2);
  out.push_back('"');
  for (const char ch : value) {
    switch (ch) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(ch);
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool unquoted(std::string_view value, std::string* out) {
  const std::string text = trim(value);
  if (text.size() < 2 || text.front() != '"' || text.back() != '"')
    return false;
  out->clear();
  out->reserve(text.size() - 2);
  for (std::size_t i = 1; i + 1 < text.size(); ++i) {
    const char ch = text[i];
    if (ch != '\\') {
      out->push_back(ch);
      continue;
    }
    if (i + 2 >= text.size())
      return false;
    const char escaped = text[++i];
    switch (escaped) {
      case '\\':
        out->push_back('\\');
        break;
      case '"':
        out->push_back('"');
        break;
      case 'n':
        out->push_back('\n');
        break;
      case 'r':
        out->push_back('\r');
        break;
      case 't':
        out->push_back('\t');
        break;
      default:
        return false;
    }
  }
  return true;
}

bool is_hex(char ch) {
  return std::isxdigit(static_cast<unsigned char>(ch)) != 0;
}

} // namespace

std::filesystem::path default_settings_path() {
  return std::filesystem::path(home_directory()) / ".plusmc" / "launcher.toml";
}

std::filesystem::path default_cache_path() {
  return std::filesystem::path(home_directory()) / ".plusmc" / "packs";
}

Settings default_settings() {
  Settings settings;
  settings.cache_path = default_cache_path().string();
  return settings;
}

std::string theme_name(Theme theme) {
  switch (theme) {
    case Theme::ShallowBlue:
      return "shallow-blue";
    case Theme::Default:
    default:
      return "default";
  }
}

std::optional<Theme> parse_theme(std::string_view value) {
  const std::string name = lower(trim(value));
  if (name == "default" || name == "dawn")
    return Theme::Default;
  if (name == "shallow-blue" || name == "shallow_blue" || name == "horizon")
    return Theme::ShallowBlue;
  return std::nullopt;
}

std::string default_accent(Theme theme) {
  return theme == Theme::ShallowBlue ? "#6fc6d8" : "#e58a61";
}

std::string normalize_accent(std::string_view value) {
  std::string text = trim(value);
  if (text.empty())
    return {};
  if (text.front() == '#')
    text.erase(text.begin());
  if (std::any_of(text.begin(), text.end(), [](char ch) { return !is_hex(ch); }))
    return {};
  if (text.size() == 3) {
    text = {text[0], text[0], text[1], text[1], text[2], text[2]};
  }
  if (text.size() != 6)
    return {};
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return "#" + text;
}

bool valid_accent(std::string_view value) {
  const std::string text = trim(value);
  return text.empty() || !normalize_accent(text).empty();
}

std::string effective_accent(const Settings& settings) {
  const std::string custom = normalize_accent(settings.accent);
  return custom.empty() ? default_accent(settings.theme) : custom;
}

bool load_settings(const std::filesystem::path& path, Settings* settings,
                   std::string* error) {
  if (settings == nullptr) {
    if (error != nullptr)
      *error = "no settings destination";
    return false;
  }
  Settings loaded = default_settings();
  std::error_code exists_error;
  if (!std::filesystem::exists(path, exists_error)) {
    if (exists_error) {
      if (error != nullptr)
        *error = "cannot inspect " + path.string() + ": " + exists_error.message();
      return false;
    }
    *settings = std::move(loaded);
    return true;
  }

  std::ifstream input(path);
  if (!input) {
    if (error != nullptr)
      *error = "cannot read " + path.string();
    return false;
  }

  bool custom_accent_seen = false;
  std::string line;
  int line_number = 0;
  while (std::getline(input, line)) {
    ++line_number;
    const std::string text = trim(line);
    if (text.empty() || text.front() == '#' || text.front() == ';')
      continue;
    const std::size_t equals = text.find('=');
    if (equals == std::string::npos) {
      if (error != nullptr)
        *error = "line " + std::to_string(line_number) + " has no '='";
      return false;
    }
    const std::string key = trim(std::string_view(text).substr(0, equals));
    const std::string raw_value = trim(std::string_view(text).substr(equals + 1));
    std::string value;
    if (!unquoted(raw_value, &value)) {
      if (error != nullptr)
        *error = "line " + std::to_string(line_number) + " has an unreadable value";
      return false;
    }

    if (key == "theme") {
      const std::optional<Theme> theme = parse_theme(value);
      if (!theme) {
        if (error != nullptr)
          *error = "line " + std::to_string(line_number) + " has an unknown theme";
        return false;
      }
      loaded.theme = *theme;
    } else if (key == "accent") {
      custom_accent_seen = true;
      if (!valid_accent(value)) {
        if (error != nullptr)
          *error = "line " + std::to_string(line_number) + " has an invalid accent";
        return false;
      }
      loaded.accent = normalize_accent(value);
    } else if (key == "offline_name") {
      loaded.offline_name = trim(value);
    } else if (key == "microsoft_client_id") {
      loaded.microsoft_client_id = trim(value);
    } else if (key == "client_executable") {
      loaded.client_executable = value;
    } else if (key == "cache_path") {
      loaded.cache_path = value;
    }
  }
  if (!input.eof()) {
    if (error != nullptr)
      *error = "cannot finish reading " + path.string();
    return false;
  }

  if (loaded.offline_name.empty())
    loaded.offline_name = default_settings().offline_name;
  if (loaded.client_executable.empty())
    loaded.client_executable = default_settings().client_executable;
  if (loaded.cache_path.empty())
    loaded.cache_path = default_settings().cache_path;
  if (!custom_accent_seen)
    loaded.accent.clear();

  *settings = std::move(loaded);
  return true;
}

bool save_settings(const std::filesystem::path& path, const Settings& settings,
                   std::string* error) {
  std::error_code directory_error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), directory_error);
    if (directory_error) {
      if (error != nullptr)
        *error = "cannot create " + path.parent_path().string() + ": " +
                 directory_error.message();
      return false;
    }
  }

  std::ostringstream out;
  out << "# +MC launcher preferences.\n";
  out << "theme = " << quote_value(theme_name(settings.theme)) << "\n";
  if (!settings.accent.empty())
    out << "accent = " << quote_value(normalize_accent(settings.accent)) << "\n";
  out << "offline_name = " << quote_value(settings.offline_name) << "\n";
  if (!settings.microsoft_client_id.empty())
    out << "microsoft_client_id = " << quote_value(settings.microsoft_client_id) << "\n";
  out << "client_executable = " << quote_value(settings.client_executable) << "\n";
  out << "cache_path = " << quote_value(settings.cache_path) << "\n";

  const std::filesystem::path temporary = path.string() + ".tmp";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file) {
      if (error != nullptr)
        *error = "cannot write " + temporary.string();
      return false;
    }
    file << out.str();
    if (!file) {
      if (error != nullptr)
        *error = "cannot finish writing " + temporary.string();
      return false;
    }
  }

  std::error_code rename_error;
  std::filesystem::rename(temporary, path, rename_error);
  if (rename_error) {
    // Windows does not replace an existing file with rename. Retry after
    // removing it; the temporary file is still complete if the removal fails.
    std::error_code remove_error;
    std::filesystem::remove(path, remove_error);
    if (remove_error) {
      std::error_code ignored;
      std::filesystem::remove(temporary, ignored);
      if (error != nullptr)
        *error = "cannot replace " + path.string() + ": " + remove_error.message();
      return false;
    }
    rename_error.clear();
    std::filesystem::rename(temporary, path, rename_error);
  }
  if (rename_error) {
    if (error != nullptr)
      *error = "cannot replace " + path.string() + ": " + rename_error.message();
    return false;
  }
  return true;
}

} // namespace mc::launcher
