# Phase 1 — Network core (in progress)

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
      allowed so tests can stub the session server)
- [x] Login slice reworked into auth + finish: Encryption Request (server id,
      DER key, verify token, should-authenticate) → Encryption Response
      (RSA-encrypted secret + token) → token verify → hasJoined → enable
      cipher → Set Compression + Login Success (real Mojang profile) → ack.
      Failures after the response are sent **encrypted** (vanilla behaviour); a
      bad verify token closes the connection without a packet
- [x] `--online-mode` server flag (off by default; offline flow unchanged and
      still regression-tested)
- [x] `tests/online_join_test.py` (ctest `join-online`): fake Yggdrasil server
      + real encryption handshake with the `cryptography` python client —
      premium join reaches play with the Mojang profile, wrong verify token is
      silently closed, a 204 player gets an encrypted "Failed to verify
      username!" disconnect, and the hasJoined digest is cross-checked against
      an independent Python implementation of the Java hexdigest

Real-client manual acceptance against Mojang's live session server still needs a
premium account (the encryption handshake + cipher stream are byte-exercised by
the stub test above; the TLS path to sessionserver.mojang.com is otherwise
untouched code).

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
- [ ] Clientbound ids still live in `ids.h` as constants — they move into data
      tables with codegen (codecs for both directions)

## Remaining Phase-1 work (ordered)

Play slice gap (real-client presentation):
- [ ] Tab list (player info) + skins for other players
- [ ] Manual acceptance: join with a real 26.x client through the full flow

Login slice (online mode):
- [ ] Login Plugin Request/Response (modded servers / proxies)
- [ ] Manual acceptance with a premium account against Mojang's live session
      server

Cross-cutting:
- [ ] **Fuzz target** for frame parsing / `Reader` (libFuzzer), first CI corpus

## Notes / open items

- Windows networking is out of scope for Phase 1 (POSIX-only guard in
  `src/net/tcp_server.h`). Platform order is macOS (primary) → Linux → Windows (third,
  via the small platform abstraction in PLAN §6.2 — see §3.5).
- `server.properties`/`eula.txt`/whitelist/ops parity is tracked in Phase 2 per
  PLAN §11, but keep CLI flags aligned with `server.properties` names where possible.
