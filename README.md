# +MC (PlusMC)

A Minecraft **Java Edition** server written from scratch in **C++** — engineered for speed,
scale, vanilla fidelity, and plugin compatibility, the way PumpkinMC is in Rust but native.

- **Fast:** multi-threaded, data-oriented C++ core with a data-driven content pipeline.
- **Vanilla-first:** loads Mojang's own data (registries, recipes, loot tables, tags, …) so
  content parity is *measured by construction* against a Parity Suite, not claimed.
- **Versions:** canonical simulation of the **latest release** (currently 26.2, protocol 776)
  with in-engine translation so older clients (down to **1.8**) can join.
- **Plugins (roadmap order):** own **native C++ plugin API** → **+MC Converter** (analyze /
  score / port Paper-Bukkit plugins) → **embedded-JVM bridge** to run unmodified Paper/Spigot/
  Bukkit `.jar` plugins (PatchBukkit-style) → **Pumpkin WASM plugin** compatibility.

> **Status:** Phase 0 ✅ (data tool + CI) · **Phase 1 done** — `plusmc` builds and
> serves **server list ping** and a full **join → play** flow for the current version
> (26.2 / protocol 776): login (**premium by default — `--offline-mode` for local/LAN;
> online verifies via RSA encryption + Yggdrasil auth**), known-packs negotiation, registry data, a void world with spawn
> chunk batch, keep-alives, two-player chat relay, **player presence** (tab list +
> in-world spawn/despawn, byte-validated against live two-player vanilla 26.2
> captures), **live movement relay** (rel moves / look / teleport), online-mode
> **skins** (hasJoined `textures` property replayed in the tab list), and **login
> plugin request/response** — with the online flow tested against a stubbed session
> server. A **bugfix + hardening pass** closed a broadcast use-after-free race,
> hardened framing against hostile length claims, and added a join/leave churn
> stress test, all clean under ASan/UBSan (~270k fuzz inputs).
>
> **Phase 2 (world & blocks) done — milestones A–F:** Anvil
> read/write round-trips (byte-verified against vanilla 26.2), chunk streaming
> from a real world (and on demand when a player moves), block place/break with
> full block-state ids, `/gamemode` `/tp` `/give` `/time`, world persistence
> with autosave + shutdown flush, hosting-panel compatibility
> (`server.properties` / `eula.txt` / `whitelist.json` / `ops.json`), a
> day/night clock, and vanilla-faithful block drops (tool gate from the
> code-side `requiresCorrectToolForDrops` flag). **16/16 ctest green** in
> Release and ASan. Premium/online mode is the default (`--offline-mode` for
> local/LAN).
>
> **Phase 3 (content depth) done — milestones A–J, gate green:** item registry +
> inventories, the full window protocol, block containers and block entities,
> the recipe engine + recipe book, furnaces + XP (as real orbs), the survival
> loop (health, hunger, armour, damage, death/respawn), status effects,
> enchantments, consumables/potions/brewing, fire (spreading and ageing on a
> scheduled block-tick queue), weather, mobs (pathing, melee, loot), crops and
> leaves on a per-chunk random-tick pass, and TNT (fuse, blast, chain reaction).
> Every rule is taken from the decompiled 26.2 source and pinned by a test: the
> exit criterion — **Tier A green** (`docs/PLAN.md` §3.1) — is a single
> end-to-end scenario (`ctest -L tier-a`) walking the whole Tier-A list in one
> session, and the full suite is **59/59** in Release and under ASan/UBSan.
> Progress trackers: `docs/PHASE1.md`, `docs/PHASE2.md`, `docs/PHASE3.md`.
> Manual-acceptance runbook: `docs/MANUAL_ACCEPTANCE.md`. Roadmap: `docs/PLAN.md`.

## Layout

```
docs/PLAN.md              # the master plan (read this first)docs/PHASE1.md             # Phase-1 task list / progress
docs/PHASE2.md             # Phase-2 (world & blocks) task list / progress
docs/PHASE3.md             # Phase-3 (content depth) task list / progress
src/                      # the engine (net/ protocol/ server/ world/)
tools/vanilla-data/       # Phase 0 data tool (C++)
tests/                    # ctest integration tests
```

## Build & test

Requires CMake ≥ 3.24, a C++20 compiler, zlib, OpenSSL (premium/online-mode encryption /
Yggdrasil auth), and libcurl or the `curl` CLI (for downloads).

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build       # builds plusmc-vanilla-data and plusmc
ctest --test-dir build --output-on-failure   # 16 tests: fixture encoders, loot,
                                              # status/ping, login, join(+online),
                                              # world-join, churn, block-interact,
                                              # commands, persistence, hosting
```

## Run the Phase-1 server

```bash
# Premium (default): only authenticated accounts can join (needs network reachability to Mojang)
./build/src/plusmc --host 0.0.0.0 --port 25565 --motd "A +MC server"
# Offline/LAN (no auth, cracked clients):
./build/src/plusmc --host 0.0.0.0 --port 25565 --offline-mode --motd "A +MC server (offline)"
```

The advertised version comes from the newest extract under `data/vanilla/` (run the
vanilla-data tool first) or `--protocol`/`--version-name` overrides. Point any Minecraft
client's server list at it, or drive a full offline join with `tests/join_test.py --offline-mode` (it
implements a raw-socket 26.2 client: login → configuration → play, two players, tab
presence, chat relay, movement, leave handling, graceful shutdown).

Fuzz the protocol parsing layer (frame parsing + codec) with `fuzz/frame_reader_fuzz.cpp`
— a libFuzzer target where the toolchain supports it, plus a standalone driver that runs
under ASan/UBSan anywhere. Build with `-DPLUSMC_BUILD_FUZZERS=ON`; see `fuzz/CMakeLists.txt`.


## Usage: vanilla-data

```bash
# latest release (26.2)
./build/plusmc-vanilla-data --version latest --out data/vanilla

# a specific version, from an already-downloaded jar
./build/plusmc-vanilla-data --version 1.21.11 --jar ~/Downloads/server.jar --out data/vanilla

# list what's available
./build/plusmc-vanilla-data --list-versions
```

Extracts `version.json` and the full `data/minecraft/**` datapack tree into
`data/vanilla/<version>/`, plus an `index.json` summary. The Phase-1 server reads
`version.json` from the newest extract to advertise its version/protocol.


## License

- **Core** (engine + tools): GNU GPL v3 — see [`LICENSE`](LICENSE).
- **Native plugin API** (planned, `src/pluginapi/`): dual **MIT OR Apache-2.0** so plugin
  authors can ship closed-source plugins — see [`LICENSE.PLUGIN-API`](LICENSE.PLUGIN-API).
- **Mojang data** is not covered by these licenses and is never committed to this repo —
  see [`NOTICE.md`](NOTICE.md) and `docs/PLAN.md` §2.3.
