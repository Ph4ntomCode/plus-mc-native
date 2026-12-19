#!/usr/bin/env python3
"""Exercise real native worker failures without taking down a live session."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

import native_toolchain
import plugin_test
import plugin_loader_test
import wire_client

SOURCE = r'''
#include "pluginapi/plugin.h"
#include <cstdlib>
#include <thread>
#include <chrono>
#include <csignal>
#if MODE == 6 || MODE == 7
#include <string>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#endif
#ifndef CHILD_EXE
#define CHILD_EXE ""
#endif
#ifndef CHILD_PID_FILE
#define CHILD_PID_FILE ""
#endif
static const pmc_host_api* api;
static void command(void*, pmc_command* cmd) {
  if (MODE == 1) std::raise(SIGABRT);
  if (MODE == 2) for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
  api->reply(api->host, cmd->reply, "survivor answered");
}
static void blocked(void*) {
  for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}
static void queued(void*) {
  api->log(api->host, PMC_LOG_ERROR, "stale async callback ran");
}
static void enable(void*) {
  if (MODE == 5) {
    api->schedule_async(api->host, blocked, nullptr);
    api->schedule_async(api->host, queued, nullptr);
  }
}
#if MODE == 6 || MODE == 7
static void spawn_child() {
#ifdef _WIN32
  std::string command = std::string("\"") + CHILD_EXE + "\" \"" + CHILD_PID_FILE + "\"";
  for (char& c : command) if (c == '/') c = '\\';
  STARTUPINFOA si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessA(nullptr, &command[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                      nullptr, nullptr, &si, &pi)) {
    api->log(api->host, PMC_LOG_ERROR, "child process creation failed");
    return;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
#else
  const pid_t pid = fork();
  if (pid < 0) {
    api->log(api->host, PMC_LOG_ERROR, "child process fork failed");
    return;
  }
  if (pid == 0) {
    execl(CHILD_EXE, CHILD_EXE, CHILD_PID_FILE, static_cast<char*>(nullptr));
    _exit(127);
  }
#endif
}
static void hook_child(void*, pmc_event*) {
  static bool spawned = false;
  if (spawned) return;
  spawned = true;
  spawn_child();
#if MODE == 6
  // The hook now exceeds the worker's two-second deadline; the host must stop
  // the worker and every child it started.
  for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
#endif
}
#endif
static int load(const pmc_host_api* a, void**) {
  api = a;
#if MODE == 6
  return a->on(a->host, PMC_EVENT_TICK, hook_child, nullptr);
#elif MODE == 7
  return a->on(a->host, PMC_EVENT_SERVER_START, hook_child, nullptr);
#else
  return a->command(a->host, NAME, NAME, command, nullptr);
#endif
}
static void disable(void*) {
  if (MODE == 4) for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}
static const pmc_plugin plugin{sizeof(pmc_plugin), PMC_PLUGIN_ABI_VERSION, NAME,
  "1.0.0", nullptr, nullptr, load, enable, disable, nullptr};
PMC_PLUGIN_EXPORT const pmc_plugin* pmc_plugin_entry() {
  if (MODE == 3) std::_Exit(73);
  return &plugin;
}
'''

CHILD_SOURCE = r'''
#include <chrono>
#include <fstream>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
int main(int argc, char** argv) {
  if (argc != 2) return 2;
  std::ofstream out(argv[1], std::ios::binary);
#ifdef _WIN32
  out << GetCurrentProcessId();
#else
  out << getpid();
#endif
  out << "\n";
  out.close();
  for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
  return 0;
}
'''


def c_string(path):
    return json.dumps(str(path).replace("\\", "/"))


def compile_child(compiler, root):
    source = root / "child.cpp"
    source.write_text(CHILD_SOURCE, encoding="utf-8")
    executable = root / ("child.exe" if os.name == "nt" else "child")
    if native_toolchain.msvc_driver(compiler):
        command = [str(compiler), "/nologo", "/EHsc", "/std:c++20", str(source),
                   "/Fe:" + str(executable)]
    else:
        command = [str(compiler), "-std=c++20", str(source), "-o", str(executable)]
    result = subprocess.run(command, capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=120)
    if result.returncode or not executable.is_file():
        raise RuntimeError(f"child fixture compile failed ({result.returncode}): "
                           f"{command!r}\n{result.stdout}{result.stderr}")
    return executable


def pid_alive(pid):
    if os.name == "nt":
        import ctypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.restype = ctypes.c_void_p
        kernel32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
        kernel32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ulong)]
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not handle:
            return False
        try:
            code = ctypes.c_ulong()
            ok = kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
            return bool(ok) and code.value == 259  # STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    try:
        status = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
        if ") Z " in status:
            return False
    except OSError:
        pass
    return True


def wait_dead(pid, timeout=5.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if not pid_alive(pid):
            return True
        time.sleep(0.05)
    return not pid_alive(pid)


def wait_pid_file(path, timeout=8.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            text = path.read_text(encoding="utf-8").strip()
        except OSError:
            text = ""
        if text:
            return int(text)
        time.sleep(0.01)
    raise AssertionError(f"child fixture did not write its pid file: {path}")


def kill_pid(pid):
    if os.name == "nt":
        import ctypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.restype = ctypes.c_void_p
        kernel32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
        kernel32.TerminateProcess.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        handle = kernel32.OpenProcess(0x0001, False, pid)  # PROCESS_TERMINATE
        if handle:
            try:
                kernel32.TerminateProcess(handle, 1)
            finally:
                kernel32.CloseHandle(handle)
        return
    try:
        os.kill(pid, signal.SIGKILL)
    except OSError:
        pass


def write_plugin(root, compiler, mode, name, child=None, pid_file=None):
    plugin = root / "plugins" / name
    plugin.mkdir(parents=True)
    source = root / f"{name}.cpp"
    defines = f'#define MODE {mode}\n#define NAME "{name}"\n'
    if child is not None:
        defines += (f"#define CHILD_EXE {c_string(child)}\n"
                    f"#define CHILD_PID_FILE {c_string(pid_file)}\n")
    source.write_text(defines + SOURCE, encoding="utf-8")
    native_toolchain.compile_module(compiler, source, Path(__file__).resolve().parents[1] / "src",
                                    plugin / (name + native_toolchain.module_suffix()))
    (plugin / "+mc-plugin.toml").write_text(
        f'name = "{name}"\nversion = "1.0.0"\napi = 1\nlibrary = "{name}"\n',
        encoding="utf-8")


def run_hooks(server, compiler, root):
    """Hook callbacks run in the native worker; their child processes must die
    when the hook times out and when the worker is cancelled at shutdown."""
    child = compile_child(compiler, root)
    timeout_pid_file = root / "hooktimeout.pid"
    cancel_pid_file = root / "hookcancel.pid"
    write_plugin(root, compiler, 6, "hooktimeout", child, timeout_pid_file)
    write_plugin(root, compiler, 7, "hookcancel", child, cancel_pid_file)
    log = root / "server.log"
    pids = []
    stopped = None
    proc, handle = plugin_loader_test.start(str(server), str(root / "plugins"), str(log),
                                            wire_client.server_env(None))
    try:
        plugin_loader_test.wait_for_log(log, "plugins: enabled hookcancel")
        plugin_loader_test.wait_for_log(log, "listening on")
        timeout_pid = wait_pid_file(timeout_pid_file)
        cancel_pid = wait_pid_file(cancel_pid_file)
        pids = [timeout_pid, cancel_pid]
        # Both children must be alive while their worker still runs. The timeout
        # hook blocks the tick thread for two seconds before the host stops it.
        assert pid_alive(timeout_pid), f"hooktimeout child {timeout_pid} was not alive before timeout"
        assert pid_alive(cancel_pid), f"hookcancel child {cancel_pid} was not alive"
        plugin_loader_test.wait_for_log(log, "hooktimeout: native worker timeout", timeout=8)
        assert wait_dead(timeout_pid), f"timed-out hook child {timeout_pid} survived"
        print("PASS hook timeout kills worker descendants", flush=True)
        assert pid_alive(cancel_pid), f"hookcancel child {cancel_pid} died before shutdown"
        stopped = plugin_loader_test.stop(proc, handle)
        content = log.read_text(errors="replace")
        assert stopped == 0, f"server shutdown failed ({stopped}): {content[-3000:]}"
        assert "plugins: unloaded hookcancel" in content, content[-3000:]
        assert wait_dead(cancel_pid), f"cancelled hook child {cancel_pid} survived worker shutdown"
        print("PASS worker cancellation kills hook descendants", flush=True)
        print("PASS native worker hook child-process tests")
    except BaseException:
        if stopped is None:
            try:
                plugin_loader_test.stop(proc, handle)
            except BaseException:
                pass
        for pid in pids:
            if pid_alive(pid):
                kill_pid(pid)
        raise


def main():
    if len(sys.argv) < 4:
        raise SystemExit(f"usage: {sys.argv[0]} <server> [--smoke|--hooks|<data>] <compiler>")
    flag = sys.argv[2]
    smoke = flag == "--smoke"
    hooks = flag == "--hooks"
    if smoke or hooks:
        server = Path(sys.argv[1]).resolve()
        # Do not resolve the compiler path: `/usr/bin/clang++` can be a symlink
        # to `clang`, and clang only links libstdc++ when argv[0] keeps the
        # `++` driver name. Resolving it breaks standalone C++ child builds.
        compiler = Path(sys.argv[3]).absolute()
        data = None
    else:
        server, data, compiler = (Path(x).resolve() for x in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix='native-worker-') as tmp:
        root = Path(tmp)
        if hooks:
            run_hooks(server, compiler, root)
            return
        for mode, name in enumerate(('survivor', 'crashprobe', 'hangprobe', 'entryprobe',
                                     'stopprobe', 'asyncprobe')):
            if smoke and mode in (1, 2):
                continue
            write_plugin(root, compiler, mode, name)
        log = root / 'server.log'
        if smoke:
            proc, handle = plugin_loader_test.start(str(server), str(root / 'plugins'), str(log),
                                                    wire_client.server_env(None))
            try:
                for marker in ('entryprobe: load failed', 'plugins: enabled survivor', 'listening on',
                               'asyncprobe: native worker timeout'):
                    plugin_loader_test.wait_for_log(log, marker)
                assert proc.poll() is None
            finally:
                code = plugin_loader_test.stop(proc, handle)
            content = log.read_text(errors='replace')
            assert code == 0 and 'stopprobe: native worker timeout' in content, content[-3000:]
            assert 'stale async callback ran' not in content
            print('PASS entry exit, async timeout, queued callback retirement and shutdown timeout')
            return
        proc, port = plugin_test.start(str(server), str(data), ['--plugins', str(root / 'plugins')],
                                       str(log), dict(os.environ, PLUSMC_AUTOSAVE_SECS='0'))
        bot = None
        try:
            plugin_test.wait_for_log(log, 'entryprobe: load failed')
            bot = plugin_test.Bot('WorkerProbe', port)
            bot.join()
            for name, reason in [('crashprobe', 'disconnected'), ('hangprobe', 'timeout')]:
                start = time.monotonic()
                bot.send_chat('/' + name)
                plugin_test.wait_for_log(log, f'{name}: native worker {reason}', timeout=8)
                bot.send_chat('/survivor')
                plugin_test.wait_for_chat(bot, lambda s: 'survivor answered' in s, what=name)
                assert time.monotonic() - start < 10
                assert proc.poll() is None
        finally:
            if bot:
                bot.close()
            code, content = plugin_test.stop(proc, str(log))
            assert code == 0, content[-3000:]
        assert 'stopprobe: native worker timeout' in content, content[-3000:]
        assert 'asyncprobe: native worker timeout' in content, content[-3000:]
        assert 'stale async callback ran' not in content
        print('PASS entry exit, command abort, command timeout, healthy peer and shutdown timeout')


if __name__ == '__main__':
    main()
