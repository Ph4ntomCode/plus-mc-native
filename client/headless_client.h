#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "chunk_data.h"
#include "chunk_store.h"
#include "companion.h"
#include "entity_store.h"
#include "inventory.h"

namespace mc::account {
class LoginStream;
}

namespace mc::net {
class Connection;
}

namespace mc::client {

// Phase 14A is deliberately narrow: it speaks the canonical 777 protocol and
// does not touch a window, assets or a JVM. The renderer and the translated
// T1 path are later milestones.
struct HeadlessOptions {
  std::string host = "127.0.0.1";
  uint16_t port = 25565;
  std::string name = "NativeClient";
  std::string chat = "hello from plusmc-client";
  std::string profile;
  bool safe_mode = false;
  int timeout_ms = 30000;
  // Keep the spawn batch's decoded chunks instead of only counting them; the
  // window's world view (Phase 14B step 3) meshes this snapshot.
  bool keep_world = false;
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
  // The join's game mode (0 survival, 1 creative), kept for the block
  // interaction the window's clicks send.
  int gamemode = 0;
  int chunks = 0;
  int batch_count = -1;
  int first_chunk_x = 0;
  int first_chunk_z = 0;
  int entity_packets = 0;
  int inventory_slots = -1;
  int system_chats = 0;
  bool chat_echo = false;
  int64_t elapsed_ms = 0;
  // The synchronise-position packet's view: where the player spawns and where
  // they look. The world view builds its camera from these.
  double spawn_x = 0, spawn_y = 0, spawn_z = 0;
  float yaw = 0, pitch = 0;
  // The spawn batch when `HeadlessOptions::keep_world` asked for it.
  std::vector<DecodedChunk> world;
};

// Runs one headless session. Returns 0 only after login, configuration, the
// spawn chunk batch, a movement packet and (when `chat` is non-empty) the
// server's echo of that chat. The summary is filled on both success and
// failure so the CLI can print a useful error.
int run_headless(const HeadlessOptions& options, HeadlessSummary* summary);

// One `player_position` packet as the wire carries it: the teleport id, the
// absolute x/y/z, the velocity the server computed, the look it accepts and the
// bitfield of fields that are relative to the client's own value. This is the
// packet body, not the client's position: `player.h`'s fold_relative_position
// turns it into a ServerPosition and the frame loop reconciles with it.
struct PositionSnapshot {
  uint32_t teleport_id = 0;
  double x = 0, y = 0, z = 0;
  double dx = 0, dy = 0, dz = 0;
  float yaw = 0, pitch = 0;
  uint32_t relatives = 0;
};

// A live play session (Phase 14B step 5, the streaming world). `run_headless`
// is a probe that stops at the spawn batch; this keeps the connection so the
// frame loop can poll it while the player walks. It shares the wire helpers in
// headless_client.cpp — one decoder, one set of packet ids — and adds the play
// state a streaming client needs:
//
//   * chunk data is inserted into the caller's `ChunkStore`, and the column plus
//     its four neighbours are reported dirty (their border faces change);
//   * Set Chunk Cache Center moves the centre and **prunes** the columns the
//     server dropped — it never sends a forget packet for them;
//   * keep-alives are acknowledged, teleports are accepted, and a disconnect is
//     reported instead of silently ending the world.
//
// The movement packets are the client's own position: `send_position` is what
// tells the server to stream a new square. Physics stays local (14B-6); server
// authority and reconciliation are 14C.
class LiveSession {
public:
  const auto& pack_lines() const {
    return companion_.lines();
  }
  struct Spawn {
    double x = 0, y = 0, z = 0;
    float yaw = 0, pitch = 0;
    int view_distance = -1;
    // The game mode the server put this player in (0 survival, 1 creative):
    // creative breaks a block on START_DESTROY_BLOCK and owns its own inventory
    // slots, so the client needs it.
    int gamemode = 0;
    // The cache radius the server announced. Chunks outside centre + radius are
    // not held; a column that arrives outside it is dropped on the next centre
    // move, as a vanilla client's cache does.
    int radius = -1;
  };

  struct PollResult {
    int packets = 0;
    int chunks = 0;            // chunk-data packets applied
    int pruned = 0;            // columns dropped (cache-centre move or force-unload)
    int centre_moves = 0;      // centre packets that actually moved the centre
    int batches = 0;           // chunk batches finished
    int block_updates = 0;     // block updates that changed a held cell
    int acks = 0;              // block-interaction sequence acks
    int inventory_packets = 0; // container content / slot packets applied
    int windows_opened = 0;    // open_screen packets applied (a chest, a furnace)
    int windows_closed = 0;    // container_close packets that ended the window
    int vitals_packets = 0;    // set_health / set_experience packets applied
    bool teleported = false;
    bool closed = false; // the server disconnected or the socket ended
  };

  LiveSession();
  ~LiveSession();
  LiveSession(const LiveSession&) = delete;
  LiveSession& operator=(const LiveSession&) = delete;

  // Connects, logs in, configures and reads the spawn batch into `store`, then
  // acknowledges the batch and sends Player Loaded. On failure returns false
  // with `error` and leaves no connection open.
  bool open(const HeadlessOptions& options, ChunkStore* store, Spawn* spawn, std::string* error);

  // Reads packets for at most `budget_ms` (and `max_packets`), applying them to
  // `store` and appending changed columns to `dirty`. A budget of 0 drains what
  // is already queued without waiting for more.
  PollResult poll(ChunkStore* store, std::vector<std::pair<int, int>>* dirty, double budget_ms,
                  int max_packets);

  // True when a packet is waiting right now (no wait).
  bool readable() const;

  // Waits up to `timeout_ms` for a packet. `poll` never blocks (a frame loop
  // cannot afford it), so a caller that is *waiting* for the stream rather than
  // drawing it — the streaming smoke run's settle pass — waits here instead of
  // asking an idle socket thousands of times a second.
  bool wait_readable(int timeout_ms) const;

  bool send_position(double x, double y, double z, bool on_ground);

  // Sends one chat message. A leading '/' is a command, which the server's chat
  // packet routes to its dispatcher; the reconcile smoke uses it to ask the
  // server to teleport this player while the frame loop is running.
  bool send_chat(const std::string& message);

  // The newest authoritative position packet `poll` applied, and how many it
  // has seen. A packet never carries the client tick it describes (777 has no
  // tick field), so the frame loop reconciles against the tick its last report
  // described; `PollResult::teleported` says one arrived this poll.
  const PositionSnapshot& last_position() const {
    return last_position_;
  }
  int position_packets() const {
    return position_packets_;
  }

  // The wire's ServerboundPlayerAction ordinals this client sends: the dig
  // starts, and a survival release finishes it (creative breaks on the start).
  static constexpr int kDigStart = 0;
  static constexpr int kDigStop = 2;

  // Block interaction (14C). Every call takes the next sequence number; the
  // server acknowledges each one with Block Changed Ack, which `poll` counts.
  bool dig(int action, int x, int y, int z, int face);
  // `cursor` is the hit point inside the block, 0..1 per axis, from BlockPick.
  bool place_block(int x, int y, int z, int face, const double cursor[3]);
  // A creative client owns its inventory slots: this writes one hotbar slot
  // (menu slot 36 + `hotbar_slot`) with a stack of `item_id`. The server ignores
  // it outside creative mode, which is vanilla's own gate.
  bool set_creative_slot(int hotbar_slot, int item_id, int count);
  bool set_held_slot(int hotbar_slot);

  bool alive() const {
    return alive_;
  }
  const std::string& error() const {
    return error_;
  }
  int view_distance() const {
    return spawn_.view_distance;
  }
  int radius() const {
    return spawn_.radius;
  }
  int chunks_received() const {
    return chunks_received_;
  }
  int batches_finished() const {
    return batches_finished_;
  }
  int positions_sent() const {
    return positions_sent_;
  }
  int block_updates() const {
    return block_updates_;
  }
  int acks() const {
    return acks_;
  }
  // The entities this client is currently paired with, as the relay reported
  // them. The store is keyed by id and ordered by it; nothing here is predicted.
  const EntityStore& entities() const {
    return entities_;
  }
  int entity_spawns() const {
    return entity_spawns_;
  }
  int entity_removals() const {
    return entity_removals_;
  }
  int entity_moves() const {
    return entity_moves_;
  }
  int entity_data() const {
    return entity_data_;
  }
  // The player menu as the server described it (container_set_content and
  // container_set_slot): slots 36..44 are the hotbar the HUD draws.
  const PlayerInventory& inventory() const {
    return inventory_;
  }
  // The player's own vitals, updated from set_health (health, food, saturation)
  // and set_experience (progress, level, total). Air is local (max_air 300).
  const PlayerVitals& vitals() const {
    return vitals_;
  }
  // Local air tracking for a caller that knows the player's head is underwater.
  void set_air(int air, int max_air = 300);
  // The block menu the server opened over it (14C, the container screens): its
  // id, menu type, title and slots while open, and cleared once the server
  // closes it or the client does.
  const ContainerWindow& container() const {
    return container_;
  }
  int windows_opened() const {
    return windows_opened_;
  }
  int windows_closed() const {
    return windows_closed_;
  }
  // Sends container_close for the open window and forgets it locally; the
  // server's own close is idempotent. False when no window is open.
  bool close_container();

  // The vanilla ClickType ordinals this client sends. PICKUP takes a slot's
  // stack onto the cursor, QUICK_MOVE (shift-click) moves it into the player's
  // inventory, QUICK_CRAFT is one click of a drag and PICKUP_ALL is the
  // double-click gather.
  static constexpr int kClickPickup = 0;
  static constexpr int kClickQuickMove = 1;
  static constexpr int kClickSwap = 2;
  static constexpr int kClickClone = 3;
  static constexpr int kClickThrow = 4;
  static constexpr int kClickQuickCraft = 5;
  static constexpr int kClickPickupAll = 6;

  // Clicks on the player's own inventory menu (window 0) while no block
  // container is open. The click carries window 0's last state id and cursor;
  // the server answers with container_set_slot (window 0) and set_cursor_item,
  // which poll() applies to inventory_. The server recomputes the result itself,
  // so no optimistic slot change is made here. False when a block container is
  // open, the click names an invalid slot, or the write fails.
  bool click_player_slot(int slot, int button, int click_type);

  // container_click for the open window: `slot` is a menu slot (-1 for a click
  // outside the window), `button` 0 is the left button and 1 the right. The
  // click carries the window's recorded state id and the cursor the client holds
  // before it, because the server rejects a click from a view it has moved past.
  // False when no window is open or the write fails.
  bool click_container_slot(int slot, int button, int click_type);

  // One drag, in three parts: begin_drag starts it with `kind` (kDragLeft,
  // kDragRight or kDragMiddle, from inventory.h, where the button is packed), and
  // the stack being handed out must be on the cursor; drag_over sweeps a menu
  // slot; end_drag hands out what it swept. The server answers the end with the
  // slots it changed and the cursor, so a caller waits on those. False when no
  // window is open, the write fails, or there is no drag to sweep or end.
  bool begin_drag(int kind);
  bool drag_over(int slot);
  bool end_drag();

  // PICKUP_ALL: the double-click gather, which tops the cursor up with this
  // slot's item from the whole menu.
  bool gather_from_slot(int slot);
  int packets_sent_blocks() const {
    return next_sequence_ - 1;
  }
  int ignored_packets() const {
    return ignored_packets_;
  }
  const Spawn& spawn() const {
    return spawn_;
  }
  // The centre the server last set (the player's chunk, as the server sees it).
  bool have_centre() const {
    return have_centre_;
  }
  int centre_x() const {
    return centre_x_;
  }
  int centre_z() const {
    return centre_z_;
  }
  void close();

private:
  Companion companion_;
  std::unique_ptr<mc::net::Connection> connection_;
  std::unique_ptr<mc::account::LoginStream> transport_;
  int threshold_ = -1;
  bool alive_ = false;
  std::string error_;
  Spawn spawn_;
  int centre_x_ = 0;
  int centre_z_ = 0;
  bool have_centre_ = false;
  int chunks_received_ = 0;
  int batches_finished_ = 0;
  int positions_sent_ = 0;
  PositionSnapshot last_position_;
  int position_packets_ = 0;
  int block_updates_ = 0;
  int acks_ = 0;
  // Starts at 1 so the first interaction is never sequence 0 (a server may read
  // 0 as "no sequence"); every block packet takes the next value.
  int next_sequence_ = 1;
  int ignored_packets_ = 0;
  EntityStore entities_;
  PlayerInventory inventory_;
  PlayerVitals vitals_;
  ContainerWindow container_;
  // The kind a drag in progress started with, or -1: QUICK_CRAFT's sweep and end
  // clicks carry it in their button too, but taking it from here keeps the
  // gesture consistent if a caller mixes the calls up.
  int drag_kind_ = -1;
  int windows_opened_ = 0;
  int windows_closed_ = 0;
  int entity_spawns_ = 0;
  int entity_removals_ = 0;
  int entity_moves_ = 0;
  int entity_data_ = 0;
};

} // namespace mc::client
