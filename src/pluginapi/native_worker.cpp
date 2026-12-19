// SPDX-License-Identifier: GPL-3.0-or-later
#include "pluginapi/native_worker.h"
#include "core/log.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#include <mach-o/dyld.h>
#else
extern char** environ;
#endif
#endif

namespace mc::plugins::worker {
namespace {
using Clock = std::chrono::steady_clock;
using Error = std::runtime_error;
constexpr uint32_t max_frame = 4 * 1024 * 1024;
// Paired processes run the same executable. All frames and nested strings are
// bounded. No callback or plugin data address is ever invoked by the parent.
struct Frame {
  std::vector<char> bytes;
  size_t pos = 0;
  std::deque<std::string> strings;
  void append(const void* src, size_t size) {
    if (size > max_frame - bytes.size())
      throw Error("native IPC frame too large");
    if (size)
      bytes.insert(bytes.end(), static_cast<const char*>(src),
                   static_cast<const char*>(src) + size);
  }
  void take(void* dst, size_t size) {
    if (size > bytes.size() - pos)
      throw Error("short native IPC frame");
    if (size)
      std::memcpy(dst, bytes.data() + pos, size);
    pos += size;
  }
  template <class T> void put(T v) {
    static_assert(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>);
    append(&v, sizeof(v));
  }
  void put(const char* text) {
    if (!text) {
      put(UINT32_MAX);
      return;
    }
    size_t n = std::strlen(text);
    put(uint32_t(n));
    append(text, n);
  }
  template <class T> T get() {
    if constexpr (std::is_same_v<T, const char*>) {
      auto n = get<uint32_t>();
      if (n == UINT32_MAX)
        return nullptr;
      if (n > bytes.size() - pos)
        throw Error("bad native IPC string");
      strings.emplace_back(bytes.data() + pos, n);
      pos += n;
      return strings.back().c_str();
    } else if constexpr (std::is_same_v<T, bool>) {
      return get<uint8_t>() != 0;
    } else {
      static_assert(!std::is_pointer_v<T>);
      T v{};
      take(&v, sizeof(v));
      return v;
    }
  }
  template <class... A> void write(A... args) {
    (put(args), ...);
  }
  template <class... A> explicit Frame(A... args) {
    write(args...);
  }
};

enum class Op : uint32_t {
  Done,
  Exception,
  Open,
  Load,
  Enable,
  Disable,
  Unload,
  Close,
  Event,
  Command,
  Task,
  Suggest,
  Entity,
#define SIMPLE(name) name,
#define SPECIAL(name) name,
#include "native_slots.inc"
#undef SIMPLE
#undef SPECIAL
};
struct Channel {
  std::recursive_mutex mutex;
  unsigned depth = 0;
  Clock::time_point deadline = Clock::time_point::max();
#ifdef _WIN32
  using Endpoint = HANDLE;
  HANDLE fd = INVALID_HANDLE_VALUE;
  HANDLE process = nullptr;
  HANDLE job = nullptr;
  bool connected() const {
    return fd != INVALID_HANDLE_VALUE;
  }
  ~Channel() {
    terminate();
    if (connected())
      CloseHandle(fd);
  }
  void terminate() {
    if (job) {
      // Terminate the whole worker tree, not only the direct worker process.
      TerminateJobObject(job, 1);
      if (process)
        WaitForSingleObject(process, 1000);
      CloseHandle(job);
      job = nullptr;
    } else if (process) {
      TerminateProcess(process, 1);
      WaitForSingleObject(process, 1000);
    }
    if (process) {
      CloseHandle(process);
      process = nullptr;
    }
  }
  void connect_pair(Channel& child) {
    static std::atomic<unsigned long> serial{0};
    const auto name = L"\\\\.\\pipe\\plusmc-worker-" + std::to_wstring(GetCurrentProcessId()) +
                      L"-" + std::to_wstring(++serial);
    fd = CreateNamedPipeW(name.c_str(),
                          PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                          PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
    if (!connected())
      throw Error("cannot create native worker pipe");
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    child.fd = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &sa, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
    if (!child.connected())
      throw Error("cannot open native worker pipe");
  }
  void start(Channel& background) {
    Channel child, async_child;
    connect_pair(child);
    background.connect_pair(async_child);
    std::array<wchar_t, 32768> path{};
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!n || n >= path.size())
      throw Error("native worker executable unavailable");
    HANDLE handles[] = {child.fd, async_child.fd};
    std::wstring command = L"\"" + std::wstring(path.data()) + L"\" --native-worker";
    for (auto h : handles)
      command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(h));
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<unsigned char> storage(bytes);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes))
      throw Error("native worker attribute initialization failed");
    HANDLE worker_job = CreateJobObjectW(nullptr, nullptr);
    if (!worker_job)
      throw Error("cannot create native worker job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(worker_job, JobObjectExtendedLimitInformation, &job_limits,
                                 sizeof(job_limits))) {
      CloseHandle(worker_job);
      throw Error("cannot configure native worker job");
    }
    PROCESS_INFORMATION info{};
    bool ok =
        UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  handles, sizeof(handles), nullptr, nullptr) &&
        CreateProcessW(path.data(), command.data(), nullptr, nullptr, TRUE,
                       EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED,
                       nullptr, nullptr, &startup.StartupInfo, &info);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    if (!ok) {
      CloseHandle(worker_job);
      throw Error("cannot start native worker");
    }
    // A hook may start child processes. Assign the suspended worker to its own
    // job before it runs so every descendant inherits the job and is terminated
    // with it; fail closed if the job cannot be assigned.
    if (!AssignProcessToJobObject(worker_job, info.hProcess)) {
      TerminateProcess(info.hProcess, 1);
      WaitForSingleObject(info.hProcess, 1000);
      CloseHandle(info.hThread);
      CloseHandle(info.hProcess);
      CloseHandle(worker_job);
      throw Error("cannot assign native worker to job");
    }
    if (ResumeThread(info.hThread) == static_cast<DWORD>(-1)) {
      TerminateJobObject(worker_job, 1);
      WaitForSingleObject(info.hProcess, 1000);
      CloseHandle(info.hThread);
      CloseHandle(info.hProcess);
      CloseHandle(worker_job);
      throw Error("cannot resume native worker");
    }
    CloseHandle(info.hThread);
    process = info.hProcess;
    job = worker_job;
  }
  void transfer(char* p, size_t size, bool sending) {
    while (size) {
      DWORD timeout = INFINITE;
      if (deadline != Clock::time_point::max()) {
        auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (ms <= 0)
          throw Error("native worker timeout");
        timeout = DWORD(ms);
      }
      // Exactly one operation is outstanding on this endpoint at a time.
      OVERLAPPED op{};
      DWORD n = 0;
      BOOL ok =
          sending ? WriteFile(fd, p, DWORD(size), &n, &op) : ReadFile(fd, p, DWORD(size), &n, &op);
      if (!ok && GetLastError() == ERROR_IO_PENDING) {
        const auto wait = WaitForSingleObject(fd, timeout);
        if (wait != WAIT_OBJECT_0) {
          CancelIoEx(fd, &op);
          GetOverlappedResult(fd, &op, &n, TRUE);
          throw Error(wait == WAIT_TIMEOUT ? "native worker timeout" : "native worker wait failed");
        }
        ok = GetOverlappedResult(fd, &op, &n, FALSE);
      }
      if (!ok || !n)
        throw Error("native worker disconnected");
      p += n;
      size -= n;
    }
  }
#else
  using Endpoint = int;
  int fd = -1;
  pid_t pid = -1;
  bool connected() const {
    return fd >= 0;
  }
  ~Channel() {
    terminate();
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }
  void terminate() {
    if (pid > 0) {
      // The worker is its own process-group leader (POSIX_SPAWN_SETPGROUP),
      // so a negative pid terminates every child it started as well.
      ::kill(-pid, SIGKILL);
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
      }
      pid = -1;
    }
  }
  void connect_pair(Channel& child) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair))
      throw Error("cannot create native IPC socket");
    fd = pair[0];
    child.fd = pair[1];
    for (int d : pair) {
      if (fcntl(d, F_SETFD, FD_CLOEXEC) < 0)
        throw Error("native IPC close-on-exec failed");
#ifdef SO_NOSIGPIPE
      int yes = 1;
      if (setsockopt(d, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)))
        throw Error("native IPC signal control failed");
#endif
    }
  }
  void start(Channel& background) {
    Channel child, async_child;
    connect_pair(child);
    background.connect_pair(async_child);
    std::array<char, 4096> path{};
#ifdef __APPLE__
    uint32_t length = path.size();
    if (_NSGetExecutablePath(path.data(), &length))
      throw Error("native worker executable unavailable");
    char** env = *_NSGetEnviron();
#else
    auto length = readlink("/proc/self/exe", path.data(), path.size() - 1);
    if (length <= 0 || size_t(length) >= path.size() - 1)
      throw Error("native worker executable unavailable");
    char** env = environ;
#endif
    char flag[] = "--native-worker";
    char* argv[] = {path.data(), flag, nullptr};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions))
      throw Error("native spawn setup failed");
    // The first socketpair is allocated before the second. Move both
    // sources out of the destination range even with closed stdio.
    for (auto* c : {&child, &async_child}) {
      if (c->fd <= 4) {
        int copy = fcntl(c->fd, F_DUPFD_CLOEXEC, 5);
        if (copy < 0) {
          posix_spawn_file_actions_destroy(&actions);
          throw Error("native worker descriptor duplication failed");
        }
        ::close(c->fd);
        c->fd = copy;
      }
    }
    int rc = posix_spawn_file_actions_adddup2(&actions, child.fd, 3);
    if (!rc)
      rc = posix_spawn_file_actions_adddup2(&actions, async_child.fd, 4);
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 34)
    if (!rc)
      rc = posix_spawn_file_actions_addclosefrom_np(&actions, 5);
#endif
#endif
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr)) {
      posix_spawn_file_actions_destroy(&actions);
      throw Error("native spawn attributes failed");
    }
#ifdef __APPLE__
    if (!rc)
      rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP);
    for (int i = 0; i < 3 && !rc; ++i)
      if (fcntl(i, F_GETFD) >= 0)
        rc = posix_spawn_file_actions_addinherit_np(&actions, i);
#else
    if (!rc)
      rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
#endif
    if (!rc)
      rc = posix_spawnattr_setpgroup(&attr, 0);
    pid_t id = -1;
    if (!rc)
      rc = posix_spawn(&id, path.data(), &actions, &attr, argv, env);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (rc)
      throw Error("cannot start native worker");
    pid = id;
  }
  void transfer(char* p, size_t size, bool sending) {
    while (size) {
      int ms = -1;
      if (deadline != Clock::time_point::max()) {
        ms = int(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count());
        if (ms <= 0)
          throw Error("native worker timeout");
      }
      pollfd desc{fd, short(sending ? POLLOUT : POLLIN), 0};
      int rc = poll(&desc, 1, ms);
      if (rc < 0 && errno == EINTR)
        continue;
      if (!rc)
        throw Error("native worker timeout");
      if (rc < 0)
        throw Error("native worker poll failed");
      int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
      flags |= MSG_NOSIGNAL;
#endif
      auto n = sending ? send(fd, p, size, flags) : recv(fd, p, size, MSG_DONTWAIT);
      if (n < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      if (n <= 0)
        throw Error("native worker disconnected");
      p += n;
      size -= n;
    }
  }
#endif
  void send_frame(Frame& frame) {
    uint32_t n = frame.bytes.size();
    transfer(reinterpret_cast<char*>(&n), 4, true);
    transfer(frame.bytes.data(), n, true);
  }
  Frame receive() {
    uint32_t n;
    transfer(reinterpret_cast<char*>(&n), 4, false);
    if (n > max_frame || n < 4)
      throw Error("invalid native IPC length");
    Frame frame;
    frame.bytes.resize(n);
    transfer(frame.bytes.data(), n, false);
    return frame;
  }
};

struct Cookie {
  uintptr_t fn;
  uintptr_t data;
};
template <class Fn> Cookie cookie(Fn fn, void* data) {
  return {reinterpret_cast<uintptr_t>(fn), reinterpret_cast<uintptr_t>(data)};
}
using Text = const char*;
using Enchants = std::array<pmc_item_enchantment, 32>;
std::vector<Text> arguments(Frame& f, uint32_t n) {
  if (n > 65536)
    throw Error("too many native arguments");
  std::vector<Text> args(n);
  for (auto& a : args)
    a = f.get<Text>();
  return args;
}
// Only the worker thread that received the callback may make nested calls.
// In particular a plugin-created thread cannot borrow a registration scope.
struct Guest {
  static thread_local Channel* stream;
  std::mutex retained_mutex;
  pmc_host_api api{};
  pmc_plugin plugin{};
  void* handle = nullptr;
  void* data = nullptr;
  std::set<std::string> retained;
  static thread_local Guest* active;
  static Frame invoke(void* host, Frame request) {
    if (!active)
      throw Error("host call outside a native worker callback");
    // Send only token validity. The parent supplies its own pointer and applies
    // the same per-call null handling as direct ABI dispatch.
    request.put(uint8_t(host == active));
    auto& channel = *stream;
    channel.send_frame(request);
    for (;;) {
      auto f = channel.receive();
      auto op = f.get<Op>();
      if (op == Op::Done)
        return f;
      active->dispatch(op, f);
    }
  }
  template <Op op, class R, class... A> static auto simple(R (*)(void*, A...)) {
    return +[](void* host, A... args) -> R {
      auto result = invoke(host, Frame(op, args...));
      if constexpr (std::is_same_v<R, Text>) {
        Text text = result.get<Text>();
        std::lock_guard lock(active->retained_mutex);
        return text ? active->retained.emplace(text).first->c_str() : nullptr;
      } else if constexpr (!std::is_void_v<R>)
        return result.get<R>();
    };
  }
  template <Op op, class T, class... A> static int snapshot(void* host, T* out, A... args) {
    if (!out) {
      if constexpr (op == Op::entity_get || op == Op::entity_find)
        return PMC_ENTITY_INVALID;
      if constexpr (op == Op::inventory_get)
        return PMC_INVENTORY_OUT_OF_RANGE;
      return -1;
    }
    auto result = invoke(host, Frame(op, out->struct_size, args...));
    int rc = result.get<int>();
    if (!rc)
      result.take(out, std::min<size_t>(out->struct_size, sizeof(T)));
    return rc;
  }
  static int world(void* host, Op op, int x, int y, int z, char* out, uint32_t n) {
    if (!out)
      return -2;
    auto r = invoke(host, Frame(op, x, y, z, std::min(n, max_frame / 2)));
    int rc = r.get<int>();
    if (!rc) {
      Text s = r.get<Text>();
      std::memcpy(out, s, std::strlen(s) + 1);
    }
    return rc;
  }
  void initialize() {
    api.struct_size = sizeof(api);
    api.abi_version = PMC_PLUGIN_ABI_VERSION;
    api.host = this;
#define SIMPLE(name) api.name = simple<Op::name>(api.name);
#define SPECIAL(name)
#include "native_slots.inc"
#undef SIMPLE
#undef SPECIAL
    api.reply = [](void* host, pmc_reply* reply, Text s) {
      if (reply)
        invoke(host, Frame(Op::reply, s));
    };
    api.on = [](void* host, uint32_t type, pmc_event_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::on, cookie(fn, d), type)).get<int>() : -1;
    };
    api.command = [](void* host, Text n, Text u, pmc_command_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::command, cookie(fn, d), n, u)).get<int>() : -1;
    };
    api.command_level = [](void* host, Text n, Text u, int l, pmc_command_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::command_level, cookie(fn, d), n, u, l)).get<int>() : -1;
    };
    api.command_permission = [](void* host, Text n, Text u, Text p, pmc_command_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::command_permission, cookie(fn, d), n, u, p)).get<int>()
                : -1;
    };
    api.command_suggestions = [](void* host, Text n, pmc_command_suggestions_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::command_suggestions, cookie(fn, d), n)).get<int>() : -1;
    };
    api.schedule = [](void* host, uint32_t delay, uint32_t repeat, pmc_task_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::schedule, cookie(fn, d), delay, repeat)).get<uint64_t>()
                : uint64_t(0);
    };
    api.schedule_async = [](void* host, pmc_task_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::schedule_async, cookie(fn, d))).get<uint64_t>()
                : uint64_t(0);
    };
    api.entities = [](void* host, pmc_entity_fn fn, void* d) {
      return fn ? invoke(host, Frame(Op::entities, cookie(fn, d))).get<int>() : -1;
    };
    api.player_get = [](void* host, Text n, pmc_player* p) {
      return snapshot<Op::player_get>(host, p, n);
    };
    api.entity_get = [](void* host, int id, pmc_entity* p) {
      return snapshot<Op::entity_get>(host, p, id);
    };
    api.entity_find = [](void* host, Text n, pmc_entity* p) {
      return snapshot<Op::entity_find>(host, p, n);
    };
    api.inventory_get = [](void* host, Text n, int slot, pmc_item* p) {
      return snapshot<Op::inventory_get>(host, p, n, slot);
    };
    api.world_block = [](void* host, int x, int y, int z, char* p, uint32_t n) {
      return world(host, Op::world_block, x, y, z, p, n);
    };
    api.world_biome = [](void* host, int x, int y, int z, char* p, uint32_t n) {
      return world(host, Op::world_biome, x, y, z, p, n);
    };
    api.inventory_stack_get = [](void* host, Text name, int slot, pmc_item_stack* p,
                                 pmc_item_enchantment* e, uint32_t n) -> int {
      if (!p || p->struct_size < sizeof(*p) || n > 32 || (n && !e))
        return PMC_STACK_INVALID;
      auto r = invoke(host, Frame(Op::inventory_stack_get, name, slot, n));
      int rc = r.get<int>();
      if (!rc || rc == PMC_STACK_BUFFER_TOO_SMALL)
        *p = r.get<pmc_item_stack>();
      if (!rc)
        r.take(e, p->enchantment_count * sizeof(*e));
      return rc;
    };
    api.inventory_stack_replace = [](void* host, Text name, int slot, const pmc_item_stack* p,
                                     const pmc_item_enchantment* e, uint32_t n,
                                     uint64_t* receipt) -> int {
      if (!p || p->struct_size < sizeof(*p) || n > 32 || (n && !e) || !receipt)
        return PMC_STACK_INVALID;
      Frame f(Op::inventory_stack_replace, name, slot, n, *p);
      f.append(e, n * sizeof(*e));
      auto r = invoke(host, std::move(f));
      int rc = r.get<int>();
      if (rc >= 0)
        *receipt = r.get<uint64_t>();
      return rc;
    };
    api.command_tree = [](void* host, const pmc_command_tree* t) {
      if (!t || t->struct_size < sizeof(*t) || !t->callback || t->alias_count > 16 ||
          t->node_count > 256 || (t->alias_count && !t->aliases) || (t->node_count && !t->nodes))
        return -1;
      Frame f(Op::command_tree, cookie(t->callback, t->plugin_data), t->name, t->flags, t->op_level,
              t->permission, t->alias_count, t->node_count);
      for (uint32_t i = 0; i < t->alias_count; ++i)
        f.put(t->aliases[i]);
      auto* next = reinterpret_cast<const unsigned char*>(t->nodes);
      for (uint32_t i = 0; i < t->node_count; ++i) {
        uint32_t stride;
        std::memcpy(&stride, next, sizeof(stride));
        if (stride < sizeof(pmc_command_node) || stride > 4096)
          return -1;
        pmc_command_node node{};
        std::memcpy(&node, next, sizeof(node));
        next += stride;
        node.struct_size = sizeof(node);
        f.write(node, node.name);
      }
      return invoke(host, std::move(f)).get<int>();
    };
  }
  void dispatch(Op op, Frame& f);
};
thread_local Channel* Guest::stream = nullptr;
thread_local Guest* Guest::active = nullptr;

void Guest::dispatch(Op op, Frame& f) {
  Frame out(Op::Done);
  try {
    switch (op) {
    case Op::Open: {
      Text path = f.get<Text>();
      Text entry = f.get<Text>();
#ifdef _WIN32
      auto library = std::filesystem::absolute(std::filesystem::u8path(path));
      handle = LoadLibraryExW(library.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      if (!handle)
        throw Error("LoadLibraryExW failed with error " + std::to_string(GetLastError()));
      auto fn = reinterpret_cast<const pmc_plugin* (*)()>(
          GetProcAddress(static_cast<HMODULE>(handle), entry));
#else
      handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
      if (!handle)
        throw Error(dlerror());
      auto fn = reinterpret_cast<const pmc_plugin* (*)()>(dlsym(handle, entry));
#endif
      if (!fn)
        throw Error(std::string("no '") + entry + "' symbol");
      auto* p = fn();
      if (!p)
        throw Error(std::string(entry) + " returned null");
      uint32_t n;
      std::memcpy(&n, p, sizeof(n));
      if (n < offsetof(pmc_plugin, name) + sizeof(p->name))
        throw Error("descriptor struct_size " + std::to_string(n) +
                    " is too small to contain the ABI version and plugin name");
      // Each pointer is copied only if its complete slot is available.
      plugin.struct_size = n;
      plugin.abi_version = p->abi_version;
#define SLOT(name)                                                                                 \
  if (n >= offsetof(pmc_plugin, name) + sizeof(p->name))                                           \
  plugin.name = p->name
      SLOT(name);
      SLOT(version);
      SLOT(on_load);
      SLOT(on_enable);
      SLOT(on_disable);
      SLOT(on_unload);
#undef SLOT
      out.write(plugin.abi_version, plugin.name, plugin.version, uint8_t(!!plugin.on_enable),
                uint8_t(!!plugin.on_disable), uint8_t(!!plugin.on_unload));
      break;
    }
    case Op::Load:
      out.put(plugin.on_load ? plugin.on_load(&api, &data) : 0);
      break;
    case Op::Enable:
      plugin.on_enable(data);
      break;
    case Op::Disable:
      plugin.on_disable(data);
      break;
    case Op::Unload:
      plugin.on_unload(data);
      break;
    case Op::Close:
      if (handle)
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
      break;
    default: {
      auto c = f.get<Cookie>();
      auto d = reinterpret_cast<void*>(c.data);
      if (op == Op::Task)
        reinterpret_cast<pmc_task_fn>(c.fn)(d);
      else if (op == Op::Entity) {
        auto e = f.get<pmc_entity>();
        reinterpret_cast<pmc_entity_fn>(c.fn)(d, &e);
      } else if (op == Op::Command) {
        auto cmd = f.get<pmc_command>();
        cmd.name = f.get<Text>();
        cmd.player = f.get<Text>();
        auto args = arguments(f, cmd.argc);
        cmd.argv = args.data();
        reinterpret_cast<pmc_command_fn>(c.fn)(d, &cmd);
      } else if (op == Op::Event) {
        auto e = f.get<pmc_event>();
        e.player = f.get<Text>();
        e.message = f.get<Text>();
        e.block = f.get<Text>();
        e.previous = f.get<Text>();
        e.item = f.get<Text>();
        e.entity_type = f.get<Text>();
        e.killer_name = f.get<Text>();
        e.damage_type = f.get<Text>();
        // A throwing listener still contributes its cancellation decision.
        try {
          reinterpret_cast<pmc_event_fn>(c.fn)(d, &e);
          out.put(e.cancel);
        } catch (const std::exception& error) {
          out = Frame(Op::Exception, error.what(), e.cancel);
        } catch (...) {
          out = Frame(Op::Exception, "plugin threw", e.cancel);
        }
      } else if (op == Op::Suggest) {
        auto q = f.get<pmc_command_suggestion_request>();
        q.player = f.get<Text>();
        q.input = f.get<Text>();
        q.partial = f.get<Text>();
        auto args = arguments(f, q.completed_count);
        q.completed_arguments = args.data();
        auto list = f.get<pmc_command_suggestion_list>();
        int rc = reinterpret_cast<pmc_command_suggestions_fn>(c.fn)(d, &q, &list);
        out.write(rc, list);
      } else
        throw Error("unknown worker operation");
    }
    }
  } catch (const std::exception& e) {
    out = Frame(Op::Exception, e.what());
  } catch (...) {
    out = Frame(Op::Exception, "plugin threw");
  }
  stream->send_frame(out);
}
struct RemoteException : Error {
  using Error::Error;
};
struct Process final : Worker {
  Channel main_stream, background;
  std::atomic<bool> failed{false};
  static thread_local Channel* current;
  struct Binding {
    Process* owner;
    Cookie id;
  };
  std::map<std::pair<uintptr_t, uintptr_t>, Binding> bindings;
  std::mutex bindings_mutex;
  const pmc_host_api& api;
  std::string name, version;
  pmc_plugin descriptor{};
  explicit Process(const pmc_host_api& a) : api(a) {}
  ~Process() override {
    if (main_stream.connected() && !failed)
      try {
        call(Frame(Op::Close));
      } catch (...) {
      }
  }
  Frame call(Frame request, pmc_reply* reply = nullptr, bool async = false, int* cancel = nullptr) {
    auto& channel = async || current == &background ? background : main_stream;
    std::lock_guard lock(channel.mutex);
    auto& depth = channel.depth;
    if (failed)
      throw Error("native worker unavailable");
    if (!depth) {
      // Enable can stage initialization while the installed version still serves players.
      Op op{};
      std::memcpy(&op, request.bytes.data(), sizeof(op));
      channel.deadline = Clock::now() + std::chrono::seconds(op == Op::Enable ? 15 : 2);
    }
    struct Scope {
      unsigned& depth;
      Channel* saved;
      ~Scope() {
        current = saved;
        --depth;
      }
    } scope{depth, current};
    current = &channel;
    ++depth;
    try {
      if (depth > 16)
        throw Error("native IPC recursion limit");
      channel.send_frame(request);
      for (;;) {
        auto f = channel.receive();
        auto op = f.get<Op>();
        if (op == Op::Done)
          return f;
        if (op == Op::Exception) {
          auto reason = f.get<Text>();
          if (cancel && f.pos < f.bytes.size())
            *cancel = f.get<int>();
          throw RemoteException(reason ? reason : "plugin threw");
        }
        Frame result(Op::Done);
        serve(op, f, result, reply);
        channel.send_frame(result);
      }
    } catch (const RemoteException&) {
      throw;
    } catch (const std::exception& e) {
      if (!failed.exchange(true)) {
        main_stream.terminate();
        if (on_failure)
          on_failure();
        mc::log::error("plugins: ", name, ": ", e.what(), "; worker stopped");
      }
      throw;
    }
  }
  const pmc_plugin* open(const std::filesystem::path& library, const std::string& entry) override {
    main_stream.start(background);
    const auto path = library.u8string();
    auto r = call(Frame(Op::Open, reinterpret_cast<Text>(path.c_str()), entry.c_str()));
    descriptor.struct_size = sizeof(descriptor);
    descriptor.abi_version = r.get<uint32_t>();
    if (auto s = r.get<Text>()) {
      name = s;
      descriptor.name = name.c_str();
    }
    if (auto s = r.get<Text>()) {
      version = s;
      descriptor.version = version.c_str();
    }
    descriptor.on_load = [](const pmc_host_api*, void** d) {
      return static_cast<Process*>(*d)->call(Frame(Op::Load)).get<int>();
    };
    if (r.get<bool>())
      descriptor.on_enable = [](void* d) { static_cast<Process*>(d)->call(Frame(Op::Enable)); };
    if (r.get<bool>())
      descriptor.on_disable = [](void* d) { static_cast<Process*>(d)->call(Frame(Op::Disable)); };
    if (r.get<bool>())
      descriptor.on_unload = [](void* d) { static_cast<Process*>(d)->call(Frame(Op::Unload)); };
    return &descriptor;
  }
  static void event(void* d, pmc_event* e) {
    auto& b = *static_cast<Binding*>(d);
    auto r = b.owner->call(Frame(Op::Event, b.id, *e, e->player, e->message, e->block, e->previous,
                                 e->item, e->entity_type, e->killer_name, e->damage_type),
                           e->reply, false, &e->cancel);
    e->cancel = r.get<int>();
  }
  static void command(void* d, pmc_command* cmd) {
    auto& b = *static_cast<Binding*>(d);
    Frame f(Op::Command, b.id, *cmd, cmd->name, cmd->player);
    for (int i = 0; i < cmd->argc; ++i)
      f.put(cmd->argv[i]);
    b.owner->call(std::move(f), cmd->reply);
  }
  static int suggest(void* d, const pmc_command_suggestion_request* q,
                     pmc_command_suggestion_list* list) {
    auto& b = *static_cast<Binding*>(d);
    Frame f(Op::Suggest, b.id, *q, q->player, q->input, q->partial);
    for (uint32_t i = 0; i < q->completed_count; ++i)
      f.put(q->completed_arguments[i]);
    f.put(*list);
    auto r = b.owner->call(std::move(f));
    int rc = r.get<int>();
    *list = r.get<pmc_command_suggestion_list>();
    return rc;
  }
  static void task(void* d) {
    auto& b = *static_cast<Binding*>(d);
    b.owner->call(Frame(Op::Task, b.id));
  }
  static void async_task(void* d) {
    auto& b = *static_cast<Binding*>(d);
    b.owner->call(Frame(Op::Task, b.id), nullptr, true);
  }
  static void entity(void* d, const pmc_entity* e) {
    auto& b = *static_cast<Binding*>(d);
    b.owner->call(Frame(Op::Entity, b.id, *e));
  }
  template <class R, class... A> void simple(R (*fn)(void*, A...), void* h, Frame& f, Frame& out) {
    std::tuple<A...> args{f.get<A>()...};
    std::apply(
        [&](auto... a) {
          if constexpr (std::is_void_v<R>)
            fn(h, a...);
          else
            out.put(fn(h, a...));
        },
        args);
  }
  void serve(Op op, Frame& f, Frame& out, pmc_reply* reply);
};

thread_local Channel* Process::current = nullptr;

void Process::serve(Op op, Frame& f, Frame& out, pmc_reply* reply) {
  if (f.pos >= f.bytes.size())
    throw Error("missing native host token");
  void* h = f.bytes.back() ? api.host : nullptr;
  f.bytes.pop_back();
  switch (op) {
#define SIMPLE(name)                                                                               \
  case Op::name:                                                                                   \
    simple(api.name, h, f, out);                                                                   \
    return;
#define SPECIAL(name)
#include "native_slots.inc"
#undef SPECIAL
#undef SIMPLE
  case Op::reply:
    if (reply)
      api.reply(h, reply, f.get<Text>());
    return;
  case Op::player_get: {
    pmc_player p{};
    p.struct_size = f.get<uint32_t>();
    int rc = api.player_get(h, f.get<Text>(), &p);
    out.write(rc, p);
    return;
  }
  case Op::inventory_get: {
    pmc_item p{};
    p.struct_size = f.get<uint32_t>();
    Text n = f.get<Text>();
    int rc = api.inventory_get(h, n, f.get<int>(), &p);
    out.write(rc, p);
    return;
  }
  case Op::entity_get:
  case Op::entity_find: {
    pmc_entity p{};
    p.struct_size = f.get<uint32_t>();
    int rc = op == Op::entity_get ? api.entity_get(h, f.get<int>(), &p)
                                  : api.entity_find(h, f.get<Text>(), &p);
    out.write(rc, p);
    return;
  }
  case Op::world_block:
  case Op::world_biome: {
    int x = f.get<int>(), y = f.get<int>(), z = f.get<int>();
    uint32_t n = f.get<uint32_t>();
    if (n > max_frame / 2)
      throw Error("native block buffer too large");
    std::vector<char> text(n + 1);
    int rc =
        (op == Op::world_block ? api.world_block : api.world_biome)(h, x, y, z, text.data(), n);
    out.write(rc, static_cast<Text>(text.data()));
    return;
  }
  case Op::inventory_stack_get:
  case Op::inventory_stack_replace: {
    Text name = f.get<Text>();
    int slot = f.get<int>();
    uint32_t n = f.get<uint32_t>();
    Enchants e{};
    if (n > e.size())
      throw Error("invalid enchantment count");
    if (op == Op::inventory_stack_get) {
      pmc_item_stack p{};
      p.struct_size = sizeof(p);
      int rc = api.inventory_stack_get(h, name, slot, &p, e.data(), n);
      out.write(rc, p, e);
    } else {
      auto p = f.get<pmc_item_stack>();
      f.take(e.data(), n * sizeof(e[0]));
      uint64_t receipt = 0;
      int rc = api.inventory_stack_replace(h, name, slot, &p, e.data(), n, &receipt);
      out.write(rc, receipt);
    }
    return;
  }
  case Op::entities: {
    Binding b{this, f.get<Cookie>()};
    out.put(api.entities(h, entity, &b));
    return;
  }
  default:
    break;
  }
  const auto id = f.get<Cookie>();
  Binding* b;
  {
    std::lock_guard lock(bindings_mutex);
    auto key = std::make_pair(id.fn, id.data);
    if (bindings.size() >= 65536 && !bindings.contains(key))
      throw Error("native registration limit");
    b = &bindings.try_emplace(key, Binding{this, id}).first->second;
  }
  switch (op) {
  case Op::on:
    out.put(api.on(h, f.get<uint32_t>(), event, b));
    break;
  case Op::schedule: {
    auto delay = f.get<uint32_t>();
    out.put(api.schedule(h, delay, f.get<uint32_t>(), task, b));
    break;
  }
  case Op::schedule_async:
    out.put(api.schedule_async(h, async_task, b));
    break;
  case Op::command_suggestions:
    out.put(api.command_suggestions(h, f.get<Text>(), suggest, b));
    break;
  case Op::command:
  case Op::command_level:
  case Op::command_permission: {
    Text n = f.get<Text>(), u = f.get<Text>();
    if (op == Op::command)
      out.put(api.command(h, n, u, command, b));
    else if (op == Op::command_level)
      out.put(api.command_level(h, n, u, f.get<int>(), command, b));
    else
      out.put(api.command_permission(h, n, u, f.get<Text>(), command, b));
    break;
  }
  case Op::command_tree: {
    pmc_command_tree t{};
    t.struct_size = sizeof(t);
    t.name = f.get<Text>();
    t.flags = f.get<uint32_t>();
    t.op_level = f.get<int>();
    t.permission = f.get<Text>();
    t.alias_count = f.get<uint32_t>();
    t.node_count = f.get<uint32_t>();
    if (t.alias_count > 16 || t.node_count > 256)
      throw Error("invalid native command tree");
    auto aliases = arguments(f, t.alias_count);
    t.aliases = aliases.data();
    std::vector<pmc_command_node> nodes(t.node_count);
    for (auto& node : nodes) {
      node = f.get<pmc_command_node>();
      node.struct_size = sizeof(node);
      node.name = f.get<Text>();
    }
    t.nodes = nodes.data();
    t.callback = command;
    t.plugin_data = b;
    out.put(api.command_tree(h, &t));
    break;
  }
  default:
    throw Error("unknown native host operation");
  }
}
bool enabled = false;
} // namespace
void enable() {
  enabled = true;
}
std::unique_ptr<Worker> create(const pmc_host_api& api) {
  if (enabled)
    return std::make_unique<Process>(api);

  return {};
}
int run(int argc, char** argv) {
  try {
#ifdef _WIN32
    if (argc != 4)
      return 1;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    auto main_fd = reinterpret_cast<HANDLE>(std::stoull(argv[2]));
    auto async_fd = reinterpret_cast<HANDLE>(std::stoull(argv[3]));
    for (auto h : {main_fd, async_fd})
      if (GetFileType(h) != FILE_TYPE_PIPE || !SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0))
        return 1;
#else
    if (argc != 2)
      return 1;
    (void)argv;
    constexpr int main_fd = 3, async_fd = 4;
    for (auto fd : {main_fd, async_fd})
      if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        return 1;
#endif
    Guest guest;
    guest.initialize();
    auto dispatch = [&guest](Channel::Endpoint fd) {
      Channel channel;
      channel.fd = fd;
      Guest::stream = &channel;
      Guest::active = &guest;
      try {
        for (;;) {
          auto f = channel.receive();
          auto op = f.get<Op>();
          guest.dispatch(op, f);
          // Host retirement drains both streams before closing the library.
          // Exit without running destructors concurrently with the reader.
          if (op == Op::Close)
            std::_Exit(0);
        }
      } catch (...) {
        std::_Exit(1);
      }
    };
    std::thread(dispatch, async_fd).detach();
    dispatch(main_fd);
    return 1;
  } catch (...) {
    return 1;
  }
}
} // namespace mc::plugins::worker
