# Phase-1 manual acceptance runbook

Everything machine-verifiable in Phase 1 is covered by the automated suite
(`ctest`: `vanilla-data-smoke`, `status-ping`, `login-plugin`, `join`,
`join-online`) plus live wire captures against a vanilla 26.2 server. These
manual checks cover what only a **real client** and, for the premium flow,
**Mojang's live session server** can confirm. Run them once per supported
release before declaring Phase 1 complete, and again after any protocol- or
login-affecting change.

## Prerequisites

- A real Minecraft client matching the served protocol. Phase 1 targets 26.2
  (protocol 776). The server reports `--version-name` / `--protocol`; the
  launcher must allow the version (a modded/vanilla 26.2 install).
- For the premium flow: a **paid** Minecraft account (cracked/offline
  accounts cannot complete Yggdrasil auth) and network access to
  `sessionserver.mojang.com:443`.
- A built `plusmc` binary: `cmake -S . -B build && cmake --build build -j`.

## A. Offline flow (no account needed)

1. **Start** (premium is the default — add `--offline-mode` for LAN/cracked):
   ```bash
   build/src/plusmc --host 127.0.0.1 --port 25565 --motd "acceptance" --offline-mode
   ```
   Wait for `listening on 127.0.0.1:25565`.

2. **Multiplayer join**: add `127.0.0.1:25565` as a server. Expect:
   - Server list ping shows the MOTD, correct version name (26.2),
     and 0/20 players.
   - Join lands you **in-game** (empty void world) with no errors.
   - You can open chat and send a message (chat relay is exercised by the
     automated suite; confirm the client accepts it without "unknown packet"
     spam in `--debug` logs).

3. **Presence (two clients)**: launch a second client with a different
   username and join.
   - Tab list shows **both** players.
   - Each client sees the other **spawn in-world** at their join position.
   - Walk one player around: the other sees live movement with no
     teleporting/snapping (i16 rel-move path) — except when a large jump
     legitimately teleports (0x23).
   - Disconnect one: the other sees the player despawn and leave tab.

4. **Idle stability**: leave a client idle in-game for **10+ minutes**.
   - No timeout/disconnect (keep-alive path); wiggle the mouse occasionally
     to confirm rotation-only packets are accepted.
   - The server stays responsive to new joins.

5. **Clean shutdown**: Ctrl-C the server. Expect the log's `shutting down` /
   `bye` and exit code 0. (SIGTERM: `kill <pid>`.)

### Check off when
- [ ] Ping/status renders correctly
- [ ] Offline join reaches play with no client errors
- [ ] Chat is accepted and relayed (two clients)
- [ ] Tab list + in-world spawn both ways (two clients)
- [ ] Movement relays live without desync
- [ ] Leave/despawn handled cleanly
- [ ] 10-minute idle stay + fresh joins still work
- [ ] Ctrl-C / SIGTERM exit is clean (0)

## B. Premium flow (paid account, online mode)

1. **Start** (premium is now the default — just omit `--offline-mode`):
   ```bash
   build/src/plusmc --host 127.0.0.1 --port 25565 --motd "acceptance online"
   ```
   Expect `online mode: enabled` in the log.

2. **Join with the premium account**. Expect:
   - The encryption handshake completes (log: `login: <name>
     (authenticated via Yggdrasil)` — this confirms Mojang accepted the
     `hasJoined` digest, the one path the stub test cannot fully prove).
   - You reach play in-game.

3. **Skin**: press F5 / open the inventory or tab. Your character should
   render with your **real skin** (textures property from the profile is
   replayed in the tab-list entry).

4. **Wrong-account sanity** (optional but valuable): join the same server
   from a **second, different** premium account — both accounts must appear
   separately with their own skins.

5. **Negative checks** (any offline/cracked client, or a client that fails
   auth):
   - A client that cannot complete the handshake is disconnected; an
     authenticated-but-rejected join (e.g. blocked via a future whitelist)
     shows the disconnect reason in-game.
   - `--debug` logs show the failure reason server-side.

### Check off when
- [ ] `authenticated via Yggdrasil` appears against the **live** session server
- [ ] Premium join reaches play (encrypted channel end-to-end)
- [ ] Real skin renders (textures property intact through Login Success + tab)
- [ ] Second premium account joins independently with its own skin
- [ ] Auth failure paths disconnect cleanly with the vanilla reason

## C. Hosting panel + survival (Phase 2 milestone F)

1. **Layout a server root** the way a host does (a directory with the four
   files; the world is created for you), then start with just `--config-dir`:
   ```bash
   mkdir -p /tmp/host
   printf 'server-port=25565\nmotd=hosted by plusmc\nmax-players=4\ngamemode=creative\nwhite-list=false\nlevel-name=world\n' > /tmp/host/server.properties
   printf 'eula=true\n' > /tmp/host/eula.txt
   build/src/plusmc --config-dir /tmp/host
   ```
   Expect the log to advertise the file's motd/port and `serving world`,
   `/tmp/host/world/level.dat` to appear, and the world to survive a restart.
2. **EULA gate**: with `eula=false` (or no `eula.txt`) the server must refuse to
   start with the vanilla message; deleting `eula.txt` next to a
   `server.properties` should bootstrap one containing `eula=false`.
3. **Whitelist**: set `white-list=true` and add only your name to
   `whitelist.json`; a second account must be kicked at login with
   "You are not whitelisted on this server!" while the listed one joins.
4. **Ops**: add an `ops.json` entry for one name. A non-op's `/time query
   daytime` is denied with a permission message; the op's runs normally.
5. **Day/night**: watch the sky move over a couple of minutes (or `/time
   query daytime` rise). `PLUSMC_DAY_CYCLE=0` freezes the clock.
6. **Drops**: in survival with a wooden pickaxe, break stone → cobblestone
   drops as an item entity; break it bare-handed → nothing. Break dirt
   bare-handed → dirt. Give yourself a diamond pickaxe and break obsidian →
   obsidian drops.

### Check off when
- [ ] `server.properties` values are honoured (and a CLI flag overrides one)
- [ ] `eula=false` refuses to start; deleting the file bootstraps it
- [ ] Non-whitelisted name is kicked, listed name joins
- [ ] Non-op is denied commands, op is allowed
- [ ] Sky advances; `PLUSMC_DAY_CYCLE=0` freezes it
- [ ] Stone drops cobblestone to a pickaxe only; leaves drop a sapling

## D. Regression triggers to re-run after any change

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure          # 16/16
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-asan --output-on-failure
```

Plus a fuzz pass (CI `fuzz` job, or locally):
`cmake -S . -B build-fuzz -DPLUSMC_FUZZ=ON && cmake --build build-fuzz -j`

## Reporting

Record date, plusmc commit, client version, and pass/fail per checklist item
in the Phase-1 completion notes when filing the milestone.
