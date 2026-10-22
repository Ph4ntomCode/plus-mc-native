// SPDX-License-Identifier: GPL-3.0-or-later
#include "net/tcp_server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <system_error>
#include <thread>
#include <utility>

#include "core/log.h"

namespace mc::net {

namespace {

// `Connection.configureSerialization`: vanilla puts a netty `ReadTimeoutHandler`
// of 30 seconds on every channel, so half a minute of silence is what ends a
// session there. This server's own keep-alive is the *other* half of that
// arrangement (15 s apart in vanilla, and a session whose keep-alive goes
// unanswered is dropped when the next one is due) — the read timeout only has to
// be longer than the client's chance to answer one. That is why the floor lives
// on Connection rather than being applied here: the accept loop uses
// `Options::receive_timeout_ms`, which main() derives from the configured
// keep-alive, so a tuned cadence moves this backstop with it instead of reaping
// healthy-but-silent sessions first.
// The write bound has no vanilla counterpart and is not a timeout in the same
// sense: nothing legitimate holds a send for 15 seconds, and a peer that stops
// reading must not be able to stall a write (and, with it, the shared broadcast
// machinery).
constexpr int kSendTimeoutSeconds = 15;
constexpr int kListenBacklog = 128;
// How long shutdown() waits for in-flight session threads after force-closing
// their sockets (see tcp_server.h). A session handles the resulting EOF in
// milliseconds, so this bounds a wedged handler rather than describing a normal
// wait; a thread still running at the bound is logged and left to the process.
constexpr int kConnectionDrainSeconds = 10;

} // namespace

Connection::Connection(int fd, int receive_timeout_ms) : fd_(fd) {
  // A zero/negative SO_RCVTIMEO means "wait forever" to the kernel, which would
  // turn the wrong option into a session that can never be reaped.
  if (receive_timeout_ms <= 0)
    receive_timeout_ms = kDefaultReceiveTimeoutMs;
  timeval recv_timeout{};
  recv_timeout.tv_sec = receive_timeout_ms / 1000;
  recv_timeout.tv_usec = (receive_timeout_ms % 1000) * 1000;
  setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout));
  timeval send_timeout{};
  send_timeout.tv_sec = kSendTimeoutSeconds;
  setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
}

Connection::~Connection() {
  close();
}

bool Connection::read_exact(uint8_t* out, size_t n) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = recv(fd_, out + got, n - got, 0);
    if (r > 0) {
      got += static_cast<size_t>(r);
      continue;
    }
    if (r == 0)
      return false; // clean EOF
    if (errno == EINTR)
      continue;
    // EAGAIN/EWOULDBLOCK (timeout) and other errors all end the session.
    return false;
  }
  return true;
}

bool Connection::write_all(const uint8_t* data, size_t n) {
  // Per-connection, not global: frame ordering is a property of one socket.
  // Held across the whole frame so two writers cannot interleave bytes, and
  // released only when the frame is on its way (see tcp_server.h).
  std::lock_guard<std::mutex> lock(write_mu_);
  size_t sent = 0;
  while (sent < n) {
    ssize_t r = send(fd_, data + sent, n - sent, MSG_NOSIGNAL);
    if (r > 0) {
      sent += static_cast<size_t>(r);
      continue;
    }
    if (r < 0 && errno == EINTR)
      continue;
    return false;
  }
  return true;
}

void Connection::close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

TcpServer::~TcpServer() {
  shutdown();
}

bool TcpServer::start(Options options) {
  options_ = std::move(options);

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    log::error("socket(): ", std::strerror(errno));
    return false;
  }
  int reuse = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(options_.port);
  if (inet_pton(AF_INET, options_.host.c_str(), &addr.sin_addr) != 1) {
    if (options_.host == "localhost") {
      inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    } else {
      log::error("cannot parse host '", options_.host, "' (dotted IPv4 only for now)");
      ::close(fd);
      return false;
    }
  }

  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    log::error("bind(", options_.host, ":", options_.port, "): ", std::strerror(errno));
    ::close(fd);
    return false;
  }
  if (listen(fd, kListenBacklog) != 0) {
    log::error("listen(): ", std::strerror(errno));
    ::close(fd);
    return false;
  }
  // Non-blocking so the accept thread can drain the queue and re-select; it
  // never blocks indefinitely inside accept().
  int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);

  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  port_ = ntohs(addr.sin_port);

  int wake[2];
  if (pipe(wake) != 0) {
    log::error("pipe(): ", std::strerror(errno));
    ::close(fd);
    return false;
  }
  wake_read_ = wake[0];
  wake_write_ = wake[1];

  running_ = true;
  listen_fd_.store(fd);
  try {
    accept_thread_ = std::thread([this] { accept_loop(); });
  } catch (const std::system_error& e) {
    log::error("cannot start accept thread: ", e.what());
    running_ = false;
    listen_fd_.store(-1);
    ::close(fd);
    ::close(wake[0]);
    ::close(wake[1]);
    wake_read_ = -1;
    wake_write_ = -1;
    return false;
  }
  return true;
}

void TcpServer::accept_loop() {
  auto handler = options_.handler;
  const int receive_timeout_ms = options_.receive_timeout_ms;
  int listen_fd = listen_fd_.load();

  while (running_) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(listen_fd, &rfds);
    FD_SET(wake_read_, &rfds);
    int max_fd = std::max(listen_fd, wake_read_) + 1;

    int r = select(max_fd, &rfds, nullptr, nullptr, nullptr);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      log::error("select(): ", std::strerror(errno), " — stopping accept loop");
      break;
    }
    if (FD_ISSET(wake_read_, &rfds))
      break; // shutdown() asked us to stop

    if (FD_ISSET(listen_fd, &rfds)) {
      // Drain the ready queue; accept() is non-blocking so it returns EAGAIN
      // when drained and we loop back to select().
      for (;;) {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        int client = accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (client < 0) {
          if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
          if (errno == EINTR || errno == ECONNABORTED)
            continue;
          // Persistent failures (e.g. EMFILE under fd exhaustion) must not
          // turn into a hot spin.
          log::error("accept(): ", std::strerror(errno), " — backing off");
          std::this_thread::sleep_for(std::chrono::milliseconds(25));
          break;
        }
        // BSD/macOS accept() inherits O_NONBLOCK from the listening socket
        // (Linux does not); Connection is a blocking API, so clear it or an
        // idle recv() returns EAGAIN instantly and drops the session.
        int cflags = fcntl(client, F_GETFL, 0);
        if (cflags >= 0)
          fcntl(client, F_SETFL, cflags & ~O_NONBLOCK);
        // Register the connection *before* its thread exists, and erase it and
        // close the fd together under `conns_mu_`. That pairing is what makes
        // the registry trustworthy: while an fd is in `live_conns_` it is open
        // and owned by a running handler thread, so shutdown() may force it
        // closed and then wait for the set to empty (see shutdown()).
        {
          std::lock_guard<std::mutex> lock(conns_mu_);
          live_conns_.insert(client);
        }
        try {
          std::thread([client, handler, this, receive_timeout_ms] {
            Connection conn(client, receive_timeout_ms);
            handler(conn);
            {
              std::lock_guard<std::mutex> lock(conns_mu_);
              live_conns_.erase(client);
              conn.close();
            }
            conns_cv_.notify_all();
          }).detach();
        } catch (const std::system_error& e) {
          // Keep the registry honest if the thread could not start: an fd left
          // in it would make shutdown() wait out its bound for a thread that
          // never ran.
          log::error("cannot start session thread: ", e.what());
          {
            std::lock_guard<std::mutex> lock(conns_mu_);
            live_conns_.erase(client);
          }
          conns_cv_.notify_all();
          ::close(client);
        }
      }
    }
  }

  // Ownership split (avoids a data race on the wake fds): the accept thread
  // closes only wake_read_ (its own select fd). shutdown() writes to and then
  // closes wake_write_ after joining, so no two threads ever touch the same
  // fd or the same plain-int member concurrently.
  ::close(listen_fd);
  listen_fd_.store(-1);
  if (wake_read_ >= 0) {
    ::close(wake_read_);
    wake_read_ = -1;
  }
}

void TcpServer::shutdown() {
  if (!running_.exchange(false))
    return;
  // Wake the accept thread out of select(). If it already exited (e.g. on a
  // select() error) the write lands harmlessly in the pipe and join() returns
  // immediately; wake_write_ is closed only here, after the thread is done.
  if (wake_write_ >= 0) {
    const uint8_t byte = 1;
    ssize_t rc = ::write(wake_write_, &byte, 1);
    (void)rc;
  }
  if (accept_thread_.joinable())
    accept_thread_.join();
  if (wake_write_ >= 0) {
    ::close(wake_write_);
    wake_write_ = -1;
  }

  // Drain the session threads. main() returns as soon as this function does,
  // and the handler threads use the engine's namespace-scope mutexes and the
  // world; letting them outlive main() means static destruction destroys those
  // under them (SIGABRT, "mutex lock failed: Invalid argument" — the 200-bot
  // mover soak hit it, and a host's Ctrl-C reaches it with far fewer players).
  // The accept thread is already joined, so nothing new can register.
  //
  // Two passes, because the two ways a session parks are woken differently:
  //  - `SHUT_RD` first: a session parked in recv() sees the ordinary EOF and
  //    runs the teardown it runs for a disconnecting client. That is the clean
  //    path — it is what leaves the session's own `disconnected` line in the
  //    log, so a run can be read back afterwards.
  //  - `SHUT_RDWR` for whatever is left: a session parked in a write (a client
  //    that stopped reading, a broadcast backlog) is not woken by `SHUT_RD`,
  //    and this is the part that actually guarantees no session outlives main().
  //
  // `::shutdown` and not `close`: the fd is the handler thread's, and the thread
  // closes it under `conns_mu_` as it unregisters, so an fd in the set is
  // always open and its number cannot have been reused.
  {
    std::lock_guard<std::mutex> lock(conns_mu_);
    for (int fd : live_conns_)
      ::shutdown(fd, SHUT_RD);
  }
  {
    std::unique_lock<std::mutex> lock(conns_mu_);
    conns_cv_.wait_for(lock, std::chrono::seconds(kConnectionDrainSeconds),
                       [this] { return live_conns_.empty(); });
  }
  {
    std::lock_guard<std::mutex> lock(conns_mu_);
    for (int fd : live_conns_)
      ::shutdown(fd, SHUT_RDWR);
  }
  std::unique_lock<std::mutex> lock(conns_mu_);
  if (!conns_cv_.wait_for(lock, std::chrono::seconds(kConnectionDrainSeconds),
                          [this] { return live_conns_.empty(); })) {
    log::warn("shutdown: ", live_conns_.size(),
              " session thread(s) still running; they end with the process");
  }
}

} // namespace mc::net
