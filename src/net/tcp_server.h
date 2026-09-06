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
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

#include "net/stream.h"

namespace mc::net {

// A single accepted socket. Blocking reads with a receive timeout.
class Connection : public Stream {
public:
  explicit Connection(int fd);
  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // Reads exactly `n` bytes. Returns false on EOF, timeout, or error.
  bool read_exact(uint8_t* out, size_t n) override;
  // Writes all `n` bytes. Returns false on error / closed peer.
  bool write_all(const uint8_t* data, size_t n) override;

  void close();
  int fd() const {
    return fd_;
  }

private:
  int fd_ = -1;
};

// Accept loop. One handler call per accepted connection; each handler runs on
// its own thread (interim design, see header comment).
class TcpServer {
public:
  struct Options {
    std::string host = "0.0.0.0"; // dotted IPv4 only for now
    uint16_t port = 25565;        // 0 => kernel-assigned port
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
  // Stops the accept loop. In-flight handler threads are not joined (they end
  // when their session finishes or the process exits).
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
};

} // namespace mc::net
