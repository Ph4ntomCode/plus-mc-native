# Phase 1 — Network core (machine-verifiable work done)

> **Status:** every machine-verifiable Phase-1 item is done and covered by the
> ctest suite. What remains is not code: **manual acceptance** with a real 26.x
> client and a premium account against Mojang's live session server (runbook:
> `docs/MANUAL_ACCEPTANCE.md`). The **packet-table dispatch** is complete in
> both directions: serverbound ids resolve to canonical names, and clientbound
> ids are now *derived* from tables generated out of vanilla's own 776
> registration order (`tools/gen_protocol_table.py` ->
> `src/protocol/packet_ids.generated.h`), so no packet id is hand-transcribed.

Goal (from `PLAN.md` §11): the latest client (26.x) completes handshake/auth
(online + offline), joins an empty world, moves, chats, sees other players; clean
disconnect; fuzz-safe packet layer; T0 codec architecture with data-driven packet
tables. Full T1–T9 client translation is Phase 9 — this phase builds the T0
(canonical) wire stack only.

## Vertical slice — Server List Ping (DONE)

First working slice, verified end-to-end (status/ping is wire-identical across every
supported version era, so it doubles as the conformance baseline):

- [x] `src/net/byte_buffer.*` — VarInt/VarLong + big-endian primitives codec
- [x] `src/protocol/framing.*` — length-prefixed frame read/write, 8 MiB cap
- [x] `src/net/tcp_server.*` — POSIX accept loop + `Connection` (interim
      thread-per-connection design; reactor swap planned in §6.2 before scale-out).
      Graceful shutdown via self-pipe wakeup; non-blocking accept with drain loop;
      per-connection fd ownership split (no cross-thread fd races)
- [x] `src/server/status.*` — handshake decode → status JSON → ping/pong session
- [x] `src/main.cpp` — CLI config + data-driven version advertisement
      (scans `data/vanilla/<version>/version.json`, newest data version wins)
- [x] `tests/status_ping_test.py` — boots `plusmc` on a kernel-assigned port, drives the
      flow as a raw client, asserts JSON + pong echo, then SIGTERM and asserts a clean
      exit 0 (registered in ctest as `status-ping`)
- [x] Graceful shutdown on SIGINT/SIGTERM (main loop flag + self-pipe accept wakeup)

Verified locally against extracted 26.2 data: advertises `26.2 / protocol 776`.
Hardening notes: the accept loop clears `O_NONBLOCK` on accepted sockets (BSD/macOS
inherits it from the listening socket, Linux does not — a blocking `Connection`
otherwise sees instant `EAGAIN`); stress-tested 90 concurrent idle/garbage/status
connections + SIGTERM mid-storm → clean exit, no errors.

## Vertical slice — offline join → play (DONE for protocol 776, validated)

*(Protocol 776 was the served version when this slice landed; the canonical
26.3/777 path arrived in Phase 9.)*

Second slice, byte-validated against a real vanilla 26.2 server capture (offline
mode, compression on):

- [x] `src/protocol/framing.*` — **compression** (threshold negotiated via Set
      Compression; every post-negotiation frame is `[length][dataLength][data]`,
      under-threshold packets carry `dataLength = 0` + raw packet)
- [x] `src/server/client_config.*` — client-config assets (registry listings,
      tags) loaded from `data/vanilla/<version>/clientconfig/` (derived from the
      vanilla capture; registry entries sent without NBT when known-packs match)
- [x] `src/server/session.*` — per-connection state machine:
      handshake → login → configuration → play
- [x] Login slice: Login Start, Set Compression, Login Success (776 shape:
      profile uuid+name+properties, then session-id UUID), Login Acknowledged
- [x] Configuration slice: brand plugin message, feature flags, known-packs
      negotiation (server → client → serverbound echo), registry data, tags,
      Finish Configuration + ack
- [x] Play slice: Join Game, Set Default Spawn, Player Abilities, Game Event
      (change gamemode), Set Center Chunk, Synchronize Player Position;
      chat relay as system chat; movement/keep-alive/client-tick etc. accepted
- [x] **Spawn chunk batch**: Chunk Batch Start → nine all-air chunks (3×3 around
      the spawn chunk, byte-identical to a captured vanilla 26.2 void chunk) →
      Chunk Batch Finished(9), so a client leaves "Loading terrain"; the client
      is left floating over the void (world/chunk streaming is Phase 2).
      `src/server/void_chunk.*` (generator), validated against the vanilla
      capture byte-for-byte
- [x] **Keep-alives**: clientbound cadence (default 10 s) with pending-ack
      tracking and a timeout disconnect, mirroring vanilla 26.2 semantics
      (kick after ~15 s without an ack). Cadence/timeout are env-tunable
      (`PLUSMC_KEEPALIVE_MS` / `PLUSMC_KEEPALIVE_TIMEOUT_MS`) so the join test
      exercises the path quickly. Drives itself from a dedicated thread while
      the blocking frame reader idles (reactor phase moves this into the event
      loop, PLAN §6.2)
- [x] Two-player join (both players settle the chunk batch and answer
      keep-alives) + chat relay + movement + clean shutdown
      (`tests/join_test.py`, registered in ctest as `join`)

### Protocol-776 details pinned against the vanilla capture

Three real bugs were caught only by comparing our bytes with a live vanilla 26.2
server (captured via a raw-socket join bot):

1. **Sync Position relative flags are a `u32`** in 776 (`PositionUpdateRelatives`
   bitflags: x/y/z/yaw/pitch/dx/dy/dz/yawDelta) — not the `u8` of older versions.
   We wrote 1 byte; vanilla writes 4. A real client misparses the old shape.
2. **Set Default Spawn Position carries yaw + pitch** (LevelData.RespawnData:
   dimension + packed position + two `f32`s). We omitted the pitch field.
3. Join Game dimension-name order follows vanilla's registry order
   (`overworld, the_nether, the_end`).

Cross-checks that came back clean: Join Game field set/order (matches the 776 wiki
schema and minecraft-data 775 `packet_login`), Player Abilities bytes identical to
vanilla, all play packet ids re-verified against the clientbound table
(0x31 login, 0x40 abilities, 0x48 sync position, 0x5e center chunk, 0x61 default
spawn, 0x79 system chat; play-state Update Tags is 0x85 per the byte capture — the
earlier table-order guess of 0x86 was wrong and is unused on the wire anyway).

## Online-mode login (DONE, verified against a stubbed session server)

- [x] `src/net/stream.*` — byte-transport abstraction; `Connection` and
      `CipherStream` (AES-128-CFB8, key = IV = shared secret) both implement it,
      so a session can switch mid-login from plain to encrypted framing
      (framing/status/session now read and write through `Stream&`)
- [x] `src/net/cipher_stream.*` — OpenSSL AES-128-CFB8 wrapper; feedback state
      lives in the object (never reset per packet), one context per direction
- [x] `src/server/online_auth.*` — per-process RSA-1024 keypair (DER
      SubjectPublicKeyInfo public key, as the client's key loader expects),
      PKCS#1 v1.5 private-key decrypt, the Java-style signed-hex SHA-1 digest
      over (server id ‖ secret ‖ pubkey), and the Yggdrasil `hasJoined` query
      (HTTPS via OpenSSL; `PLUSMC_AUTH_URL` env override, plain `http://` URLs
      allowed so tests can stub the session server). The https lookup
      **verifies the certificate chain and the host name** against the system
      CA store (what vanilla gets from the JVM trust store — without it any
      host that completes a handshake could answer for any player), and the
      whole request is bounded at 10 s (connect, read and write), so a quiet
      session server fails the login instead of pinning the session thread
- [x] Login slice reworked into auth + finish: Encryption Request (server id,
      DER key, verify token, should-authenticate) → Encryption Response
      (RSA-encrypted secret + token) → token verify → hasJoined → enable
      cipher → Set Compression + Login Success (real Mojang profile) → ack.
      Failures after the response are sent **encrypted** (vanilla behaviour); a
      bad verify token closes the connection without a packet
- [x] `--online-mode` server flag (**on by default** — premium-only; pass
      `--offline-mode` for local/LAN testing; offline flow regression-tested via
      `--offline-mode` in the join/block/commands/world/churn tests)
- [x] `tests/online_join_test.py` (ctest `join-online`): fake Yggdrasil server
      + real encryption handshake with the `cryptography` python client —
      premium join reaches play with the Mojang profile, wrong verify token is
      silently closed, a 204 player gets an encrypted "Failed to verify
      username!" disconnect, and the hasJoined digest is cross-checked against
      an independent Python implementation of the Java hexdigest
- [x] `tests/online_auth_tls_test.py` (ctest `join-online-tls`): the other half
      of the same lookup — a session server over **HTTPS with a self-signed
      certificate** that would authenticate any name is refused (encrypted
      "Authentication servers are unreachable. Try again later.") and the
      impostor's handler is never reached. Red-checked: with
      `SSL_CTX_set_verify(..., SSL_VERIFY_NONE, ...)` the same stub is accepted
      and the join proceeds, which is the impersonation this pins shut

Real-client manual acceptance against Mojang's live session server still needs a
premium account (the encryption handshake + cipher stream are byte-exercised by
the stub test above, and `join-online-tls` pins the verification; what is left
for a human is Mojang answering a *real* digest, the client's own rendering and
its error text). The recorded run in `docs/MANUAL_ACCEPTANCE.md`'s log has the
result of querying the live endpoint with an unjoinable name.

## T0 packet-table dispatch (DONE)

- [x] `src/protocol/packet_table.*` — data-driven **serverbound** tables per
      connection state (protocol 776): wire id → canonical name (minecraft-data
      snake_case; the stable contract behavior keys on). Rows exercised by the
      tests/capture are byte-verified; the rest of the play rows come from
      minecraft-data 26.1 (775) and are flagged "re-verify on first real-client
      observation"
- [x] Session dispatch now resolves every incoming packet to its canonical name
      and routes through `kPlayHandlers` (chat / keep-alive-ack / ping) with a
      single generic read loop — no per-version id `switch` in session logic.
      Recognized-but-inert packets (movement, acks, ...) are table rows with no
      handler; unknown ids keep the debug log. Same pattern is used for the
      login-acknowledged / configuration waits and the status exchange
- [x] Serverbound id constants removed from `ids.h` (now only clientbound ids +
      `State`); adding a packet = one protocol-table row + one handler row
- [x] Play ping request (0x26) now echoes the int32 payload schema-correctly
      (previously echoed the raw tail), covered by the join test
- [x] Clientbound ids moved into data tables: `protocol/packet_ids.h` resolves
      names/ids over the generated tables
      (`protocol/packet_ids.generated.h`, produced by
      `tools/gen_protocol_table.py` from the decompiled 26.2
      `*Protocols.java` templates — registration order *is* the id), and every
      constant in `ids.h` is `checked_packet_id(clientbound_id(...))`, i.e. a
      compile-time lookup that fails the build on a name the table does not
      have. The generated tables also cross-check the hand-written serverbound
      dispatch table id for id (`tests/protocol_ids_test.cpp`, ctest
      `protocol-ids`), which retires the "re-verify on first real-client
      observation" notes on the 775-era rows: all 69 play rows, the login,
      status, configuration and handshake rows are 776-correct.
      Remaining for a future codec pass: the *field layouts* are still code
      (only the ids are data today), and the regenerated tables are for the
      canonical version only (T1..T9 translation tables come with Phase 9)

## Player presence / tab list (DONE for protocol 776, validated)

*(As above: this is the 776-era slice; the canonical 26.3/777 path is Phase 9.)*

- [x] Wire formats reverse-engineered from **live vanilla 26.2 two-player
      captures** (Alice idles, Bob joins/leaves), not guessed from the wiki:
      Player Info Update 0x46 (u8 actions bitmask 0xFF + per-action payloads:
      name/properties, init-chat absent, game mode, listed, latency, display
      absent, priority, hat), Player Info Remove 0x45 (prefixed uuid array),
      Remove Entities 0x4d (prefixed entity-id array), and Spawn Entity 0x01
      for players — vanilla spawns players via the **generic Add Entity**
      packet: id, uuid, `minecraft:player` registry index 156, x/y/z, LpVec3
      velocity (single `0x00` when zero — format decoded from the decompiled
      `LpVec3` class: 15-bit components + scale), xRot/yRot/yHeadRot, data
- [x] `session.cpp` player registry rows now carry entity id, gamemode and a
      last-known stance (updated from Move Player Position / Position & Look /
      Rotation packets), so players spawn at tracked positions
- [x] Presence handshake mirrors vanilla ordering: the joining player gets its
      own tab entry plus every existing player's entry + spawn once its chunk
      batch is sent; each existing player receives the newcomer's entry + spawn
      at the same point. On leave the remaining players get the vanilla leave
      burst (0x4d despawn then 0x45 tab remove)
- [x] `tests/join_test.py` now asserts cross-presence: B sees A (tab + spawn
      type 156, uuid == server offline-uuid re-derived in Python), A sees B,
      B also gets its own entry, and A receives B's despawn + tab removal when
      B closes

Known interim gaps (real-client acceptance items, not protocol bugs):
- No per-entity metadata (0x63) / attributes (0x83) after spawn — the client
  uses defaults (fine for visibility)

## Live movement relay (DONE)

- [x] A player's moves are broadcast to everyone who has them spawned, using
      the same packets vanilla 26.2 uses (schemas from minecraft-data 775 and
      a live capture of vanilla relaying a walking player, 8-byte
      rel_entity_move bodies):
      - rel move (0x35): entity id + 3 × i16 deltas at 1/4096-block
        precision + on-ground — for ordinary small steps
      - move+look (0x36) when the step also changes rotation
      - look (0x38) for rotation-only changes (yaw/pitch angle bytes)
      - entity teleport (0x23, Sync Entity Position) for jumps whose deltas
        do not fit the i16 field: absolute x/y/z + velocity (f64 ×3) + yaw/
        pitch as f32 (776 change) + on-ground. The 776 teleport schema was
        confirmed from a real capture (58-byte bodies = 1 + 24 + 24 + 8 + 1)
- [x] Relay state per player (last relayed position + angle bytes) lives in the
      registry row; quantized deltas that would overflow i16 fall back to a
      teleport. A viewer that has not spawned the mover yet simply drops the
      deltas — the later absolute spawn (and any teleport) re-bases them, so
      no drift is possible
- [x] `tests/join_test.py` walks a full relay sequence against B's socket:
      rel move deltas 2048 (0.5 blocks), look byte 64 (yaw 90), move+look
      (deltas + yaw byte 128), and a 5000-block jump as an absolute teleport
      — all decoded and asserted field-exactly

## Online-mode skins (DONE)

- [x] hasJoined profile **properties** (already parsed into `MojangProfile`)
      now flow through `LoginAuth` → `run_play` → the player registry and are
      written into the tab-list Add Player payload with the same encoding as
      Login Success (name / value / optional signature). Online players thus
      carry the `textures` blob to every viewer, which is what lets a real
      client render the skin (the client fetches the texture URL itself)
- [x] `tests/online_join_test.py` fake hasJoined already returns a signed
      `textures` property; the premium-join client now reads on past Join Game
      and asserts its own tab entry (0x46) carries that exact property value +
      signature — verified end-to-end through the encrypted login flow

## Fuzz target for the parsing layer (DONE, corpus committed)

- [x] `fuzz/frame_reader_fuzz.cpp` — one input, three views: (1) as a frame
      buffer through `consume_frame()` (the poll-loop path), (2) as a raw byte
      stream through `read_frame()` via a memory `Stream` (the socket path),
      (3) as bare bytes for `decode_varint()`. Every frame that parses is then
      walked with `net::Reader` under a deterministic, data-selected sequence
      of typed reads. Codec contracts are asserted with `__builtin_trap`:
      failed decodes must not advance the reader, successful ones must, and
      positions never leave the buffer
- [x] `fuzz/CMakeLists.txt` — two targets sharing the harness:
      `fuzz-frame-standalone` (driver main + corpus replay + deterministic
      pseudo-random + mutated inputs; builds with any compiler so it runs
      under ASan/UBSan on toolchains without libFuzzer) and, when the compiler
      accepts it, `fuzz-frame-reader` (real libFuzzer). Enabled by
      `-DPLUSMC_BUILD_FUZZERS=ON`; seed corpus in `fuzz/corpus/frame_reader/`
      (valid plain/compressed frames across thresholds + hostile inputs:
      oversized claims, truncated varints, corrupt zlib)
- [x] First campaign (120k inputs, ASan/UBSan, corpus-mutating) — no crashes.
      The harness immediately exposed two resource-waste paths that are also
      genuine server hardening wins, both fixed in `framing.cpp`:
      - `read_frame` allocated the full claimed frame size (up to 8 MiB)
        before any bytes arrived; a hostile length claim forced the
        allocation even against a silent peer. Now reads in 16 KiB slices
        (`read_exact_chunked`), so memory tracks bytes actually received
      - `inflate_all` pre-sized its output to the claimed uncompressed size;
        a garbage/lying stream cost a full up-to-8 MiB allocation. Now
        inflates in bounded chunks and grows only as output is produced
      Both keep the exact success semantics (stream end, exact size, all
      input consumed) — the full ctest suite re-verified after the change

Build/run (documented in `fuzz/CMakeLists.txt`):

```
cmake -B build-fuzz -DPLUSMC_BUILD_FUZZERS=ON \
      -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
cmake --build build-fuzz --target fuzz-frame-standalone
./build-fuzz/fuzz/fuzz-frame-standalone fuzz/corpus/frame_reader/* --iters 120000
```

## CI fuzzing (DONE)

- [x] `.github/workflows/ci.yml` gains a `fuzz` job (ubuntu + clang, ASan/UBSan
      on the whole tree): builds `fuzz-frame-standalone`, then runs the real
      libFuzzer target with a **120-second budget** (`-max_total_time=120`)
      when the toolchain can link it (probe is a full compile+link test — a
      compile-only check wrongly claims support on Apple clang, whose fuzzer
      runtime is missing), and always runs the standalone driver over
      40 000 corpus-mutating inputs

## Remaining Phase-1 work (ordered)

Play slice gap (real-client presentation):
- [ ] Manual acceptance: join with a real 26.x client through the full flow

Login slice (online mode):
- [x] Login Plugin Request/Response: `--login-plugin-request <channel>` sends
      a server-initiated request per configured channel (message ids 1..N)
      before Set Compression and reads the response (success data or refusal);
      `tests/login_plugin_test.py` (ctest `login-plugin`) drives a full
      exchange end-to-end. This also caught a real parser bug — the response
      packet id was never consumed, so every real response was rejected
- [ ] Manual acceptance with a premium account against Mojang's live session
      server

## Bugfix + hardening pass (DONE)

- [x] **Broadcast lifetime fix (use-after-free race)**: join/leave/relay
      broadcasts snapshotted other sessions' raw stream pointers under the
      registry lock and wrote *after* releasing it — a session that timed out
      in that window tore down its transport while another session was still
      writing through it. All writes to registry members now happen under
      `g_players_mutex`, with a documented lock order (players → write) and
      `broadcast_system_chat` flipped to match (it previously took the write
      lock first — an ABBA inversion once broadcasts hold the registry lock)
- [x] **`SO_SNDTIMEO` on connections**: a peer that stops reading could stall
      the global write lock indefinitely; sends are now bounded like receives
- [x] **Max-players enforced atomically** at registry registration (the
      advertised cap was never checked; a 101st player could join a 100-cap
      server). The full-server disconnect goes out after Join Game, which
      clients accept any time in play
- [x] **Live online count in the status response** (`online_player_count()`),
      replacing the hard-coded 0
- [x] **Chat message length capped at 256** (vanilla's own limit) so an
      oversized message is never fanned out as a giant frame
- [x] **`tests/churn_test.py`** (ctest `join-churn`): steady bots stream
      movement while churners join/disconnect in cycles, hammering the
      registry add/remove + broadcast paths. Passed 5+ repeated ASan/UBSan
      runs after the locking fix; also caught a test-harness cwd bug (ctest
      runs from the build dir — the server now gets an absolute `--data` path)
- [x] Login Plugin Response parser bug fixed (see the login-plugin entry): the
      response's packet id was never consumed, so every real response was
      rejected and the session closed

Remaining risks are documented interim design limits, not bugs: one global
write lock (per-connection locks + the reactor arrive in Phase 5 §6.2), a
kicked-but-uncooperative client lingers up to the receive timeout before
its registry entry is dropped, and pre-play TCP handshake spam can still spawn
one thread per connection (no admission control before the async networking
phase).

The receive timeout is **derived from the keep-alive**, with vanilla's 30 s as a
floor: `keep_alive_ms + keep_alive_timeout_ms + 1 s`, never below 30 s
(`Connection::kDefaultReceiveTimeoutMs`). The shipped 10 s keep-alive and 15 s
reply window land below that floor, so the default is exactly 30 s — vanilla's
own number, from `Connection.configureSerialization`'s netty
`ReadTimeoutHandler(30)` — while a tuned cadence moves the backstop with it. A fixed 30 s was wrong the moment the
cadence was raised: with `PLUSMC_KEEPALIVE_MS=60000` no keep-alive is even sent
inside half a minute, so the socket closed under a client the keep-alive still
considered alive (advancement-persistence-wire's silent rejoin was dropped at
30 s, and its next play packet hit a broken pipe). `main.cpp` logs the effective
value before the listener starts — `socket read timeout: 361s (keep-alive 60s +
300s reply window)` — and the `socket-timeout` test pins the default, an
above-floor cadence, and a below-floor one without waiting any of them out.

The floor used to be 15 s, which was wrong in a way only a quiet client could
see: half a minute of silence is survivable in vanilla, and nothing about a
session is dead at 15 s — a client that is merely not sending (a test watching
the world, a client whose OS suspended it) was dropped mid-session. The tests
that watch the world without talking found it: `weather-wire` spends up to 24 s
idle in its rain step and was disconnected about half the time, which read as
"`/weather clear` does nothing". The *write* bound stays at 15 s; it has no
vanilla counterpart and exists so a peer that stops reading cannot stall a send
(and with it the shared broadcast machinery).

## Manual acceptance runbook

A human with a real client + premium account should follow
`docs/MANUAL_ACCEPTANCE.md` (offline flow, then premium flow). Everything
machine-verifiable has been verified by the automated suite; the runbook covers
what only a real client + live Mojang session server can confirm.

## Notes / open items

- Windows networking is out of scope for Phase 1 (POSIX-only guard in
  `src/net/tcp_server.h`). Platform order is macOS (primary) → Linux → Windows (third,
  via the small platform abstraction in PLAN §6.2 — see §3.5).
- `server.properties`/`eula.txt`/whitelist/ops parity is tracked in Phase 2 per
  PLAN §11, but keep CLI flags aligned with `server.properties` names where possible.
