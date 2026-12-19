// SPDX-License-Identifier: GPL-3.0-or-later
//
// The outbound mailbox is what keeps a peer that stopped reading from delaying
// another player's chat. These are the properties the chat broadcast depends
// on, asserted against a stream that blocks in `write_all` exactly like a full
// socket:
//
//   * a pump blocked inside `write_all` does not hold the mailbox against the
//     publisher — the queue is swapped out before the write, so a broadcast
//     keeps queueing while the peer is wedged (this is the regression: a queue
//     that wrote under its own lock would block here);
//   * one wedged peer does not delay another: with one mailbox's pump stuck in
//     the transport, a second player's chat is queued and written at once;
//   * a peer that never drains is dropped at kMaxQueuedBytes, counted, instead
//     of growing the queue without bound;
//   * close() stops the pump and refuses late enqueues, which is what makes it
//     safe for the registry to keep the box past a session's death;
//   * wait() wakes on a queued frame rather than sitting out its timeout, so a
//     chat line is not delayed to the pump's 200 ms cadence;
//   * the build-and-enqueue step both registries use (`queue_to_recipients`)
//     returns while one recipient's pump is blocked in `write_all`, and the
//     other recipient still gets the one frame built for their shared key. That
//     step is handed mailboxes, not streams, so this is a check a fan-out that
//     went back to writing each peer's socket under its registry lock cannot
//     pass: it would sit inside the blocked peer's send, and its recipient list
//     would have to carry a stream that this test does not give it.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "net/stream.h"
#include "server/outbound_mailbox.h"

using namespace std::chrono_literals;

static int failures = 0;

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

namespace {

// A stream that blocks in `write_all` until it is released — a peer that has
// stopped reading, seen at the socket write. `entered` is what lets a test know
// the pump is really inside the transport, not merely scheduled.
class BlockingStream : public mc::net::Stream {
public:
  bool read_exact(uint8_t*, size_t) override {
    return false;
  }
  bool write_all(const uint8_t* data, size_t n) override {
    std::unique_lock<std::mutex> lock(mu_);
    entered_ = true;
    cv_.notify_all();
    cv_.wait(lock, [this] { return released_; });
    written_.insert(written_.end(), data, data + n);
    return true;
  }

  bool wait_entered(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this] { return entered_; });
  }

  void release() {
    std::lock_guard<std::mutex> lock(mu_);
    released_ = true;
    cv_.notify_all();
  }

  size_t written() const {
    return written_.size();
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool entered_ = false;
  bool released_ = false;
  std::vector<uint8_t> written_;
};

// A stream that takes everything: a healthy client.
class RecordingStream : public mc::net::Stream {
public:
  bool read_exact(uint8_t*, size_t) override {
    return false;
  }
  bool write_all(const uint8_t* data, size_t n) override {
    written.insert(written.end(), data, data + n);
    return true;
  }

  std::vector<uint8_t> written;
};

// Two bytes is not a real frame; the mailbox is opaquely framed bytes, so the
// contents only have to be distinguishable and countable.
std::vector<uint8_t> frame_of(uint8_t tag) {
  return {0x7C, tag};
}

void test_wait_wakes_on_a_queued_frame() {
  mc::server::OutboundMailbox box;
  std::thread waiter([&box] { box.wait(5000); });
  // Let the waiter reach the wait before the frame is queued.
  std::this_thread::sleep_for(50ms);
  const auto start = std::chrono::steady_clock::now();
  CHECK(box.enqueue(frame_of('x')));
  waiter.join();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(elapsed < 500ms);
}

void test_enqueue_does_not_wait_for_a_blocked_write() {
  mc::server::OutboundMailbox box;
  BlockingStream stalled;
  // The pump has to have something to write, or it returns without touching the
  // transport. One chat line, then it is inside the stalled peer's send.
  CHECK(box.enqueue(frame_of('p')));
  std::thread pump([&box, &stalled] { (void)box.pump(stalled); });

  // The premise: the pump is inside write_all, which is where a peer that has
  // stopped reading holds it.
  CHECK(stalled.wait_entered(2000ms));

  // The publisher must keep queueing while that is true. This is the exact
  // shape of the bug: with the queue written under the mailbox's own lock, the
  // broadcast would sit here until the 15 s send timeout. The publisher runs
  // on its own thread so a queue that does block is reported rather than
  // hanging the harness — the transport is released either way.
  std::atomic<bool> published{false};
  std::atomic<int> accepted{0};
  std::thread publisher([&box, &published, &accepted] {
    for (int i = 0; i < 200; ++i) {
      if (box.enqueue(frame_of(static_cast<uint8_t>('a' + (i % 26)))))
        ++accepted;
    }
    published = true;
  });
  std::this_thread::sleep_for(300ms);
  CHECK(published.load());
  CHECK(accepted.load() == 200);

  stalled.release();
  publisher.join();
  pump.join();

  // ...and what was queued during the block is still delivered afterwards.
  RecordingStream healthy;
  CHECK(box.pump(healthy));
  CHECK(healthy.written.size() == 200 * 2);
  CHECK(stalled.written() == 2); // the frame the pump was holding
}

void test_one_wedged_peer_does_not_delay_another() {
  mc::server::OutboundMailbox wedged_box;
  mc::server::OutboundMailbox healthy_box;
  BlockingStream wedged;
  RecordingStream healthy;

  CHECK(wedged_box.enqueue(frame_of('p')));
  std::thread pump([&wedged_box, &wedged] { (void)wedged_box.pump(wedged); });
  CHECK(wedged.wait_entered(2000ms));

  // One broadcast: queue for both players, then the healthy session's pump
  // delivers. The wedged peer's transport is still blocked in write_all, so if
  // a broadcast could reach it, this would not finish inside the budget. On its
  // own thread, so a blocking queue is a reported failure and not a hang.
  std::atomic<bool> delivered{false};
  std::thread broadcaster([&] {
    if (wedged_box.enqueue(frame_of('m')) && healthy_box.enqueue(frame_of('m')) &&
        healthy_box.pump(healthy))
      delivered = true;
  });
  std::this_thread::sleep_for(300ms);
  CHECK(delivered.load());
  CHECK(healthy.written.size() == 2);

  wedged.release();
  broadcaster.join();
  pump.join();
}

// The fan-out body itself: lock-free by contract (the caller copies the
// recipients out under its registry lock), and it only ever enqueues.
void test_a_fan_out_queues_while_a_peer_is_blocked() {
  auto wedged_box = std::make_shared<mc::server::OutboundMailbox>();
  auto healthy_box = std::make_shared<mc::server::OutboundMailbox>();
  BlockingStream wedged;
  RecordingStream healthy;

  // Give the wedged peer's pump a frame so it is really inside the transport.
  CHECK(wedged_box->enqueue(frame_of('p')));
  std::thread pump([&wedged_box, &wedged] { (void)wedged_box->pump(wedged); });
  CHECK(wedged.wait_entered(2000ms));

  // Two translated peers on one protocol: one broadcast, one shared key.
  const std::vector<mc::server::FanOutRecipient> recipients = {
      {wedged_box, 776, -1},
      {healthy_box, 776, -1},
  };
  std::atomic<int> builds{0};
  std::atomic<std::size_t> addressed{0};
  std::atomic<bool> returned{false};
  std::thread publisher([&] {
    addressed = mc::server::queue_to_recipients(recipients, [&builds](int key) {
      ++builds;
      return frame_of(key == 776 ? 't' : 'u');
    });
    returned = true;
  });
  // The wedged peer is still blocked here, so a fan-out that wrote to it would
  // still be sitting in that send.
  std::this_thread::sleep_for(300ms);
  CHECK(returned.load());
  CHECK(addressed.load() == 2);
  CHECK(builds.load() == 1); // one build for the shared (key, threshold)

  const std::vector<uint8_t> expected = mc::protocol::encode_frame(frame_of('t'), -1);

  // The healthy peer's own pump delivers what the fan-out queued for it...
  CHECK(healthy_box->pump(healthy));
  CHECK(healthy.written == expected);

  // ...and the blocked peer's frame was queued, not dropped: once its pump is
  // released and the queue is drained again, it is still there.
  wedged.release();
  publisher.join();
  pump.join();
  RecordingStream after;
  CHECK(wedged_box->pump(after));
  CHECK(after.written == expected);
}

void test_a_peer_that_never_drains_is_dropped() {
  mc::server::OutboundMailbox box;
  RecordingStream io;
  const std::vector<uint8_t> frame(1000, 0x41); // 1 KiB "frames", for exact maths
  size_t accepted = 0;
  for (int i = 0; i < 400; ++i) {
    if (box.enqueue(frame))
      ++accepted;
  }
  const size_t capacity = mc::server::OutboundMailbox::kMaxQueuedBytes / frame.size();
  CHECK(accepted == capacity);
  CHECK(box.take_dropped() == 400 - capacity);
  CHECK(box.pump(io));
  CHECK(io.written.size() == capacity * frame.size());
}

void test_close_stops_the_pump_and_refuses_late_enqueues() {
  mc::server::OutboundMailbox box;
  RecordingStream io;
  CHECK(box.enqueue(frame_of('x')));
  box.close();
  // A broadcast that found the registry entry just before the session ended
  // must not resurrect it, and the pump must not write to a dying transport.
  CHECK(!box.enqueue(frame_of('y')));
  CHECK(!box.pump(io));
  CHECK(io.written.empty());
}

} // namespace

int main() {
  test_wait_wakes_on_a_queued_frame();
  test_enqueue_does_not_wait_for_a_blocked_write();
  test_one_wedged_peer_does_not_delay_another();
  test_a_fan_out_queues_while_a_peer_is_blocked();
  test_a_peer_that_never_drains_is_dropped();
  test_close_stops_the_pump_and_refuses_late_enqueues();
  if (failures == 0)
    std::printf("outbound mailbox: a blocked write never delays a publisher "
                "or a fan-out\n");
  return failures == 0 ? 0 : 1;
}
