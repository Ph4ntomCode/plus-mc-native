// SPDX-License-Identifier: GPL-3.0-or-later
#include "modapi/mod_build.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

#include "modapi/abi_sync.h"
#include "modapi/mod_package.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace mc::modapi {

namespace {
volatile std::sig_atomic_t g_build_cancel_requested = 0;
} // namespace

void request_build_cancel() {
  g_build_cancel_requested = 1;
}

bool build_cancel_requested() {
  return g_build_cancel_requested != 0;
}

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxManifestBytes = 256 * 1024;
constexpr std::size_t kMaxScanEntries = 100000;
constexpr std::size_t kMaxCommandOutput = 128 * 1024;
constexpr std::size_t kProcessOutputTail = 8000;

std::string trim(const std::string& value) {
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

std::string lower(std::string value) {
  for (char& c : value)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

std::string upper_ident(std::string value) {
  for (char& c : value) {
    if (c == '-' || c == '.')
      c = '_';
    else
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return value;
}

std::string tail_of(const std::string& text, std::size_t limit) {
  if (text.size() <= limit)
    return text;
  return "...(" + std::to_string(text.size() - limit) + " bytes truncated)...\n" +
         text.substr(text.size() - limit);
}

std::string json_path(const fs::path& path) {
  return path.generic_string();
}

bool read_small_file(const fs::path& path, std::size_t limit, std::string* out,
                     std::string* error) {
  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  if (ec) {
    *error = "cannot read " + path.string() + ": " + ec.message();
    return false;
  }
  if (size > limit) {
    *error = path.string() + " is larger than " + std::to_string(limit) + " bytes";
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *error = "cannot read " + path.string();
    return false;
  }
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

std::string find_in_path(const std::string& name) {
  if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
    return name;
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr)
    return {};
#if defined(_WIN32)
  const char separator = ';';
  const std::array<const char*, 2> suffixes = {".exe", ".cmd"};
#else
  const char separator = ':';
  const std::array<const char*, 2> suffixes = {"", nullptr};
#endif
  std::string path(path_env);
  std::size_t start = 0;
  while (start <= path.size()) {
    const std::size_t end = path.find(separator, start);
    std::string directory =
        end == std::string::npos ? path.substr(start) : path.substr(start, end - start);
    if (directory.empty())
      directory = ".";
    for (const char* suffix : suffixes) {
      if (suffix == nullptr)
        continue;
      const fs::path candidate = fs::path(directory) / (name + suffix);
      std::error_code ec;
      if (fs::is_regular_file(candidate, ec)) {
#if defined(_WIN32)
        return candidate.string();
#else
        if (::access(candidate.c_str(), X_OK) == 0)
          return candidate.string();
#endif
      }
    }
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
  return {};
}

std::string resolve_program(const fs::path& explicit_path, const char* env_name,
                            const std::string& fallback) {
  if (!explicit_path.empty())
    return explicit_path.string();
  if (env_name != nullptr) {
    if (const char* configured = std::getenv(env_name))
      if (configured[0] != '\0')
        return configured;
  }
  const std::string found = find_in_path(fallback);
  return found.empty() ? fallback : found;
}

struct ProcessResult {
  bool started = false;
  bool timed_out = false;
  bool cancelled = false;
  int exit_code = -1;
  std::string output;
};

void append_command_output(std::string* output, const char* data, std::size_t size) {
  if (output->size() >= kMaxCommandOutput)
    return;
  const std::size_t room = kMaxCommandOutput - output->size();
  output->append(data, std::min(size, room));
}

#if defined(_WIN32)
std::wstring widen(const std::string& text) {
  if (text.empty())
    return {};
  const int bytes = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0);
  if (bytes <= 0)
    return {};
  std::wstring wide(static_cast<std::size_t>(bytes), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), bytes);
  return wide;
}

std::string narrow(const std::wstring& text) {
  if (text.empty())
    return {};
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0, nullptr, nullptr);
  if (bytes <= 0)
    return {};
  std::string out(static_cast<std::size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), bytes,
                      nullptr, nullptr);
  return out;
}

std::wstring quote_windows(const std::wstring& argument) {
  if (argument.empty())
    return L"\"\"";
  if (argument.find_first_of(L" \t\n\v\"") == std::wstring::npos)
    return argument;
  std::wstring out = L"\"";
  std::size_t backslashes = 0;
  for (const wchar_t c : argument) {
    if (c == L'\\') {
      ++backslashes;
    } else if (c == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      if (backslashes)
        out.append(backslashes, L'\\');
      backslashes = 0;
      out.push_back(c);
    }
  }
  if (backslashes)
    out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}

bool run_process(const std::vector<std::string>& argv, const fs::path& cwd,
                 const std::map<std::string, std::string>& environment, ProcessResult* result,
                 std::string* error, int timeout_ms = 0) {
  *result = ProcessResult{};
  if (argv.empty()) {
    *error = "empty command";
    return false;
  }
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
  HANDLE read_handle = nullptr;
  HANDLE write_handle = nullptr;
  if (!CreatePipe(&read_handle, &write_handle, &attributes, 0)) {
    *error = "cannot create process output pipe";
    return false;
  }
  SetHandleInformation(read_handle, HANDLE_FLAG_INHERIT, 0);
  HANDLE null_input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (null_input == INVALID_HANDLE_VALUE)
    null_input = nullptr;
  // Put the child in a job object so timeout/cancellation and a main process
  // exit also terminate descendants that would otherwise keep the pipe open.
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job == nullptr) {
    CloseHandle(write_handle);
    CloseHandle(read_handle);
    if (null_input != nullptr)
      CloseHandle(null_input);
    *error = "cannot create Windows Job Object for build process";
    return false;
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                               sizeof(limits))) {
    const DWORD code = GetLastError();
    CloseHandle(job);
    CloseHandle(write_handle);
    CloseHandle(read_handle);
    if (null_input != nullptr)
      CloseHandle(null_input);
    *error = "cannot configure Windows Job Object for build process (Windows error " +
             std::to_string(static_cast<unsigned long>(code)) + ")";
    return false;
  }
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdOutput = write_handle;
  startup.StartupInfo.hStdError = write_handle;
  startup.StartupInfo.hStdInput = null_input != nullptr ? null_input : GetStdHandle(STD_INPUT_HANDLE);
  std::vector<BYTE> attribute_storage;
  bool attribute_list_ready = false;
  // The attribute list keeps a pointer to this handle array, and
  // CreateProcessW validates its entries when the process is created, so it
  // must stay alive outside the initialization block.
  HANDLE inherited[2] = {write_handle, null_input};
  const DWORD inherited_count = null_input != nullptr ? 2u : 1u;
  SIZE_T attribute_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
  if (attribute_size != 0) {
    attribute_storage.resize(attribute_size);
    startup.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &attribute_size)) {
      if (UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                    PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                    inherited_count * sizeof(HANDLE), nullptr, nullptr)) {
        attribute_list_ready = true;
      } else {
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        startup.lpAttributeList = nullptr;
      }
    } else {
      startup.lpAttributeList = nullptr;
    }
  }
  if (!attribute_list_ready)
    startup.StartupInfo.cb = sizeof(STARTUPINFOW);
  std::wstring command_line;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    if (i)
      command_line.push_back(L' ');
    command_line += quote_windows(widen(argv[i]));
  }
  std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
  mutable_command.push_back(L'\0');
  const std::wstring wide_cwd = widen(cwd.string());
  struct SavedEnvironment {
    std::string name;
    std::optional<std::string> value;
  };
  std::vector<SavedEnvironment> saved;
  for (const auto& [name, value] : environment) {
    const std::wstring wide_name = widen(name);
    DWORD needed = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
    if (needed > 0) {
      std::wstring existing(needed, L'\0');
      const DWORD written =
          GetEnvironmentVariableW(wide_name.c_str(), existing.data(), needed);
      existing.resize(written);
      saved.push_back({name, narrow(existing)});
    } else {
      saved.push_back({name, std::nullopt});
    }
    SetEnvironmentVariableW(wide_name.c_str(), widen(value).c_str());
  }
  PROCESS_INFORMATION process{};
  DWORD creation_flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;
  if (attribute_list_ready)
    creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
  const BOOL created = CreateProcessW(
      nullptr, mutable_command.data(), nullptr, nullptr, TRUE, creation_flags, nullptr,
      wide_cwd.empty() ? nullptr : wide_cwd.c_str(),
      attribute_list_ready ? &startup.StartupInfo : reinterpret_cast<LPSTARTUPINFOW>(&startup),
      &process);
  if (attribute_list_ready && startup.lpAttributeList != nullptr)
    DeleteProcThreadAttributeList(startup.lpAttributeList);
  for (const SavedEnvironment& item : saved) {
    const std::wstring wide_name = widen(item.name);
    if (item.value)
      SetEnvironmentVariableW(wide_name.c_str(), widen(*item.value).c_str());
    else
      SetEnvironmentVariableW(wide_name.c_str(), nullptr);
  }
  CloseHandle(write_handle);
  if (null_input != nullptr)
    CloseHandle(null_input);
  if (!created) {
    CloseHandle(read_handle);
    CloseHandle(job);
    *error = "cannot start " + argv[0] + " (Windows error " +
             std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
    return false;
  }
  // Fail closed if the suspended process cannot join the job or resume: a
  // command running outside the job could leak descendants on timeout/cancel.
  if (!AssignProcessToJobObject(job, process.hProcess)) {
    const DWORD code = GetLastError();
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 1000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(read_handle);
    CloseHandle(job);
    *error = "cannot assign build process to Windows Job Object (Windows error " +
             std::to_string(static_cast<unsigned long>(code)) + ")";
    return false;
  }
  if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
    const DWORD code = GetLastError();
    TerminateJobObject(job, 1);
    WaitForSingleObject(process.hProcess, 1000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(read_handle);
    CloseHandle(job);
    *error = "cannot resume build process (Windows error " +
             std::to_string(static_cast<unsigned long>(code)) + ")";
    return false;
  }
  result->started = true;
  std::string output;
  char buffer[4096];
  const auto start = std::chrono::steady_clock::now();
  bool exited = false;
  bool terminated = false;
  auto terminate_tree = [&]() {
    terminated = true;
    TerminateJobObject(job, 1);
  };
  const auto drain_available = [&]() {
    for (;;) {
      DWORD available = 0;
      if (!PeekNamedPipe(read_handle, nullptr, 0, nullptr, &available, nullptr) || available == 0)
        return;
      DWORD read = 0;
      const DWORD want = std::min<DWORD>(available, sizeof(buffer));
      if (!ReadFile(read_handle, buffer, want, &read, nullptr) || read == 0)
        return;
      append_command_output(&output, buffer, read);
    }
  };
  for (;;) {
    drain_available();
    if (!exited && WaitForSingleObject(process.hProcess, 20) == WAIT_OBJECT_0) {
      exited = true;
      // CTRL_BREAK can terminate the direct child at the same moment the host
      // records cancellation; keep the cancellation classification.
      if (g_build_cancel_requested != 0)
        result->cancelled = true;
      // A descendant inside the job may flush output just after the direct
      // child exits. Drain for a short quiet window, then terminate the whole
      // job so no descendant survives and drain once more.
      const auto drain_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
      while (std::chrono::steady_clock::now() < drain_until) {
        drain_available();
        Sleep(5);
      }
      drain_available();
      if (!terminated)
        terminate_tree();
      drain_available();
      break;
    }
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
            .count();
    if (!terminated && timeout_ms > 0 && elapsed >= timeout_ms) {
      result->timed_out = true;
      terminate_tree();
    }
    if (!terminated && g_build_cancel_requested != 0) {
      result->cancelled = true;
      terminate_tree();
    }
    if (terminated) {
      if (WaitForSingleObject(process.hProcess, 5000) == WAIT_OBJECT_0) {
        exited = true;
        drain_available();
        drain_available();
        break;
      }
    }
  }
  if (!exited)
    WaitForSingleObject(process.hProcess, 5000);
  CloseHandle(job); // KILL_ON_JOB_CLOSE terminates any surviving descendants.
  CloseHandle(read_handle);
  DWORD exit_code = 1;
  GetExitCodeProcess(process.hProcess, &exit_code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  result->output = std::move(output);
  result->exit_code = static_cast<int>(exit_code);
  if (result->timed_out) {
    *error = "command timed out after " + std::to_string(timeout_ms) + " ms:\n" +
             tail_of(result->output, kProcessOutputTail);
    return false;
  }
  if (result->cancelled) {
    *error = "command cancelled:\n" + tail_of(result->output, kProcessOutputTail);
    return false;
  }
  return true;
}
#else
std::string shell_quote(const std::string& value) {
  std::string out = "'";
  for (const char c : value) {
    if (c == '\'')
      out += "'\\''";
    else
      out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

bool run_process(const std::vector<std::string>& argv, const fs::path& cwd,
                 const std::map<std::string, std::string>& environment, ProcessResult* result,
                 std::string* error, int timeout_ms = 0) {
  *result = ProcessResult{};
  if (argv.empty()) {
    *error = "empty command";
    return false;
  }
  int pipes[2];
  if (::pipe(pipes) != 0) {
    *error = "cannot create process pipe: " + std::string(std::strerror(errno));
    return false;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipes[0]);
    ::close(pipes[1]);
    *error = "cannot fork: " + std::string(std::strerror(errno));
    return false;
  }
  if (pid == 0) {
    ::setpgid(0, 0);
    ::close(pipes[0]);
    if (::dup2(pipes[1], STDOUT_FILENO) < 0 || ::dup2(pipes[1], STDERR_FILENO) < 0)
      ::_exit(127);
    if (pipes[1] != STDOUT_FILENO && pipes[1] != STDERR_FILENO)
      ::close(pipes[1]);
    if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
      const char* message = "cannot change directory to project\n";
      (void)!::write(STDERR_FILENO, message, std::strlen(message));
      ::_exit(126);
    }
    for (const auto& [name, value] : environment)
      ::setenv(name.c_str(), value.c_str(), 1);
    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const std::string& argument : argv)
      args.push_back(const_cast<char*>(argument.c_str()));
    args.push_back(nullptr);
    ::execvp(args[0], args.data());
    const std::string message = "cannot execute " + argv[0] + ": " + std::strerror(errno) + "\n";
    (void)!::write(STDERR_FILENO, message.data(), message.size());
    ::_exit(127);
  }
  // Ensure the group exists even if the child has not reached setpgid yet.
  ::setpgid(pid, pid);
  ::close(pipes[1]);
  const int flags = ::fcntl(pipes[0], F_GETFL, 0);
  if (flags >= 0)
    ::fcntl(pipes[0], F_SETFL, flags | O_NONBLOCK);
  result->started = true;
  std::string output;
  char buffer[4096];
  bool child_done = false;
  bool eof = false;
  bool terminated = false;
  bool use_kill = false;
  int status = 0;
  const auto start = std::chrono::steady_clock::now();
  auto deadline = start;
  if (timeout_ms > 0)
    deadline = start + std::chrono::milliseconds(timeout_ms);
  auto terminate_at = start;
  const auto kill_group = [&](int signal) {
    if (pid > 0)
      ::kill(-pid, signal);
  };
  const auto drain_available = [&]() {
    for (;;) {
      const ssize_t count = ::read(pipes[0], buffer, sizeof(buffer));
      if (count > 0) {
        append_command_output(&output, buffer, static_cast<std::size_t>(count));
        continue;
      }
      if (count < 0 && errno == EINTR)
        continue;
      if (count == 0)
        eof = true;
      break;
    }
  };
  auto now = start;
  while (!(child_done && (eof || now - terminate_at > std::chrono::milliseconds(100)))) {
    now = std::chrono::steady_clock::now();
    if (!child_done) {
      pid_t waited = ::waitpid(pid, &status, WNOHANG);
      if (waited == pid) {
        child_done = true;
        terminate_at = now;
      } else if (waited < 0 && errno != EINTR) {
        child_done = true;
        terminate_at = now;
      }
    }
    if (!terminated && timeout_ms > 0 && now >= deadline) {
      result->timed_out = true;
      terminated = true;
      terminate_at = now;
      kill_group(SIGTERM);
    }
    if (!terminated && g_build_cancel_requested != 0) {
      result->cancelled = true;
      terminated = true;
      terminate_at = now;
      kill_group(SIGTERM);
    }
    if (terminated && !use_kill && now - terminate_at >= std::chrono::milliseconds(200)) {
      use_kill = true;
      kill_group(SIGKILL);
    }
    pollfd descriptor{pipes[0], static_cast<short>(POLLIN | POLLHUP), 0};
    const int ready = ::poll(&descriptor, 1, 20);
    if (ready > 0)
      drain_available();
    if (eof && child_done)
      break;
    if (child_done && !eof && now - terminate_at > std::chrono::milliseconds(100)) {
      // A descendant inherited stdout/stderr and kept the pipe open after the
      // direct child exited. Terminate the whole process group and drain.
      kill_group(SIGKILL);
      drain_available();
      break;
    }
    if (terminated && child_done)
      break;
  }
  ::close(pipes[0]);
  if (!child_done) {
    kill_group(SIGKILL);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    child_done = true;
  }
  // No descendant may outlive the command; clean up anything still in the
  // process group (including processes that closed stdout).
  kill_group(SIGKILL);
  if (WIFEXITED(status))
    result->exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status))
    result->exit_code = 128 + WTERMSIG(status);
  else
    result->exit_code = -1;
  result->output = std::move(output);
  if (result->timed_out) {
    *error = "command timed out after " + std::to_string(timeout_ms) + " ms:\n" +
             tail_of(result->output, kProcessOutputTail);
    return false;
  }
  if (result->cancelled) {
    *error = "command cancelled:\n" + tail_of(result->output, kProcessOutputTail);
    return false;
  }
  return true;
}
#endif

struct TargetInfo {
  std::string name;
  std::string os;
  std::string arch;
  std::string rust_triple;
  std::string zig_triple;
  std::string suffix;
};

bool target_info(const std::string& name, TargetInfo* out) {
  static const std::vector<TargetInfo> kTargets = {
      {"macos-x86_64", "macos", "x86_64", "x86_64-apple-darwin", "x86_64-macos", ".dylib"},
      {"macos-aarch64", "macos", "aarch64", "aarch64-apple-darwin", "aarch64-macos", ".dylib"},
      {"linux-x86_64", "linux", "x86_64", "x86_64-unknown-linux-gnu", "x86_64-linux-gnu", ".so"},
      {"linux-aarch64", "linux", "aarch64", "aarch64-unknown-linux-gnu", "aarch64-linux-gnu",
       ".so"},
      {"windows-x86_64", "windows", "x86_64", "x86_64-pc-windows-gnu", "x86_64-windows-gnu",
       ".dll"},
      {"windows-aarch64", "windows", "aarch64", "aarch64-pc-windows-gnullvm",
       "aarch64-windows-gnu", ".dll"},
  };
  for (const TargetInfo& candidate : kTargets) {
    if (candidate.name == name) {
      *out = candidate;
      return true;
    }
  }
  return false;
}

std::string host_arch_name() {
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
  return "aarch64";
#else
  return "x86_64";
#endif
}

std::string host_os_name() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "linux";
#endif
}

// ---- manifests -------------------------------------------------------------

struct Manifest {
  fs::path path;
  std::string kind; // "client" or "server"
  std::string name;
  std::string version;
  std::string api;
  std::string entry;
  std::string library;
};

std::string strip_toml_comment(const std::string& line) {
  bool quoted = false;
  char quote = 0;
  for (std::size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (quoted) {
      if (c == '\\' && quote == '"' && i + 1 < line.size())
        ++i;
      else if (c == quote)
        quoted = false;
      continue;
    }
    if (c == '"' || c == '\'') {
      quoted = true;
      quote = c;
      continue;
    }
    if (c == '#')
      return line.substr(0, i);
  }
  return line;
}

bool parse_quoted_value(const std::string& raw, std::string* out, std::string* error) {
  std::string value = trim(raw);
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
    std::string decoded;
    for (std::size_t i = 1; i + 1 < value.size(); ++i) {
      const char c = value[i];
      if (c == '\\') {
        if (i + 2 >= value.size()) {
          *error = "unterminated escape in manifest string";
          return false;
        }
        const char next = value[++i];
        switch (next) {
        case 'n': decoded.push_back('\n'); break;
        case 't': decoded.push_back('\t'); break;
        case 'r': decoded.push_back('\r'); break;
        case '\\': decoded.push_back('\\'); break;
        case '"': decoded.push_back('"'); break;
        default:
          *error = std::string("unsupported escape \\") + next + " in manifest string";
          return false;
        }
      } else if (c == '"') {
        *error = "unescaped quote in manifest string";
        return false;
      } else {
        decoded.push_back(c);
      }
    }
    *out = decoded;
    return true;
  }
  if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') {
    if (value.find('\'', 1) != value.size() - 1) {
      *error = "unescaped single quote in manifest string";
      return false;
    }
    *out = value.substr(1, value.size() - 2);
    return true;
  }
  if (value.empty()) {
    *error = "empty manifest value";
    return false;
  }
  for (const char c : value) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      *error = "unquoted manifest value contains whitespace";
      return false;
    }
  }
  *out = value;
  return true;
}

bool valid_identifier(const std::string& value) {
  if (value.empty() || value.size() > 64)
    return false;
  if (!std::isalnum(static_cast<unsigned char>(value[0])))
    return false;
  for (const char c : value)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '-')
      return false;
  return value.find("..") == std::string::npos;
}

bool valid_library_stem(const std::string& value) {
  if (value.empty() || value.size() > 64)
    return false;
  if (!std::isalnum(static_cast<unsigned char>(value[0])))
    return false;
  for (const char c : value)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-')
      return false;
  return true;
}

bool parse_mod_manifest(const fs::path& project, Manifest* manifest, std::string* error) {
  const fs::path client = project / "+mc-client.toml";
  const fs::path plugin = project / "+mc-plugin.toml";
  std::error_code ec;
  const bool has_client = fs::is_regular_file(client, ec);
  const bool has_plugin = fs::is_regular_file(plugin, ec);
  if (has_client && has_plugin) {
    *error = "ambiguous mod manifest: project has both +mc-client.toml and +mc-plugin.toml";
    return false;
  }
  fs::path path;
  if (has_client)
    path = client;
  else if (has_plugin)
    path = plugin;
  else {
    *error = "no mod project manifest in " + project.string() +
             ": expected +mc-client.toml or +mc-plugin.toml";
    return false;
  }
  std::string text;
  if (!read_small_file(path, kMaxManifestBytes, &text, error))
    return false;
  std::map<std::string, std::string> values;
  std::istringstream stream(text);
  std::string raw;
  int line_number = 0;
  while (std::getline(stream, raw)) {
    ++line_number;
    if (!raw.empty() && raw.back() == '\r')
      raw.pop_back();
    const std::string line = trim(strip_toml_comment(raw));
    if (line.empty())
      continue;
    if (line.front() == '[') {
      *error = path.string() + ":" + std::to_string(line_number) +
               ": tables are not supported in a mod manifest";
      return false;
    }
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos) {
      *error = path.string() + ":" + std::to_string(line_number) + ": expected key = value";
      return false;
    }
    const std::string key = trim(line.substr(0, equals));
    if (key.empty() ||
        !std::all_of(key.begin(), key.end(), [](unsigned char c) {
          return std::isalnum(c) || c == '_' || c == '-';
        })) {
      *error = path.string() + ":" + std::to_string(line_number) + ": invalid manifest key";
      return false;
    }
    if (values.contains(key)) {
      *error = path.string() + ":" + std::to_string(line_number) + ": duplicate key '" + key + "'";
      return false;
    }
    std::string parsed;
    if (!parse_quoted_value(line.substr(equals + 1), &parsed, error)) {
      *error = path.string() + ":" + std::to_string(line_number) + ": " + *error;
      return false;
    }
    values.emplace(key, parsed);
  }
  const bool is_client = has_client;
  manifest->path = path;
  manifest->kind = is_client ? "client" : "server";
  auto require = [&](const char* key, std::string* field) -> bool {
    const auto it = values.find(key);
    if (it == values.end() || it->second.empty()) {
      *error = path.string() + ": missing required key '" + key + "'";
      return false;
    }
    *field = it->second;
    return true;
  };
  if (!require("name", &manifest->name) || !require("version", &manifest->version) ||
      !require("api", &manifest->api) || !require("entry", &manifest->entry) ||
      !require("library", &manifest->library))
    return false;
  if (manifest->api != "1") {
    *error = path.string() + ": api " + manifest->api + " is not supported (expected api = 1)";
    return false;
  }
  if (!valid_identifier(manifest->name)) {
    *error = path.string() + ": invalid mod name '" + manifest->name +
             "' (use 1..64 letters, digits, '.', '_' or '-')";
    return false;
  }
  if (!valid_library_stem(manifest->library)) {
    *error = path.string() + ": invalid library name '" + manifest->library +
             "' (use 1..64 letters, digits, '_' or '-' without an extension)";
    return false;
  }
  if (manifest->version.size() > 64 ||
      std::any_of(manifest->version.begin(), manifest->version.end(),
                  [](unsigned char c) { return c < 0x20 || c == 0x7f; })) {
    *error = path.string() + ": invalid mod version";
    return false;
  }
  if (is_client) {
    const auto kind = values.find("kind");
    if (kind == values.end() || kind->second.empty()) {
      *error = path.string() + ": missing required key 'kind' (must be \"client\")";
      return false;
    }
    if (kind->second != "client") {
      *error = path.string() + ": kind must be \"client\" for +mc-client.toml, got \"" +
               kind->second + "\"";
      return false;
    }
    if (manifest->entry != "pmc_client_mod_entry") {
      *error = path.string() + ": client entry must be \"pmc_client_mod_entry\", got \"" +
               manifest->entry + "\"";
      return false;
    }
  } else {
    const auto kind = values.find("kind");
    if (kind != values.end() && kind->second != "server") {
      *error = path.string() + ": kind must be \"server\" for +mc-plugin.toml, got \"" +
               kind->second + "\"";
      return false;
    }
    if (manifest->entry != "pmc_plugin_entry") {
      *error = path.string() + ": server entry must be \"pmc_plugin_entry\", got \"" +
               manifest->entry + "\"";
      return false;
    }
  }
  return true;
}

struct ProjectInfo {
  fs::path root;
  std::string language; // "rust" or "cpp"
  Manifest manifest;
  std::string crate_name;
};

bool has_language_source(const std::string& extension, bool rust_language) {
  static const std::set<std::string> cpp_extensions = {
      ".c", ".cc", ".cp", ".cpp", ".cxx", ".c++", ".h", ".hh", ".hpp",
      ".hxx", ".h++", ".inl", ".m", ".mm"};
  static const std::set<std::string> rust_extensions = {".rs"};
  return rust_language ? rust_extensions.contains(extension) : cpp_extensions.contains(extension);
}

bool parse_cargo_toml(const fs::path& root, std::string* crate_name, std::string* error) {
  std::string text;
  if (!read_small_file(root / "Cargo.toml", kMaxManifestBytes, &text, error))
    return false;
  std::string section;
  std::string package_name;
  std::string lib_name;
  std::string crate_types;
  std::istringstream stream(text);
  std::string raw;
  while (std::getline(stream, raw)) {
    if (!raw.empty() && raw.back() == '\r')
      raw.pop_back();
    const std::string line = trim(strip_toml_comment(raw));
    if (line.empty())
      continue;
    if (line.front() == '[' && line.back() == ']') {
      section = trim(line.substr(1, line.size() - 2));
      continue;
    }
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos)
      continue;
    const std::string key = trim(line.substr(0, equals));
    const std::string value = trim(line.substr(equals + 1));
    if (section == "package" && key == "name") {
      std::string parsed;
      std::string parse_error;
      if (parse_quoted_value(value, &parsed, &parse_error))
        package_name = parsed;
    } else if (section == "lib") {
      if (key == "name") {
        std::string parsed;
        std::string parse_error;
        if (parse_quoted_value(value, &parsed, &parse_error))
          lib_name = parsed;
      } else if (key == "crate-type") {
        crate_types = lower(value);
      }
    }
  }
  if (package_name.empty()) {
    *error = (root / "Cargo.toml").string() + ": [package] name is missing";
    return false;
  }
  if (crate_types.find("cdylib") == std::string::npos) {
    *error = (root / "Cargo.toml").string() +
             ": [lib] crate-type must include \"cdylib\" so the mod exports a loadable module";
    return false;
  }
  if (lib_name.empty()) {
    lib_name = package_name;
    for (char& c : lib_name)
      if (c == '-')
        c = '_';
  }
  if (lib_name.empty() || lib_name.find('/') != std::string::npos ||
      lib_name.find('\\') != std::string::npos) {
    *error = (root / "Cargo.toml").string() + ": invalid [lib] name";
    return false;
  }
  *crate_name = lib_name;
  return true;
}

bool detect_project(const fs::path& project, ProjectInfo* info, std::string* error) {
  std::error_code ec;
  if (!fs::is_directory(project, ec)) {
    *error = "mod project directory not found: " + project.string();
    return false;
  }
  const bool has_cargo = fs::is_regular_file(project / "Cargo.toml", ec);
  const bool has_cmake = fs::is_regular_file(project / "CMakeLists.txt", ec);
  if (has_cargo && has_cmake) {
    *error = "hybrid project refused: " + project.string() +
             " has both Cargo.toml and CMakeLists.txt; a native mod must be either pure Rust "
             "or pure C++";
    return false;
  }
  if (!has_cargo && !has_cmake) {
    *error = "no mod project found in " + project.string() +
             ": expected Cargo.toml (pure Rust) or CMakeLists.txt (pure C++)";
    return false;
  }
  const bool rust = has_cargo;
  info->root = project;
  info->language = rust ? "rust" : "cpp";
  std::vector<fs::path> foreign;
  std::vector<fs::path> forbidden_sources;
  std::size_t entries = 0;
  fs::recursive_directory_iterator iterator(project, fs::directory_options::skip_permission_denied,
                                            ec);
  if (ec) {
    *error = "cannot scan " + project.string() + ": " + ec.message();
    return false;
  }
  for (const fs::recursive_directory_iterator end; iterator != end; iterator.increment(ec)) {
    if (++entries > kMaxScanEntries) {
      *error = "project scan exceeded " + std::to_string(kMaxScanEntries) + " entries";
      return false;
    }
    if (ec) {
      *error = "cannot scan " + project.string() + ": " + ec.message();
      return false;
    }
    const fs::directory_entry& entry = *iterator;
    if (entry.is_directory(ec)) {
      if (entry.path() == project)
        continue;
      const std::string name = entry.path().filename().string();
      if (name == ".git" || name == "target" || name == "dist" || name == "node_modules" ||
          name == ".cache" || starts_with(name, "build") || starts_with(name, ".")) {
        iterator.disable_recursion_pending();
      }
      continue;
    }
    if (!entry.is_regular_file(ec))
      continue;
    const fs::path& path = entry.path();
    const std::string filename = path.filename().string();
    if (rust) {
      if (filename == "CMakeLists.txt")
        foreign.push_back(path);
      if (has_language_source(lower(path.extension().string()), false))
        forbidden_sources.push_back(path);
    } else {
      if (filename == "Cargo.toml" || filename == "build.rs")
        foreign.push_back(path);
      if (has_language_source(lower(path.extension().string()), true))
        forbidden_sources.push_back(path);
    }
  }
  if (ec) {
    *error = "cannot scan " + project.string() + ": " + ec.message();
    return false;
  }
  auto sorted_unique = [](std::vector<fs::path> paths) {
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    return paths;
  };
  foreign = sorted_unique(std::move(foreign));
  forbidden_sources = sorted_unique(std::move(forbidden_sources));
  if (!foreign.empty()) {
    *error = "hybrid project refused: " + project.string() + " is a pure " +
             (rust ? "Rust" : "C++") + " project but contains " + foreign[0].string() +
             (foreign.size() > 1 ? " (and " + std::to_string(foreign.size() - 1) + " more)" : "") +
             "; keep each mod project pure Rust or pure C++";
    return false;
  }
  if (!forbidden_sources.empty()) {
    *error = "hybrid project refused: " + project.string() + " is a pure " +
             (rust ? "Rust" : "C++") + " project but contains " +
             (rust ? "C/C++ source" : "Rust source") + " " +
             forbidden_sources[0].string() +
             (forbidden_sources.size() > 1
                  ? " (and " + std::to_string(forbidden_sources.size() - 1) + " more)"
                  : "") +
             "; remove it or split the project";
    return false;
  }
  if (rust && !parse_cargo_toml(project, &info->crate_name, error))
    return false;
  return parse_mod_manifest(project, &info->manifest, error);
}

// ---- binary format validation ---------------------------------------------

uint16_t le16(const std::vector<uint8_t>& bytes, std::size_t offset) {
  return static_cast<uint16_t>(bytes[offset] | (static_cast<uint16_t>(bytes[offset + 1]) << 8));
}

uint32_t le32(const std::vector<uint8_t>& bytes, std::size_t offset) {
  return static_cast<uint32_t>(bytes[offset]) | (static_cast<uint32_t>(bytes[offset + 1]) << 8) |
         (static_cast<uint32_t>(bytes[offset + 2]) << 16) |
         (static_cast<uint32_t>(bytes[offset + 3]) << 24);
}

bool validate_artifact(const fs::path& path, const TargetInfo& target, std::uint64_t* size,
                       std::string* format, std::string* error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *error = "cannot open built artifact " + path.string();
    return false;
  }
  std::vector<uint8_t> bytes(128, 0);
  in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  const std::size_t got = static_cast<std::size_t>(in.gcount());
  in.close();
  if (got < 4) {
    *error = path.string() + " is too small to be a native module";
    return false;
  }
  std::error_code ec;
  *size = fs::file_size(path, ec);
  if (ec) {
    *error = "cannot stat " + path.string() + ": " + ec.message();
    return false;
  }
  if (target.os == "macos") {
    const bool mach_o = bytes[0] == 0xcf && bytes[1] == 0xfa && bytes[2] == 0xed && bytes[3] == 0xfe;
    if (!mach_o || got < 8) {
      *error = path.string() + " is not a 64-bit Mach-O module for " + target.name;
      return false;
    }
    const uint32_t cpu = le32(bytes, 4);
    const uint32_t expected = target.arch == "aarch64" ? 0x0100000c : 0x01000007;
    if (cpu != expected) {
      *error = path.string() + " has Mach-O CPU type " + std::to_string(cpu) + " but " +
               target.name + " needs " + std::to_string(expected);
      return false;
    }
    *format = target.arch == "aarch64" ? "Mach-O 64-bit arm64" : "Mach-O 64-bit x86-64";
    return true;
  }
  if (target.os == "linux") {
    if (!(bytes[0] == 0x7f && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F') || got < 20) {
      *error = path.string() + " is not an ELF module for " + target.name;
      return false;
    }
    if (bytes[4] != 2 || bytes[5] != 1) {
      *error = path.string() + " is not a 64-bit little-endian ELF module";
      return false;
    }
    const uint16_t machine = le16(bytes, 18);
    const uint16_t expected = target.arch == "aarch64" ? 183 : 62;
    if (machine != expected) {
      *error = path.string() + " has ELF machine " + std::to_string(machine) + " but " +
               target.name + " needs " + std::to_string(expected);
      return false;
    }
    *format = target.arch == "aarch64" ? "ELF 64-bit aarch64" : "ELF 64-bit x86-64";
    return true;
  }
  if (target.os == "windows") {
    if (!(bytes[0] == 'M' && bytes[1] == 'Z') || got < 0x40) {
      *error = path.string() + " is not a PE module for " + target.name;
      return false;
    }
    const uint32_t pe_offset = le32(bytes, 0x3c);
    if (pe_offset > 64 * 1024 * 1024) {
      *error = path.string() + " has an invalid PE header offset";
      return false;
    }
    std::ifstream pe(path, std::ios::binary);
    pe.seekg(static_cast<std::streamoff>(pe_offset));
    std::vector<uint8_t> header(32, 0);
    pe.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
    if (pe.gcount() < 32 || header[0] != 'P' || header[1] != 'E' || header[2] != 0 ||
        header[3] != 0) {
      *error = path.string() + " has no valid PE signature";
      return false;
    }
    const uint16_t machine = le16(header, 4);
    const uint16_t expected = target.arch == "aarch64" ? 0xaa64 : 0x8664;
    if (machine != expected) {
      *error = path.string() + " has PE machine " + std::to_string(machine) + " but " +
               target.name + " needs " + std::to_string(expected);
      return false;
    }
    if (le16(header, 24) != 0x20b) {
      *error = path.string() + " is not a PE32+ module";
      return false;
    }
    *format = target.arch == "aarch64" ? "PE32+ arm64" : "PE32+ x86-64";
    return true;
  }
  *error = "unknown target " + target.name;
  return false;
}

// ---- temporary workspace ---------------------------------------------------

class TempDirectory {
public:
  TempDirectory() = default;
  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;
  ~TempDirectory() { cleanup(); }
  bool create(const fs::path& parent, const std::string& prefix, std::string* error) {
    cleanup();
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
      *error = "cannot create " + parent.string() + ": " + ec.message();
      return false;
    }
#if defined(_WIN32)
    const auto serial = static_cast<unsigned long>(_getpid());
#else
    const auto serial = static_cast<unsigned long>(::getpid());
#endif
    for (int attempt = 0; attempt < 100; ++attempt) {
      const fs::path candidate =
          parent / (prefix + std::to_string(serial) + "-" + std::to_string(attempt));
      if (fs::exists(candidate, ec))
        continue;
      if (!fs::create_directory(candidate, ec)) {
        if (ec)
          continue;
        continue;
      }
      path_ = candidate;
      return true;
    }
    *error = "cannot create a temporary build directory under " + parent.string();
    return false;
  }
  const fs::path& path() const { return path_; }
  void cleanup() {
    if (path_.empty())
      return;
    std::error_code ec;
    fs::remove_all(path_, ec);
    path_.clear();
  }
private:
  fs::path path_;
};

bool copy_file_checked(const fs::path& source, const fs::path& destination, std::string* error) {
  std::error_code ec;
  if (destination.has_parent_path())
    fs::create_directories(destination.parent_path(), ec);
  if (ec) {
    *error = "cannot create " + destination.parent_path().string() + ": " + ec.message();
    return false;
  }
  fs::copy_file(source, destination, fs::copy_options::overwrite_existing, ec);
  if (ec) {
    *error = "cannot copy " + source.string() + " to " + destination.string() + ": " +
             ec.message();
    return false;
  }
  return true;
}

bool looks_like_offline_failure(const std::string& output) {
  const std::string lowered = lower(output);
  return lowered.find("offline") != std::string::npos ||
         lowered.find("no matching package named") != std::string::npos ||
         lowered.find("failed to download") != std::string::npos ||
         lowered.find("not in the cache") != std::string::npos ||
         lowered.find("attempting to make an http request") != std::string::npos;
}

// ---- build steps -----------------------------------------------------------

struct BuildContext {
  BuildOptions options;
  ProjectInfo project;
  std::string cmake;
  std::string cargo;
  std::string rustc;
  std::string rustup;
  std::string zig;
  std::string host_target;
  fs::path scratch;
  fs::path fresh_include;
  fs::path sdk_prefix;
  fs::path cargo_target_dir;
  bool sdk_ready = false;
};

bool ensure_fresh_header(BuildContext& context, std::string* error) {
  const fs::path root = context.options.source_root;
  const fs::path abi = root / "sdk" / "abi" / "client_abi.rs";
  const fs::path header = root / "sdk" / "include" / "plusmc" / "generated" / "client_abi.h";
  AbiSyncResult sync;
  if (!sync_client_abi_files(abi, header, false, &sync)) {
    *error = "cannot sync client ABI header: " + sync.error;
    return false;
  }
  std::string generated;
  if (!generate_client_abi_header(abi, &generated, error))
    return false;
  context.fresh_include = context.scratch / "include";
  const fs::path fresh_header = context.fresh_include / "plusmc" / "generated" / "client_abi.h";
  if (!write_text_file_atomic(fresh_header, generated, error))
    return false;
  return true;
}

bool ensure_sdk_prefix(BuildContext& context, std::string* error) {
  if (context.sdk_ready)
    return true;
  const fs::path root = context.options.source_root;
  const fs::path sdk_source = root / "sdk";
  std::error_code ec;
  if (!fs::is_regular_file(sdk_source / "CMakeLists.txt", ec)) {
    *error = "SDK source not found under " + root.string() +
             " (pass --root <repo-root> or set PLUSMC_ROOT)";
    return false;
  }
  const fs::path build = context.scratch / "sdk-build";
  const fs::path prefix = context.scratch / "sdk-prefix";
  const std::vector<std::string> configure = {
      context.cmake,
      "-S",
      sdk_source.string(),
      "-B",
      build.string(),
      "-DCMAKE_BUILD_TYPE=Release",
      "-DCMAKE_INSTALL_PREFIX=" + prefix.string(),
      "-DCMAKE_INSTALL_LIBDIR=lib",
  };
  ProcessResult process;
  if (!run_process(configure, context.scratch, {}, &process, error, context.options.command_timeout_ms))
    return false;
  if (process.exit_code != 0) {
    *error = "SDK CMake configure failed:\n" + tail_of(process.output, kProcessOutputTail);
    return false;
  }
  const std::vector<std::string> install = {context.cmake, "--install", build.string(),
                                            "--config", "Release"};
  if (!run_process(install, context.scratch, {}, &process, error, context.options.command_timeout_ms))
    return false;
  if (process.exit_code != 0) {
    *error = "SDK CMake install failed:\n" + tail_of(process.output, kProcessOutputTail);
    return false;
  }
  const fs::path config = prefix / "lib" / "cmake" / "plusmc" / "plusmc-config.cmake";
  if (!fs::is_regular_file(config, ec)) {
    *error = "SDK install did not produce " + config.string();
    return false;
  }
  // Ensure the freshly synchronized header is in the prefix too, even when an
  // existing prefix was reused.
  const fs::path abi = root / "sdk" / "abi" / "client_abi.rs";
  AbiSyncResult ignored;
  if (!sync_client_abi_files(abi, prefix / "include" / "plusmc" / "generated" / "client_abi.h",
                             false, &ignored)) {
    *error = "cannot sync SDK prefix header: " + ignored.error;
    return false;
  }
  context.sdk_prefix = prefix;
  context.sdk_ready = true;
  return true;
}

bool make_zig_linker_wrapper(BuildContext& context, const TargetInfo& target, fs::path* wrapper,
                             std::string* error) {
  if (context.zig.empty()) {
    *error = "linking " + target.name +
             " needs Zig; pass --zig <path>, set PLUSMC_ZIG, or put zig on PATH";
    return false;
  }
#if defined(_WIN32)
  // A batch file cannot be executed directly as a CreateProcess linker, so
  // compile a tiny native trampoline that runs `<zig> cc -target <triple> ...`.
  auto c_string = [](const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (const char c : value) {
      if (c == '\\' || c == '"')
        out.push_back('\\');
      out.push_back(c);
    }
    return out;
  };
  std::string rewrite;
  if (target.os == "windows") {
    rewrite =
        "    if (strcmp(arg, \"-nodefaultlibs\") == 0 || strcmp(arg, \"-l:libpthread.a\") == 0 ||\n"
        "        strcmp(arg, \"-lmsvcrt\") == 0)\n"
        "      continue;\n"
        "    if (strcmp(arg, \"-lsynchronization\") == 0)\n"
        "      arg = \"-lapi-ms-win-core-synch-l1-2-0\";\n"
        "    if (strcmp(arg, \"-lgcc_eh\") == 0)\n"
        "      arg = \"-lunwind\";\n"
        "    if (strncmp(arg, \"-Wl,\", 4) == 0 && strlen(arg) > 8 &&\n"
        "        strcmp(arg + strlen(arg) - 4, \".def\") == 0)\n"
        "      arg += 4;\n";
  }
  const fs::path source = context.scratch / ("zig-wrapper-" + target.name + ".c");
  const std::string source_text =
      "#include <process.h>\n"
      "#include <stdint.h>\n"
      "#include <stdlib.h>\n"
      "#include <string.h>\n"
      "int main(int argc, char** argv) {\n"
      "  const char* zig = \"" + c_string(context.zig) + "\";\n"
      "  char** args = (char**)calloc((size_t)argc + 4, sizeof(char*));\n"
      "  int n = 0;\n"
      "  args[n++] = (char*)zig;\n"
      "  args[n++] = \"cc\";\n"
      "  args[n++] = \"-target\";\n"
      "  args[n++] = \"" + c_string(target.zig_triple) + "\";\n"
      "  for (int i = 1; i < argc; ++i) {\n"
      "    const char* arg = argv[i];\n" +
      rewrite +
      "    args[n++] = (char*)arg;\n"
      "  }\n"
      "  args[n] = NULL;\n"
      "  intptr_t rc = _spawnv(_P_WAIT, zig, (const char* const*)args);\n"
      "  return rc < 0 ? 127 : (int)rc;\n"
      "}\n";
  std::string write_error;
  if (!write_text_file_atomic(source, source_text, &write_error)) {
    *error = write_error;
    return false;
  }
  const fs::path exe = context.scratch / ("zig-wrapper-" + target.name + ".exe");
  ProcessResult process;
  // Build the trampoline for the host so it can run on this machine; only the
  // linker invocation inside it targets the requested cross triple.
  if (!run_process({context.zig, "cc", "-O2", "-o", exe.string(), source.string()},
                   context.scratch, {}, &process, error, context.options.command_timeout_ms))
    return false;
  if (process.exit_code != 0) {
    *error = "cannot build Zig linker wrapper:\n" + tail_of(process.output, 2000);
    return false;
  }
  *wrapper = exe;
  return true;
#else
  const fs::path script = context.scratch / ("zig-cc-" + target.name + ".sh");
  // Rust's windows-gnu cdylib link passes its export list as `-Wl,<file>.def`.
  // Zig's linker accepts a `.def` file as a positional input but rejects the
  // `-Wl,` form, so translate that one argument shape before exec. Rust also
  // passes `-nodefaultlibs` plus MinGW library names that Zig 0.17 does not
  // ship; dropping those lets Zig supply its own MinGW runtime instead, and
  // its libunwind replaces the GCC unwinder Rust asks for.
  std::string text = "#!/bin/sh\n";
  text += "n=$#\ni=0\nwhile [ $i -lt $n ]; do\n";
  text += "  a=$1; shift\n";
  if (target.os == "windows") {
    text += "  case \"$a\" in\n";
    text += "    -nodefaultlibs|-l:libpthread.a|-lmsvcrt)\n";
    text += "      i=$((i+1)); continue ;;\n";
    text += "    -lsynchronization) a=-lapi-ms-win-core-synch-l1-2-0 ;;\n";
    text += "    -lgcc_eh) a=-lunwind ;;\n";
    text += "    -Wl,*.def) a=${a#-Wl,} ;;\n";
    text += "  esac\n";
  } else {
    text += "  case \"$a\" in -Wl,*.def) a=${a#-Wl,} ;; esac\n";
  }
  text += "  set -- \"$@\" \"$a\"\n  i=$((i+1))\ndone\nexec ";
  text += shell_quote(context.zig);
  text += " cc -target " + target.zig_triple + " \"$@\"\n";
  std::string write_error;
  if (!write_text_file_atomic(script, text, &write_error)) {
    *error = write_error;
    return false;
  }
  std::error_code ec;
  fs::permissions(script,
                  fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                      fs::perms::others_read | fs::perms::others_exec,
                  fs::perm_options::replace, ec);
  if (ec) {
    *error = "cannot mark Zig linker wrapper executable: " + ec.message();
    return false;
  }
  *wrapper = script;
  return true;
#endif
}

bool build_rust_target(BuildContext& context, const TargetInfo& target, const fs::path& staged,
                       BuildResult* result, std::string* error) {
  const fs::path manifest_path = context.project.root / "Cargo.toml";
  std::map<std::string, std::string> environment;
  // A Windows host building the windows-gnu Rust target needs Zig as its
  // linker only when no native GNU linker is on PATH (for example a host with
  // only an MSVC Rust toolchain). Prefer the native linker for host builds so
  // Cargo build scripts use the same proven path as builds without Zig.
  const bool host_windows_zig = target.os == "windows" && host_os_name() == "windows" &&
                                !context.zig.empty() && find_in_path("gcc").empty() &&
                                find_in_path("x86_64-w64-mingw32-gcc").empty();
  if (target.name != context.host_target || host_windows_zig) {
    fs::path wrapper;
    if (!make_zig_linker_wrapper(context, target, &wrapper, error))
      return false;
    environment["CARGO_TARGET_" + upper_ident(target.rust_triple) + "_LINKER"] = wrapper.string();
  }
  auto invoke = [&](bool offline, ProcessResult* process) {
    std::vector<std::string> command = {context.cargo, "build", "--release", "--manifest-path",
                                        manifest_path.string(), "--target-dir",
                                        context.cargo_target_dir.string(), "--target",
                                        target.rust_triple};
    if (context.options.jobs > 0)
      command.insert(command.end(), {"--jobs", std::to_string(context.options.jobs)});
    if (offline)
      command.push_back("--offline");
    return run_process(command, context.project.root, environment, process, error,
                        context.options.command_timeout_ms);
  };
  ProcessResult process;
  if (!invoke(true, &process))
    return false;
  if (process.exit_code != 0 && looks_like_offline_failure(process.output)) {
    if (!invoke(false, &process))
      return false;
  }
  if (process.exit_code != 0) {
    const bool target_hint = lower(process.output).find("target may not be installed") !=
                                 std::string::npos ||
                             lower(process.output).find("can't find crate for `std`") !=
                                 std::string::npos;
    if (target_hint && !context.rustup.empty() && target.name != context.host_target) {
      ProcessResult install;
      if (run_process({context.rustup, "target", "add", target.rust_triple}, context.project.root,
                      {}, &install, error, context.options.command_timeout_ms) &&
          install.exit_code == 0) {
        if (!invoke(false, &process))
          return false;
      }
    }
  }
  if (process.exit_code != 0) {
    *error = "cargo build failed for " + target.name + " (" + target.rust_triple +
             "); install the Rust target with `rustup target add " + target.rust_triple +
             "` if it is missing:\n" + tail_of(process.output, kProcessOutputTail);
    return false;
  }
  const fs::path release = context.cargo_target_dir / target.rust_triple / "release";
  fs::path artifact;
  std::error_code ec;
  const std::string expected_name =
      (target.suffix == ".dll" ? context.project.crate_name
                               : "lib" + context.project.crate_name) +
      target.suffix;
  if (fs::is_regular_file(release / expected_name, ec)) {
    artifact = release / expected_name;
  } else if (fs::is_directory(release, ec)) {
    std::vector<fs::path> candidates;
    for (const fs::directory_entry& entry : fs::directory_iterator(release, ec)) {
      if (!entry.is_regular_file(ec))
        continue;
      if (entry.path().extension() == target.suffix)
        candidates.push_back(entry.path());
    }
    std::sort(candidates.begin(), candidates.end());
    if (candidates.size() == 1)
      artifact = candidates.front();
  }
  if (artifact.empty()) {
    *error = "cargo produced no " + target.suffix + " artifact for crate " +
             context.project.crate_name + " under " + release.string();
    return false;
  }
  const fs::path module_name = context.project.manifest.library + target.suffix;
  if (!copy_file_checked(artifact, staged / module_name, error))
    return false;
  if (!copy_file_checked(context.project.manifest.path,
                         staged / context.project.manifest.path.filename(), error))
    return false;
  BuildArtifact built;
  built.target = target.name;
  built.path = staged / module_name;
  if (!validate_artifact(built.path, target, &built.size, &built.format, error))
    return false;
  result->artifacts.push_back(std::move(built));
  return true;
}

bool build_cpp_target(BuildContext& context, const TargetInfo& target, const fs::path& staged,
                      BuildResult* result, std::string* error) {
  if (!ensure_sdk_prefix(context, error))
    return false;
  const fs::path build_dir = context.scratch / ("cmake-build-" + target.name);
  const fs::path install_dir = context.scratch / ("cmake-install-" + target.name);
  std::string cxx_flags = "-I" + context.fresh_include.string();
  std::vector<std::string> configure = {
      context.cmake,
      "-S",
      context.project.root.string(),
      "-B",
      build_dir.string(),
      "-DCMAKE_BUILD_TYPE=Release",
      "-DCMAKE_PREFIX_PATH=" + context.sdk_prefix.string(),
      "-DCMAKE_INSTALL_PREFIX=" + install_dir.string(),
  };
  const std::string ninja = find_in_path("ninja");
  if (!ninja.empty())
    configure.insert(configure.end(), {"-G", "Ninja"});
  if (target.name != context.host_target) {
    if (context.zig.empty()) {
      *error = "cross-building C++ for " + target.name +
               " needs Zig; pass --zig <path>, set PLUSMC_ZIG, or put zig on PATH";
      return false;
    }
    std::string system_name;
    std::string processor;
    if (target.os == "windows") {
      system_name = "Windows";
      processor = target.arch == "aarch64" ? "ARM64" : "x86_64";
    } else if (target.os == "linux") {
      system_name = "Linux";
      processor = target.arch;
    } else {
      system_name = "Darwin";
      processor = target.arch == "aarch64" ? "arm64" : "x86_64";
    }
    cxx_flags += " -target " + target.zig_triple;
    // Keep the default executable try-compile: forcing STATIC_LIBRARY makes
    // CMake archive a cross-compiled COFF object with the host `ar`, which
    // hangs on macOS. Zig links the tiny compiler probe executable itself.
    configure.insert(configure.end(),
                     {"-DCMAKE_SYSTEM_NAME=" + system_name,
                      "-DCMAKE_SYSTEM_PROCESSOR=" + processor,
                      "-DCMAKE_CXX_COMPILER=" + context.zig, "-DCMAKE_CXX_COMPILER_ARG1=c++"});
    // Zig's `-bundle` handling expects an `_main` entry. Use the dynamic
    // library form for macOS modules, as the native bundle is not loadable.
    if (target.os == "macos")
      configure.push_back("-DCMAKE_MODULE_LINKER_FLAGS=-dynamiclib");
  }
  configure.push_back("-DCMAKE_CXX_FLAGS=" + cxx_flags);
  ProcessResult process;
  if (!run_process(configure, context.scratch, {}, &process, error, context.options.command_timeout_ms))
    return false;
  if (process.exit_code != 0) {
    *error = "CMake configure failed for " + target.name + ":\n" +
             tail_of(process.output, kProcessOutputTail);
    return false;
  }
  std::vector<std::string> build = {context.cmake, "--build", build_dir.string(), "--config",
                                    "Release"};
  if (context.options.jobs > 0)
    build.insert(build.end(), {"--parallel", std::to_string(context.options.jobs)});
  if (!run_process(build, context.scratch, {}, &process, error, context.options.command_timeout_ms))
    return false;
  if (process.exit_code != 0) {
    *error = "CMake build failed for " + target.name + ":\n" +
             tail_of(process.output, kProcessOutputTail);
    return false;
  }
  const std::vector<std::string> install = {context.cmake, "--install", build_dir.string(),
                                            "--config", "Release"};
  if (!run_process(install, context.scratch, {}, &process, error, context.options.command_timeout_ms))
    return false;
  if (process.exit_code != 0) {
    *error = "CMake install failed for " + target.name + ":\n" +
             tail_of(process.output, kProcessOutputTail);
    return false;
  }
  // Locate the built shared module. Prefer an installed artifact, then fall
  // back to the build tree for CMake projects without install rules.
  auto find_module = [&](const fs::path& directory) -> fs::path {
    std::error_code ec;
    if (!fs::is_directory(directory, ec))
      return {};
    std::vector<fs::path> preferred;
    std::vector<fs::path> fallback;
    for (fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied,
                                             ec),
         end;
         !ec && it != end; it.increment(ec)) {
      if (it->is_directory(ec)) {
        const std::string name = it->path().filename().string();
        if (name == "CMakeFiles")
          it.disable_recursion_pending();
        continue;
      }
      if (!it->is_regular_file(ec))
        continue;
      const std::string extension = lower(it->path().extension().string());
      if (extension != ".so" && extension != ".dylib" && extension != ".dll")
        continue;
      if (it->path().stem() == context.project.manifest.library)
        preferred.push_back(it->path());
      else
        fallback.push_back(it->path());
    }
    std::sort(preferred.begin(), preferred.end());
    if (!preferred.empty())
      return preferred.front();
    std::sort(fallback.begin(), fallback.end());
    return fallback.empty() ? fs::path{} : fallback.front();
  };
  fs::path artifact = find_module(install_dir);
  if (artifact.empty())
    artifact = find_module(build_dir);
  if (artifact.empty()) {
    *error = "CMake produced no loadable module for " + context.project.manifest.library + " (" +
             target.name + ")";
    return false;
  }
  const fs::path module_name = context.project.manifest.library + target.suffix;
  if (!copy_file_checked(artifact, staged / module_name, error))
    return false;
  if (!copy_file_checked(context.project.manifest.path,
                         staged / context.project.manifest.path.filename(), error))
    return false;
  BuildArtifact built;
  built.target = target.name;
  built.path = staged / module_name;
  if (!validate_artifact(built.path, target, &built.size, &built.format, error))
    return false;
  result->artifacts.push_back(std::move(built));
  return true;
}

} // namespace

std::string build_host_target() {
  const std::string target = current_host_target();
  if (target != "unsupported")
    return target;
  return host_os_name() + "-" + host_arch_name();
}

bool resolve_build_targets(const std::string& specification, std::vector<std::string>* targets,
                           std::string* error) {
  targets->clear();
  const std::string host = build_host_target();
  TargetInfo host_info;
  if (!target_info(host, &host_info)) {
    *error = "unsupported host target '" + host + "'";
    return false;
  }
  auto add = [&](const std::string& name) {
    if (std::find(targets->begin(), targets->end(), name) == targets->end())
      targets->push_back(name);
  };
  std::size_t start = 0;
  while (start <= specification.size()) {
    const std::size_t comma = specification.find(',', start);
    const std::string raw =
        comma == std::string::npos ? specification.substr(start)
                                   : specification.substr(start, comma - start);
    const std::string piece = trim(raw);
    if (piece.empty()) {
      *error = "empty target in --targets '" + specification + "'";
      return false;
    }
    if (piece == "all") {
      add(host);
      for (const char* other : {"macos-x86_64", "windows-x86_64", "linux-x86_64"}) {
        TargetInfo info;
        target_info(other, &info);
        if (info.os != host_info.os)
          add(other);
      }
    } else if (piece == "host") {
      add(host);
    } else if (piece == "macos" || piece == "windows" || piece == "linux") {
      const std::string arch = host_info.os == piece ? host_info.arch : "x86_64";
      add(piece + "-" + arch);
    } else {
      TargetInfo info;
      if (!target_info(piece, &info)) {
        *error = "unknown target '" + piece +
                 "' (use host, all, or one of macos-x86_64, macos-aarch64, windows-x86_64, "
                 "windows-aarch64, linux-x86_64, linux-aarch64)";
        return false;
      }
      add(piece);
    }
    if (comma == std::string::npos)
      break;
    start = comma + 1;
  }
  if (targets->empty()) {
    *error = "no build targets requested";
    return false;
  }
  return true;
}

bool build_mod_project(const BuildOptions& options, BuildResult* result) {
  BuildResult local;
  auto fail = [&](const std::string& message) {
    local.ok = false;
    local.error = message;
    // Artifacts built for earlier targets live in the temporary scratch
    // directory; a failed build publishes nothing, so do not report paths
    // that disappear when the scratch is cleaned up.
    local.artifacts.clear();
    if (result)
      *result = local;
    return false;
  };
  std::string error;
  std::vector<std::string> targets;
  if (!resolve_build_targets(options.targets, &targets, &error))
    return fail(error);
  std::error_code ec;
  const fs::path project = fs::absolute(options.project_dir, ec).lexically_normal();
  if (ec)
    return fail("cannot resolve project path " + options.project_dir.string() + ": " +
                ec.message());
  ProjectInfo info;
  if (!detect_project(project, &info, &error))
    return fail(error);
  local.language = info.language;
  local.kind = info.manifest.kind;
  local.name = info.manifest.name;
  local.version = info.manifest.version;
  local.library = info.manifest.library;

  BuildContext context;
  context.options = options;
  context.project = info;
  context.options.project_dir = project;
  context.options.source_root =
      options.source_root.empty() ? default_source_root() : fs::absolute(options.source_root, ec);
  if (ec || !fs::is_regular_file(context.options.source_root / "sdk" / "abi" / "client_abi.rs",
                                ec))
    return fail("source tree not found under " + context.options.source_root.string() +
                " (pass --root <repo-root> or set PLUSMC_ROOT)");
  context.host_target = build_host_target();
  context.cmake = resolve_program(options.cmake_executable, "PLUSMC_CMAKE", "cmake");
  context.cargo = resolve_program(options.cargo_executable, "PLUSMC_CARGO", "cargo");
  context.rustc = resolve_program({}, "PLUSMC_RUSTC", "rustc");
  context.rustup = resolve_program({}, "PLUSMC_RUSTUP", "rustup");
  if (context.cargo == "cargo" && find_in_path("cargo").empty())
    return fail("cargo not found on PATH (needed for Rust mod projects)");
  if (context.cmake == "cmake" && find_in_path("cmake").empty())
    return fail("cmake not found on PATH (needed for C++ mod projects)");
  context.zig = options.zig_executable.empty() ? resolve_program({}, "PLUSMC_ZIG", "zig")
                                               : options.zig_executable.string();
  if (!context.zig.empty() && context.zig != "zig" && !fs::is_regular_file(context.zig, ec))
    context.zig.clear();
  if (context.zig == "zig" && find_in_path("zig").empty())
    context.zig.clear();

  const fs::path out_argument =
      options.output_dir.empty() ? project / "dist" : options.output_dir;
  const fs::path output = fs::absolute(out_argument, ec).lexically_normal();
  if (ec)
    return fail("cannot resolve output directory: " + ec.message());

  TempDirectory scratch;
  if (!scratch.create(output, ".plusmc-build-", &error))
    return fail(error);
  context.scratch = scratch.path();
  context.cargo_target_dir = context.scratch / "cargo-target";

  if (!ensure_fresh_header(context, &error))
    return fail(error);

  // Build every requested target into staging first. Nothing under
  // <out>/<target> changes until all requested targets succeed.
  const fs::path staging = context.scratch / "stage";
  for (const std::string& target_name : targets) {
    TargetInfo target;
    if (!target_info(target_name, &target))
      return fail("unknown target '" + target_name + "'");
    const fs::path staged = staging / target_name / info.manifest.name;
    fs::create_directories(staged, ec);
    if (ec)
      return fail("cannot create staging directory for " + target_name + ": " + ec.message());
    bool ok = info.language == "rust"
                  ? build_rust_target(context, target, staged, &local, &error)
                  : build_cpp_target(context, target, staged, &local, &error);
    if (!ok)
      return fail(error);
  }

  // Publish all staged target trees. Keep the canonical target directory and,
  // for the host target, an OS-name alias (`macos`, `linux`, `windows`) used by
  // older helper scripts.
  for (const BuildArtifact& staged_artifact : local.artifacts) {
    const fs::path relative = fs::relative(staged_artifact.path, staging);
    const fs::path destination = output / relative;
    const fs::path staged_dir = staged_artifact.path.parent_path();
    fs::remove_all(destination.parent_path(), ec);
    ec.clear();
    fs::create_directories(destination.parent_path().parent_path(), ec);
    if (ec)
      return fail("cannot create " + destination.parent_path().parent_path().string() + ": " +
                  ec.message());
    fs::rename(staged_dir, destination.parent_path(), ec);
    if (ec) {
      // Cross-device rename fallback: copy the staged files into place.
      ec.clear();
      fs::create_directories(destination.parent_path(), ec);
      if (!ec) {
        for (const fs::directory_entry& entry : fs::directory_iterator(staged_dir, ec)) {
          if (!entry.is_regular_file(ec))
            continue;
          fs::copy_file(entry.path(), destination.parent_path() / entry.path().filename(),
                        fs::copy_options::overwrite_existing, ec);
          if (ec)
            break;
        }
      }
      if (ec)
        return fail("cannot publish " + destination.parent_path().string() + ": " +
                    ec.message());
    }
    TargetInfo target;
    target_info(staged_artifact.target, &target);
    if (staged_artifact.target == context.host_target) {
      const fs::path alias = output / target.os / info.manifest.name;
      fs::remove_all(alias, ec);
      ec.clear();
      fs::create_directories(alias, ec);
      if (!ec) {
        for (const fs::directory_entry& entry :
             fs::directory_iterator(destination.parent_path(), ec)) {
          if (!entry.is_regular_file(ec))
            continue;
          fs::copy_file(entry.path(), alias / entry.path().filename(),
                        fs::copy_options::overwrite_existing, ec);
          if (ec)
            break;
        }
      }
      if (ec)
        return fail("cannot publish host alias " + alias.string() + ": " + ec.message());
    }
  }
  for (BuildArtifact& artifact : local.artifacts) {
    artifact.path = output / artifact.target / info.manifest.name / artifact.path.filename();
  }
  local.ok = true;
  scratch.cleanup();
  if (result)
    *result = local;
  return true;
}

namespace {

bool json_utf8_continuation(unsigned char byte) {
  return (byte & 0xc0) == 0x80;
}

// Number of bytes in a valid UTF-8 sequence starting at `index`, or 0 when the
// bytes there are malformed. Overlong encodings, surrogate code points and code
// points above U+10FFFF are rejected, matching RFC 3629.
std::size_t json_utf8_sequence_length(const std::string& text, std::size_t index) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  const unsigned char lead = bytes[index];
  if (lead < 0x80)
    return 1;
  std::size_t length = 0;
  unsigned char second_min = 0x80;
  unsigned char second_max = 0xbf;
  if (lead >= 0xc2 && lead <= 0xdf) {
    length = 2;
  } else if (lead >= 0xe0 && lead <= 0xef) {
    length = 3;
    if (lead == 0xe0)
      second_min = 0xa0;
    else if (lead == 0xed)
      second_max = 0x9f;
  } else if (lead >= 0xf0 && lead <= 0xf4) {
    length = 4;
    if (lead == 0xf0)
      second_min = 0x90;
    else if (lead == 0xf4)
      second_max = 0x8f;
  } else {
    return 0;
  }
  if (index + length > text.size())
    return 0;
  if (bytes[index + 1] < second_min || bytes[index + 1] > second_max)
    return 0;
  for (std::size_t offset = 2; offset < length; ++offset) {
    if (!json_utf8_continuation(bytes[index + offset]))
      return 0;
  }
  return length;
}

} // namespace

std::string json_escape(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 8);
  constexpr char kHex[] = "0123456789abcdef";
  for (std::size_t index = 0; index < text.size();) {
    const unsigned char byte = static_cast<unsigned char>(text[index]);
    if (byte >= 0x80) {
      const std::size_t length = json_utf8_sequence_length(text, index);
      if (length != 0) {
        out.append(text, index, length);
        index += length;
        continue;
      }
      // Deterministic replacement policy: every malformed byte becomes one
      // U+FFFD escaped as ASCII, so machine-readable output stays valid UTF-8.
      out += "\\ufffd";
      ++index;
      continue;
    }
    ++index;
    switch (byte) {
    case '"': out += "\\\""; break;
    case '\\': out += "\\\\"; break;
    case '\b': out += "\\b"; break;
    case '\f': out += "\\f"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default:
      if (byte < 0x20) {
        out += "\\u00";
        out += kHex[byte >> 4];
        out += kHex[byte & 0x0f];
      } else {
        out.push_back(static_cast<char>(byte));
      }
    }
  }
  return out;
}

std::string build_result_json(const BuildResult& result) {
  std::ostringstream out;
  out << "{\"ok\":" << (result.ok ? "true" : "false");
  if (!result.error.empty())
    out << ",\"error\":\"" << json_escape(result.error) << "\"";
  if (!result.language.empty())
    out << ",\"language\":\"" << json_escape(result.language) << "\"";
  if (!result.kind.empty())
    out << ",\"kind\":\"" << json_escape(result.kind) << "\"";
  if (!result.name.empty())
    out << ",\"name\":\"" << json_escape(result.name) << "\"";
  if (!result.version.empty())
    out << ",\"version\":\"" << json_escape(result.version) << "\"";
  if (!result.library.empty())
    out << ",\"library\":\"" << json_escape(result.library) << "\"";
  out << ",\"artifacts\":[";
  for (std::size_t i = 0; i < result.artifacts.size(); ++i) {
    const BuildArtifact& artifact = result.artifacts[i];
    if (i)
      out << ",";
    out << "{\"target\":\"" << json_escape(artifact.target) << "\",\"path\":\""
        << json_escape(json_path(artifact.path)) << "\",\"size\":" << artifact.size
        << ",\"format\":\"" << json_escape(artifact.format) << "\"}";
  }
  out << "]}";
  return out.str();
}

} // namespace mc::modapi
