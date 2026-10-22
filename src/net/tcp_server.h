// SPDX-License-Identifier: GPL-3.0-or-later
//
// Minimal POSIX TCP plumbing for Phase 1 (Linux/macOS). Interim
// thread-per-connection design; the plan targets an async reactor (io_uring /
// kqueue / IOCP) before scale-out (docs/PLAN.md §6.2). The Connection API is
// deliberately narrow so the reactor swap does not touch protocol code.
//
// Shutdown uses a self-pipe: shutdown() writes a byte to wake the accept
// thread out of select(), which is the portable way to interrupt a blocked
// accept (calling shutdown()/close() on a listening socket from another
// thread does NOT reliably wake accept()). fd ownership is split so no two
// threads race on the same fd: the accept thread closes only wake_read_, and
// shutdown() writes to then closes wake_write_ after joining.
#pragma once

#if defined(_WIN32)
#error "+MC Phase 1 networking is POSIX-only for now (Linux/macOS). Windows comes later."
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

#include "net/stream.h"

namespace mc::net {

// A single accepted socket. Blocking reads with a receive timeout.
class Connection : public Stream {
public:
  // Vanilla's netty ReadTimeoutHandler bound (`Connection.configureSerialization`).
  // It is a *floor*, not a fixed rule: main() raises it for a server whose own
  // keep-alive cadence is longer, because a socket that times out before the
  // keep-alive does drops clients the keep-alive still considers alive.
  static constexpr int kDefaultReceiveTimeoutMs = 30000;
  explicit Connection(int fd, int receive_timeout_ms = kDefaultReceiveTimeoutMs);
  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // Reads exactly `n` bytes. Returns false on EOF, timeout, or error.
  bool read_exact(uint8_t* out, size_t n) override;
  // Writes all `n` bytes. Returns false on error / closed peer.
  //
  // Serialized per connection: two threads writing this socket (a session
  // thread answering and a tick thread relaying) must not interleave frame
  // bytes, and there are hundreds of sockets — one mutex for all of them (the
  // server used to hold a single global write lock in session.cpp) made every
  // connection queue behind every other. The lock lives here, so every writer
  // is covered whether it goes through the engine's write() helper or calls
  // the framing layer directly. `read_exact` does not take it: only one thread
  // reads a connection, and the send side never blocks a receive.
  bool write_all(const uint8_t* data, size_t n) override;

  void close();
  int fd() const {
    return fd_;
  }

private:
  int fd_ = -1;
  std::mutex write_mu_;
};

// Accept loop. One handler call per accepted connection; each handler runs on
// its own thread (interim design, see header comment).
class TcpServer {
public:
  struct Options {
    std::string host = "0.0.0.0"; // dotted IPv4 only for now
    uint16_t port = 25565;        // 0 => kernel-assigned port
    // Silence that ends a connection (see Connection). main() sets it from the
    // keep-alive settings so the socket backstop never preempts them.
    int receive_timeout_ms = Connection::kDefaultReceiveTimeoutMs;
    std::function<void(Connection&)> handler;
  };

  TcpServer() = default;
  ~TcpServer();
  TcpServer(const TcpServer&) = delete;
  TcpServer& operator=(const TcpServer&) = delete;

  // Binds and starts the accept loop. Returns false on bind/listen failure.
  bool start(Options options);
  // Actual bound port (useful when Options::port == 0).
  uint16_t port() const {
    return port_;
  }
  // Stops the accept loop, then drains the in-flight handler threads before
  // returning: it force-closes every still-registered connection (which is the
  // event each session's read loop already handles) and waits for the handler
  // threads to leave the registry.
  //
  // The wait is not a formality. The handler threads are detached and main()
  // returns straight after this call, so with sessions still running static
  // destruction would tear down the mutexes (and the world) they are still
  // using — an abort, not a clean exit. A 200-bot mover soak reproduced exactly
  // that ('mutex lock failed: Invalid argument', SIGABRT, main already back in
  // its caller); the drain is what makes the shutdown graceful at scale. If a
  // thread does not drain within the bound the old ordering is preserved and a
  // warning is logged rather than hanging a host.
  void shutdown();

private:
  void accept_loop();

  Options options_;
  uint16_t port_ = 0;
  // Atomic: written by the accept thread (closed => -1) and read by shutdown()
  // from another thread; a plain int here would be a data race.
  std::atomic<int> listen_fd_{-1};
  // Self-pipe wakeup (see header comment). Owned by the accept thread.
  int wake_read_ = -1;
  int wake_write_ = -1;
  std::atomic<bool> running_{false};
  std::thread accept_thread_;
  // The connections whose handler threads are still running, and the fds they
  // own. Registration happens in the accept loop *before* the handler thread is
  // spawned and the erase happens under the same mutex *as* the close, so an fd
  // in this set is always an open fd owned by a live thread — shutdown() can
  // safely force it closed and then wait for the set to empty. Guarded by
  // conns_mu_ (which shutdown() also waits on, via conns_cv_).
  std::mutex conns_mu_;
  std::condition_variable conns_cv_;
  std::unordered_set<int> live_conns_;
};

} // namespace mc::net
