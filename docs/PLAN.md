 # +MC (PlusMC) — Master Plan

A Minecraft **Java Edition** server written from scratch in C++, designed for speed, scale,
vanilla fidelity, and plugin compatibility.

> **Codename:** PlusMC · **Core engine:** C++20/23 · **Primary target:** latest Minecraft release (26.x line)
> **Companion docs:** [`VERSION-MATRIX.md`](VERSION-MATRIX.md) (version/protocol/data tables)
>
> **Status:** Planning (this is the founding document). Current date: September 2026.
> Latest stable release at time of writing: **26.3 (protocol 777)**; 26.4 is snapshot-only
> and has no released protocol yet.

---

## Table of contents

1. [The ask, restated](#1-the-ask-restated)
2. [Double-checked facts & sources](#2-double-checked-facts--sources)
3. [Reality check: what "100% vanilla" and "1.8 → latest" really mean](#3-reality-check)
4. [How PaperMC actually handles versions (and why we can't copy that)](#4-how-papermc-actually-handles-versions)
5. [Version support architecture](#5-version-support-architecture)
6. [Engine architecture](#6-engine-architecture)
7. [Data pipeline: vanilla parity by construction](#7-data-pipeline)
8. [Performance engineering](#8-performance-engineering)
9. [Plugin strategy](#9-plugin-strategy)
10. [Testing & the parity suite](#10-testing--the-parity-suite)
11. [Roadmap & phases](#11-roadmap--phases)
12. [Repository layout](#12-repository-layout)
13. [Risks, mitigations & self-critique](#13-risks-mitigations--self-critique)
14. [Open decisions](#14-open-decisions)

---

## 1. The ask, restated

Build, from zero, in C++:

1. **A Minecraft server** ("+MC") that is *insanely fast / super optimized*, like PumpkinMC (Rust) but in C++.
2. **Nearly 100% vanilla features** — measured, not vibes.
3. **Supports clients from 1.8 up to the latest version** (26.x as of 2026).
4. **Plugin ecosystems**, in priority order (decided with the owner):
   - **Own native C++ plugin API** (first),
   - A **converter/analyzer** ("+MC Converter") that helps Paper/Bukkit plugins work on +MC,
   - Support for **unmodified Paper/Bukkit/Spigot `.jar` plugins** via an embedded-JVM bridge (later big phase, PatchBukkit-style),
   - Bonus: run **PumpkinMC plugins** (WASM components) too.
5. **Primary use-cases** (all four selected): vanilla survival/SMP, minigame & hub servers,
   large networks (1000+ players), and PvP servers — so the engine must be *correct*
   (full simulation) **and** *scalable* (multi-core) **and** *low-latency*.

This document is the single source of truth for *why* and *in what order* we build it.

---

## 2. Double-checked facts & sources

Everything in this plan was verified against public sources in September 2026. Where a claim
matters, a source is named so it can be re-checked when the plan is revisited.

### 2.1 Minecraft versions & protocol numbers

- Mojang switched to **year-based versioning in 2026** (`26.1`, `26.2`, …) after 1.21.x
  (source: mojang.com "Minecraft new version numbering system", Dec 2025).
- **Latest stable release: 26.3 → protocol 777, dataVersion 5023.** 26.4 is still
  snapshot-only; snapshots use synthetic protocols and are not translated.
- Protocol ladder (verified against PrismarineJS `minecraft-data` `protocolVersions.json` and
  minecraft.wiki "Protocol version"): `1.8 = 47` … `1.21 = 767`, `1.21.11 = 774`,
  `26.1.x = 775`, `26.2 = 776`, `26.3 = 777`. Full table in
  [`VERSION-MATRIX.md`](VERSION-MATRIX.md).
- Since `1.16.4-pre1`, **development builds use synthetic protocol numbers `≥ 0x40000000`**
  (1073741824) so they never collide with releases (minecraft.wiki).
- Every jar ships a `version.json` containing its **protocol version and data version**
  (minecraft.wiki, "Storage location") — this is our machine-readable ground truth.
- Mojang publishes a **version manifest** at `https://piston-meta.mojang.com/mc/game/version_manifest_v2.json`
  listing every version. Each entry points at a per-version metadata JSON (also on
  piston-meta) that holds the actual server/client download URLs and checksums — the schema
  no longer embeds `downloads` inline (discovered & handled during Phase 0).

### 2.2 Reference servers (what exists, what it proves)

| Project | Language | Age (2026) | State | Lesson for us |
|---|---|---|---|---|
| **Paper/Spigot** | Java | ~12–13 yr | De-facto standard; ~100% vanilla | It is a *per-version fork of Mojang's server* — see §4 |
| **PumpkinMC** | Rust | ~28 mo to beta (Aug 2026) | Beta; "far from feature parity with vanilla" (their own GitHub discussion #99) | Even an excellent modern team needs years to approach parity; **plugin API went WASM** (Feb 2026, dual MIT/Apache-2.0) |
| **PatchBukkit** | Rust+Java | 2026 | "Early development with growing support" | Embedded-JVM + protobuf FFI is the proven way to run Bukkit/Paper jars on a native server — we copy the *architecture*, not the code |
| **Cuberite** | C++ | ~15 yr | Officially ~1.8–1.12.2 era | The classic failure mode: hand-wiring each new protocol version → you permanently lag behind. Design versioning as *data*, not code |
| **Minestom** | Java | ~5 yr | No survival parity; powerful extension API | Even a well-funded OSS API-first server doesn't reach full vanilla mechanics |

### 2.3 Resource rule

Follow [NOTICE](../NOTICE.md#mojang-data). Implement behavior independently.
Borrow all Minecraft resources read-only from a local installation. Use
original art and synthetic fixtures. Never copy or ship game code or resources.

### 2.4 Why these facts reshape the plan

1. "Support 1.8 → latest" cannot mean "run 8 eras of simulation perfectly" — see §3–§5.
2. "100% vanilla" is only measurable if we **define it as a test suite** (§10).
3. Plugin compatibility is three different products (native SDK, converter, JVM bridge) and
   must be phased (§9).
4. Every Minecraft release (~3–4/yr now) must be a **data refresh + mechanics patch**, not a
   rewrite — the architecture in §6–§7 exists to make that true.

---

## 3. Reality check

### 3.1 What "nearly 100% vanilla features" means

Vanilla Minecraft is roughly: a block/redstone/fluid physics engine, hundreds of items and
blocks, a full combat system, a mob/AI ecosystem (100+ entity types), a data-driven
worldgen pipeline, villages/structures, enchantments/potions/status effects, advancements,
a command engine, inventories/containers/recipe book, scoreboards, statistics, and more —
plus **multiplayer protocol, auth, and save formats** for each era.

Nobody has ever shipped that from scratch for a *current* version. Not Cuberite (15 yr),
not Pumpkin (2.5 yr, beta), not Minestom. So:

- **"100% vanilla" is a direction and a measuring stick, not a single milestone.**
- We define it as **coverage tiers**, each with an automated Parity Suite (§10) that is the
  *only* accepted definition of "done":
  - **Tier A — Playable core:** join/spawn, movement, chat, blocks place/break, day cycle,
    drops, inventories, containers, crafting, furnaces, XP/levels, death/respawn, commands.
  - **Tier B — Mechanics depth:** combat/damage/armor, hunger, status effects, enchantments,
    redstone, fluids, pistons, TNT, projectiles, mobs (hostile + passive), breeding,
    villagers/trading, raid/boss basics, advancements, statistics, scoreboards.
  - **Tier C — Full content parity:** every mob behavior, structure, biome, worldgen feature,
    enchant, advancement, vanilla bug-for-bug behavior our Parity Suite can express.
  - **Tier D — Scale & ops:** 1000+ players on commodity hardware, anti-lag, imports,
    proxy compatibility, backups.

Release 1.0 means: **Tier A + Tier B are green on the Parity Suite for the then-latest
release, with Tier C ≥ 90% measured coverage**, and plugins/multi-version §5/§9 features at
their own declared maturity.

### 3.2 What "support 1.8 to the latest" means (decision D1)

The owner asked "how does PaperMC do it?" — short answer in §4, full consequence here:

**One engine, one canonical simulation version.** The engine simulates the *latest* game
(the 26.x line). Clients from any supported older version (down to 1.8) connect through an
**in-engine protocol/content translation layer** — the same mechanism the ViaVersion family
uses in front of modern Paper servers today (networks run 1.8.9 PvP clients into 1.21 Paper
every day). Older clients therefore experience **modern mechanics**; what we guarantee them is
*join, play, and have the world, blocks, items, chat, and combat behave sensibly and
consistently* — with per-version approximations only where the old protocol physically cannot
express new content.

**Explicitly out of scope (until revisited in §14):** era-accurate simulation profiles that
recreate 1.8 redstone quirks, 1.9 combat, or 1.12 worldgen inside the same engine. That is a
second server's worth of work per era and no one has ever done it.

### 3.3 Non-goals (stated so scope can't creep)

- **Bedrock Edition clients** (Geyser-style translation is a separate product).
- **Forge/Fabric/Liteloader-style mods or third-party mod loaders.** They require deep
  client hooks and a per-loader ecosystem; +MC does not host them. The only client extension
  path is the first-party, signed, WASM-sandboxed companion client planned in §9.7, which
  never loads server-supplied native code. Ordinary plugin-level extension (§9.2–§9.4)
  remains server-only.
- **Snapshot/pre-release builds as served versions.** We follow stable releases only (dev
  protocol numbers are synthetic and ignored).
- **Era-accurate old-version mechanics** (D1 above), unless §14 reopens it.
- **Copying Mojang code or assets** beyond the terms in §2.3.

### 3.4 Effort honesty

- Solo developer: this is a **multi-year marathon** even to Tier B. The roadmap is ordered so
  there is a demoable milestone every few months, and so a community can form early (that is
  how Pumpkin survived 28 months to beta with ~dozens of contributors).
- If your real goal is "a Paper-quality modern server with the *least* total work," the honest
  engineering answer is Paper itself (or Pumpkin + PatchBukkit). **The bet we are making is
  that C++ native performance/scale plus a genuinely nice native plugin API creates something
  those can't.** Everything in this plan optimizes for that bet, not for "least work."

### 3.5 Platform support order (decided)

- **macOS — first-class, primary.** The owner's daily platform; every PR must build and pass
  here and in CI (macos-clang). It is the reference platform for correctness.
- **Linux — first-class, secondary.** CI runs gcc + clang on ubuntu; because most production
  Minecraft hosts are Linux, scale/ops validation (Phase 5) happens on Linux first.
- **Windows — supported, third priority.** The goal is a genuinely working server on Windows,
  not a separate product. Engine code (codec, framing, status, future sim) is written
  portable from day one; the OS-touching surface stays tiny and isolated so Windows is a
  backend swap, not a rewrite: `net/` (Phase 1 is deliberately POSIX-only — see the `#error`
  guard in `src/net/tcp_server.h`), signal handling in `src/main.cpp`, and the async I/O
  reactor (`io_uring` on Linux, `kqueue` on macOS, IOCP on Windows via the small abstraction
  in §6.2). Windows builds are added incrementally once macOS/Linux milestones are met.

---

## 4. How PaperMC actually handles versions

People often assume Paper "supports many versions with one codebase." It does not:

1. **Paper is not a reimplementation.** For each Minecraft version, the Paper team takes
   *Mojang's actual server* for that version, applies Mojang's official mappings to make
   names readable, and layers thousands of their own patches on top. "Paper 1.21.4" **is**
   Mojang 1.21.4 + patches. That is why Paper is ~100% vanilla: it literally runs vanilla.
2. Therefore **version support = maintaining N parallel forks**, one per supported release.
   It is cheap for them because each fork starts from Mojang's code and their patch set
   mostly applies cleanly. But the API and internals they expose change every version.
3. **Plugins compile against one version** (declared in `plugin.yml` `api-version`) and are
   usually version-locked: many touch `net.minecraft.server.*` (NMS) or versioned Paper APIs,
   which is why "will it run on 1.21.4" is a real question even on Paper, and why servers
   running many plugins are pinned to one version (1.8.8, 1.12.2, 1.16.5, 1.20.1, 1.21.x are
   the famous plugin islands).
4. **Cross-version play** is provided by a *separate* translation layer — ViaVersion family —
   that sits between old clients and a modern server.

**Why we can't copy that:** Mojang's server is proprietary Java we may not fork. A from-scratch
engine has *one* codebase, so its only rational strategy is the ViaVersion one: canonical
modern simulation + translation toward each old client, driven by data (§5, §7).

---

## 5. Version support architecture

### 5.1 Canonical version policy

- **Canonical internal game version:** latest stable release at build time (26.3 now,
  protocol 777). Development snapshots, including the 26.4 snapshots, are not canonical
  targets.
- Every time a new release lands, the **data refresh pipeline** (§7) upgrades content data;
  gameplay code changes only where mechanics actually changed (diff-driven from the Parity
  Suite, §10).
- Protocol translation targets old *clients*; world data is always stored in the modern
  format internally.

### 5.2 Translation tiers (clients → canonical)

Tiers are ordered by how much work each translation step is. Full per-version table in
[`VERSION-MATRIX.md`](VERSION-MATRIX.md). Summary:

| Tier | Client range | Why it's a tier boundary |
|---|---|---|
| T0 (canonical) | 26.x | Full parity target |
| T1 | 1.20.5–1.21.11 | Data-component era; same codec family as modern |
| T2 | 1.19.4–1.20.4 | Pre-`1.20.5` protocol changes |
| T3 | 1.19–1.19.2 | Chat-signing & 1.19.1 changes |
| T4 | 1.18–1.18.2 | Deep-slate world height (-64…320), chunk format change |
| T5 | 1.16.5–1.17.1 | Cave-cliffs era + dataVersion jump |
| T6 | 1.14–1.16.4 (477–754) | Combat-update mechanics; dimension codec (1.16) |
| T7 | 1.13–1.13.2 | **The Flattening** — numeric → namespaced IDs (biggest mapping cliff) |
| T8 | 1.9–1.12.2 | Post-combat-update old world (1.12.2 plugin island) |
| T9 | 1.8–1.8.9 | Oldest target; PvP client island (protocol 47) |

Each tier is a pipeline of declarative, data-driven translators:

1. **Packet translation** — packet IDs and field layouts per tier. Modern-era layouts we code;
   old layouts are derived from community protocol data (PrismarineJS `minecraft-data`
   maintains them and is the reference we validate against). Snapshot protocol numbers are
   synthetic (`≥ 0x40000000`) and are *not* supported — releases only.
2. **Content mapping** — block/item/entity/effect ID maps across the 1.13 Flattening and per
   major content drops. Generated from old vs new registry dumps (both are data, see §7).
   Unknown/new content degrades to a configured fallback (the ViaRewind approach: 1.8 client
   sees a modern block as its nearest old visual).
3. **Semantic mapping** — NBT → data components (1.20.5+), chat component formats per era,
   skin/flavor data, enchantment renames, chat-signing policy for pre-1.19.1 clients.
4. **Feature policy** — a per-tier capability matrix (e.g., old clients can't show new
   particles/menus; some new mechanics are hidden for them) with defaults + config overrides.

**Performance note:** translation happens on the wire codec path, off the simulation threads;
a translated session should cost less than a few % of a core.

### 5.3 World data across eras

- **On disk:** always modern format. We implement one correct modern Anvil read/write path
  (sections, paletted containers, heightmap, light) — never one writer per era.
- **World import (later feature):** reading a folder saved by an older server version.
  Within the modern era (1.20.5+ → 26.x) that is a dataVersion bump + targeted upgrade
  steps. Older eras (pre-1.13 numeric IDs, pre-1.18 heights, pre-1.20.5 NBT items) get
  **import converters written per era**, in the same spirit as Mojang's DataFixerUpper but
  only for the few paths we actually support. Importing is optional and never blocks core.
- **Cross-era multiplayer sharing a world:** out of scope. One world = canonical mechanics.

### 5.4 Chat signing (1.19.1+)

Old clients cannot produce signed chat. Policy: per-tier chat-security profile; servers that
want maximum old-client compatibility run with secure profile relaxed for legacy sessions
(configurable, default documented like current modern servers).

### 5.5 Networking expectations of the broader ecosystem

Support what network owners need: status ping, modern + legacy BungeeCord/Velocity forwarding
(so +MC slots into existing networks), online/offline auth (Yggdrasil), server list
customization, query/RCON later, and player-info/skin pipelines. Bedrock is an explicit
**non-goal** (out of scope).

---

## 6. Engine architecture

```
┌──────────────────────────  +MC Core (C++) ──────────────────────────┐
│                                                                      │
│  Network layer          Simulation core          Persistence         │
│  ┌──────────────────┐   ┌──────────────────┐   ┌──────────────────┐  │
│  │ codecs/translation│   │ world (regions)  │   │ Anvil save       │  │
│  │ (T0..T9 tiers)    │  │ chunks/sections  │   │ async I/O        │  │
│  │ auth/encryption   │   │ tick scheduler  │   │ autosave/backup  │  │
│  │ status/ping       │   │ entities (ECS)  │   └──────────────────┘  │
│  │ proxy forwarding  │   │ blocks/redstone │   Registry & data      │
│  └──────────────────┘   │ fluids/physics   │   ┌──────────────────┐  │
│                         │ lighting         │   │ loaded vanilla   │  │
│                         │ combat/items     │   │ data (§7) +      │  │
│                         │ AI / spawning    │   │ codegen'd tables │  │
│                         │ commands/perms   │   └──────────────────┘  │
│                         └──────────────────┘                        │
│  Plugin hosts (see §9): native SDK (Tier 0), WASM (later),          │
│  embedded JVM bridge (later), converter (CLI + in-server)           │
└──────────────────────────────────────────────────────────────────────┘
```

### 6.1 Module layout (target tree — grows as phases land)

```
src/
  core/         startup, config, lifecycle, logging
  net/          listeners, framing, compression, encryption, per-conn state machine
  protocol/     packet defs (canonical T0) + generated codecs
  translation/  T1..T9 tier pipelines, content/semantic maps (data-driven)
  auth/         Yggdrasil online/offline, skins, proxy forwarding
  registry/     loading vanilla data (§7), codegen'd lookup tables
  world/        chunk storage, sections, Anvil I/O, heightmaps
  light/        async lighting engine
  sim/          tick scheduler, regions, entities (ECS), blocks/redstone/fluids
  combat/  ai/  villages/  worldgen/      (mechanic subsystems)
  commands/     command tree, permissions
  pluginapi/    native plugin ABI (headers), loader, event bus (§9.2)
  bridge/       JVM bridge host (Phase 10)
tools/
  vanilla-data/   local server compatibility metadata (§7)
  converter/      plugin analyzer/porter (+MC Converter)
tests/  bench/  data/vanilla/<version>/   (local compatibility metadata, gitignored)
```

### 6.2 Concurrency model (built for 1000+ players and large worlds)

- **Fixed 20 TPS timestep** with headroom accounting, like modern optimized servers.
- **Region-based parallelism:** the world is partitioned into tick regions with their own
  ownership (the approach multithreaded servers/Pumpkin use). Each region ticks entities,
  blocks, redstone, AI on a worker; cross-region effects (projectiles, sounds, chunk borders,
  player crossing) are exchanged through deferred, ordered messages. Net result must be
  **deterministic enough to test** — ordering contracts are defined in the sim spec, not by
  accident of thread timing.
- **Async everything-else:** chunk generation, chunk I/O, saves, lighting, packet send, and
  auth all run off the sim threads. Zero blocking calls in the tick path.
- **Data-oriented design:** SoA entity storage (ECS), paletted chunk sections mirroring
  vanilla's format, arena/pool allocators, no per-block heap churn, no lock contention on hot
  paths (SPSC queues between threads).
- **Networking:** async I/O (`io_uring` on Linux, `kqueue`/IOCP elsewhere — via a small
  abstraction, e.g. asio or a thin custom loop), packet batching per tick, TCP_NODELAY +
  coalescing, compression offloaded, and a per-connection protocol state machine on a worker
  pool (players chat/fly while the sim runs elsewhere; only sim-relevant packets hit the sim).

### 6.3 Block, item, and registry model

- Runtime block/item handles are **namespaced registry IDs**, not numeric IDs (the 1.13+
  model). Numeric IDs exist only inside old-client translation tables.
- Block *states* are compactly encoded in paletted sections; behaviors are dispatched through
  a generated state machine from vanilla data plus our C++ behavior implementations.

### 6.4 Engineering tooling & dependency policy

Multi-year C++ projects live or die by conventions, so fix these in Phase 0:

- **Toolchain:** C++20 now (verified builds with AppleClang 13, GCC, Clang); move to C++23/26
  when all CI toolchains support it. CMake ≥ 3.24 + Ninja. CI matrix: macOS + Linux both
  first-class (macOS primary per §3.5), Windows added behind the platform abstraction.
- **Quality gates:** `clang-format` + `clang-tidy` on every PR; ASan/UBSan in CI, TSan for
  the sim tests, libFuzzer for packet parsers. No warnings allowed on the main toolchains.
- **Dependency policy:** prefer small, battle-tested C libs over frameworks; each dependency
  needs a written justification. Likely keepers: OpenSSL (RSA/AES/outbound TLS), zlib + zstd
  (compression), a JSON lib (evaluate simdjson for hot paths; the tiny self-contained parser
  in `tools/vanilla-data` stays for tooling), protobuf (only for the JVM bridge, Phase 10).
  Candidates to decide later: logging, test framework (doctest/Catch2-style), networking
  (asio vs thin custom loop — see §6.2), WASM runtime (Phase 8).
- **Profiling culture:** Tracy/perf available from Phase 1; every perf-sensitive change ships
  with a before/after from `bench/`.

---

## 7. Data pipeline

### 7.1 Installed resources

The [server metadata reader](../tools/vanilla-data/README.md) reads a local
server jar in memory and records compatibility numbers. The [native client](NATIVE-CLIENT.md#6-installed-resources)
checks a live game installation and stores only an index of references and
hashes. Neither workflow downloads the game or extracts a resource tree.
Historical generator instructions that assume extracted game files are obsolete.

### 7.2 What is *not* data (the real work)

Worldgen *code* (density functions exist as JSON in modern versions — a huge win — but the
engine that interprets them is ours to write), mob AI, redstone ordering, combat math,
packet layouts, and every "surprising quirk" vanilla players depend on. **Those are the
person-decades.** The Parity Suite (§10) is the ledger that tracks them.

---

## 8. Performance engineering

**Targets (measured in CI, hardware noted):**

- Steady **20.0 TPS** (no dropped ticks) under load; `mspt` never sustained above ~45 ms on a
  benchmark world with 200+ players simulated, on commodity hardware (8-core).
- Design headroom for **1000+ concurrent players** on multi-core hosts (regions scale with
  cores; the sim is not a single-thread bottleneck by construction).
- Startup: load vanilla data + empty world in **< 5 s** (Pumpkin's "1000× faster startup"
  claim shows what data-driven native servers achieve — we should land in the same league).
- Memory: a loaded, lit chunk far under 100 KB average; no per-tick heap allocation on the
  sim path (arena/object pools); stable long-run RSS (no leak creep — measured over 24 h soak).
- PvP / low-latency (selected use-case): player packet → server response within **one tick
  (≤ 50 ms)** at 200+ simulated players; entity state broadcast on the standard 20 Hz cadence;
  no per-player per-tick work that grows superlinearly with world size.

**Techniques (shortlist):** §6.2 concurrency; async light engine in the spirit of
Starlight-class algorithms (our own implementation); SIMD where it pays (light, heightmaps,
bulk block ops); zero-copy packet paths with per-tick batching; Zstd/zlib choices behind a
codec knob; Tracy/perf profiling as a daily habit; a `bench/` harness with regression gates.

**Honest note:** raw speed is *not* the hard part of this project (C++ + data-driven design
will be fast). Correctness at speed is the hard part. Benchmarks without the Parity Suite
measure nothing.

---

## 9. Plugin strategy

Three products, one roadmap. Decided order: **own native API first → converter → JVM bridge
(later) → Pumpkin-WASM compat (bonus).**

### 9.1 The three ecosystems we must serve

| Ecosystem | What plugins actually are | Feasibility of running unmodified |
|---|---|---|
| +MC native (ours) | C/C++ shared objects against our ABI | Native (duh) |
| PumpkinMC | **WASM components** (WIT-defined API; API MIT/Apache-2.0) | High — host same `.wasm` via a WASM runtime + implement their WIT interfaces |
| Bukkit/Spigot/Paper | **Java bytecode** against versioned APIs + often NMS/reflection | Only via an embedded JVM + reimplemented API surface (PatchBukkit proves it) |

### 9.2 Phase: own native plugin API (+MC SDK)

The implemented SDK scope and its checks are defined in
[`NATIVE_SDK.md`](NATIVE_SDK.md); broader ecosystem/platform acceptance is tracked
in [`PLUGIN_ACCEPTANCE.md`](PLUGIN_ACCEPTANCE.md).

- **ABI:** stable, versioned **C ABI** with an optional C++ header wrapper.
  Complete original fields retain their layout under ABI 1, and new fields are
  appended. A module guards appended features with the host's `struct_size`.
  Content-data refreshes do not themselves change this ABI; retained prior-host
  execution checks one guarded consumer, rather than promising every binary on
  every engine version.
- **Surface:** lifecycle (`on_load`/`on_enable`/`on_disable`), typed **events** (player,
  block, entity, world, server) with cancel/skip semantics, **commands** + command tree
  registration, **scheduler** (sync/async/after-ticks), **permissions** (provider interface
  with defaults), **config** (TOML/JSON), world/entity/player accessors over the core API,
  metadata, and a plugin manifest (`+mc-plugin.toml`).
- **Threading contract:** callbacks run on documented host/session/worker
  threads. The host copies snapshots, queues session-owned mutations, checks
  inputs and drains callbacks before unload. Plugin state still requires
  synchronization, and native memory errors or nonreturning callbacks can crash
  or stall the process. Blocking work belongs on the async API.
- **Security:** native code is trusted (server-owner's choice, like every native game
  extension). For untrusted third parties, the WASM host (§9.5) is the sandboxed path.
- **Ecosystem:** template repo, examples, docs site, and a small stdlib (economy/chat/homes
  style modules) to seed adoption.

### 9.3 Phase: +MC Converter (the "make Paper plugins work for +MC" tool)

Honest scope: **automatically translating arbitrary Java plugin logic to native C++ is not
generally possible** (Java reflection, dynamic classloading, versioned NMS, bytecode agents).
What a converter *can* do — and what we will build:

1. **Analyzer:** decompile-free static scan of the plugin jar (bytecode-level, using the same
   tooling the JVM bridge needs later). Output: target server/API version, `api-version`,
   exact Bukkit/Spigot/Paper classes and methods used, **NMS usage report**, reflection
   hotspots, and a **compatibility score** (Green/Yellow/Red).
2. **Mapper:** where the plugin only uses clean API surface, produce a **mapping report** from
   Bukkit/Paper API calls to the +MC native API (or, later, to the JVM-bridge equivalent).
   Version-to-version NMS mappings come from Mojang's official mappings (which exist for the
   eras we support) — this also powers the JVM bridge.
3. **Porter:** for Green/Yellow plugins, emit a **port scaffold** (native +MC project with the
   plugin's config, commands, permissions, and events generated/translated where mechanical) —
   turning "porting a plugin" from weeks to hours for well-behaved plugins.
4. **Registry:** a public **compatibility catalog** ("+MC Verified") of popular plugins with
   their score, tested version, and port status — the thing server owners will actually check
   before switching. The local index is `plusmc-convert catalog`; the hosted list, its history
   and its review process are future work.

The converter is also the natural place to implement the user-facing idea of "a plugin that
makes Paper plugins work": it runs as a CLI **and** as an in-server module.

### 9.4 Phase (later, large): JVM bridge — run unmodified Paper/Bukkit .jar plugins

Architecture blueprint = **PatchBukkit's proven design** (Pumpkin-MC/PatchBukkit
`ARCHITECTURE.md`; we reimplement, we don't copy):

- A **Java side** that reimplements the server-side Bukkit/Spigot/Paper API surface
  (`org.bukkit.*`, `io.papermc.paper.*`) over a narrow native bridge, and a **C++ side**
  that hosts an embedded JVM **on its own dedicated thread**. Bridge calls serialize
  through one worker so each JNI environment stays on its owning thread and the bridge
  has one explicit execution order.
- **FFI:** JNI for C++→Java; Java **FFM + Protocol Buffers** for Java→C++ (PatchBukkit's
  faster, type-safe choice). Protobuf `.proto` definitions generate both sides.
- **Plugin loading:** discover jars, resolve inter-plugin dependencies (topological load
  order), **resolve Maven libraries at runtime** (many plugins ship only their own code),
  then instantiate/enable via a custom plugin loader.
- **Events & commands:** bidirectional bridge; C++ fires engine events → Java dispatches
  through the Bukkit event system → cancel status returns to C++. Commands route to the
  appropriate side.
- **Version pinning:** the bridge targets **one Paper API profile per era** (start: the
  modern Paper API matching our canonical version). NMS-touching plugins are handled by a
  mapping layer where the calls are mappable; the rest get a precise "why not" from the
  analyzer (§9.3).
- **Threading contract (the hard part):** plugin event handlers must not race the C++ sim.
  The bridge runs handlers on the region/main threads (sync) or marshals to them; hot
  lookups cross the FFI in batches, not per-object calls.
- **Success metric:** a curated **anchor-plugin catalog** (EssentialsX-class utilities,
  LuckPerms, WorldEdit-core flows, Vault/PlaceholderAPI-style APIs, CoreProtect, Multiverse-
  class multiverse) green in CI on a real world. Each catalog entry names the exact unmodified
  JAR and pinned Paper API profile, records its declared dependencies/libraries, and proves
  startup, enable/disable, representative API calls, event delivery plus cancellation,
  command execution and suggestions, permissions, scheduler/thread behavior, persistence/config
  access, and interaction with another anchor where applicable. A green catalog is a runtime
  result from the real bridge; descriptor parsing, bytecode analysis, a private bridge-owned
  entrypoint, or a converter report cannot substitute for it. Anchor plugins *are* the spec for
  the bridge. NMS/reflection-heavy plugins are separate entries with explicit mapped coverage or
  a precise unsupported reason; the catalog never treats a clean `api-version` field as proof of
  compatibility.

### 9.5 Bonus phase: PumpkinMC plugin (WASM) compatibility

Pumpkin plugins are compiled to **WASM components** whose interface is public WIT
(`pumpkin-plugin-wit` v0.2, dual MIT/Apache). Because the API is open and versioned, +MC can host
the **same `.wasm` files** by implementing those WIT interfaces on a WASM runtime (wasmtime
class runtime via C API) — a genuine "Pumpkin plugins run on +MC" story, and our sandboxed
plugin path in one move. Risks: Pumpkin's API is young and changing (they announced the WASM
switch Feb 2026); we track a pinned WIT version and treat this as an ecosystem adapter that
lags their releases.

### 9.6 Later phase: server-driven content (without a per-pack client mod)

The native API (§9.2) extends the **server**; it cannot yet make a client render a
block, item, mob, sound or dimension the client binary has never seen. That is
the gap between "+MC plugins" and the ceiling Paper hits too: a Sift-style
content update — new ores, fluids, mobs, skyboxes, sounds — needs a client mod on
every player today. The fix is not a bigger hardcoded registry; it is to make the
client dumb and the server authoritative about **content**, with one rule:

> *The server dictates reality; the client only draws it.*

Scope note: +MC is a **server**, so none of this makes a stock Minecraft client
render content it does not ship. "The client" here is either a +MC companion
client we would ship, or a thin content-driver mod installed once that implements
the manifest/registry protocol — much smaller than a per-content-pack mod. Until
one of those exists, a server using custom content must present vanilla
fallbacks to vanilla clients and know which client is which; that negotiation
is part of the manifest version, not an afterthought. The launcher, per-server profile
and sandboxed client runtime that would ship such a client are planned in §9.7; this
section remains the server-side content contract.

- **Session content manifest.** On join the server sends a versioned manifest:
the content ids registered for this session, the numeric block/entity/item ids
they map to, and an asset table (kind, byte size, SHA-256, inline or CDN URL).
The client resolves it before spawn. Unknown kinds and a missing or unverified
asset fall back to a placeholder; they never make the client trust the server
more.
- **Content-addressed asset cache.** Assets are fetched by hash, verified before
use and installed atomically under a per-server cache directory. The cache is
keyed by SHA-256, so two servers share an entry and a changed file is a new key.
The client caps file size, asset count, decode dimensions and decompression
ratio; a malformed PNG, model or audio file is dropped and the session is refused
with a logged reason; a hash mismatch deletes the bytes, refuses the session and
tells the player. Downloads are chunked, resumable and abortable.
- **Data-driven registries.** No block id, model path or mob behaviour is
hardcoded in the client. A custom block is a generic state whose manifest entry
declares its properties (solid, light, hardness, render layer, texture set); a
custom entity is a generic renderer plus a server-chosen model/animation set.
The server owns behaviour; the client owns presentation. Numeric protocol ids
become a session-local namespace with the vanilla registry as the fallback and
the vanilla client's own data as the compatibility floor.
- **Server-sent presentation parameters.** A small typed set of shader uniforms
(time, fog colour/density, sky gradient, ambient tint), particle/sound events and
animation states can be streamed. This is **data, not shader source**: the client
ships a fixed shader set with named uniforms, and the server may only set values
inside declared ranges. Custom geometry, if it comes, is a bounded fixed-format
vertex/index stream with explicit limits, not a file the client parses as code.
The same rule covers custom skyboxes and fluid ripples.
- **Lua for content logic (server only).** A LuaJIT/Sol3 embedding gives content
authors a fast no-compile path (`RegisterBlock`, `RegisterEntity`, recipes,
events). The script runs **only on the server**, in a sandbox with no
filesystem/network/process access and per-tick instruction, memory and wall-clock
budgets. It binds to the same C ABI as native plugins, so a hot path can move to
C++ later without changing the content pack's surface. The client never receives
Lua, bytecode, native code or shader source.
- **Security is the feature.** The lesson of the 2023 BleedingPipe class of
mod-network exploits is that "the server sends it, the client runs it" is a
remote-code-execution design. Therefore: no executable payloads (`.so`, `.dll`,
`.exe`, scripts, bytecode, shader source) ever cross to the client; assets are
parsed by maintained, fuzzed libraries (for example `stb_image` for PNG/JPEG and
`tinyobjloader`/glTF parsers for geometry) behind strict length/format checks;
filenames are never taken from the server (ids map to hashes, hashes map to a
cache path); paths are sanitised and confined to the cache root; every asset is
SHA-256 verified against the manifest the client received; asset downloads use
TLS and the manifest is authenticated as part of the session; size/count/time budgets and
a kill switch bound the damage. A malicious server can waste bandwidth, show ugly
content or disconnect the player — it cannot run code or write outside the cache.
- **Failure and compatibility.** Manifests negotiate a version; unknown fields
are ignored; a client that cannot verify content joins in a vanilla-only mode
with placeholders rather than executing anything. A server may advertise a
resource-pack URL, but the client's verification and sandbox rules are identical.

Ordering: the native API and its lifecycle stay the trusted path; §9.6 is the
untrusted-content path, alongside the WASM host (§9.5). Start with textures and
block models, then custom block states/entities, then sounds/animations, then
shader uniforms; Lua content comes after the registry and asset pipeline because
it is only as safe as the data it can describe. This is deliberately a post-1.0
phase: it changes the client's rendering and registry architecture, and the
security budget (fuzzing, parser hardening, cache isolation) is most of the work.

### 9.7 Later phase: launcher, mod delivery and isolated client packs

The desktop launcher and command-line core install signed packages into
per-server profiles. The native companion checks the profile on join and runs
bounded presentation WASM. Operators publish signed `.pmcpack` exports at an HTTP(S)
URL. Each export carries signed metadata and declared client content. Native
libraries stay in the server's private `.pmcmod` archive.
See [the launcher guide](PHASE13.md#2d-desktop-launcher), [client plan](NATIVE-CLIENT.md)
and [distribution gates](MOD_DISTRIBUTION.md).

The requirement is a server that can advertise a mod, a player who is prompted on join,
automatic platform checking and download, and a client that stays simple. The design keeps
three artifacts separate:

| Artifact | Runs where | Delivered how |
| --- | --- | --- |
| Native server mod (C++/Rust) | Server only | Installed by the server owner; never sent to a client |
| Client pack (WASM + data assets) | +MC companion client only | Signed archive, downloaded by the launcher after a prompt |
| Paper/Bukkit `.jar` | Server only, through the JVM bridge (§9.4) | Installed by the server owner; no client download |

**The hard rule:** a server never sends native code, scripts, bytecode or shader source to
a client. Client presentation code is a `wasm32-wasip2` component in a capability-limited
host; assets are data. A server that needs custom rendering advertises a client pack; a
server that only changes gameplay needs none.

**Server gate.** Before loading, the server validates the signed package, checks the exact
host target (`macos-aarch64`, `macos-x86_64`, `linux-x86_64`, `linux-aarch64`,
`windows-x86_64`, ...), inspects the binary header (ELF/Mach-O/PE and architecture), checks
the ABI/engine range and resolves dependencies. A missing target or failed signature refuses
the plugin with a logged reason; the server and unrelated plugins still start. A foreign
binary is never executed "to test" compatibility.

**Join flow.** The launcher inspects an unsigned offer over `plusmc:mods/v1`.
Desktop installation pins the reviewed revision and checks the archive bytes
and signature against the chosen author key. Only the live companion acknowledges
the verified profile. Optional content permits vanilla play. Required content
produces a disconnect with the package label and launcher instructions.

**Isolation.** Each address and port has a separate selection and revision history.
The client discards presentation messages on disconnect. Single-player isolation
and permission expansion prompts remain open.

**Paper/Bukkit.** The planned JVM bridge is server-side. The current Java lifecycle prototype
does not implement Bukkit/Paper APIs, so ordinary Paper/Bukkit jars do not execute. If a
future Paper plugin needs custom client content, it must expose a client pack through the
same manifest, not push a jar to the client. Native mods and Paper plugins may coexist once
the Paper bridge is implemented; the launcher does not install Java.

**Phasing.** 13A is the server-owned package slice; its packer, verifier, platform and
signature gate, dependency checks and `--mods` loading path are implemented and tested
(`docs/MOD_DISTRIBUTION.md` §0). The 13B desktop and CLI launchers cover review,
download/cache/rollback and per-server profiles. A single-package advertisement may use a
direct archive URL; multi-package advertisements require one `{sha256}` URL template, and
the launcher verifies every archive before activating the complete set as one profile
revision. The 13C preview includes a native window, terrain rendering and a
limited WASM HUD. 13D supports signed local catalogs and revocation. Catalog
operations, independent review and signed installers remain open.

### 9.8 Current plugin and mod implementation status

The roadmap's phase names do not mean every planned capability in a phase is complete.
This checklist records the implemented slices and the remaining work that blocks a full
compatibility claim:

| Area | Implemented in this tree | Still incomplete |
|---|---|---|
| **Phase 6 — native C/C++ plugins** | Prefix-stable C ABI, installed C/C++ SDK/template, loader/lifecycle, documented event triggers and player pre-damage cancellation, formal typed command trees and suggestions, scheduler, bounded nested TOML/JSON config, revision-checked durability/enchantment inventory writes and persistence, examples, staged transactional reload/unload, signed package loading, numeric dependency constraints, and permission nodes/defaults with startup UUID/name overrides. Host, live gameplay and retained prior-host prefix checks provide executable evidence. | The global `ops.json` gate remains authoritative; permission overrides have no live edit commands or group/wildcard inheritance. Selectors, redirects, arbitrary component editing and mob pre-damage events are future extensions. Independent publisher, inspected Windows runtime, signed cross-release provenance and independent acceptance review remain unverified. See [`NATIVE_SDK.md`](NATIVE_SDK.md), [`PLUGIN_API.md`](PLUGIN_API.md) and [`NATIVE_API_COVERAGE.md`](NATIVE_API_COVERAGE.md). |
| **Phase 7 — converter** | Analyzer, mapper, port scaffolds, local catalog and signed static report publishing are implemented. | A score/report is not runtime compatibility; generated ports still require human implementation and the catalog is not proof that a plugin runs. See [`PHASE7.md`](PHASE7.md). |
| **Phase 8 — Pumpkin WASM** | Sandboxed core runtime, a live server host and a substantial subset of Pumpkin v0.2 interfaces/commands. | This is a partial WIT implementation, not general Pumpkin compatibility. Unbacked imports/shapes still trap; command requirement callbacks fail closed. See [`PHASE8.md`](PHASE8.md). |
| **Phase 10 — Paper/Bukkit JARs** | Descriptor discovery/order, optional embedded JVM, and lifecycle callbacks for the private `PluginEntrypoint` contract. | Ordinary Paper/Bukkit JARs remain `NOT_ENABLED`: the API/FFI, event and command bridge, Maven resolution and anchor-plugin catalog are not complete. See [`PHASE10.md`](PHASE10.md). |
| **Phase 13 — mod distribution** | Signed packages, server advertisements, desktop and CLI installation, rollback, companion WASM, local catalog and revocation. | Independent and cross-platform checks, catalog distribution and installer signing remain open. See [13B evidence](evidence/launcher-13b/README.md). |

The native acceptance runner records the required test selection, executable/source hashes,
CTest results and rejected skips in `docs/evidence/native-acceptance-current/report.json`.
Repository fixture checks do not establish independent publisher compatibility or change
the partial and blocked statuses in [`PLUGIN_ACCEPTANCE.md`](PLUGIN_ACCEPTANCE.md).
An independent verifier must rerun the exact command before a release claim.

---

## 10. Testing & the parity suite

The Parity Suite is the definition of "vanilla." Strategy:

1. **Data-derived unit tests:** recipes, loot tables, tags, registries — golden tests
   generated from the extracted vanilla data (§7). If we load their data, these pass by
   construction; the tests exist to catch loader bugs.
2. **Protocol conformance:** a test client drives both a vanilla server and +MC with identical
   scripts; wire-level expectations and packet responses are diffed. Fuzzing on every packet
   handler (CI corpus + libFuzzer) from Phase 1 — this is a network server; security is a
   feature.
3. **Mechanics scenarios:** scripted in-world tests (place observer clock → expect N BUD
   updates; hit zombie with sword X → expected damage; breed cows with wheat → expected
   babies; drop item into hopper chain → expected destination). Scenario lists are per-Tier
   (§3.1) and each one is a CI job that runs the scenario on **vanilla and on +MC** and
   diffs.
4. **Worldgen diff harness:** generate the same seed on vanilla and +MC, read both saved
   region files, compare chunk palettes/structures/biomes statistically (thresholds, not
   bit-exactness at first). This is how worldgen parity is actually measured.
5. **Behavior oracle:** where mechanics can't be expressed as scenarios, black-box probes
   against vanilla (the community "Mineflayer"-style bot approach) generate expectations we
   commit as fixtures.
6. **Performance gates:** the `bench/` suite (§8) fails CI on regressions.
7. **Pins of our own streams:** where a subsystem's sequence is the port's rather
   than vanilla's (the decoration stream of Phase 4's feature stage, the
   random-tick pass's own `Level.randValue`, the natural spawner's `Level.random`
   chain, the precipitation pass's gate and sampled column, the scheduled
   block-tick loop's fire delays, the scheduled fluid-tick loop's own ladder),
   there is no jar output to diff against, and property assertions (counts, legal
   states, determinism) are exactly what a silent drift satisfies. So a small,
   deliberate set of inputs is dumped and checked in, and the test replays the
   subsystem and compares its output row for row:
   `tests/fixtures/worldgen/feature_*`, `tests/fixtures/random_tick/`,
   `tests/fixtures/mob_spawn/` (the natural spawner's `Level.random` chain),
   `tests/fixtures/weather/` (the precipitation pass's 1-in-48 gate and its
   sampled column), `tests/fixtures/block_tick/` (the scheduled-tick queue and
   the drain that dispatches it) and `tests/fixtures/fluid_tick/` (the same shape
   over the fluid queue — and the one pin that needs no seed, because
   `fluid_tick` takes no draw at all; that pin also records the loop's own read
   budget, one read per cell per dispatch, so a duplicated lookup lands as a
   diff instead of a silent per-tick cost) and `tests/fixtures/region_tick/` (the
   region-parallel drain's own snapshot: which entries a tick drains, the
   canonical `(region, position)` order they are sorted into, the range each
   region is handed, and the lane count's invisibility measured on the loop
   rather than on a synthetic workload). All seven generators take `--diff`, which
   writes nothing and prints the patch (`tools/fixture_diff.h`), so a
   regeneration is a reviewable change rather than only a red test. These pins
   freeze the stream — they say *that* something moved, not whether it was meant
   to — so the rule is: read the patch before rewriting.

8. **Mutation sweeps over the gates' own numbers:** a gate that asserts a value
   passes on a correct engine and says nothing about a broken one.
   `tools/mutation_probe.py` closes that direction: each probe reverts one engine
   path in a scratch copy, rebuilds, and runs the Tier-B gate, and a probe counts
   only when the gate fails *and* the traceback's step and the assertion both
   match what it claims to break — a revert whose blast radius is wider reads
   OFF-TARGET rather than passing. Five of its thirteen probes are near misses
   that keep the feature and move its number past the step's tolerance
   (`armor_near` costs 1.495 where the pin allows ±0.01 around 1.424, the
   smallest error that pin can see; `instant_amount` deals 5 points of instant
   damage where the pin needs 6, and one point is all an integer pin can
   resolve), and `noop` is a compiled but equal rewrite that has to leave the
   gate green, so a stale object cannot let a probe bite on the previous probe's
   code. The whole tree is snapshotted once per run and every restore works from
   those bytes, so a file another session edits mid-sweep is named at the end
   instead of turning an honest restore into DIFFERS. The scratch tree lives in
   the user cache (`$XDG_CACHE_HOME/plusmc-probe`) rather than under `$TMPDIR`,
   where a cleaner would reap it, so the build one sweep pays for is still there
   for the next. A sweep is a coffee break, not a unit test, so it is not under
   ctest; `tests/mutation_probe_test.py` stubs the build and the gate and covers
   the sweep's own contract — the mid-run note, the silence without it, and the
   byte-identical restore — in CI. Run on this tree: all thirteen probes as
   expected (the near miss at 1.495 bit; the `instant` pair failed step 3b with
   "instant damage must take health off the bar" reporting a bar refilled to
   20 of 20, and with "Instant Damage I is 6 points: 14.8333 -> 9.8333"; the
   no-op stayed green to step 24).

The parity harness must use a locally installed server as its control.

Coverage numbers are reported per Tier on every PR merge — the "nearly 100% vanilla" claim
in marketing must quote these numbers.

---

## 11. Roadmap & phases

Sequencing rationale (given all four use-cases were selected): correctness of core sim first
(needed by everyone), then mechanics depth (survival/PvP), then scale-out (networks),
then plugin products (native → converter → bridge), then legacy clients, then hardening;
server-driven content (§9.6) is the post-1.0 follow-on that lets plugins add content,
not just logic.

> Effort labels (XS→XXL) assume a small core team (1–3 full-time) with community help.
> They are planning magnitudes, not promises.

| # | Phase | Outcome / gate (definition of done) | Size |
|---|---|---|---|
| 0 | **Data pipeline** ✅ | `vanilla-data` reads a local jar and emits compatibility metadata. CI uses synthetic jars. Repo conventions, license, CI. | S |
| 1 | **Network core** | Latest client (26.x) completes handshake/auth (online+offline), joins an empty world, moves, chats, sees other players; clean disconnect; fuzz-safe packet layer; T0 codec architecture in place with data-driven packet tables. | L |
| 2 | **World & blocks** | Modern Anvil read/write round-trips (incl. sections/palettes/heightmaps); world loads/saves; chunk streaming; block place/break with states; day/night; drops; basic commands (gamemode, tp, give, time); hosting-panel compatibility (vanilla `server.properties` / `eula.txt` / `whitelist.json` / `ops.json` handling). Survival loop A starts. | XL |
| 3 | **Content depth** | All block/item registries from data; inventories, containers, crafting (recipe engine), furnaces, XP/levels, death/respawn; combat/damage/armor basics; hunger; status effects; enchantment table basics. **Gate: Tier A green.** | XL |
| 4 | **Mechanics depth** | Redstone system, fluids, pistons, TNT, projectiles; full combat (crits, shields, knockback, elytra); mobs: hostile + passive + breeding + villagers/trading; spawning rules; advancements/statistics/scoreboards; structures & worldgen engine reading vanilla JSON (density functions etc.). **Gate: Tier B green, Tier C ≥ 90% measured.** | XXL (the marathon) |
| 5 | **Scale & ops** | Region-based sim parallelized; 1000-player soak tests; proxy forwarding; autosave/backups; ops tooling; perf targets (§8) met in CI. | XL |
| 6 | **Native plugin API v1** | +MC SDK, loader, events/commands/scheduler/permissions, examples, docs; 5+ seed plugins; ABI stability policy adopted. Gate: the frozen C ABI, lifecycle, dependency/version checks, event cancellation, command registration/execution, permission nodes/providers and command enforcement, scheduler, config/data access, unload/reload, and documented thread rules each have an executable fixture or integration test; any unsupported surface is listed in `PLUGIN_API.md`. | L |
| 7 | **+MC Converter v1** | Analyzer + mapper + port scaffolds + Verified catalog shell; reports for top-100 popular plugins published. Gate: every report identifies API/NMS/reflection use and tested target versions; generated scaffolds build; catalog entries include evidence and are never described as runtime compatibility unless a runnable test proves it. | L |
| 8 | **Pumpkin-WASM compat** | Host the same `.wasm` plugins as Pumpkin (pinned WIT). Gate: the pinned component package, all claimed backed imports, lifecycle, commands, events, async callbacks, and failure paths pass live-server tests; unsupported imports and known gaps remain explicit. *Can slip; ecosystem adapter.* | M–L |
| 9 | **Legacy clients** | Translation tiers rolled out newest→oldest: T1→T2→…→T9 (1.8). Each tier ships with its client-era content maps, feature policy, and a protocol test suite. Priority order respects use-cases (PvP → reach T9 early, but only after engine maturity allows). | XL per tier group |
| 10 | **JVM bridge (Paper .jar plugins)** | PatchBukkit-style bridge + anchor-plugin catalog green (see §9.4). Converter v2 targets the bridge. Gate: on the pinned supported Paper API profile, unmodified third-party Bukkit/Spigot/Paper JARs load and enable in a real server process with dependency ordering and runtime Maven libraries; lifecycle, representative Bukkit/Paper API calls, event delivery and cancellation, commands, permissions, scheduler/threading, config/data access, inter-plugin calls, reload/disable, and failure isolation are exercised by anchor-plugin tests. Java↔C++ FFI and protocol schemas are versioned and tested. NMS/reflection/bytecode-agent behavior is either mapped and tested for that profile or rejected with a precise analyzer reason; it is never implied by API metadata alone. Ordinary JARs remain `NOT_ENABLED` until every gate is green. | XXL |
| 11 | **Hardening → 1.0** | Full fuzz/security pass, crash/leak soak, docs, packaging, upgrade story across data refreshes; 1.0 = §3.1 criteria. | L |
| 12 | **Server-driven content** (post-1.0) | A session content manifest, a SHA-256-verified asset cache, data-driven block/entity registries, typed server-set presentation parameters, and sandboxed server-side Lua — custom content without a per-pack client mod, and never an executable payload on the wire (§9.6). | XXL |
| 13 | **Companion launcher & mod delivery** (post-1.0) | Signed `.pmcmod` packages with per-host native server modules and optional WASM client packs; a server gate for OS/architecture, ABI, engine, signature and dependencies; a launcher that prompts, verifies, caches, rolls back and activates a pack only for one server; a sandboxed companion client. Gate: package signatures, hashes, dependency resolution, platform/ABI rejection, atomic install/rollback, per-server isolation and required/optional join behavior are tested end to end. Native server code is never downloaded to clients; Paper/Bukkit jars stay server-side (§9.7). | XXL |
| 14 | **Native C++ client** (post-1.0) | Standalone C++20 client with no JVM at runtime: one-time vanilla asset/data preparation, generated protocol tables, native window/terrain/entity rendering, inventory and interaction, chat/UI, local native mods, and a launcher that starts native code. Canonical 777 first, then T1 774; Java mods are explicitly unsupported. Architecture and gates: [`NATIVE-CLIENT.md`](NATIVE-CLIENT.md). | XXL |

Status: **Phase 0 ✅ complete.** **Phase 1 in progress (last stretch)** — status/ping and the
full join → configuration → play flow (26.3 / protocol 777) are done: offline and
**online mode** (RSA encryption handshake + AES/CFB8 stream + Yggdrasil hasJoined), spawn
chunk batch, keep-alives, chat relay, **player presence** (tab list + in-world
spawn/despawn), **live movement relay** (rel moves / look / teleport), online-mode
**skins**, and **login plugin request/response** (`--login-plugin-request`, for modded
servers / proxies) — byte-validated against live single- and two-player vanilla 26.2
captures, online flow tested against a stubbed session server. **Dispatch is table-driven
in both directions** (T0 codec architecture): serverbound ids resolve to canonical names
(`protocol/packet_table.*`), and the clientbound ids the send paths use are derived from
tables generated out of vanilla's own 776 registration order
(`tools/gen_protocol_table.py` -> `protocol/packet_ids.generated.h`; every `ids.h`
constant is a compile-time lookup that fails the build on a name that is not there) —
no per-version id switches in session logic and no hand-transcribed clientbound ids. A
protocol **fuzz target** runs in CI under a time budget. A **bugfix + hardening pass** closed a use-after-free race
in the presence/movement broadcasts (all registry writes now happen under the registry
lock), added `SO_SNDTIMEO`, atomic max-players enforcement, a live status player count,
and a join/leave churn stress test (`join-churn`, clean under repeated ASan/UBSan runs;
~270k fuzz inputs, no crashes). The generated tables also cross-check the hand-written
serverbound table id for id (`tests/protocol_ids_test.cpp`, ctest `protocol-ids`), which
retires the 775-era "re-verify" notes on its rows. Remaining: manual acceptance with a
real client / premium account (runbook in `docs/MANUAL_ACCEPTANCE.md`) — the last
non-code item; packet *field layouts* are still hand-written code (only the ids are data
today), which is the codec-codegen work tracked in `docs/PHASE1.md`.

**Phase 2 complete** — modern Anvil read/write round-trips (byte-verified against a live
26.2 server: flat 7280 B, real overworld 38945 B), chunk streaming from a served world
(and on demand when a player moves), block place/break with the full 32 366-state block
registry, `/gamemode` `/tp` `/give` `/time`, world persistence (per-chunk dirty tracking,
atomic region writes, autosave + shutdown flush), hosting-panel compatibility
(`server.properties` / `eula.txt` / `whitelist.json` / `ops.json`), a 20 TPS day/night
clock, and vanilla-faithful block drops (loot tables flattened + the code-side
`requiresCorrectToolForDrops` tool gate). Premium/online mode is the default. Tracker:
`docs/PHASE2.md`; **16/16 ctest green in Release and ASan**. Next: Phase 3 (content
depth — inventories/containers/crafting/XP/combat).

**Phase 3 complete — milestones A–J, gate green.** Item registry and inventories, the
full window protocol, block containers and block entities, the recipe engine and
recipe book, furnaces and XP, the survival loop (health, hunger, armour, damage,
death/respawn), status effects, enchantments, consumables/potions/brewing, fire,
weather, mobs (pathing, melee, loot), crops and leaves on a configured random-tick
pass, and TNT — each pinned by a test, with the phase's exit criterion
(`ctest -L tier-a`) one session walking the whole Tier-A list in order. Tracker:
`docs/PHASE3.md`.

**Phase 4 in progress — mechanics depth.** Done: the light engine and its in-world
wiring, natural mob spawning, fluids, redstone and piston cores, combat depth,
projectiles, mob breeding, the full **90-type mob roster** (generated from a Java probe
of the 26.2 server jar and the vanilla data, not hand-written), **villagers and
trading** (the pack's `villager_trade` registry, the merchant screen and the trade
itself), **statistics and scoreboards** (the stat registry and `award_stats`, the
scoreboard model and its packets), **advancements** (every
`advancement/**/*.json` in the pack as generated data — 1,688 advancements, 3,689
criteria, 126 displays — the progress model, the visibility walk, the trigger
events including the `location` trigger's biome predicate and the `enter_block`
and `effects_changed` triggers, and `update_advancements` on the wire), dropped
items as real entities (gravity, merge,
lifetime, pickup), the **world generator**'s noise, biome and surface stages, and the
mob population's own save file
(`<world>/mobs.dat`: every live mob's entity id and the animal state that
references it — a breeding pair's partner, a baby's parent, the love clocks —
survives a restart), and the advancement store beside it
(`<world>/advancements.dat`: every player's advancement progress and known
recipes, adopted on a join and written on the autosave, the shutdown and a
disconnect). The generator compiles
`noise_settings/overworld.json` into `src/world/worldgen_table.h` (330 density-function
nodes, 63 noise parameter sets, 118 splines) and reproduces the real 26.2 server's own
noise-stage chunks **byte-identically** (98,304 cells each), and its surface stage
reproduces twelve biome-shaped post-surface chunks — 1,179,648 cells —
**state-identically**: `ctest -R worldgen` passes all 152,191 of its fixture checks. Those
fixtures are 26.2 ground truth only; the open 26.3 re-dump (mapped server jar, ported
probe, regenerated tables, re-pinned tests) is scoped in
`convo/request_All_worldgen_263_redump.json`.
The biome stage
places the real overworld biomes from the multi-noise preset (7,594 parameter points
dumped from the game's own registry, searched with a port of the game's RTree), and
the generator is wired into chunk streaming: `--worldgen <seed>` serves the
generator's decorated overworld (the cave and canyon carvers cut out of the
surface column, then the feature stage), and `ctest -R worldgen-wire` joins a
client and judges the streamed chunks against the same vanilla post-carver dumps
block for block (it asks the binary for the carved arm,
`PLUSMC_WORLDGEN_STAGE=carved`, because the decoration stream is this port's own). The generator now also carries the pack's feature, placed-feature, carver and structure registries as generated tables
(`tools/gen_worldgen_registry_table.py`: 226 configured features plus 16 inline selector
definitions, 262 placed features, 4 carvers, 54 structures/sets, and the sets' own
placement configs) and applies **every configured feature kind** (ore, scattered-ore,
block-column, monster-room, freeze-top-layer, seagrass, fallen-tree, simple-block,
block-pile, disk, spring, tree, the selectors, ice spike, geode, the two
structure-template fossils and the rest)
(`ctest -R worldgen-feature`: the eleven decoration steps, every placement modifier those
kinds use, `OreFeature.doPlace`, `MonsterRoomFeature`, `SnowAndFreezeFeature`,
`SeagrassFeature`, `FallenTreeFeature` (with its `trunk_vine` and
`attached_to_logs` decorators) and the
trunk/foliage placers); the
streamed world is noise, biome, surface and carved. Still open for the phase: the
structure pieces beyond the applied families — every set's placement config, the candidate-chunk math, the frequency gate, the exclusion zone, the resolved biome sets and the start-chunk biome test are carried and pinned, and the stronghold ring list is reproduced (`world/worldgen_structure.cpp`); the shipwreck, swamp-hut, igloo, buried-treasure, desert-pyramid, jungle-temple, mineshaft, stronghold, ocean-monument and woodland-mansion kinds are applied — `world/worldgen_structure_piece.cpp` builds the twenty shipwreck templates through vanilla's pivot, palette and height rules and stitches a hull across the six chunks it touches, the hand-coded `SwampHutPiece` through its orientation and mirror/rotation transforms, the three-template igloo through its per-piece surface snap and marker air write, the buried chest through its ocean-floor scan and reorientation, the 21 x 21 desert pyramid through its four-chunk height rule, chests and global afterPlace sand shuffle, the selector-driven 12 x 15 jungle temple, the mineshaft's room plus recursive corridors/crossings/stairs with its support, rail, spawner and minecart-chest proxy, the stronghold's concentric-ring retry loop, thirteen room kinds, portal room, libraries and inflated start box, the ocean monument's 49-room graph, twelve piece kinds and shared-stream water-shell writer, the woodland mansion's 73-template grid/placer and 514-piece start with its cobblestone foundation, the pillager outpost's size-7 jigsaw over its four pools with the watchtower's inside connector and expansion hack, villages' five-member weighted start with its retry and `FeaturePoolElement` pieces (seed 42's `(53, -55)` taiga start is 148 pieces and its 99-chunk bulk dump matches `VillageProbe` cell for cell), and the ancient city's 91-piece deep-dark graph anchored by `minecraft:city_anchor` with its three degradation processor lists — and their chests, plus the monster room's chests and spawner, now carry generated block entities filled from the pack's 71 structure container tables (`world/worldgen_loot.cpp`, `ctest -R worldgen-loot`) — and the bastion's size-6 nether jigsaw, the hand-coded nether fortress recursion and the recursive end-city graph are built and pinned as well (not applied: the engine generates the overworld only), so no jigsaw family is registry-only any more. The phase's **gate machinery exists**: `ctest -R tier-b-gate` walks
§3.1's Tier-B list in one session (labelled `tier-b`; it walks the boss-bar
HUD and leaves the wither, dragon and raid encounters to `wither-fight`,
`dragon-fight` and `raid`), and `ctest -R tier-coverage`
measures Tier C against the pack's own registries and prints the number — **100.0%
item-weighted, 100.0% category-weighted** on 26.2, meeting Tier C's ≥90% target.
Tracker: `docs/PHASE4.md`.

**Phase 5 code-complete apart from measurement — scale & ops.** Its first
slice is measurement, because §8's
targets are numbers a running server has to produce and none of them existed:
`src/core/metrics.{h,cpp}` reports ticks/s, work per tick (average and peak),
the busy fraction of a core and RSS on `--metrics-interval <s>`, the loop is now
a deadline-scheduled fixed-timestep clock (it used to run ~19.70 TPS idle
instead of 20.0, and repaid the drift in catch-up bursts), and `bench/soak.py`
drives N real protocol clients against the binary (one thread of non-blocking
sockets, `bench/botnet.py`) and reports idle, stationary and moving windows
separately. Measured baseline on a 4-core box: startup 0.02–0.25 s, 20.0 TPS
held throughout, **100 connected players at 1.7 ms per tick standing still
against 13.4 ms with all of them moving** — the tick is dominated by movement
relay, not entity simulation, which is the measured case for §6.2's region
ownership and interest management — and RSS flat over a 45 s soak, with the
per-view half measured against a *counted* chunk set rather than an assumed one
(~460 KB per *resident* chunk, so the world store's budget — 4096 columns by
default, or a byte ceiling, `PLUSMC_CHUNK_BUDGET_MB` — is what caps a spread
population at ~2 GB while it is handed tens of thousands of distinct chunks;
~1 MB per player; and given back to the store once the players leave — an idle
release down to a small floor (`PLUSMC_CHUNK_FLOOR_COLUMNS`, 64 by default),
measured on both page counters: the 1.8 GB a spread population streamed leaves
the process's footprint (1.93 GB → 60 MB) and mostly stays in its resident set
(24 MB back at the gesture, 288 MB over the following 45 s). A column's cell
buffers are now their own page mappings (`core/page_alloc.h`), so a release
returns those frames as well: 333 MB 45 s after the last bot against 1.94 GB
before, and 1.82 GB with the same binary's `PLUSMC_PAGE_ALLOC_MIN_KB=17` — and
the packed cell container that landed with it cut a generated column's cells
from 384 KiB to ~10 KiB, below the mapping cutoff, so a packed store's remaining
resident set is the heap's share and a generated 40-bot cell peaks near 139 MB —
and the light half of that share now returns too: the arrays live in 2 KiB slots,
two to a 4 KiB page, unmapped when both are free (`core/slab_pool.h`), so on the
same binary and the same 960 released columns the leave window ends at 57.5 MB
against 72.4 MB with `PLUSMC_LIGHT_ALLOC=0` — with the borrow handle
(`ChunkLease`) pinning any column a caller is holding). Re-measured on the 18 Oct
tree, where the send-time relight leaves the store full of unlit ring columns,
the same release is a wash (70.8 against 71.2 MB, `docs/PHASE5.md` §4). The
multi-process driver now carries a **1000-client population** on one box
(`--bot-processes 10`): 20.59 s join, 20.19 TPS and 3.10 ms of work per tick
over a 20 s window, with ~1.06 MB of RSS per player (`docs/PHASE5.md` §4, "A
1000-player population").
Tracker:
`docs/PHASE5.md` (the ordered remaining work, the harness's honest bounds, the
corrected first baseline and what is still unexplained). Item 8's first slice
landed with it: scheduled world snapshots with rotation (`--backup-interval`,
`--backup-keep`) and a restore *drill* (`--restore-backup <name>`) that a ctest
runs end to end by comparing the region file's bytes before and after it; its
second half is the ops tooling — `--validate-config`, a read-only dry run of the
startup checks (exit 0 valid, 1 refused, warnings never fail), and
`--metrics-file`, which appends each metrics window as a JSON object per line
for a host to tail or forward (`ctest -R 'config-validate|metrics-file'`). The
item's last piece landed with those: `plusmc-restore` runs the same drill as a
*command* (`--list`, `--restore <name>`, `--dry-run`) with no server, no world
open and no config, sharing the drill's own validator so a dry run refuses in the
copy's own words (`ctest -R restore-cli`), and the exported lines are written to
a published schema, `docs/metrics.schema.json`, with the format version as each
record's first key. Item 2's first 200-player point landed with it: 200
standing-still clients cost 4.4 ms of a 50 ms tick at 20.0 TPS with no resyncs,
and a paired 200-mover run puts the movement relay's fan-out at ~3.4x the rest
of the mover cost. That soak also found and closed a real teardown bug: with
players still connected the server aborted at shutdown, because its detached
session threads outlived `main()`; `TcpServer::shutdown()` now drains them, and
`ctest -R join-churn` pins the ordering. Item 5 is in CI as well:
`ctest -R perf-gate` measures one idle server (startup, work per tick, a TPS
floor and boot memory) against floors carried by a checked-in baseline record,
so a sustained regression fails a build instead of living in a paragraph; the
loaded curve stays `bench/soak.py`'s job. What remains is measurement rather
than feature work: the quiet-box re-cuts, the 1000-mover arm, and the Linux
200-mover/proxy/long-soak cells.

**Phase 6 started — the native plugin API.** §9.2's first working slice is the
ABI and the loader, deliberately built so it assumes no unfinished mechanics:
`src/pluginapi/plugin.h` is a versioned C ABI (ABI 1, `struct_size` on every
struct so additive fields stay compatible) that a plugin compiles against and
links nothing from the engine for; `src/pluginapi/plugin_host.{h,cpp}` discovers
`<dir>/*/+mc-plugin.toml` manifests, dlopens each module, checks its descriptor's
ABI and name, and runs `on_load` → `on_enable` → events → `on_disable` →
`on_unload` (reverse load order; `tls_current` + caught exceptions keep one bad
plugin from taking the process down). The surface is a **cancelable chat event**
(a plugin answers the sender and can drop the broadcast), a **command registry**
that is only offered the lines no built-in accepted — a plugin cannot shadow
`/tp` — and a **tick scheduler** (`schedule`/`cancel`, 0 = next pump), with
`--plugins <dir>` wired through `main.cpp`'s fixed-timestep loop and
`session.cpp`'s chat/command paths. Slice 2 appended **read accessors** (a player
snapshot with its observed velocity, a block state and a biome), slice 3 appended the **authoritative
block writer** (`world_set_block` runs the engine's own `/setblock` path, so the
world, the clients, the neighbour fan-out and the redstone graph all see it),
and slice 4 appended the **entity listing** and **player-inventory accessors**:
`entities` visits players, mobs, drops, orbs, TNT, projectiles, potions and
clouds as snapshots; `inventory_get` copies the slot snapshot the owning session
published, and `inventory_set` queues the write for that session, which applies
it through the menu path — the stack moves, the revision advances and the client
is sent the slot (or the open menu is resynced and the equipment relay carries
an armour/hand change). Slice 5 appended the **entity writes**: `entity_despawn`
discards a non-player entity, sends its viewers Remove Entities and drops the
tracking relationship; `entity_damage` runs the mob hurt path synchronously
(damage event, hurt animation and health word, with a lethal hit left to the
world tick) and queues a player's hit for that player's session; and
`entity_teleport` moves an entity, zeroes its velocity and sends the
authoritative position sync, with a player's move queued the same way. Slice 6
appended the by-id **entity lookup**: `entity_get` copies one entity's snapshot
— including its delta movement and facing — from the registry that owns the id
(players, mobs, drops, orbs, TNT, projectiles, potions and clouds) instead of
making a plugin walk the whole `entities` listing to find it, and answers
`PMC_ENTITY_NOT_FOUND` for an id that died or was discarded. Slice 7 appended
the **player lifecycle events**: `PMC_EVENT_PLAYER_JOIN` fires once the join
burst is done and the registry entry is live, with a reply handle that answers
the joining player; `PMC_EVENT_PLAYER_LEAVE` fires after the entry and the
leave burst are gone, carrying the last known name. Neither is cancelable, and
a leave is delivered only for a join the host announced. Slice 8 appended the
**cancelable block events**: `PMC_EVENT_BLOCK_PLACE` fires before a player's
block-item placement and `PMC_EVENT_BLOCK_BREAK` before a completed dig's side
effects, each carrying the cell, the canonical block state, the state it
replaces and that state's id. A cancel keeps the world and the stack unchanged:
the client is sent the existing block state (and, for a placement, the slot it
predicted consuming), the sequence is acknowledged, and the event's reply
handle answers the player. Slice 9 appended the **cancelable item-use event**:
`PMC_EVENT_ITEM_USE_ON` fires before a bucket or flint-and-steel use on a
block, carrying the item, the clicked cell and face and the clicked state;
TNT priming, fire lighting and both bucket directions are covered. A cancel
skips the fluid, TNT, fire, wear and stat, restores the predicted cells and the
used slot, and answers the player. Slice 10 appended the **plugin environment**:
a manifest can name its dependencies (`depends = ["other"]`), and the host loads
and enables them first and disables dependents first; a missing dependency, a
refused one or a cycle refuses only the plugins that need it and prints the
cycle. Each plugin also gets `<plugin directory>/data`, created before `on_load`
and returned by the ABI's `data_dir`, so settings and state survive a module
reinstall. Slice 11 appended the **plugin config**: before `on_load` the host
reads `<data_dir>/config.toml` (flat quoted strings, integers and booleans) and
exposes typed getters; a malformed or duplicate key refuses that plugin with the
file and line, while a missing file is an empty config. The example reads
`greeting`, `heartbeat_ticks` and `debug`. Slice 12 appended the **async
scheduler**: `schedule_async` queues a one-shot callback on the host's single
worker thread for blocking work, `cancel` drops it while queued, and unload
drains the queue and waits for the running callback before closing the module.
Slice 13 appended **command permissions**: `command_level` registers a command
with a minimum operator level (0..4) and `player_op_level` reads the same
`ops.json` view; the host refuses a caller below the level before the handler,
while the engine's existing operator-only command gate still runs first. Slice 14
froze **ABI 1**: `src/pluginapi/abi-v1.json` records the reviewed layout and
`tools/check_plugin_abi.py` refuses any inserted, removed, reordered, retyped or
renamed field, any host-table entry that is not appended, and any changed enum
value; its negative test mutates a header to prove the gate, and a CI job runs
both. Adding fields or enum values at the end stays compatible.
`examples/greeter/` is the checked-in example (chat filter, join welcome and
leave log, block-event log with `/blockguard`, item-use log with `/itemguard`,
`/greet`, `/whereami`, `/pillar`,
`/entities`, `/entget`, `/invget`, `/invset`, `/entdmg`, `/enttp`,
`/entdespawn`, 20-tick heartbeat) and
`/entities`, `/entget`, `/invget`, `/invset`, `/entdmg`, `/enttp`,
`/entdespawn`, 20-tick heartbeat) and
`ctest -R plugin-load` drives it
over the real wire, including the write's two `block_update` packets, the entity
listing, one entity's by-id snapshot with its velocity and facing, the inventory
write's `container_set_slot`, the damage/hurt/health and position sync packets,
Remove
Entities and the vanished listing, a lethal hit's death event with the tick's
loot and experience entities, the queued player half, a real placement and dig
with one allowed and one denied of each, a real bucket pickup and filled-bucket
placement and a denied and allowed TNT priming through `/itemguard`, the join
welcome and leave log, the original host-table prefix, the wrong-ABI refusal
and a bad `--plugins` path refusing the start. The current limitations are
recorded in `docs/PLUGIN_API.md`: inventory and player writes are queued;
entity writes expose a bounded field set; block events cover player actions;
async work uses one worker; permission overrides are startup-loaded; and
reload is command-driven with dependents retired first. Later SDK additions
provide formal command trees, nested config, bounded stack components and
player pre-damage cancellation. Retained old/new host evidence and the
remaining platform/ecosystem qualifications are in
`docs/NATIVE_API_COVERAGE.md`. Slice 15 appended the **entity-death event**:
`PMC_EVENT_ENTITY_DEATH` fires once per mob death, after kill credit, loot and
orbs are resolved, carrying the dead id, registry type, death position and the
credited killer; it is a notification (not cancelable) and runs on the thread
that resolved the death. The example keeps the most recent one and `/deaths`
prints it. Slice 16 appended the **world clock and weather**: `world_time` and
`world_set_time` read and move the overworld clock through the same path
`/time set` takes (the `SetTime` update goes out inside the call), and
`world_weather`/`world_set_weather` report and set the level's mode through
`/weather`'s own parameters and default durations. The example's `/worldclock`,
`/setworldtime` and `/setweather` exercise all four, and `ctest -R plugin-load`
asserts the broadcast clock and the read-back mode. Slice 17 appended **player
messaging**: `player_message` sends one `system_chat` line to a player by name
(case-insensitive), `broadcast` sends the same line to everyone in play and
answers how many were reached, and `player_count` reads the live population —
the gap that previously left a plugin able to answer only the player whose
event or command it was in. The example's `/dm`, `/broadcast` and `/online`
exercise all three, and `ctest -R plugin-load` asserts the decoded client-side
`system_chat` lines plus the count agreeing between `/online` and the
broadcast. Slice 18 appended the **player state writes**:
`player_set_gamemode` runs the engine's own game-mode change (the GameEvent,
the abilities packet and the tab-list update), `player_set_health` moves the
survival state the engine damages and heals, and `player_set_food` sets food
and saturation with vanilla's clamp. All three are queued for the target's own
session, like the inventory write, so the call reports accepted rather than
completed. The example's `/setgm`, `/heal` and `/feed` exercise them, and
`ctest -R plugin-load` decodes GameEvent 3 and the real `set_health` packets.
Slice 19 appended the **by-name entity lookup**: `entity_find` resolves the
first live match in a fixed order (player name, mob display or registry name,
item name, then orbs, TNT, projectiles, potions and clouds) and fills the same
snapshot `entity_get` returns. The example's `/find` exercises it, and
`ctest -R plugin-load` resolves a player case-insensitively, a cow by both
names and refuses an absent name. The same test now proves slice 17's
messaging across two real connections: a direct line reaches the second
client, and a broadcast reaches both with a count of two. Slice 20 appended the
**config writers**: `config_set_string`, `config_set_int` and `config_set_bool`
update the live flat config and rewrite `<data_dir>/config.toml` atomically,
with the same key/value rules as the reader. The example's
`/config <key> [value]` reads and writes all three types, and
`ctest -R plugin-load` round-trips them, changes a key's type, refuses an
invalid key, checks the rewritten file and restarts the server to prove the
values are re-read. Slice 21 appended the **runtime lifecycle**: `/plugins`
lists the loaded plugins, `/plugins reload <name>` validates the manifest and
config, then loads and enables a staged candidate while the installed plugin
continues serving callbacks. Candidate registrations stay private until
commit. Validation, module-load or enable failure preserves the installed
instance, its registrations and its in-memory config. On success, commit
retires the original, drains its callbacks and removes its registrations and
work before publishing the replacement. Arbitrary lifecycle writes to shared
data, world state or external systems cannot be rolled back. `/plugins unload
<name>` closes one plugin. The work is queued by the command and applied at
the end of a tick, where the tick thread is outside every plugin callback; a
retiring plugin refuses new dispatches, the unload waits for the handlers
already running (session threads and the async worker included), and a plugin
another loaded plugin depends on is refused until the dependent is gone.
`ctest -R plugin-load` reloads the example while a player stays connected,
proves an out-of-band config edit only takes effect through the reload, and
unloads the dependency fixture before the reload can proceed. Phase 6's last
code item is **weather persistence**: a `--world` server writes the four fields
`level.dat` carries (`rainTime`, `thunderTime`, `raining`, `thundering`) at
shutdown and on every autosave tick, and merges them into the existing file, so
the seed, spawn and generator settings survive; the next start restores the
mode, its countdowns and the ramped levels (+MC's own `rainLevel` /
`thunderLevel` float tags, so a fade resumes mid-ramp). `ctest -R level_weather`
pins a fresh world's clear defaults, a storm
read back through a fresh open, the spawn surviving the merge, and clearing the
storm again. The four seed plugins (`caretaker`, `announcer`, `homes`, `kit`)
cover the 5+ gate alongside `greeter`, each exercising a different ABI surface,
with `ctest -R plugin-seeds` pinning their manifests and sources.

**Phase 7 started — the +MC Converter analyzer.** §9.3's first slice is
`plusmc-convert analyze <plugin.jar> [--json]`: a decompile-free scan that reads
the plugin manifest and every class's constant pool (bounded by the package
gate's ZIP reader), names the Bukkit/Paper API, NMS/CraftBukkit and reflection
references, lists the declared commands and permissions, and prints a
Green/Yellow/Red score with a reason. Green means only the mapped
plugin/event/command/scheduler/config surface is named; Yellow means wider
Bukkit API; Red means NMS, reflection or no manifest. `ctest -R converter-analyze`
builds real class files and JARs in Python and pins the score, the report, the
JSON shape and every refusal (short/truncated class, wrong magic, traversing
entry, malformed manifest, no classes) — no Java toolchain and no checked-in
binaries. Slice 2 is the **mapper**: `plusmc-convert map` gives every Bukkit
class and member reference a native symbol with a **mapped**, **partial** or
**gap** status and a note, prints class/member counts and a coverage number,
and carries the same decision into JSON for a catalog. `ctest -R converter-map`
pins a mixed report, a field reference, ignored library references, unknown API
and NMS gaps, the JSON summary and an unreadable archive. Slice 3 is the
**porter**: `plusmc-convert port <plugin.jar> --out <dir>` writes a native
project (`+mc-plugin.toml`, a source file whose manifest commands and six ABI
event classes are registered with working default bodies, a CMakeLists and a README) plus
`port.json`, the work diff naming every command, permission, event, partial and
gap the human still has to finish. It refuses a non-empty output directory and
a JAR with no manifest. `ctest -R converter-port` compiles the scaffold against
the real `plugin.h` with the engine's compiler (`-Wall -Wextra -Werror`) and
builds it through the generated CMake project, then pins the work diff, the
deterministic output and every refusal. Slice 4 is the **catalog**: `plusmc-convert
catalog <dir> [--out index.json] [--json]` indexes every jar under a directory
from the same analyzer and mapper — score, declared api-version, coverage and a
portable/partial/refused/unreadable status — into a deterministic, schema-versioned
JSON file; a jar that cannot be read is a listed entry with a null score, not a
failed scan. `ctest -R converter-catalog` pins all four statuses, the summary,
the text report, determinism and every refusal. Slice 5 makes the mapper
**descriptor-aware** for overloads whose behavior differs: the array form of
`sendMessage` is partial while the single-line form stays mapped, the map report
prints the descriptor, and `map`/`catalog` accept `--fail-under <percent>`. The
catalog gate writes the index first and then exits 1 on the first portable or
partial entry below the floor, so CI keeps the artifact and still fails the
build. `ctest -R 'converter-(map|catalog)'` pins both. Slice 6 adds
`--from-port`: it re-analyzes a newer jar, rewrites only `+mc-plugin.toml` and
`port.json`, and preserves the human's source, CMake project and README
byte-for-byte; commands/events no longer registered in the preserved source are
`manual` work items, and a changed identifier is refused before anything is
written. Slice 7 makes that update add new work: scaffolds carry handler and
registration markers, and commands/events new to the jar get a generated handler and
registration inserted immediately above them while every existing line is kept.
A missing or repeated marker leaves the source byte-identical and the new items
`manual`; the inserted source is compiled in the test. `ctest -R converter-port`
pins the insertion, the fallback and the refusals. Slice 8 appends the
**publishable Verified report**: `catalog --report <file.md>` renders the same
scan as a deterministic ranked Markdown document (portable, then partial, then
refused, then unreadable; coverage inside a status), with `--top <n>` capping
the rows at 100 by default, while `--out` still writes the schema-1 index for
machines. The document carries its own limits — `portable` is an API-surface
statement, not a portability proof — and both files are written before
`--fail-under` can fail, so a gated run keeps its artifact. `ctest -R
converter-catalog` pins the ranking, the cap, deterministic bytes and every
option refusal. Tracker: `docs/PHASE7.md`. Slice 9 finished the deployment half: `catalog
--history` appends an append-only ledger (one row per jar per run; a re-scan of
an unchanged tree adds no run and reproduces the previous delta), `--publish`
writes `index.json`, `verified.md`, `index.html`, `history.tsv` and
`SHA256SUMS` as one static site, `--sign-key` signs those sums with Ed25519 and
`verify-site` checks a published copy with or without the public key.
`ctest -R converter-publish` pins the run-over-run deltas, the byte-identical
re-publish, the signature and its tamper failures, and every refusal. Phase 7
is complete.

**Phase 8 started — the WASM package gate.** Slice 1 is `plusmc-wasm inspect
<module.wasm | package-dir> [--json] [--require-hostable]`: a bounded reader
for the core-module and component headers that lists every import and export,
validates section order, sizes and type indices, and decides whether the
pinned `plusmc:host` surface provides every import. Anything else — `wasi:*`,
an unknown host function, a memory/table/global import — makes the module
`blocked` with the import named; a component is inspected but not approved
until the component layer is hosted. `ctest -R wasm-module` assembles real
WebAssembly bytes in Python and pins the verdicts, the JSON and every
structural refusal.

**Phase 8 slice 2 landed — the pinned runtime.** `plusmc-wasm run` instantiates a
`hostable` core module in the engine's own MVP interpreter (no fetched runtime, no
JIT) and calls `pmc_wasm_load` / `pmc_wasm_enable` / `pmc_wasm_disable` under hard
instruction, wall-clock, call-depth, memory-page and host-byte budgets. Every effect
goes through `Host`; the CLI records messages, keeps the config and block maps and
answers world reads, while a budget stop, trap or non-zero lifecycle result is a named
refusal rather than a partial run. Load-time subset checks refuse tables, reference
types, SIMD, threads, bulk memory and multi-value with the feature named. `ctest -R
wasm-runtime` assembles real modules in Python and pins a completed lifecycle, host
calls, every budget, the traps and the CLI range checks. Tracker: `docs/PHASE8.md`.

**Phase 8 slice 3's adapter and linker landed.**
`plusmc-wasm-adapt <module.wasm | package-dir> [--json] [--require-mapped]
[--require-full]` reads the component layer's import and export sections (the gate
checks only the section table), maps every imported `pumpkin:plugin/*@0.2.0` interface
onto a table transcribed from `pumpkin-plugin-wit` v0.2, and lists each backed and
unbacked member with its real WIT signature. Statuses are `mapped`, `blocked`,
`not-component` and `unreadable`; an untracked interface (including real Pumpkin ones
such as `gui`) or a component without `on-load` is blocked with the name in the report,
and `--require-mapped`/`--require-full` are the CI gates. `plusmc-wasm run` then links
the subset the 156 backed members need: instance imports, member aliases, `canon
lower`, one core instantiation, core-export aliases, `canon lift`, canonical option
validation, and a linked lifecycle whose numeric host calls are reported. That
includes `logging.log`'s enum and string through `plusmc:host/log_level`,
`world.get-block-state-id`'s named `block-pos` record through
`plusmc:host/world_get_block`, `world.get-block`'s full `block` record through
`plusmc:host/world_get_block_info`, `logging.log-tracing`'s byte list through
`plusmc:host/log_tracing`, `server.get-player-by-name`'s typed player handle through
`plusmc:host/server_player_by_name`, the player's `get-position` / `get-yaw` /
`get-pitch` reads through `plusmc:host/player_get_*`, `server.broadcast` through
`plusmc:host/server_broadcast`, the `scheduler` delayed/repeating/cancel calls
through `plusmc:host/scheduler_*`, UUID generation/parsing/formatting, i18n JSON
translation loading/lookup and the complete item-stack resource (identity/count,
durability, enchantments, lore/custom names, item model/glint, attribute modifiers,
custom NBT and opaque data components) through their host calls, structured
`text-component` construction plus
`player.send-system-message`, with `overlay` setting the existing SystemChat
action-bar flag, through their typed host calls. Scheduled tasks are dispatched to
`handle-task` by the live server tick, and a cancelled task is removed.
`ctest -R wasm-component-run` assembles those components in Python and pins the host
calls, the v0.2 async lifecycle (`init-plugin`, async `on-load` / `on-unload`,
`task.return`, resource drop and the error result), the accepted options and every
refusal. `player.chat`, `world.set-block` and `server.broadcast` accept synchronous
or async lowerings; the async form completes one-shot host work behind a subtask and
delivers it through `waitable-set.join` / `wait` (check 38). The checked-in
cargo-component artifact still uses synchronous wrappers because its generator emits
them. A component importing only fully backed tracked interfaces is accepted by
`--require-full`. The remaining async imports outside the
table, records/lists outside the strict item-stack shapes, resource methods outside
item-stack and the JSON/serialization text members remain.

**Phase 8 slice 4 landed — the live server host.** `plusmc --wasm-plugins <dir>` loads
`+mc-wasm.toml` core-module and component packages before the listener, binds `Host` to
live players, world block reads/writes, the entity registry and a per-plugin config file
under `<config-dir>/wasm/`, and runs `disable` / `on-unload` at shutdown. Component
packages use the linked v0.2 lifecycle (`init-plugin`, async `on-load` / `on-unload`);
a broken package is logged and skipped, an unreadable directory is a startup error.
`ctest -R '^wasm'` is 6/6, and the
five CLI suites also pass under ASan/UBSan. The interpreter's innermost-loop branch path
measures 45 ms against 69 ms for 5,000,001 steps (median of 15 interleaved runs).

**Phase 8 command dispatch landed.** A component command registered through
`context.register-command` now reaches the live session: the server matches the
registered tree, creates typed command-sender and consumed-args handles, calls the
component's `handle-command` (the callback form, or the async stackful form whose
`task.return` result it awaits), and routes its feedback to the invoking player; a
`command-error` result is reported to the sender by its variant case name. The checked-in cargo-component fixture proves `/compiled sub hello` end to end,
including the greedy argument and the SystemChat reply. Its suggestion handler answers
live tab-completion, and every loaded package's command tree is advertised in the
client's `commands` packet, encoded once per plugin generation and shared by every
join. Requests no plugin owns fall back to the canonical built-in tree for literals,
gamemode, time and boolean values, item/block/registry ids, coordinates and
online-player/entity selectors. Plugin suggestion tooltips are serialized into the
suggestion packet's component field.

**Phase 8 command surface is mostly landed.** Both v0.2 command exports are hosted: the
callback form and the async stackful form that reports through `task.return`. Every
argument type the runtime can produce is advertised with a real parser id and property
payload (`difficulty` as a single-word string, the only type this revision has no
parser id for), and the node budget is checked against each command's whole subtree so
the cached packet body cannot be overshot. The live suite proves the async path end to
end — a `/asyncprobe` command whose guest returns through `task.return` executes and
reaches the player — and asserts the advertised parser id and payload length for
integer, string (both kinds), entity, score holder, resource and time arguments, the
built-in name collision, and the node cap.
Command nodes may register `require-with-handler-id`, but the live dispatcher still
fails closed with `Command requirement handlers are not supported` instead of invoking
that callback. The bounded-integer dispatch case passes in the focused
`wasm-server` fixture; one earlier broad run observed an intermittent assertion
before that check, so the full selection should be rerun when the surrounding
plugin gates change. This requirement limitation remains explicitly covered by
the live test.

**Phase 9 started — T1 status, 1.21.11 login/configuration and play entry.** The tier
table maps release protocols to T0/T1 and classifies the rest as unsupported. Status
ping advertises each T1 client's own protocol; canonical 26.3 / 777 keeps the
operator's `--version-name`. The first real translation slice accepts **1.21.11 /
774**: its generated packet table drives Login Success (UUID + name + properties, no
26.3 session id), and its captured 23-registry / 29,649-byte tags payload completes
configuration. After Finish Configuration the server enters 1.21.11 Play with Join
Game, the load-start event, a view-distance batch of translated terrain, initial
position and a keep-alive. Movement, chat, the player inventory, block
placement/breaking, item drops/pickup and nearby item/mob/player tracking are
implemented; projected item-component patches and per-tier entity metadata (the
health and baby words, a villager's `VillagerData`, and a mob's effect-particle
list with its ambience byte — whose indexes *and* particle ids are generated
from each release's own bytecode and data-generator report) are served, and so
is villager trading (1.21.11's merchant screen, its own offer codec — read out
of that release's classes — the trade selection, the take and the offer's use
count). The use key is served too: 1.21.11's `use_item` in air starts and
finishes a consumable's use on vanilla's 20 Hz clock (the held slot resyncs, a
drunk potion leaves its bottle, the granted effect rides that release's
`update_mob_effect`), and the player's own health/food/saturation now reach the
client as `set_health`. Protocols 766–773 still fail closed. The 774 path also carries
the level's world clock (Set Time in 1.21.11's `gameTime`/`dayTime`/`tickDayTime`
shape, at entry and on every `/time`) and the weather tick's rain Game Events, so
a translated sky matches the canonical one instead of a frozen midnight. `ctest
-R status-t1` and `ctest -R t1-config` pin the boundary. Tracker:
`docs/PHASE9.md`. 1.21.11's `data_component_type` ids are generated from that
release's own data-generator report (`tools/gen_t1_item_components.py`), and its
synched-entity-data indexes and serializer ids from its own bytecode
(`tools/gen_t1_mob_metadata.py`) — no id is invented, and what remains is the
rest of the 774 play layouts, and then 766–773.

**Phase 9 — creative mode on a translated connection.** `/gamemode` was one of
the commands the translated dispatcher refused; it now owns a per-connection
mode (`PlayState::translated_gamemode`) and sends that release's change-game-mode
Game Event and Player Abilities, so the client learns the mode it is in instead
of only the Join Game byte. Every translated interaction path reads it (creative
break, placement and consume rules, the click layer's creative flag, the food
check, the peer's tab-list entry), which also means a translated peer can be in
creative while the server's `--gamemode` stays survival. The creative screen's
`set_creative_mode_slot` is decoded too, through a new reverse projection
(`translation/item_stack_read.*` plus each tier's reverse maps): the item, the
four modelled components and every registry id inside them are mapped back by
name, opaque components keep their bytes, and an item the canonical registry
cannot name refuses the write instead of guessing. `t1-config` pins it end to
end — `/gamemode creative` arrives as event 3 with abilities `0x05` and the
vanilla speeds, a damaged enchanted sword written through the packet echoes with
the same item/damage/enchantment ids, a stone stack places without being
consumed, a break is instant with no drop, and `/gamemode survival` makes the
same write a no-op. The creative arm runs after the weather window, so a
longer session cannot turn the rain check flaky.

**Phase 10 started — plugin planning and the optional JVM host.** Slices 1–2
(`src/bridge/plugin_loader.*`, `docs/PHASE10.md`) discover plugin JARs, read
`plugin.yml` / `paper-plugin.yml` through the bounded ZIP reader and produce a
reproducible enable order with named refusals for duplicate names, missing hard
dependencies and hard cycles. Soft dependencies and `loadbefore` order with
warnings for cycles. `--bridge-plugins <dir>` (default `<config-dir>/plugins`)
puts this plan on the server's startup path; refused plugins are logged while
the server continues. Library coordinates are checked and carried in the plan,
but no libraries are fetched.

Slice 3 now embeds a real JVM when explicitly requested with
`--bridge-jvm <jdk-home>`. The dedicated worker creates the VM, loads the Java
bridge through its own class loader, performs JNI ping round trips, drains
accepted calls and destroys the VM on the same thread. The optional JDK 21+
build produces `plusmc-bridge.jar` beside the executable;
`--bridge-classpath <jar>` overrides its location. JVM startup failure refuses
to open the listener, and Java teardown failures report a nonzero exit status.
`bridge-loader`, `bridge-startup`, `bridge-java`, `bridge-jvm` and
`bridge-jvm-startup` pass on macOS with JDK 25; the 11 native host cases and Java
lifecycle harness also pass on JDK 21. A build with `PLUSMC_BRIDGE_JVM=OFF`
passes the stub and loader gates. The native server sends the dependency-resolved
plan and manifest metadata through JNI. Java now runs `onLoad` then `onEnable`
in plan order, and `onDisable` in reverse order, only for code that implements
the explicitly bridge-only `org.plusmc.bridge.api.PluginEntrypoint` contract.
Per-plugin callback failures are reported without stopping later entries. The
lifecycle test verifies ordering, failure isolation and cleanup. This interface
is not Bukkit/Paper API support: ordinary Paper/Bukkit plugin code still does
not execute. Next are pinning a Paper API profile, implementing its
server-facing types and event/native contracts, Maven library resolution, then
the real anchor-plugin catalog. The remaining work is recorded in
`docs/PHASE10.md`; the embedded host is no longer blocked on a missing JDK.

**Phase 11 started — hardening, first slice.** The security pass found a real
amplification hole on the canonical play path: the 256-character bound on a
serverbound chat message was applied *after* a `/`-prefixed message was routed to
the command dispatcher, and the two dedicated command packets (0x07, 0x08) had no
bound at all — while an unknown command is echoed back to its sender as
`Unknown command '/<everything>'`. A single frame at the 8 MiB frame cap
therefore became a reply of the same order, with the tokenizer, the per-command
logging and the feedback writer all paying for it. Vanilla's 256-character bound
now applies before anything else on all three packets, with a debug line and no
reply. `ctest -R hostile-command` drives a real join: a 400 000-character string
on each packet must produce no SystemChat over 4 KiB and no echo, ordinary
`/time` and chat must still work on the same connection, and the payload must
never reach the log.

**Phase 11's second slice is the robustness suite itself.**
`ctest -R protocol-robustness` (about 37 s, fixed seed, every case bounded by a
wall clock) boots the real binary at `--view-distance 1` and drives it with six
seeded bodies for each of the 69 declared serverbound play ids, 11 cases aimed
at attacker-controlled slots, entity ids, block positions and window ids, oversized
string lengths, eight malformed frames (zero length, past the cap, `dataLength`
zero/high/low, corrupt zlib, a 64 MiB decompression bomb, a body truncated
mid-frame), play packets sent in status and login, and duplicated or
out-of-order acknowledgements and non-finite moves — then requires a fresh
client to join and run `/time` afterwards. It found no remaining server defect:
everything it aims at is already bounded (`read_frame`'s caps and bounded
inflate, `Reader::string`'s `remaining` check, `ItemRegistry::by_id`'s range
guard, `Inventory::valid`, the finite/±30 000 000 clamps), and the first
failures were the harness misreading a JSON disconnect and a hand-built desync.
**Phase 11's third slice runs the verification instead of deferring it.** An
ASan+UBSan build of the server (Apple clang 13, `-fsanitize=address,undefined`,
`UBSAN_OPTIONS=halt_on_error=1`) passes every suite — t0/t1-config, status-t1,
wasm 6/6, neighbour 6/6, the three tier gates, commands, hostile-command,
protocol-robustness, bridge-loader, bridge-startup — with no sanitizer report and
no server change, because none was warranted. libFuzzer itself cannot link on
this toolchain (`ld: file not found: …/libclang_rt.fuzzer_osx.a`, quoted in
`docs/PHASE11.md`), so the repository's deterministic standalone target was
extended instead: it now also resolves every parsed packet id through the
dispatch tables for all five states, accepts a corpus directory, and carries five
new seeds (a 64 MiB decompression bomb behind an 8 MiB `dataLength`, the legal
`dataLength = 0` branch, an oversized string length, a frame past the cap, a
VarInt continuation run). 30 000 seeded inputs under ASan+UBSan end `RC=0` with
no crash and no UB report; `ctest -R fuzz-frame` is the 3000-iteration per-sweep
form. The soak (`tests/soak_cycles_test.py`, CTest `soak-cycles`) runs 30
join/play/disconnect cycles against the release binary — 29 MiB baseline,
peak growth 11 MiB, then a flat 37–40 MiB band — and 20 cycles under ASan with a
bounded quarantine, plateauing at ~300 MiB; no leak, no abort. The only defects
the pass found were in this project's own test harnesses (a quiet-window drain
mistaken for a deadline and a teleport request accepted after its own three-second
expiry in the commands test, and a hostile-input test that wrote before the join
burst had drained); all three are fixed. What remains is
ownership, not engineering: packaging (per-platform archive recommended, blocked
on data-redistribution terms) and the data-refresh upgrade story (refuse on a
`DataVersion` mismatch now, migrate when a second release exists), written up
with options and recommendations in `docs/PHASE11.md` §6–§7. The fuzz pass and
the leak soak still need a Linux runner for libFuzzer and LeakSanitizer, and the
exact commands for each are in §8.


**Phase 12 started — server-driven content, server half.** §9.6 describes a
session content manifest, a SHA-256-verified asset cache, data-driven
registries, typed presentation parameters and sandboxed Lua. The client-facing
half needs the Phase 14 renderer to consume a registry and a Lua runtime to
sandbox, neither of which exists here, so the server-owned half landed entire:
`--content <dir>` loads `content.json` plus a content-addressed `assets/<sha256>`
store, verifies every asset's size and SHA-256 **before the listener opens**, and
serves the pack on a new `plusmc:content/v1` plugin channel (`manifest`, `asset`
by hash, chunked at 30 000 bytes per message so a 32 767-byte plugin message is
never exceeded). No filename from the wire or the manifest ever reaches the
filesystem — the hash is both the only key and the only path segment, ids reject
`..`, `\`, `:` and control characters, and the manifest the client receives is
rebuilt from verified data rather than copied, so it carries no path and cannot
be broken by a crafted name. Budgets are per session (4096 requests, 128 MiB
served) and per pack (1024 assets, 64 MiB each, 512 MiB total); without
`--content` the channel answers "not enabled" and a stock client is never sent
anything, and a pack that lies about a hash, names a traversing id, declares an
oversized asset or is missing a file refuses to boot by reason. `ctest -R
content-channel` drives all of it against the real server and the canonical
client, including a 76 800-byte asset across three chunks and an asset swapped on
disk after boot (re-hashed on every read, so it is refused). The slice caught two
bugs of its own: `SessionSettings` is captured **by value** into the connection
handler, so the pack must be loaded before that capture or sessions read a copy
without it, and `Writer::bytes` appends raw bytes with no length prefix, which
had eaten one byte per chunk. Tracker: `docs/PHASE12.md`. **The Lua question is settled: no Lua.** The owner
dropped §9.6's script layer on performance grounds, so content logic stays in
native C++ plugins and the WASM host, and the manifest's registry half plus the
typed presentation parameters land with the native client's registry view (they
have no consumer before it). §6 of that document records the decision and the
options it rejected.

**Phase 13's server half is done — the join-time pack advertisement.** 13A
(the `.pmcmod` format, `plusmc-mod pack/verify/extract`, the host/ABI/engine gate
and `--mods` loading through the native plugin host) was already in the tree.
The launcher itself needs a client binary to start, so this slice built the half
that needs none: a server with verified packages and `--mods-url <absolute
http(s)>` answers the login-plugin channel `plusmc:mods/v1` with a session
manifest — id, version, client export SHA-256 and size, and the host/engine/API the
package was actually verified for on this machine, plus the download URL and a
required flag. The companion answers `{"accept":true,"sha256":[…]}`; an optional
pack falls back to vanilla when the client declines or is a stock client
(vanilla answers an unknown channel unsuccessfully), a required pack turns that
into a `Login Disconnect` the player can read, and an accept that names another
archive is a refusal rather than consent. The manifest is a pointer, not a trust
anchor (the launcher verifies the archive against its hash and the package's own
signature), and the server never serves the bytes, so no client-chosen path
exists on the game listener. `ctest -R mods-advert` builds a real signed package,
boots the real server and drives every row: accepted, declined, silent, wrong
hash, no `--mods-url` (no probe at all), and `ftp://`/credential-bearing/spaced
URLs refusing to boot. Tracker: `docs/PHASE13.md`. The launcher core also
landed: `plusmc-launch --host … --accept` probes the channel, lists what the
server offers, downloads over HTTP(S) with libcurl (three redirects and
a 64 MiB limit per archive), checks size and SHA-256 against the manifest,
runs the 13A preflight with an operator key, and extracts atomically into
`<cache>/<host>_<port>/<sha256>` with a marker, so a second run is a cache hit
with no HTTP request; a download that does not match its hash, a package whose id
differs from the manifest's, or an unsigned package without a key is refused and
leaves no profile, partial directory or archive behind. `ctest -R launcher` drives
all of it against a real server and a real loopback HTTP server. Multi-package
delivery uses exactly one `{sha256}` token in `--mods-url`; the launcher substitutes
each verified package digest, downloads and verifies every archive, and activates a
single deterministic profile revision for the set. The launcher then gained the player-visible flows: an
interactive prompt (install and play / play without mods / cancel, with required
packs restricted to install or cancel), client launch with the selected profile
and `PLUSMC_*` environment, activation only after the client exits 0, automatic
retention of the previous revision when a launch fails, explicit `--rollback`,
`--remove` with fallback to an eligible verified revision, and `--clear-cache`.
Two signed revisions sharing one `host:port` profile are exercised by
`ctest -R launcher-flows`, including a real `plusmc-client` launch and a scripted
failing launch; the original launcher test and `native-client` remain green.
The [desktop run](evidence/launcher-13b/README.md) also checks the signed
companion HUD and a real server join. Catalog updates are still manual.

**The translated item-component contract is now checked on both arms, and the
idle tick is proven under sanitizers.** `t1-config` used to assert that every
translated stack carried an empty component patch — true before
`t1::write_item_stack` projected 1.21.11's `data_component_type` ids, false
after, which is why it failed on whatever stack happened to carry a component
that run. The assertion is gone in favour of what it was actually protecting:
the test now decodes the patch component by component (and fails on an id it
does not know, because a skipped component mis-frames the next slot) and pins
the starter inventory's plain stone as carrying **no** components — the config
path adds none of its own — while the starter pickaxe, sword, chestplate,
potion and paper carry exactly damage 100, sharpness 3, trim `(5, 18)`, potion
`49 'Starter Tonic'` and glint override `21`. Two consecutive runs are green.
The idle-tick pickup path added last pass now has sanitizer coverage: ASan+UBSan
builds of `t0-config` and `t1-config` pass with no report, and a TSan build of
both passes with no thread warning. The one harness change that needed was
`PLUSMC_TEST_SLOWDOWN`, which scales the tests' wall-clock deadlines (not their
assertions) because an instrumented server is an order of magnitude slower:
`t0-config` failed under TSan at a 3 s/1.5 s wait that a correct-but-slow server
could not meet.

**Translated players now pick things up while standing still.** The translated
play loop is frame-driven — a packet is the only thing that wakes it — so its
pickup sweep only ran when the client moved. A drop whose ten-tick pickup delay
outlived the client's last movement packet was therefore never taken, which is
what made `t0-config` hang (only keep-alives ever arrived after the block break)
and `t1-config` lose its connection at the same step. `mc::net::Stream` gained a
`wait_readable` (the `Connection` answers it from `select`, read-ahead included;
the cipher delegates), and the translated loop now waits at most one vanilla
tick — 50 ms — for a frame and spends an idle wait on `pickup_legacy_items()`,
which is what vanilla's `Player.aiStep` gets from the server tick. Both tests
are green again (`t0-config` 25 s, `t1-config` 97 s, the times they had before),
and `t0-config`'s pickup wait is now bounded, so a future stall fails in seconds
naming the missing packet instead of burning ctest's 900 s timeout.

**14B-3 — the client reads a prepared cache, not the jar.** Phase 14B's next
unit after the title screen was the prepared asset cache, and it is in:
`plusmc-client --prepare-assets` reads the player's own client jar and asset
store once and writes a versioned, hash-indexed tree under the user's directory
(`<root>/<version>/assets/**` plus a `cache.json` of sizes and SHA-1s), built as
`<version>.new` and renamed into place so an interrupted run cannot look complete.
The frame loop now reads only that cache — no jar parse at startup, which is what
`docs/NATIVE-CLIENT.md` §3 asks for — and the title screen reports which cache it
used. A missing cache is prepared from the install on first use; an entry that no
longer matches its digest is rebuilt, and with no install left the menu run fails
and names the file that disagreed: there is no generated fallback, as
`docs/VANILLA_CLIENT_UI.md` §6 now states. Measured: preparation is 4.8 s once for
26.3 (11,604 files, 10.3 MB), a warm `--menu-smoke` frame is **0.49 s** against
**4.7 s** for a run that must prepare first, so the frame loop stopped paying the
jar's extraction on every start (dropping a per-file temp-file rename, 11k of
them, took preparation itself from 10.8 s to 4.8 s). `ctest -R asset-cache` runs
the new `tests/asset_cache_test.py` against a synthetic jar and store: manifest
digests checked with `hashlib`, `assets/../escape.txt` skipped and never written,
the rendered frame byte-identical after the install is deleted, one edited byte
and a missing manifest each making a menu run exit non-zero and name what is
wrong (no generated art is drawn), and an explicit `--assets` path that does not
exist reported instead of silently replaced by another install. Next unit: the texture atlas built from that cache.

On the fresh Release/Ninja build the whole suite is green: **207 passed, 0 failed,
3 expected skips** (`scene-texture-parity`, `mob-grid-ab`, `real-client-smoke`),
210 tests in 1402 s (`build-buffy/ctest-14b3b.log`). One earlier run of the same
binary had `entity-relay-visibility` fail its pre-slice arm at 1.73 writes per
payload against a 1.8 floor; that arm's average is timing-dependent by
construction (B is out of range while the entities spawn and walks in later, so
early payloads can only be written once) and it is green twice in isolation and
in the full run, so it is recorded as a load flake in an area this slice does not
touch, not as a regression. ASan+UBSan built `plusmc-client` and ran
`asset-cache`, `client-window` and a real 26.3 `--prepare-assets` (11,604 files)
with **0 reports**.

**14B-4 — the block atlas, from the cache.** Step 2 of `docs/PHASE14.md` §4 is
in: `client/atlas.cpp` packs the prepared cache's `textures/block/*.png` into a
256×256 RGBA atlas — a 16×16 grid of 16×16 tiles in sorted path order — with a
four-level mip chain built **per tile** (an alpha-weighted 2×2 average), so no
filter crosses a tile boundary. Each file is hash-checked against the cache
manifest before it is decoded, animated strips contribute their first frame, and
non-16×16 images are skipped rather than guessed at; the client jar is never
opened outside preparation, and the test deletes both the jar and the asset store
before rendering anything. The scene's flat checker ground is replaced by rows of
the game's own block textures that grow toward the viewer and sample the mip that
matches their size (`--render-smoke`, `--scene`), and `--atlas-smoke [--atlas-mip
N]` renders the atlas itself one texel per pixel. The atlas is built only for
runs that draw blocks: on an idle machine building it costs **0.15 s**
(`--atlas-smoke` 0.64 s against `--menu-smoke` 0.49 s before the guard), which a
title screen cannot use, so it is skipped there — measured under load the
difference is inside the noise (0.99 s vs 1.01 s; minima 0.77 vs 0.87), which is
why the idle numbers are the ones that justify the guard. `ctest -R asset-atlas`
(`tests/asset_atlas_test.py`) compares the atlas **texel for texel** with the
cache's PNGs (and `hashlib` digests), compares mip 1 with an average computed
independently in the test, renders the scene with the jar and store deleted,
checks the ground carries the textures' colours, that two runs are byte-identical
and that a cache-less run still draws the checker. On a fresh Release
configure+build the full suite is **208 passed, 0 failed, 3 expected skips** out of
211 (1543.63 s, `build-buffy/ctest-atlas.log`), and ASan+UBSan ran `asset-atlas`,
`asset-cache`, `client-window` and a real 26.3 atlas render with **0 reports**.
**Chunk meshing has landed on the window path (14B-5).** `plusmc-client --world`
joins a server, keeps the spawn chunk batch and draws it in first person;
`--world-smoke frame.ppm` renders one frame offscreen. The chunk body is decoded
section by section (paletted containers, registry ids, light masks) with no jar
access, the registry ids are resolved through the shared block-state table, and
each visible face becomes a quad carrying its atlas tile and the light of the
cell it looks into — through vanilla's lightmap ramp, `0.15 + 0.85 * light / 15` —
times vanilla's face brightness. Chunks are meshed in column order, so a batch is
the same quad list and the same frame every run; two sessions are compared by
batch, not pixel by pixel, since the server keeps ticking its world between them. A perspective-correct,
z-buffered CPU rasteriser draws them (SDL's geometry path is affine and has no
depth buffer). The atlas grid had to grow: a real 26.3 cache holds 1251 block
textures, so the fixed 16×16 grid 14B-4 shipped left `stone`, `dirt` and most of
the world without a tile — it is 32 columns with as many rows as needed (512×656
for 26.3), while a small cache still gets the 256×256 atlas.
`ctest -R world-mesh` (`tests/world_mesh_test.py`) runs a real 26.3 server, joins
with the install directory deleted, and checks the batch, the quads, the camera
(the packet's position and look), every near-ground pixel as a cache texture
its light and a face shade, two byte-identical frames of one batch, two sessions
that agree on the batch, and the untextured report. Meshing a 49-chunk batch takes
**113 ms** after two caches (best of three; **735 ms** before them, byte-identical
image), and the frame draws 208,952 quads in ~51 ms. On a fresh out-of-tree
Release build (`build-fresh`) the full suite is **210 passed, 0 failed, 3 expected
skips** out of 213 (1651.78 s, `build-buffy/verify-final.log`), and ASan+UBSan ran
`world-mesh` and `asset-atlas` with **0 reports**.
**14B-6 — the camera moves.** Input is in: `--world` captures the mouse on
click (Escape releases), relative motion turns yaw/pitch (0.15°/pixel, pitch
clamped), and WASD/arrows, Shift and Space move and jump a local player;
`client/player.cpp` is a pure 0.6×1.8×0.6 AABB with axis-separated bisected
contacts against the decoded spawn batch, using the shared registry's
`blocksMotion()` predicate (walk 4.317 m/s, sprint 5.612, jump 8.4 m/s under
32 m/s² gravity, eye `feet + 1.62`). `ctest -R client-player` pins the signs,
speeds, wall contact and jump; `--world --window --frames 2` is the live path
smoke (49 chunks, 110,524 quads). These moves are local — full player
physics/reconciliation is 14C. Details: `docs/PHASE14.md` §2f.
**14B-5b — the world streams, which completes 14B.** `--world` keeps the session
open instead of stopping at the spawn batch: the client sends its position at
vanilla's 20 Hz cadence, the server moves its chunk centre and streams one batch
of the missing columns per crossing, and the client holds exactly the announced
square. The server sends no Forget Level Chunk, so `client/chunk_store.cpp`
prunes on Set Chunk Cache Center against the advertised radius, and a chunk the
server queued before a prune is dropped on arrival — the held set is bounded by
`(2r+1)^2`, 49 at view distance 3. Meshing is per column: `client/chunk_mesh.cpp`
resolves block names and tiles once per session (`MeshCache`), keeps one quad
list per column, rebuilds only the columns an arrival or an unload can change
(and invalidates the four neighbours of a dropped column itself), and
`client/raster.cpp` draws those lists in place, so a frame that streams nothing
meshes nothing and a frame that does copies no quads. Measured on the release
build against a real 26.3 server: a 48-block walk (10.6 s) crosses three chunk
boundaries, 15 columns arrive and 15 are pruned, 49 are held throughout, 249
position packets are sent, 79 columns are meshed at 3.0–3.5 ms each, and the
incremental mesh equals a from-scratch rebuild. `ctest -R world-stream` is the
end-to-end path (walk, settle on the full square, textured frame, two identical
frames); `ctest -R client-stream` pins the store, seams and budget with no
server. Details: `docs/PHASE14.md` §2g.

**14C-1 — a click breaks and places.** The first 14C slice is the interaction
loop end to end: `client/picking.cpp` casts the crosshair's ray with the shared
`mc::world::clip_solids` walk (the one the server's arrows use) against the
client's own store, so both sides agree on the block and on the face ordinal the
wire carries; `LiveSession` sends `player_action`/`use_item_on` with a sequence,
applies the `block_update` that comes back through a palette write
(`ChunkStore::set_state`, which appends an unseen state and reports a cell it
does not hold), and counts the `block_changed_ack` — which the server sends for
refused actions too, so a prediction is never left hanging. The window binds
left click to dig (creative: one START; survival: START on press, STOP on
release), right click to place, keys 1–4 to the hotbar, and draws a crosshair
only while a window is open; a creative session seeds four hotbar slots with the
same `set_creative_mode_slot` write the inventory screen will send, because an
empty hand cannot place. `--world-interact <ppm>` is the click path with no
event loop, and `ctest -R world-interact` is its test; `ctest -R client-picking`
pins the six faces, the cursor, the reach, a chunk seam and the store's write
path with no window at all. Measured: 0.51 µs per pick (20,000 casts), break 2 ms
and place 0 ms against a local server, 2 updates / 2 acks, and the edited
columns' incremental mesh equals a from-scratch rebuild. On the Release `build-fresh`
tree the full suite is **220 passed, 3 expected skips, 0 failed** out of 223
(1485.63 s at `-j4`; at `-j32` it is not green — four runs lost 8, 16, 9 and 4
tests to the suite's own start-up load, `docs/PHASE14.md` §3); the waits that had cost earlier `-j4` attempts a test
each (`translated-item-visibility-774`'s take, `t1-config`'s batch and
`weather-wire`'s control spread) now have load-sized bounds, and a `-j3` run of
the unfixed tree was green at 1440.61 s too. 14C-2 added
`client-entities` and `entity-stream` on top of the 217-test tree. Details:
`docs/PHASE14.md` §2h.

**14C-2 — other entities.** The server's tracked-entity relay is now read end to
end: `client/entity_store.{h,cpp}` decodes the canonical 777 Add Entity (LpVec3
velocity, three rotation bytes), Entity Position Sync (26.3's `PositionPath`
type plus the end position — not the translated builder's velocity triple, which
is what a client on this protocol never receives) and Remove Entities, and keeps
an id-ordered map with the spawn/re-pair distinction and the sync's merge.
`LiveSession::poll` applies them and counts spawns, removals and syncs; Set
Entity Data is counted, not decoded (its body is framed, so skipping it cannot
misalign the stream, and this slice reads no synched value), and the
relative-move packets are not emitted by this server, so there is no decoder for
them. The frame draws each entity as a camera-facing quad in the terrain's own
depth buffer, one flat colour per type, rebuilt from the store every frame. Two
packets are the whole source: a store never predicts an entity's motion.
Measured: 0.016 µs per applied sync; one summoned pig paired in 988 ms, 6.47
blocks away, 20 syncs and 1,818 billboard pixels over 91,130 terrain pixels; after
`/mobs kill` the Remove Entities lands and the second frame has no billboard and
no pixel of the pig's colour; a real second client's player pairs through the
same store at type 159 and 12.11 blocks, 760 pixels. `ctest -R client-entities`
and `ctest -R entity-stream` are the unit and end-to-end tests. Details:
`docs/PHASE14.md` §2i.

**The canonical player got the same idle clock.** The 26.x play loop's survival
tick lived inside `tick_survival_on_packet`, so a player who sent nothing did not
tick: a drop under their feet was never taken, an effect never expired,
regeneration never landed, the pickup delay never finished — until the next
frame. A real vanilla client sends a packet every game tick, which is why this
survived so long; a bot that teleports onto a drop and then stays silent does
not, which is exactly how the full suite failed
`translated-item-visibility-774` (`the canonical player never took the
translated drop`, twice, 40 s apart). The loop now waits at most 50 ms for a
frame and spends the idle window on the same clock the packet path uses — wall
time already converts to whole ticks, so a quiet second is twenty ticks — plus
the two mirror publishes. `PLUSMC_SURVIVAL_CLOCK=packet` sessions are untouched,
so a tick-counting test still gets one tick per packet and no extras.

**Long waits around the suite are deadlines, not packet counts.** Five tests
that shared the box with a concurrent build failed in ways that were all one
bug: a single quiet window or a short poke budget for something the tick thread
had not produced yet. `dragon_fight_test.py` waited for `y > start_y + 9.0` when
the dragon settles at +8.5 and needs ticks rather than a stopwatch;
`plugin_test.py` read `/invget` and the primed TNT's `/entities` listing from one
2 s drain (both now use the file's own `wait_for_chat`);
`translated_item_visibility_test.py` poked the canonical take 32 times (8 s) and
now works against `STEP_TIMEOUT`. Each was reproduced red and then green, and
every previously failing test was re-run at least twice against the same binary.

**Phase 14's first visible slice — the native client renders a frame.** With the
owner's two decisions recorded (vendor SDL3 for the window layer; build the
asset cache from the player's own client jar; no Lua anywhere), 14B-1 landed:
`third_party/SDL3` is `release-3.4.20` with only tests/examples/docs/IDE projects
removed, wired static-only into CMake behind `-DPLUSMC_CLIENT_WINDOW=OFF`, and
`plusmc-client --window` opens a window that presents frames while
`--render-smoke frame.ppm` renders one frame offscreen as a PPM. Rendering always
goes through a software surface, so the same pixels come out with or without a
display and `ctest -R client-window` checks the frame headless with SDL's dummy
video driver: the sky gradient, sun, ground and HUD regions are distinct, two
runs are byte-identical (the frame reads no clock, which is what makes a future
screenshot comparison mean anything), `--window` presents a fixed frame count
and exits, an unusable video driver fails with a message, and a malformed
`--size` is refused before rendering. That is not a playable client: the scene
is a placeholder until 14B's prepared asset cache and chunk meshing replace it,
which is the next unit and needs no GPU. Tracker: `docs/PHASE14.md`.

**The crowded write path no longer has a global lock.** §8's 118.9 ms at 200
clustered movers was four costs, not one: a single `g_write_mutex` for every
socket, a chunk body compressed once per recipient, the compressed frame thrown
away after each write, and a spawn packet rebuilt inside the recipient loop.
Ordering is now per connection (`Connection::write_all`, plus `CipherStream`'s
keystream lock), `framing` splits into `encode_frame`/`write_encoded_frame` so
one compression can serve many connections with the bytes pinned equal by
`ctest -R framing`, the chunk cache keeps the frame for its threshold and its
default cap grew from 64/512 KiB to 384/6 MiB (one view: frame reuse 45.3 % →
60.6 % on 24 clustered movers, for 7.6 MB of RSS), and `shutdown` drains
sessions. What is **not** established: a tick-time win. The A/B is one binary
and one environment variable (`PLUSMC_WRITE_LOCK`), three paired reps an arm,
but the box sat at load 10–79 and the medians are neutral in both directions at
60 and 200 movers — so the lock is removed on structure, and the number that
would prove it needs a quiet box first (`docs/WRITE_PATH.md`, and review item
#0). Item #0's other half did land: `ctest -R perf-gate-loaded` drives sixteen
clustered movers for 12 s and holds two ratios that ambient load cannot move —
chunk sends served from a shared body (`reuse_min`) and from a shared *compressed
frame* (`frame_share_min`) — alongside §8's sustained-mspt ceiling, so turning
the frame cache off fails a build instead of living in a paragraph.

A Phase 0–2 audit (see the commit that added this note) also repaired the CI
workflow itself: it was **invalid YAML** — an unquoted `:` inside a step name —
so GitHub never loaded it at all. The `format` gate now genuinely passes over
the whole tree (generated headers are marked `clang-format off`, everything else
is clang-format 21.1.1 clean), the Linux job installs the OpenSSL headers it
requires, and macOS points CMake at Homebrew's keg-only OpenSSL.

**Sequencing guardrails:**

- Phase 4 (mechanics) is the long pole for every use-case; do not start plugin products in a
  way that assumes unfinished mechanics (converter v1 analysis works against Paper *API*
  docs, not our engine internals, so it can start early).
- The version-translation architecture (§5) is designed in Phase 1 even though no old client
  is served until Phase 9 — retrofitting it later would be the Cuberite trap.
- Every Mojang release (3–4/yr, year-based now) triggers a **data refresh + diff report**
  (§7.1); the Parity Suite tells us what broke.

---

## 12. Repository layout

```
plusmc/
├─ README.md
├─ CMakeLists.txt               # builds tools now; engine targets later
├─ docs/
│  ├─ PLAN.md                   # this file
│  ├─ VERSION-MATRIX.md
│  ├─ MOD_DISTRIBUTION.md       # §9.7 future launcher and mod delivery
│  └─ NATIVE-CLIENT.md          # Phase 14 native C++ client (planned)
├─ tools/
│  ├─ vanilla-data/             # §7.1 (implemented — Phase 0)
│  ├─ converter/                # §9.3 (Phase 7)
│  ├─ plusmc_mod.cpp            # §9.7 (13A pack/verify/extract CLI)
│  └─ plusmc-mod/               # §9.7 (future launcher-side helpers)
├─ src/                         # engine (grows from Phase 1; layout §6.1)
├─ src/modapi/                  # §9.7 (13A packer, verifier, extractor)
├─ launcher/                    # §9.7 (Phase 13B desktop launcher and profiles)
├─ client/                      # Phase 14 native C++ client and SDL renderer
├─ data/vanilla/<version>/      # extracted vanilla data (gitignored)
├─ tests/  bench/
└─ .gitignore
```

Current state (September 2026): Phase 0 is complete (`tools/vanilla-data` + CI + licensing
committed). Phase 1 is in progress: `src/` now builds `plusmc` and the first vertical
slice — **server list ping** on the canonical version, advertised data-driven from the
vanilla extracts — is implemented and covered by a ctest integration test. The live login →
configuration → play slices are tracked task-by-task in `docs/PHASE1.md`.

---

## 13. Risks, mitigations & self-critique

### 13.1 Top risks

1. **Scope is unprecedented.** Even Pumpkin (28 months, many contributors) is beta and not at
   parity. → Mitigation: coverage tiers + Parity Suite gates (§10); order work so the demoable
   core exists early; recruit OSS contributors around milestones, not promises.
2. **Mojang release treadmill.** → Data-first architecture (§7) makes each release a refresh +
   diff; the Parity Suite names the remaining work per release.
3. **Plugin bridge complexity** (Phase 10). → Model on PatchBukkit's shipped architecture;
   anchor-plugin catalog as the spec; converter analysis reused.
4. **Legality.** Copying Mojang internals would kill the project. → Clean-room rules in §2.3;
   keep game resources in the original installation.
5. **Threading bugs & non-determinism** at 1000 players. → Region ownership + ordered
   cross-region messages from day one (§6.2); soak tests; determinism harness.
6. **Single-owner burnout** (the real killer of ambitious OSS). → Small demoable milestones,
   public from Phase 0, docs culture, licensing that invites contribution (core GPLv3 like
   Pumpkin? plugin API permissive MIT/Apache so plugin authors aren't scared — open decision §14).

### 13.2 How this plan could be better (self-critique, deliberately)

- **Cut harder, sooner.** The honest read is that Phases 9–10 (1.8 clients + JVM bridge) are
  each enormous and could each sink the project. A leaner plan would make them explicit
  *option gates* at Phase 8, chosen with data (community demand, converter scores) rather
  than promised. *Recommendation: keep them in the roadmap as conditional phases.*
- **"1.8 → latest" may be the wrong framing to market.** Modern-core + translation means 1.8
  users get modern mechanics; if the PvP community specifically wants 1.8 *mechanics*, only
  an era-profile server delivers that and that is a different product. *Open question §14.*
- **The JVM bridge vs. native performance story conflict.** Running Java plugins means
  maintaining a JVM and marshaling state; a 1000-player network *with* heavy Paper plugins is
  a different machine than a pure-native 1000-player one. The plan should publish both
  performance profiles separately rather than one number. *Add to bench matrix later.*
- **Converter value is easy to overstate.** A jar that *analyzes* well may still port badly.
  The Verified catalog should be built from *tested* results only.
- **Worldgen parity via saved-chunk diffing needs a decision on "close enough."** Bit-exact is
  not achievable or worth it; §10.4 says statistical thresholds — those thresholds must be
  set by humans per-biome early or the suite will be gamed by defaults.
- **Effort estimates should be re-derived from the Parity Suite,** not from intuition, after
  Phase 3 (when scenario counts become real). This plan intentionally avoids fake month
  numbers.

### 13.3 What would make us stop / pivot

If after Phase 4 the measured Tier C coverage is still < ~70% with the current team, the
project should pivot scope (SMP-core only, or join forces with an existing native project)
rather than continue silently. The Parity Suite makes that call data-driven instead of
emotional.

---

## 14. Open decisions

1. **License — DECIDED (Sep 2026):** core GPLv3 (repo `LICENSE`); plugin API dual
   MIT OR Apache-2.0 (`LICENSE.PLUGIN-API`, texts vendored when the API lands in Phase 6).
2. **1.8-mechanics era profiles** — ever? (See §13.2.) Default: no, document as future fork
   product.
3. **Resolved.** Require a local installation for all game resources. See section 2.3.
4. **WASM as the *general* plugin runtime** (native .so for trusted, WASM for untrusted) vs
   native-only until Pumpkin-compat phase. Default: native-only for v1, WASM host at Phase 8.
5. **Anchor-plugin list** for Phase 10 — pick with server-owner input when we're close.
6. **Canonical version policy during a Mojang pre-release cycle** (e.g., right now with 26.3):
   stay on the last stable until the new stable lands, then data-refresh. Default: yes.
7. **Chat-signing default** for legacy sessions (§5.4). Default: relaxed-legacy, documented.
