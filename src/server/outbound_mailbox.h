// SPDX-License-Identifier: GPL-3.0-or-later
//
// Server-authored packets queued for one session.
//
// A broadcast used to write each recipient's socket inside `g_players_mutex`,
// and `mc::net::Connection::write_all` blocks until the frame is accepted or
// `SO_SNDTIMEO` (15 s) expires. One client that stopped reading therefore
// stalled every other player's chat, movement relay and name lookup for as long
// as its socket stayed full, and the registry lock is what made it everyone's
// problem. A broadcast now *queues* into this box and returns; the only thread
// that writes a session's transport is that session's own pump (the keep-alive
// thread, which waits on this box as well as on its 200 ms cadence).
//
// Two properties are load-bearing and are asserted in
// tests/outbound_mailbox_test.cpp against a stream that blocks in `write_all`:
//
//   * `enqueue` never waits for the transport. `pump` swaps the queue out under
//     the lock and writes *without* it, so a publisher is never queued behind a
//     peer's blocked send.
//   * a mailbox that is never drained cannot grow without bound; past
//     `kMaxQueuedBytes` frames are dropped and counted, not accumulated.
//
// Lifetime: the registry entry holds the box by shared_ptr, so an enqueue that
// races a disconnecting session appends to a box nobody drains instead of
// touching a dead stream. `close()` runs before the transport is destroyed and
// both stops the pump and wakes it.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include "net/stream.h"

namespace mc::server {

class OutboundMailbox {
public:
  // Roughly 1,800 chat lines. A peer that has drained none of this is not
  // reading; further broadcasts are dropped for it (counted, and reported by
  // the pump) rather than grown without bound.
  static constexpr size_t kMaxQueuedBytes = 256 * 1024;

  // Appends an already-framed packet. Never touches the stream and never blocks
  // on I/O, so any session's thread may call it.
  bool enqueue(const std::vector<uint8_t>& frame) {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return false;
    if (bytes_.size() + frame.size() > kMaxQueuedBytes) {
      ++dropped_;
      return false;
    }
    bytes_.insert(bytes_.end(), frame.begin(), frame.end());
    cv_.notify_one();
    return true;
  }

  // Writes what is queued. The queue is swapped out under the lock and written
  // without it, so an enqueue never waits behind this session's own blocked
  // send. Returns false once the box is closed (the session is ending).
  bool pump(mc::net::Stream& io) {
    std::vector<uint8_t> out;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (closed_)
        return false;
      out.swap(bytes_);
    }
    if (out.empty())
      return true;
    return io.write_all(out.data(), out.size());
  }

  // Waits up to `timeout_ms` for a queued frame (or for close()).
  void wait(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                 [this] { return closed_ || !bytes_.empty(); });
  }

  void close() {
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = true;
    cv_.notify_all();
  }

  // Frames dropped since the last call. A drop is otherwise invisible, so the
  // pump reports it at debug level.
  uint64_t take_dropped() {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t dropped = dropped_;
    dropped_ = 0;
    return dropped;
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<uint8_t> bytes_;
  bool closed_ = false;
  uint64_t dropped_ = 0;
};

} // namespace mc::server
