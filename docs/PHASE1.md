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
- [x] Two-player join + chat relay + movement + clean shutdown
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
spawn, 0x79 system chat, 0x86 play update tags).

## Remaining Phase-1 work (ordered)

Play slice gap (real-client idle/terrain):
- [ ] **Chunk batch markers + spawn chunks** (Chunk Batch Start/Finished) so a real
      client leaves "Loading terrain" — feeds Phase 2 chunk streaming
- [ ] **Keep-alive** cadence (~every 10 s) so idle real clients do not hit their
      30 s read-timeout disconnect; respond to serverbound keep-alive acks
- [ ] Tab list (player info) + skins for other players
- [ ] Manual acceptance: join with a real 26.x client through the full flow above

Login slice (online mode):
- [ ] Login handshake flow: Login Start / Login Plugin Request-Response,
      **Mojang Yggdrasil online-mode auth** (Join Server request/verify), offline mode
- [ ] **Encryption**: RSA keypair handshake, AES/CFB8 stream cipher, enabling after
      `Set Encryption Request`

Cross-cutting:
- [ ] Refactor the per-connection dispatch from if/switch into a packet-id **registry
      table** (T0 data-driven codec architecture, per PLAN §6.1 `protocol/`)
- [ ] **Fuzz target** for frame parsing / `Reader` (libFuzzer), first CI corpus

## Notes / open items

- Windows networking is out of scope for Phase 1 (POSIX-only guard in
  `src/net/tcp_server.h`). Platform order is macOS (primary) → Linux → Windows (third,
  via the small platform abstraction in PLAN §6.2 — see §3.5).
- `server.properties`/`eula.txt`/whitelist/ops parity is tracked in Phase 2 per
  PLAN §11, but keep CLI flags aligned with `server.properties` names where possible.
