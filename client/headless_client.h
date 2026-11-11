#pragma once

#include <cstdint>
#include <string>

namespace mc::client {

// Phase 14A is deliberately narrow: it speaks the canonical 777 protocol and
// does not touch a window, assets or a JVM. The renderer and the translated
// T1 path are later milestones.
struct HeadlessOptions {
  std::string host = "127.0.0.1";
  uint16_t port = 25565;
  std::string name = "NativeClient";
  std::string chat = "hello from plusmc-client";
  int timeout_ms = 30000;
};

struct HeadlessSummary {
  bool ok = false;
  int protocol = 777;
  std::string name;
  std::string error;
  int compression = -1;
  std::string brand;
  int registries = 0;
  size_t tag_bytes = 0;
  bool joined = false;
  int32_t entity_id = -1;
  int view_distance = -1;
  int chunks = 0;
  int batch_count = -1;
  int first_chunk_x = 0;
  int first_chunk_z = 0;
  int entity_packets = 0;
  int inventory_slots = -1;
  int system_chats = 0;
  bool chat_echo = false;
  int64_t elapsed_ms = 0;
};

// Runs one headless session. Returns 0 only after login, configuration, the
// spawn chunk batch, a movement packet and (when `chat` is non-empty) the
// server's echo of that chat. The summary is filled on both success and
// failure so the CLI can print a useful error.
int run_headless(const HeadlessOptions& options, HeadlessSummary* summary);

} // namespace mc::client
