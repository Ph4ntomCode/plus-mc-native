// SPDX-License-Identifier: GPL-3.0-or-later
//
// Test fixture used as a fake compiler/CMake/Cargo executable by
// mod_build_cli_test.py. It can emit arbitrary bytes on stdout/stderr (D7),
// exit with a chosen status, and create a small process tree that hangs until
// the build runner cancels it (D9).

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

int hex_digit(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

std::string decode_hex(const char* text) {
  std::string out;
  if (text == nullptr)
    return out;
  const std::size_t length = std::strlen(text);
  for (std::size_t i = 0; i + 1 < length; i += 2) {
    const int high = hex_digit(text[i]);
    const int low = hex_digit(text[i + 1]);
    if (high < 0 || low < 0)
      break;
    out.push_back(static_cast<char>((high << 4) | low));
  }
  return out;
}

long env_long(const char* name, long fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0')
    return fallback;
  char* end = nullptr;
  const long parsed = std::strtol(value, &end, 10);
  return end != value && *end == '\0' ? parsed : fallback;
}

void write_text(const char* env_name, const std::string& text, bool append) {
  const char* path = std::getenv(env_name);
  if (path == nullptr || *path == '\0')
    return;
  std::ofstream out(path, append ? (std::ios::binary | std::ios::app)
                                 : (std::ios::binary | std::ios::trunc));
  out << text;
}

long current_pid() {
#if defined(_WIN32)
  return static_cast<long>(GetCurrentProcessId());
#else
  return static_cast<long>(::getpid());
#endif
}

void sleep_forever() {
  for (;;)
    std::this_thread::sleep_for(std::chrono::hours(1));
}

void emit_bytes(const char* env_name, FILE* stream) {
  const std::string bytes = decode_hex(std::getenv(env_name));
  if (bytes.empty())
    return;
  long repeat = env_long("PLUSMC_FAKE_TOOL_REPEAT", 1);
  if (repeat < 1)
    repeat = 1;
  if (repeat > 100000)
    repeat = 100000;
  for (long i = 0; i < repeat; ++i)
    std::fwrite(bytes.data(), 1, bytes.size(), stream);
  std::fflush(stream);
}

void spawn_child(const char* executable, int level) {
#if defined(_WIN32)
  std::string level_text = std::to_string(level);
  const char* arguments[] = {executable, "--child", level_text.c_str(), nullptr};
  _spawnv(_P_NOWAIT, executable, arguments);
#else
  const pid_t pid = ::fork();
  if (pid == 0) {
    std::string level_text = std::to_string(level);
    ::execl(executable, executable, "--child", level_text.c_str(),
            static_cast<char*>(nullptr));
    ::_exit(127);
  }
#endif
}

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
  // Emit exact hex-decoded bytes instead of CRT text-mode CRLF translation.
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#endif
  const bool child = argc > 1 && std::strcmp(argv[1], "--child") == 0;
  const int level = child && argc > 2 ? std::atoi(argv[2]) : 0;
  const long chain_depth = env_long("PLUSMC_FAKE_TOOL_CHAIN_DEPTH", 0);
  if (child) {
    write_text("PLUSMC_FAKE_TOOL_DESCENDANT_PID_FILE",
               std::to_string(current_pid()) + "\n", true);
    if (level < chain_depth)
      spawn_child(argv[0], level + 1);
    sleep_forever();
    return 0;
  }

  write_text("PLUSMC_FAKE_TOOL_PID_FILE", std::to_string(current_pid()) + "\n", false);
  emit_bytes("PLUSMC_FAKE_TOOL_STDOUT_HEX", stdout);
  emit_bytes("PLUSMC_FAKE_TOOL_STDERR_HEX", stderr);
  if (chain_depth > 0) {
    spawn_child(argv[0], 1);
    if (env_long("PLUSMC_FAKE_TOOL_ORPHAN", 0) > 0) {
      // Let the descendant record its pid before the direct process exits, so
      // the regression can check that the job tree killed it too.
      const char* pid_path = std::getenv("PLUSMC_FAKE_TOOL_DESCENDANT_PID_FILE");
      if (pid_path != nullptr && *pid_path != '\0') {
        for (int attempt = 0; attempt < 200; ++attempt) {
          std::ifstream in(pid_path);
          std::string pid;
          if (in && std::getline(in, pid) && !pid.empty())
            break;
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }
      // Exit while the descendant still holds the inherited output pipe, like
      // a compiler daemon whose parent exits without closing its handles.
      return 0;
    }
    sleep_forever();
  }
  return static_cast<int>(env_long("PLUSMC_FAKE_TOOL_EXIT", 1));
}
