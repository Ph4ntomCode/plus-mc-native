// SPDX-License-Identifier: GPL-3.0-or-later
//
// Server-authored packets queued for one session.
//
// A broadcast used to write each recipient's socket inside a registry lock
// (`g_players_mutex` for canonical players, `g_legacy_peers_mutex` for
// translated ones), and `mc::net::Connection::write_all` blocks until the frame
// is accepted or `SO_SNDTIMEO` (15 s) expires. One client that stopped reading
// therefore stalled every other player's chat, movement relay and name lookup
// for as long as its socket stayed full, and the registry lock is what made it
// everyone's problem. A stalled peer can still hold its *own* session thread in
// a write — that is what a blocking socket does — but no other session and no
// registry lock. A broadcast now *queues* into this box and returns; the
// only thread that writes a session's transport is that session's own pump (the
// keep-alive thread on the canonical side, the play loop on its own 50 ms idle
// tick on the translated one — no extra thread, so no join to wait on at
// shutdown).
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
// races a disconnecting session cannot touch a dead stream. `close()` runs
// before the transport is destroyed; after it, `enqueue` refuses frames and
// `pump` returns false, which is what ends a session whose loop is the pump.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "net/stream.h"
#include "protocol/framing.h"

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
  // send. Returns false once the box is closed (the session is ending); a
  // failed write returns false too, and ends that session like any other
  // failed write on its transport.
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

// One addressed recipient of a fan-out. `key` decides how the frame is built:
// canonical players key on their compression threshold (the payload is the
// same for all of them), translated peers on their protocol, because each
// release has its own System Chat id and body. `threshold` is what the frame is
// encoded with.
struct FanOutRecipient {
  std::shared_ptr<OutboundMailbox> outbox;
  int key = -1;
  int threshold = -1;
};

// The build-and-enqueue half of a broadcast, shared by both registries.
//
// This is the whole fan-out body: it is handed mailboxes, not streams, so it
// cannot write a transport at all, and it takes no lock of its own (the caller
// copies the recipients out of its registry under that lock first). `build(key)`
// is called once per distinct (key, threshold) and returns the packet payload;
// an empty payload is skipped, so a release with no packet id sends nothing.
// Returns the number of recipients that had a queue.
//
// tests/outbound_mailbox_test.cpp drives this with one pump blocked inside
// `write_all`: the call must return and the other peer must get its frame, which
// is what a build-and-enqueue step that wrote the socket could not do.
template <typename Build>
std::size_t queue_to_recipients(const std::vector<FanOutRecipient>& recipients, Build&& build) {
  struct Framed {
    int key = -1;
    int threshold = -1;
    std::vector<uint8_t> frame;
  };
  std::vector<Framed> frames;
  std::size_t addressed = 0;
  for (const FanOutRecipient& recipient : recipients) {
    if (!recipient.outbox)
      continue;
    ++addressed;
    auto it = std::find_if(frames.begin(), frames.end(), [&recipient](const Framed& entry) {
      return entry.key == recipient.key && entry.threshold == recipient.threshold;
    });
    if (it == frames.end()) {
      const std::vector<uint8_t> payload = build(recipient.key);
      std::vector<uint8_t> frame;
      if (!payload.empty())
        frame = mc::protocol::encode_frame(payload, recipient.threshold);
      frames.push_back({recipient.key, recipient.threshold, std::move(frame)});
      it = frames.end() - 1;
    }
    if (!it->frame.empty())
      recipient.outbox->enqueue(it->frame);
  }
  return addressed;
}

} // namespace mc::server
