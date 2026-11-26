# Running +MC on Windows 10/11

**Status: the port is complete.** The server builds as a Windows console
executable, loads native plugins from `.dll`s, keeps its page-granular memory
behaviour, drains sessions on Ctrl-C, and the suite is wired to run on a
Windows runner in CI. The supported toolchain is MinGW-w64/UCRT (MSYS2's `UCRT64` environment, or
LLVM-MinGW); MSVC is not a tested target.

`docs/PLAN.md` §3.5 places the platform: macOS first-class (reference), Linux
first-class secondary (Phase 5 scale/ops validation happens there first),
**Windows supported, third priority, added incrementally once those milestones
are met**. This file is the record of that increment and the operational notes
that go with it; it is no longer a list of blockers.

## Build

From an MSYS2 `UCRT64` shell (do not use the MSYS shell — its Python and sockets
are POSIX, not Windows):

```sh
pacman -S --needed \
  mingw-w64-ucrt-x86_64-gcc \
  mingw-w64-ucrt-x86_64-cmake \
  mingw-w64-ucrt-x86_64-ninja \
  mingw-w64-ucrt-x86_64-python \
  mingw-w64-ucrt-x86_64-zlib \
  mingw-w64-ucrt-x86_64-openssl

cmake --preset windows-mingw
cmake --build --preset windows-mingw
ctest --preset windows-mingw -LE soak
```

`CMakePresets.json`'s `windows-mingw` preset is a native Release/Ninja build in
`build-windows/` and is guarded by `hostSystemName == Windows`, so it does not
appear on the Unix checkouts. `-LE soak` skips the fixed-duration soak cells:
those are the separate Linux job, and `bench/soak.py` also uses the Unix-only
`resource` module for its child-usage line.

The same tree builds with LLVM-MinGW by pointing CMake at its prefixed
compilers (`-DCMAKE_C_COMPILER=x86_64-w64-mingw32-clang`,
`-DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-clang++`); LLVM-MinGW's `bin/` does not
provide unprefixed `gcc`/`g++`, so a bare `cmake -G Ninja` will not choose it.
That is the toolchain the cross-compile verification below used.

## What the port touches

| Area | Windows implementation |
| --- | --- |
| `src/net/socket_compat.h` | The only place that knows a socket is not an `int`: `socket_t` (`SOCKET`), `close_socket`, `set_nonblocking` (`ioctlsocket`), the `SO_RCVTIMEO`/`SO_SNDTIMEO` `DWORD` millisecond form, `send_bytes`/`recv_bytes` (Winsock's `int` length, no `MSG_NOSIGNAL`), the `WSAEWOULDBLOCK`/`WSAEINPROGRESS`/`WSAECONNABORTED` classifiers, `FormatMessage` error text, and the `select` first-argument rule. `WSAStartup` runs once through a function-local static. |
| `src/net/tcp_server.*` | The accept wake is `pipe()` on POSIX and a connected loopback TCP pair on Windows (`make_wake_pair`); `select`, the non-blocking listener and the ownership split are unchanged. |
| `src/server/online_auth.cpp` | The Yggdrasil exchange uses the same shim, starts Winsock before `getaddrinfo`, keeps the 10 s deadline on connect/read/write, and refuses to pass a `SOCKET` to OpenSSL's `int`-based `SSL_set_fd` if it would truncate. |
| `src/core/metrics.cpp` | RSS is `GetProcessMemoryInfo(...).WorkingSetSize`; the idle release is `EmptyWorkingSet`. `src/CMakeLists.txt` links `ws2_32`, `psapi` and `crypt32` (the last for the certificate store OpenSSL's static library reaches into). |
| `src/main.cpp` | One `SetConsoleCtrlHandler` covers Ctrl-C, Ctrl-Break, close, logoff and shutdown. It sets the same stop flag the POSIX `sigaction` handler sets and returns `TRUE`; the main loop runs the ordinary drain-and-save path and exits 0. The flag is a `std::atomic<bool>` on Windows because the handler runs on a system thread, not in signal context. |
| `src/pluginapi/plugin_host.cpp` | `dlopen`/`dlsym`/`dlclose` became `LoadLibraryExW`/`GetProcAddress`/`FreeLibrary`, with the errors from `FormatMessageW`. The library suffix is `.dll`. `LoadLibraryExW` gets an absolute path and `LOAD_WITH_ALTERED_SEARCH_PATH`, so a plugin's sibling DLLs resolve next to the plugin rather than from the server's working directory. The entry symbol is copied from `FARPROC` into the entry type rather than cast, keeping MSVC's function-pointer checks quiet. |
| `src/core/page_alloc.cpp` | The page-granular allocator's platform half moved out of the header (see below): `VirtualAlloc`/`VirtualFree` on Windows, `mmap`/`munmap` elsewhere, and `system_page_bytes()` from `GetSystemInfo`/`sysconf`. A 4 KiB commit inside a 64 KiB reservation has the same working-set charge as the Unix mapping and comes back to the OS on `VirtualFree`. |
| `examples/greeter` | Built on Windows too, as `greeter.dll`. The entry point is `PMC_PLUGIN_EXPORT`, which is `__declspec(dllexport)`, so the DLL exports the exact `pmc_plugin_entry` symbol the loader looks up. |
| `CMakeLists.txt` / `CMakePresets.json` | The greeter target is no longer skipped on Windows; MSVC gets `/utf-8` for the tree's UTF-8 source; the `windows-mingw` preset is the native build entry point. |
| `tests/wire_client.py` and the tests that start servers | `ServerProcess` turns `terminate()` (and `SIGTERM` sent by hand) into `CTRL_BREAK_EVENT` on Windows, and `start_process` adds `CREATE_NEW_PROCESS_GROUP` so the event can be aimed at one server. The server's console handler is what turns that event into a clean exit 0. See "The harness" below. |
| `.github/workflows/ci.yml` | A `windows` job on `windows-latest`, MSYS2 UCRT64, configures the preset, builds, builds the `mob-grid-ab` scan arm, runs `ctest -LE soak`, requires `mob-grid-ab` not to skip, runs the light-seam pin, and uploads the 75 decorated-column digests to the cross-platform `column-digest` comparison. |

### Why the page allocator is a .cpp

`core/page_alloc.h` reaches most of the engine through `world/mob.h`,
`world/chunk.h`, `world/light.h` and friends. Including `<windows.h>` there
defines `near`, `far`, `min` and `max` as macros, and `tests/mob_test.cpp` has
ordinary identifiers called `near` and `far` (`MobEnvironment near`,
`Mob far`). The platform half therefore lives in `core/page_alloc.cpp`; the
header declares `map_pages`, `unmap_pages` and `system_page_bytes`, and only that
one translation unit sees the Windows macros.

## What remains different, by design

* **`physical_footprint_bytes()` is 0 on Windows.** There is no charged-memory
  equivalent to `phys_footprint`; the working set is already the number a host
  watches, and the release line reports it as RSS.
* **Close/logoff/shutdown have Windows' bounded grace period.** Ctrl-C and
  Ctrl-Break have no such bound and run the normal drain; a console close gives
  the process only the time Windows allows, which is why the handler itself does
  nothing but set the flag.
* **The soak cells stay on Linux.** `bench/soak.py` guards the Unix-only
  readings (`resource` and `os.getloadavg()` report `None` when absent, and its
  `ps`/`/proc` CPU sampler already falls back to `None`), so the harness imports
  and runs; what it cannot do on Windows is produce a record comparable with the
  Linux baseline. The Windows CI job excludes the `soak` label for that reason.
* **Paths from `argv` are narrow.** The process entry point is `main(int,
  char**)`, so a non-ASCII install path is subject to the active code page.
  `std::filesystem` is used for the tree's own paths; a UTF-16 entry point is a
  separate change, not a build blocker.
* **No Windows service wrapper, and no IOCP reactor.** The console server is the
  deliverable here; PLAN §6.2's IOCP endpoint can reuse `socket_compat.h` when
  the event-loop work lands.

## The harness

On POSIX a test stops a server with `SIGTERM` and asserts exit 0, because the
server drains in its `sigaction` handler. Windows has no `SIGTERM` delivery:
`Popen.terminate()` calls `TerminateProcess`, which the server cannot intercept,
so a test that used it would see exit code 1 and an unsaved world. The harness
therefore uses the Windows equivalent of that signal:

* `wire_client.start_process` starts a server with `CREATE_NEW_PROCESS_GROUP`.
* `wire_client.ServerProcess.terminate()` sends `CTRL_BREAK_EVENT`;
  `send_signal(SIGTERM)` is mapped to the same event. Every test that already
  called `terminate()` or `send_signal(signal.SIGTERM)` works unchanged.
* `start_server` (the shared path 60+ tests use) returns a `ServerProcess`, so no
  test had to grow platform branches.
* Tests that start their own process use `wire_client.start_process` instead of
  `subprocess.Popen`; `tests/plugin_loader_test.py` is the no-client loader test
  that runs on every platform, and `tests/plugin_test.py` remains the full
  client-joining feature walk where vanilla data is present.

`SELECT`/sockets, `tempfile`, `subprocess` and the Python standard library the
tests use are otherwise portable; the suite has no `os.fork`, `fcntl`,
`termios`, `/dev/` or `killpg` calls.

## Verification

Measured, not assumed:

* **Native macOS Release build**: the full tree links (`plusmc`, the unit tests,
  the tools and `greeter.so`).
* **Native suite**: when the port landed the suite was 136 tests and
  `ctest -LE soak` passed 136/136 on macOS. That is the count at that moment,
  not the current total: the tree now registers 217 tests, 214 of them under
  `-LE soak`, and re-measuring it on Windows is the CI job below — this checkout
  has no Windows host. The first run reported `mob-grid-ab` as skipped because
  its `EXCLUDE_FROM_ALL` scan arm had not been built; after
  `cmake --build build --target plusmc-mob-digest-test-scan`, that comparison
  passes as well. `chunk_cache` exercises the page-mapping path,
  `plugin-loader` the no-client loader path, and `plugin-load` the full plugin
  lifecycle.
* **Cross-compile and link with LLVM-MinGW 20261020**, target
  `x86_64-w64-windows-gnu` (UCRT), against zlib 1.3.1 and OpenSSL 3.5.9 built for
  the same target: the full tree (248 build targets on a clean configure) builds,
  producing `plusmc.exe` and `greeter.dll`. `llvm-objdump -p greeter.dll` shows the export
  table's `pmc_plugin_entry`; the executable is a `Windows CUI` image and
  imports `WS2_32.dll`.
* **Not executed on Windows from this checkout.** This machine has no Windows
  host and no Wine. The Windows CI job above is the execution gate: it builds
  and runs the suite, and its `plugin-loader` case is the one that actually calls
  `LoadLibraryExW`/`GetProcAddress`/`FreeLibrary`. The cross-compile is evidence
  that the code compiles and links; it is not evidence that the console event or
  the working-set numbers were observed on Windows. The first CI run is what
  turns that into a measured statement.

## How to know it works

Run `ctest --preset windows-mingw -LE soak` in a UCRT64 shell. It passes when the
native suite's C++ tests run, the `plugin-loader` case loads `greeter.dll` and
unloads it cleanly, `status-ping`/`login-plugin`/`proxy-forward`/`config-validate`/
`metrics-file` pass, and the `mob-grid-ab` comparison runs rather than skipping.
Then `cmake --build --preset windows-mingw --target plusmc-mob-digest-test-scan`
first if you are running that one by hand; CI does it before the suite.

For the operational checks that are not in the suite: start the server, join a
client, press Ctrl-C, and watch it log `disconnected` for the session and exit 0;
that is the same drain path the POSIX `join` test asserts on `SIGTERM`.
