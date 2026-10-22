# Running +MC on Windows 10/11: the answer, and the port it needs

**Short answer: not today, and the tree says so itself.** `src/net/tcp_server.h`
opens with

```cpp
#if defined(_WIN32)
#error "+MC Phase 1 networking is POSIX-only for now (Linux/macOS). Windows comes later."
#endif
```

so a Windows build stops at the first translation unit with a message rather than
a wall of socket errors. `docs/PLAN.md` §3.5 already places the platform: macOS
first-class (reference), Linux first-class secondary (Phase 5 scale/ops validation
happens there first), **Windows supported, third priority, added incrementally
once those milestones are met**, with §6.2's I/O abstraction (`io_uring` / `kqueue`
/ IOCP) as the endpoint it plugs into.

This file is the scope of that port, measured against the tree rather than
guessed: what refuses to compile, what is already portable, and the slices in the
order they should land.

## The surface, measured

Everything below was found by grep for POSIX headers and calls in `src/`, `tools/`
and the harness; the counts are what a first `cl.exe`/`gcc -D_WIN32` pass would hit.

| Where | What is POSIX-only | Windows equivalent |
| --- | --- | --- |
| `src/net/tcp_server.cpp` | 17–18 direct `accept/bind/listen/select/recv/send/shutdown/close` call sites; `<sys/socket.h>`, `<netinet/in.h>`, `<arpa/inet.h>`, `<sys/select.h>`, `<unistd.h>` | winsock2: same call names, `SOCKET` instead of `int`, `closesocket`, `WSAGetLastError`, `WSAStartup`/`WSACleanup` once per process |
| `src/net/tcp_server.cpp:147` | `pipe(wake)` — the pipe that wakes the accept thread out of `select()` on shutdown | no POSIX pipe for `select` on Windows: a loopback TCP pair, or `WSAEventSelect`/`WaitForMultipleObjects` (also what IOCP will want later) |
| `src/net/tcp_server.cpp:139`, `:215` | `fcntl(F_GETFL/F_SETFL, O_NONBLOCK)` for the listener and the accepted socket | `ioctlsocket(fd, FIONBIO, &one)`; note BSD's inherited-`O_NONBLOCK`-on-accept problem does not exist on Windows |
| `src/net/tcp_server.cpp:49–52`, `:112` | `setsockopt` with `struct timeval` (`SO_RCVTIMEO`/`SO_SNDTIMEO`) | same options, `DWORD` milliseconds |
| `src/net/tcp_server.cpp:80` | `send(..., MSG_NOSIGNAL)` | Windows has no `SIGPIPE` and no `MSG_NOSIGNAL`; drop the flag and treat a peer reset as a send error |
| `src/net/tcp_server.cpp:71`, `:202` | `errno == EAGAIN \|\| errno == EWOULDBLOCK` for a timeout/short read | `WSAGetLastError() == WSAEWOULDBLOCK` |
| `src/server/online_auth.cpp` | the same four headers for the session-server HTTP exchange (`unistd.h`, `sys/socket.h`, `sys/select.h`, `arpa/inet.h`) | the same shim as the net layer, once it exists |
| `src/core/metrics.cpp:12–16`, `:102–120` | RSS: `mach_task_basic_info` on Apple, `/proc/self/statm` + `sysconf(_SC_PAGESIZE)` on Linux, **no third branch** | `GetProcessMemoryInfo` (`psapi`) `WorkingSetSize`, page size from `GetSystemInfo` |
| `src/main.cpp:759–771` | `sigaction(SIGINT/SIGTERM)` for the clean-stop flag | `SetConsoleCtrlHandler` for Ctrl-C/close, `signal(SIGINT)` for the CRT path; a Windows *service* wrapper is a later, separate thing |
| `src/server/backup.cpp:185`, `tools/restore.cpp:88` | `gmtime_r` — **already handled** with a `_WIN32` → `gmtime_s` branch | done |
| `bench/soak.py:105` | `os.getloadavg()` with no guard — raises on Windows (`os.getloadavg` is Unix-only) | guard with `hasattr(os, "getloadavg")` (as `bench/tracking_churn.py` already does) or report load as `None` |

What is **already portable** and needs no work: the world, worldgen, NBT, protocol
encoding, the registries, inventory, advancements, the mob/survival logic, the
test suite's Python side, and every use of `std::thread`/`std::mutex`/
`std::filesystem`. CMake already guards `-Wall -Wextra` behind `if(NOT MSVC)` and
the codebase is C++20 with no compiler-specific extensions in the hot paths, so
MSVC and MinGW are both plausible targets; MinGW is the cheaper first one because
it keeps the POSIX-shaped build scripts and the `hdiutil`-style tooling out of it.

## The port, in slices

1. **A socket shim** (`src/net/socket_compat.h`): one place that maps
   `socket_fd` to `int`/`SOCKET`, `close_socket`, `set_nonblocking`,
   `last_error_is_would_block`, `shutdown_both`, and the `WSAStartup` guard.
   `tcp_server.cpp` and `online_auth.cpp` then compile against the shim on all
   three platforms. This is the same abstraction PLAN §6.2 wants for IOCP, so it
   is written once and reused.
2. **The accept wake**: replace `pipe(wake)` with an abstract `wake_pair` —
   `pipe` on POSIX, a connected loopback TCP pair on Windows (both ends are
   sockets, so `select` works unchanged). The fd-ownership comments in
   `tcp_server.h` stay true.
3. **Platform services** (`metrics.cpp`): `GetProcessMemoryInfo`, `GetSystemInfo`
   for the page size — the metrics line is the interface every soak record parses,
   so it must report a real number, not 0.
4. **Shutdown**: `SetConsoleCtrlHandler` that sets the same atomic stop flag
   `sigaction` sets today, so the drain-on-shutdown path (the one the load harness
   found) is exercised by Ctrl-C on Windows too.
5. **Build**: an MSVC preset (Ninja + cl) and a MinGW preset, `/utf-8` and a
   warning level instead of `-Wall -Wextra`; `CMakeLists.txt`'s existing
   `if(NOT MSVC)` guards say the intent is already there.
6. **Harness**: the `getloadavg` guard above, and a check that every path the
   tests write to is `std::filesystem`-built rather than string-concatenated.
7. **CI**: Windows is "done" when the suite runs there, not when it compiles.

## How to know it works

The port is complete when, on a Windows 10/11 machine (or a QEMU VM): the suite
passes (`ctest`), a soak record carries a non-zero `rss_bytes`, Ctrl-C with
players connected logs `disconnected` for each and exits 0, and the proxy/auth
paths still reach a session server. Until then the honest statement is the one at
the top of this file: macOS and Linux only.
