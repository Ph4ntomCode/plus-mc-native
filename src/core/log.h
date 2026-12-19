// SPDX-License-Identifier: GPL-3.0-or-later
//
// Minimal thread-safe logger for the +MC engine. Messages go to stderr so
// stdout stays free for machine-readable output (e.g. "listening on ...").
#pragma once

#include <cstdio>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace mc::log {

enum class Level { Trace = 0, Debug, Info, Warn, Error };

inline Level& current_level() {
  static Level level = Level::Info;
  return level;
}

inline void set_level(Level level) {
  current_level() = level;
}

inline bool enabled(Level level) {
  return level >= current_level();
}

// Player-supplied text on its way to the log. Chat is capped at 256 bytes but
// may still contain newlines and other control characters, and one newline
// turns a single `<name> message` line into several — which is how a plain
// player forges `[info ] ...` entries in an operator's log. Only the log is
// flattened; the in-game broadcast keeps the bytes the player sent. C0/DEL
// only, so UTF-8 text passes through untouched.
inline std::string printable(std::string_view text) {
  std::string out(text);
  for (char& ch : out) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c < 0x20 || c == 0x7F)
      ch = '?';
  }
  return out;
}

inline void emit(Level level, std::string message) {
  static std::mutex g_mutex;
  std::lock_guard<std::mutex> lock(g_mutex);
  const char* tag = "debug";
  switch (level) {
  case Level::Trace:
    tag = "trace";
    break;
  case Level::Debug:
    tag = "debug";
    break;
  case Level::Info:
    tag = "info ";
    break;
  case Level::Warn:
    tag = "warn ";
    break;
  case Level::Error:
    tag = "error";
    break;
  }
  std::fprintf(stderr, "[%s] %s\n", tag, message.c_str());
}

namespace detail {
template <typename... Args> inline void compose(Level level, Args&&... args) {
  if (!enabled(level))
    return;
  std::ostringstream os;
  (os << ... << args);
  emit(level, os.str());
}
} // namespace detail

template <typename... Args> void trace(Args&&... args) {
  detail::compose(Level::Trace, std::forward<Args>(args)...);
}
template <typename... Args> void debug(Args&&... args) {
  detail::compose(Level::Debug, std::forward<Args>(args)...);
}
template <typename... Args> void info(Args&&... args) {
  detail::compose(Level::Info, std::forward<Args>(args)...);
}
template <typename... Args> void warn(Args&&... args) {
  detail::compose(Level::Warn, std::forward<Args>(args)...);
}
template <typename... Args> void error(Args&&... args) {
  detail::compose(Level::Error, std::forward<Args>(args)...);
}

} // namespace mc::log
