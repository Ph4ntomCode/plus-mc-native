# Phase 5 — Scale & ops (tracker)

`docs/PLAN.md` §11 gives Phase 5 one line: *"Region-based sim parallelized;
1000-player soak tests; proxy forwarding; autosave/backups; ops tooling; perf
targets (§8) met in CI"* — size XL. This is the phase's tracker, and it starts
where §8 says it has to: **with measurement**. Every target in that section is a
number a running server has to produce ("steady 20.0 TPS", "mspt never sustained
above ~45 ms", "200+ players simulated", "stable long-run RSS"), and before this
file existed none of them was measured anywhere — the loop did not even record
what a tick cost.

**Status: code-complete apart from measurement.** Slice 1 (the server measures
itself, and the clock is right), the load harness, slice 2 (packet → response
latency, ordered item 6), ordered item 7 (proxy forwarding) and a 1000-client
population (§4) are in the tree; ordered items 1–8 have landed their code and
scale rigs. What remains is measurement, not feature work: the quiet-box
re-cuts (items 3, 4 and 6), the 1000-mover arm (item 1), and the Linux
200-mover/proxy/long-soak cells (item 9).

---

## 1. Where Phases 1–4 actually stand (audit)

Asked for at the start of this work ("make sure 1–4 are done, then start 5"),
so the answer is written down rather than assumed. Each row is the phase's own
gate from §11, checked against the tree on 12 Oct 2026 — not against the phase
doc's own summary of itself.

| Phase | Gate (§11) | State | What is actually left |
| --- | --- | --- | --- |
| 0 | tool extracts a dataset; CI runs it | **done** | — |
| 1 | 26.x client completes handshake/auth, joins, moves, chats; fuzz-safe layer; T0 codec architecture | **code-complete** | Two **manual** items only: a real client through the full flow and a premium account against Mojang's live session server (`docs/MANUAL_ACCEPTANCE.md`). Packet *field layouts* are still hand-written code; only the ids are data-driven (codec codegen is tracked in `docs/PHASE1.md`). |
| 2 | Anvil round-trip, world load/save, streaming, block place/break, day/night, drops, basic commands, hosting-panel compatibility | **done** | — |
| 3 | all block/item registries, inventories/containers/crafting, furnaces, XP, death/respawn, combat/armor, hunger, effects, enchant table; **Tier A green** | **done** | `tier-a-gate` walks the Tier-A list in one session and passes. |
| 4 | redstone/fluids/pistons/TNT/projectiles, full combat, mobs + breeding + villagers, spawning, advancements/stats/scoreboards, structures & worldgen from vanilla JSON; **Tier B green, Tier C ≥ 90% measured** | **gate met, Tier-C scope open** | `tier-b-gate` passes with no named exception: the boss HUD, the wither's shield/skulls/armour, the dragon's crystals/perch/phase AI and a three-wave raid all exist and have their own wire tests; `tier-coverage` measures **100.0%** item- and category-weighted, so the ≥90% half is met with room. Open *inside* the phase's own scope is Tier-C depth — every structure family now has a piece builder, and the bastion, end city and nether fortress are pinned against the server's own rows but not applied because the engine generates the overworld only. Every applied family (shipwreck, swamp hut, igloo, buried treasure, desert pyramid, jungle temple, mineshaft, stronghold, ocean monument, woodland mansion, pillager outpost, **villages** — the five-member weighted start with its retry and `FeaturePoolElement` rows — **trail ruins** — the capped archaeology passes — and **ancient cities** — the 91-piece deep-dark graph anchored by `city_anchor` — pinned by **1320** `worldgen-structure` checks) builds its pieces, and their chests plus the monster rooms' carry loot from all 71 generated structure container tables. The carvers are applied and served, and every configured feature kind is applied too — the two fossils landed in `world/worldgen_fossil.cpp`. Named in `docs/PHASE4.md` row by row and in `convo/request_All_carvers_and_structures.json`. |
| 5 | this file | **code-complete; measurement remainder** | §4 below; the only open items are the quiet-box, 1000-mover and Linux measurements named in §6. |

The honest reading: **4's gate is green, its scope is not closed**, and the open
part (carvers, structure pieces, the remaining ~30 feature kinds) is Tier-C
depth with no gate of its own — it keeps moving one kind at a time
(`block_column` + `scattered_ore` landed this session). Phase 1's remainder
needs a human with a client and an account, so it cannot be closed from here.
Neither blocks Phase 5, which is why Phase 5 starts now.

---

## 2. What Phase 5 has to produce

From §11 and §8, as checkable statements:

1. **Region-based sim parallelized** (§6.2): the world partitioned into tick
   regions with ownership, cross-region effects exchanged through ordered
   messages — *because* one sim thread cannot hold 1000 players.
2. **1000-player soak tests**: a rig that drives that many clients and reports
   TPS/mspt/memory under it.
3. **Proxy forwarding**: modern + legacy BungeeCord/Velocity forwarding, so +MC
   slots into an existing network.
4. **Autosave/backups**: the save path is already atomic per chunk (Phase 2);
   this is the operational half — backup rotation, a restore drill, crash
   recovery.
5. **Ops tooling**: the things a host needs (status, graceful shutdown, metrics
   export, config validation).
6. **Perf targets met in CI**: §8's numbers, measured, with a regression gate.

§8's targets, quoted so this file and that section cannot drift apart: steady
**20.0 TPS** with no dropped ticks; **mspt never sustained above ~45 ms** at
200+ simulated players on an 8-core box; **startup < 5 s**; a loaded chunk well
under **100 KB**; no per-tick heap allocation on the sim path; stable RSS over a
24 h soak; **player packet → response within one tick (≤ 50 ms)** at 200+
players.

## 3. What was here before this slice

Nothing to build on, which is why slice 1 is what it is:

* **No `bench/` directory at all** — §6.4 promises "every perf-sensitive change
  ships with a before/after from `bench/`", and there was no bench.
* **No tick measurement**: the loop slept a flat 50 ms and never looked at what
  the tick work cost. TPS, mspt, busy fraction, RSS were all invisible.
* **No threads in the simulation**: `std::thread` appears only in the socket
  reactor (`net/tcp_server.cpp`) and one 50 ms chunk loop in `session.cpp`. The
  sim is one thread, which is the thing §6.2 exists to change.
* **No proxy forwarding** anywhere in `src/` (the login-plugin-request channel
  exists, which is a prerequisite, not the feature).
* Saving is genuinely done: per-chunk dirty tracking, atomic region writes,
  autosave and shutdown flush (Phase 2), plus `mobs.dat` and
  `advancements.dat` on the same cadence. The *operational* half of it —
  snapshots, rotation, and a restore that has actually been run — was missing at
  this point; it landed as item 8's first slice (§4, "Backups").
* **No CI perf gate** of any kind.

## 4. Slice 1 (landed): the server measures itself, and the clock is right

Five pieces, all in the tree (the first three are slice 1's core; the driver and
the stationary split came from re-measuring it):

* **`src/core/metrics.{h,cpp}`** — the tick accounting: ticks/second over the
  window, work per tick (average and peak), busy percent, `resync` count, and
  the process's RSS (mach on macOS, `/proc` on Linux). `main.cpp` owns the
  window and reports it — `--metrics-interval <s>` (0 = off, the default) or
  `PLUSMC_METRICS_SECS`. The line goes to stderr like every other log line, and
  its `key=value` pairs are the interface the harness parses:
  `metrics: tps=20.00 work_avg_ms=0.421 work_peak_ms=1.104 busy_pct=0.8 tick_pct=0.8 resync=0 players=2 rss_bytes=33013760 uptime_s=15 ticks=301`
* **The loop is a fixed-timestep scheduler with a deadline**
  (`src/main.cpp`). It used to `sleep_for(50 ms)` *after* doing the work, so the
  real period was `50 ms + work` and the rate was
  `20 × 50 / (50 + work_ms)` — the work was paid for out of the tick rate even
  when there was headroom. It now sleeps *until* an absolute deadline, so the
  period is exactly 50 ms while the work fits inside it. Catch-up is still the
  measured wall clock (a late loop runs the ticks it missed, as before), bounded
  at five ticks: past that the backlog is dropped and counted as a `resync`
  rather than carried forever. That bound is a choice, stated here so it is
  reviewable: it trades world-clock slip for not turning a slow machine into a
  death spiral.
* **`bench/soak.py`** — the load harness: starts the real binary with
  `--metrics-interval 1`, connects N real protocol clients (the same offline
  join → configuration → play flow the wire tests use), holds them streaming
  movement at 20 Hz with keep-alives answered, and reports startup, join time,
  and the idle/loaded windows separately. `--generated <seed>`, `--world <dir>`,
  `--mobs`, `--view-distance`, `--stationary`, `--engine`, `--json`. A run
  stopped with Ctrl-C writes the window it measured up to the signal
  (`"interrupted": true`, `"interrupted_after_s"`) instead of losing the record;
  the process exits 130 after writing the record and the server log.
* **`bench/botnet.py`** — the cheap bot driver (slice 1's second half, and the
  reason the baseline below was re-measured): one thread, one `selectors` loop,
  N non-blocking sockets, instead of one Python thread per bot. The threaded
  engine is still there as `--engine threads` for comparison, and the comparison
  is itself a measurement: at 60 bots, the same 8 s window and the same settle,
  the threaded engine reports **11.99 ms** of work per tick against the loop
  engine's **8.33 ms** (busy 24.0% against 16.1%), the difference being the
  harness queueing on the sim's four cores.
* **`--stationary`** — bots that join and then stay silent except for one look
  packet every 10 s: the socket backstop is derived from the keep-alive and is
  30 s at the shipped 10 s + 15 s cadence, so a client that goes quiet for half a
  minute is correctly disconnected (raising `PLUSMC_KEEPALIVE_MS` raises the
  backstop with it, but the harness keeps the default). It is what separates "the
  cost of N players" from "the cost of N players' movement being relayed", and
  the split is the most useful thing this file now knows.

### The first baseline was wrong, and how

The first pass measured with the threaded engine, a 6 s window and no settle
after the join, and reported 60 bots at 12.87 ms of work per tick with 72.9% of a
core busy — read as "one sim thread saturates around 80 players". The cheap
driver and the `--stationary` split show that reading was wrong on three counts:
90% of that number was the harness competing with the sim, an 8 s window after a
60-client join is a transient rather than steady state, and most of what remains
is movement relay, not entity simulation. The corrected numbers are the table
below; the wrong ones are kept in `bench/baseline/` under filenames that say
`threads` so the correction is auditable rather than erased.

### The before/after that motivated the loop change

Same harness, same machine, 20 bots, 6 s, void world — only the sleep call
differs (`sleep_for(50 ms)` vs `sleep_until(deadline)`):

| Shape | idle TPS | loaded TPS (min..max, avg) | loaded work avg |
| --- | --- | --- | --- |
| flat `sleep_for(50 ms)` (before) | **19.70** | 19.68 .. 20.51 (19.96) | 1.57 ms |
| deadline `sleep_until` (after) | **19.97** | 19.93 .. 20.11 (20.00) | 1.37 ms |

Two things to read there. The idle rate moves from 19.70 to 19.97 — the old
shape loses a tick every ~3 s while doing nothing at all. And the *spread* is the
better half of the fix: the old loop's drift accumulates and is repaid in
catch-up bursts (20.51 TPS windows), while the new one holds 19.93–20.11. That
burstiness is what a player feels as rubber-banding, and it is why "steady
20.0 TPS" is a target rather than a formality.

### Measured baseline (this machine)

Intel i5-4570 (4 cores, 3.2 GHz), 24 GB RAM, macOS 11.7.11, Release build,
`build/src/plusmc`, natural spawning off (two runs must compare), view distance
8, void world unless noted, 3 s of settle after the join before the measured
window opens, and the **cheap driver** (`--engine loop`, `bench/botnet.py`):
before it existed the numbers below were measured with one Python thread per
bot, which put the harness on the same 4 cores as the sim. The raw records are
checked in under `bench/baseline/` (one JSON per row, harness, argv and engine
included), so every number here can be re-derived instead of trusted.

**Steady state: what the tick actually costs.** `--stationary` keeps the bots in
one place, which splits the two things a soak otherwise adds together — the cost
of *having* N players versus the cost of N players' movement being relayed:

| Run (loop engine) | ticks/s (avg, min..max) | work ms avg | peak ms | busy avg (max) % of a core | RSS |
| --- | --- | --- | --- | --- | --- |
| idle, no bots | 19.96 | 0.03–0.09 | 0.3–0.6 | 0.1–0.2 | 5 MB |
| 60 stationary, 8 s | 20.13 (19.08 .. 20.97) | 1.20 | 18.3 | 2.4 (4.1) | 154 MB |
| 100 stationary, 8 s | 20.00 (19.11 .. 20.96) | 1.72 | 2.8 | 3.4 (3.6) | 182 MB |
| 60 stationary, 45 s | 20.03 (19.81 .. 21.65) | 1.46 | 71.0 | 3.0 (20.8) | 170 MB |
| 20 moving, 8 s | 20.03 (19.95 .. 20.26) | 0.66 | 2.1 | 1.3 (1.5) | 160 MB |
| 40 moving, 8 s | 20.04 (19.93 .. 20.21) | 2.54 | 108.4 | 5.1 (19.3) | 168 MB |
| 60 moving, 8 s | 20.07 (17.31 .. 23.41) | 8.33 | 154.3 | 16.1 (39.1) | 173 MB |
| **60 moving, 45 s** | **20.01 (19.41 .. 20.53)** | **3.33** | **25.2** | **6.7 (11.9)** | **172 MB (flat)** |
| 100 moving, 8 s | 20.11 (19.07 .. 20.92) | 13.38 | 174.9 | 26.9 (37.8) | 191 MB |

**Re-cut 2 Nov on this tree.** The same 100 stationary cell (`--bots 100
--stationary --seconds 8 --view-distance 8`, void, one driver process) now reads
**1.496 ms of work per tick** (peak 29.4 ms, 3.0% of a core, 20.27 TPS over 8
windows, 0 resyncs, 173.6 MB RSS peak) and joins in 3.09 s. The 12 Oct row's
1.72 ms is the same cell before the tracking gate, the chunk-body cache and the
region scheduler; whether the 0.22 ms is the tree or the box is not separable
here, because the box was *not* quiet — load 68.43 with a worldgen suite sharing
it, 34.4% idle — so read the direction, not the decimal. Record:
`bench/baseline/2026-11-02-i5-4570-100bots-loop-stationary-void-8s.json`.

**What this says, and what it does not.** "Moving" here means the bot keeps
sending its three movement packets a tick; it is not walking across the world,
so this is the *relay* cost — the server fanning each player's movement out to
the others — not chunk streaming. Read that way the phase's headline gets its
evidence, but a different one than the first baseline claimed:

* **Entity simulation is cheap.** 100 connected, silent clients cost **1.72 ms**
  of a tick — 3.4% of one core, about 0.017 ms per player. There is no
  plausible reading of these numbers in which *having* 200 players is the
  problem.
* **Movement relay is the problem.** The same machine with 60 moving clients
  costs **3.33 ms** over a 45 s window and 100 costs 13.38 ms over 8 s — 2x to 8x
  the stationary cost, and the gap is the fan-out of each player's packets to
  the others (60 clients in one cluster means 59 recipients per move). This is
  exactly what §6.2's region ownership plus interest management exists to fix,
  and it is now a number rather than an intuition.
* **Short windows overstate.** 60 moving bots cost 8.33 ms over an 8 s window and
  3.33 ms over a 45 s one: the join leaves the server streaming and broadcasting
  for a while, and a 3 s settle is not enough to hide it. Quote the long window
  as steady state; the short ones are labelled as such here. (The same run
  *without* the settle, kept as `…-60bots-loop-void-8s-no-settle.json`, reads
  8.14 ms with a 146.8 ms peak and a 56.1% busy maximum — the join transient, on
  its own, is the difference between those two records.)
* **RSS is flat in time, and it is per *distinct chunk*, not per player.** Over
  the 45 s run: 187.1 MB at second 9 and 186.9 MB at second 50, i.e. no creep.
  The attribution this bullet used to carry ("~1.9 MB per connected player")
  counted clients without counting the world they were handed; with the chunk set
  counted off the wire the same records put the cost on the view — **460 KB per
  distinct chunk** and ~1 MB per player. §8's "well under 100 KB" is precisely
  the measurement that misses, and §4's "Per-view memory" is the measurement
  (including the correction to the ~120 KB per chunk this file used to quote).
* **Startup is inside the target** (0.02–0.25 s against <5 s), and **mspt is far
  inside it** (worst steady state above: 3.33 ms against ~45 ms).

One finding is still unexplained, and one that used to be here has since been
measured — the correction moves numbers other sentences lean on, so both are
recorded rather than smoothed over:

* **The void/generated anomaly pointed the other way.** The observation this
  bullet used to carry (162 MB void vs 48 MB generated, same 20 bots and view
  distance) compared an 8 s void run that had its whole view with an 8 s
  generated run that did not; measured against a *counted* denominator, matched
  cells put the generated world ~1.2–1.4x higher per distinct chunk (~590–670 KB
  against ~480–495 KB). And the ≈2.0 GB/≈17k-chunk sentence that used to sit here
  divided a run that never finished streaming by the view set it was aiming at —
  the per-chunk figure is ~460 KB, not ~120 KB. §4's "Per-view memory" is the
  ladder, the matched pair and the correction.
* **The 60-moving/8 s peak of 154 ms** (and 108 ms at 40) is not attributed: it
  is a handful of very heavy ticks in the minutes after a 60-client join. The
  45 s window's 25 ms peak is the honest steady-state figure; what causes the
  transient belongs to whoever profiles the join path.

### Suite state after the loop change

The change touches the wall-clock rate every wire test runs against, so the
suite was re-run on the frozen build. Full `ctest -j4` (100 tests): two runs,
99/100 each, with a *different* red each time — `effects` (deterministic, 3/3
repeats: the new armour durability model writes a `minecraft:damage` component
onto a worn chestplate, and that test's item decoder was written when nothing in
this engine could damage a stack; fixed on the test side, `pytest`-free, and
recorded in `convo/request_All_effects_test_damage_component_break.json`) and
`breeding-wire` (a documented load flake: it passes alone in 73.3 s on the same
binary, and README already lists that class). Reverting the loop to the old flat
sleep reproduces the `effects` failure, and the `breeding-wire` flake appeared on
the identical binary that had just passed it — neither is this slice's. The
timing-sensitive subset (`worldgen`, `worldgen-feature`, `worldgen-wire`,
`tier-coverage`, `join-churn`, `furnace`, `weather-wire`, `cooking`) is 8/8.

### Slice 2 (landed): packet → response latency (ordered item 6)

§8's last unmeasured target is "player packet → response within one tick
(≤ 50 ms)". Everything else in this file measures the *tick*; this measures one
packet's round trip, and the engine already had the instrument: a client's
`ServerboundPingRequest` is answered synchronously by `handle_ping_request`
(0x26 → 0x3E, echoing an int32), so sending it and reading the echo back is a
real round trip through the kernel, the session's own connection thread and the
bot driver's `select` loop.

`bench/soak.py --probe-period S` makes every bot probe every S seconds and
reports the loaded window's p50/p90/p99/max plus the share inside 50 ms. The flag
defaults to 0 (off) so no recorded run changes shape; when it is on, the join
transient is drained before the window opens and in-flight probes get 0.25 s
after it. The probe itself lives in `bench/botnet.py` (`Fleet(probe_period=…)`,
`drain_rtts()`).

| Run (loop engine, 1 probe/s/bot) | p50 | p90 | p99 | max | ≤ 50 ms | tick work avg | players |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 bot, 5 s — the harness's floor | 0.3 ms | 1.8 ms | 6.7 ms | 6.7 ms | 100% | 0.20 ms | 1 |
| 20 moving, 8 s | 2.2 ms | 6.3 ms | 7.1 ms | 35.1 ms | 100% | 0.64 ms | 20 |
| 60 stationary, 45 s | **16.2 ms** | 22.2 ms | 27.0 ms | 29.0 ms | **100%** | 1.35 ms | 60 |
| 60 moving, 45 s | **54.6 ms** | 203.5 ms | 458.1 ms | 601.6 ms | **45.5%** | 2.73 ms | 60 |

Both 45 s records were taken with the sibling sessions' `ctest` suites running on
the same box (`load_avg_1m` ≈ 11–14; the harness prints "the box was busy: this
record is not comparable with a quiet one"). The mover numbers are therefore an
*upper* bound and a quiet-box re-run is the honest next step — but this is not a
small effect being read through noise:

* **Standing connections are fine.** 60 clients that never move answer in 16 ms
  p50 with 100% inside one tick while the sim is 2.7% busy — so a reply is not
  waiting for the tick. One bot answers in 0.3 ms p50, which is this driver's own
  resolution: anything near that is the harness, not the server.
* **Moving players are not.** The same 60 clients, moving, answer in 54.6 ms p50
  and only 45.5% inside the target, with the sim still 5.5% busy. That gap is the
  movement *relay* — the fan-out slice 1 already identified as the dominant tick
  cost (3.33 ms/tick for 60 clustered movers against 1.46 ms for the same 60
  standing still). Slice 2 puts a delay on it: a packet sent by a player in a
  60-player cluster is queued behind 59 other players' broadcasts, and the p99 is
  nearly half a second.
* **This is the argument for item 3.** Interest management is not only about
  work per tick; a clustered mover population also costs responsiveness, and §8's
  latency target at 200+ players is unreachable while every mover writes to every
  other player.

The `--probe-period` comparability pair is the other half of the evidence: at 20
bots and 8 s the same run reads 0.664 ms of tick work without probes and 0.639 ms
with (the recorded no-probe row is 0.66 ms) — a 1 s probe per bot costs ~5% more
packets and does not move the tick numbers.

### The per-tier round trip: direct, BungeeCord, Velocity (28 Oct)

**What item 6 had left.** Slice 2's table is one TCP tier: bots straight into
the server. Item 7 put a live proxy in the tree (`tests/proxy_live.py`, the one
`proxy-forward` runs the server behind), and the remaining ask was the same
probe with that hop in it. `bench/soak.py` now takes
`--proxy bungeecord|velocity`: the server is started with the matching flag
(`--bungeecord`, or `--velocity-forwarding --velocity-secret`), the proxy is
started in front of the listening port, every bot's handshake and play traffic
crosses it, and the record's `proxy` block names the mode and both ports. The
proxy's `--uuid-seed` gives each connection its own forwarded UUID, so twenty
bots behind one proxy stay twenty players rather than twenty attempts to log in
as one.

**The measurement.** 20 moving bots, the void world, view distance 4, 20 s,
1 probe/s/bot, three runs per tier, the order rotated each rep (direct →
BungeeCord → Velocity, then BungeeCord → Velocity → direct, then Velocity →
direct → BungeeCord) so an order effect would have to survive a rotation. All
nine records are busy (CPU 26.8-49.4% idle, load 5.17-13.44); no absolute number
is a quiet-box one, but the arms were taken minutes apart on the same box, and
every run joined 20/20 with no failures.

<!-- check:numbers
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-direct-latency-20s-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-direct-latency-20s-r2.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-direct-latency-20s-r3.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-bungeecord-latency-20s-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-bungeecord-latency-20s-r2.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-bungeecord-latency-20s-r3.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-velocity-latency-20s-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-velocity-latency-20s-r2.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-cluster-vd4-velocity-latency-20s-r3.json
-->

| run | p50 | p90 | p99 | max | within 50 ms | probes | tick work |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| direct r1 | 1.23 ms | 4.07 ms | 8.66 ms | 10.19 ms | 100.0% | 400 | 0.36 ms |
| direct r2 | 0.83 ms | 4.22 ms | 6.62 ms | 7.86 ms | 100.0% | 400 | 0.48 ms |
| direct r3 | 0.95 ms | 5.57 ms | 10.00 ms | 13.78 ms | 100.0% | 400 | 0.50 ms |
| bungeecord r1 | 1.61 ms | 6.45 ms | 13.91 ms | 22.31 ms | 100.0% | 400 | 0.37 ms |
| bungeecord r2 | 1.60 ms | 7.52 ms | 14.38 ms | 15.26 ms | 100.0% | 400 | 0.54 ms |
| bungeecord r3 | 1.86 ms | 15.37 ms | 31.72 ms | 37.42 ms | 100.0% | 400 | 0.86 ms |
| velocity r1 | 1.75 ms | 9.88 ms | 15.20 ms | 17.42 ms | 100.0% | 400 | 0.53 ms |
| velocity r2 | 3.16 ms | 11.83 ms | 15.66 ms | 18.07 ms | 100.0% | 417 | 0.55 ms |
| velocity r3 | 1.71 ms | 11.76 ms | 17.27 ms | 22.76 ms | 100.0% | 403 | 0.43 ms |

**What the hop costs.** Median p50 is 0.95 ms direct against **1.62** through
the legacy proxy and **1.76** through Velocity; p90 4.22 → 7.52 → 11.76 ms; p99
8.66 → 14.38 → 15.66 ms. The second TCP hop roughly doubles the median and adds
5.7-7.0 ms at p99, which is the shape of a relay: one extra hop of scheduling on
every round trip, a second socket and its relay in the tail, and the
forwarding protocol's own handshake only at join. The two protocols are within
each other's spread — the legacy arm's worst run (31.72 ms p99, 37.42 ms max at
26.8% idle) sits outside Velocity's range in that direction, and Velocity's p50
range (1.71-3.16) overlaps the legacy arm's (1.60-1.86). Every probe in every
arm was inside the 50 ms target, and TPS is 20.006-20.024 with 0.36-0.86 ms of
tick work on all nine: the hop is a latency cost, not a server cost.

**Box and limits.** The proxy is the minimal Python one, running in the soak's
own process, so the deltas are *that* proxy's relay cost sharing a box with the
sim; a production Java proxy has its own. 20 movers is not the 200+ population
item 6's target is stated at, and every run was busy. Read the table as the tier
comparison it is, not as a proxy benchmark. These records predate the selector
relay (the subsection below re-measures the hop after it): at 20 connections the
relay has little to save, and a re-take in a busier window was not clean enough
to replace them.

### At 200 movers: the hop's price on a spread population (28 Oct)

**The cluster cannot carry the question.** 200 clustered movers with *no proxy
at all* read p50 470.8 ms and p99 1,477.6 ms, with 1.0% of probes inside the
50 ms target
(`bench/baseline/2026-10-28-i5-4570-200bots-loop-void-cluster-vd2-direct-latency-10s-r1.json`):
at that population every mover is inside every other mover's 48-block range, so
the fan-out is 200 viewers per movement packet and the queue is already seconds
deep before any hop is added. A proxy arm in that layout would measure the queue,
not the hop. The tier table therefore uses the spread layout — every mover 256
blocks from every other, so no movement packet has a viewer — where the server is
quiet enough for the hop to show.

**The measurement.** 200 bots, void, view distance 2, spread 256, 10 s loaded
window, 1 probe/s/bot, two bot processes (the Python driver, not the server, is
what 200 spread clients would otherwise cap), three runs per tier with the order
rotated each rep. Every run is busy (CPU 18.5-52.7% idle, load 8.38-20.01), so
only the tier comparison is read. All nine joined 200/200 with no failures; every
run exited 0.

<!-- check:numbers
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-direct-selectors-latency-10s-r1.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-direct-selectors-latency-10s-r2.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-direct-selectors-latency-10s-r3.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-bungeecord-selectors-latency-10s-r1.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-bungeecord-selectors-latency-10s-r2.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-bungeecord-selectors-latency-10s-r3.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-velocity-selectors-latency-10s-r1.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-velocity-selectors-latency-10s-r2.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-velocity-selectors-latency-10s-r3.json
-->

| run | p50 | p90 | p99 | max | within 50 ms | probes | tick work |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| direct r1 | 5.01 ms | 16.63 ms | 30.57 ms | 30.97 ms | 100.0% | 1900 | 9.15 ms |
| direct r2 | 4.43 ms | 6.65 ms | 11.27 ms | 11.95 ms | 100.0% | 2000 | 7.70 ms |
| direct r3 | 5.43 ms | 14.34 ms | 16.27 ms | 16.98 ms | 100.0% | 1900 | 9.27 ms |
| bungeecord r1 | 10.08 ms | 23.90 ms | 40.69 ms | 41.38 ms | 100.0% | 2000 | 8.56 ms |
| bungeecord r2 | 8.15 ms | 18.83 ms | 83.05 ms | 83.99 ms | 95.7% | 2000 | 7.91 ms |
| bungeecord r3 | 6.92 ms | 15.34 ms | 39.80 ms | 40.26 ms | 100.0% | 2000 | 8.25 ms |
| velocity r1 | 10.86 ms | 23.17 ms | 65.11 ms | 65.83 ms | 95.0% | 2000 | 9.11 ms |
| velocity r2 | 8.16 ms | 15.46 ms | 26.97 ms | 27.44 ms | 100.0% | 2000 | 7.41 ms |
| velocity r3 | 7.72 ms | 16.48 ms | 39.16 ms | 46.33 ms | 100.0% | 2000 | 8.55 ms |

**The hop's median roughly halves once its relay is not threads.** Median p50 is 5.01 ms
direct, **8.15** through BungeeCord and **8.16** through Velocity; p90 14.34 →
18.83 → 16.48 ms; p99 16.27 → 40.69 → 39.16 ms. That is +3.1 ms at the median,
versus the +6.5 ms this same layout measured with the earlier proxy, whose relay
was two blocking threads per connection — 400 of them at this population. That
matrix read 6.20 ms direct, 12.75 legacy and 12.87 Velocity at p50 (its nine
records are these filenames without `-selectors`; e.g.
[direct](bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-direct-latency-10s-r1.json),
[legacy](bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-bungeecord-latency-10s-r1.json),
[Velocity](bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-velocity-latency-10s-r1.json)).
The per-rep paired deltas narrow it: median 3.72 ms legacy and 3.73 ms Velocity,
against 6.55 and 5.51 before. The direct arm itself moved 6.20 → 5.01 with no
code change, so part of the absolute drop is a quieter box, and contention can
hit an extra hop harder than a direct one: this is a before/after on a shared box,
not a controlled A/B. What it supports is the direction and the size — the relay's
median cost fell from ~6.5 to ~3.7 ms — not a decimal.

**The tail did not follow the median.** p99 is 40.69 ms legacy and 39.16 ms
Velocity — essentially the legacy arm's 41.72 and better than Velocity's 53.68
before, but still ~40 ms against direct's 16.27. Halving the median by removing
400 threads left the tail where it was, so thread count was not what made it;
the diagnostic below locates what did: the relay serves each tick's ready set
one connection at a time, and the last probe in a 200-connection burst waits for
the rest of the set. What did improve is how much of
each distribution is inside the target: all six proxy runs keep at least 95.0%
of probes under 50 ms (two at 95.0-95.7%), where three of six fell to 90.5-95.1%
with the thread relay. TPS is 20.019-20.146 with 7.41-9.27 ms of tick work, so
none of it is the server. The two protocols remain within each other's spread
at p50 (8.15 against 8.16).

**What changed in the proxy.** `tests/proxy_live.py` now runs one `selectors`
loop for every session instead of two blocking relay threads per connection. The
handshake — and, for Velocity, the login plugin exchange — still runs on a
short-lived per-connection thread, because it is a stateful conversation with two
endpoints; once login is past, both sockets go non-blocking to the loop with a
per-peer outbox and write interest, so a socket that backs up does not stall the
others. 200 clients are 400 registered sockets on one loop rather than 400
threads, and the `proxy-forward` ctest pins the loop independently of the server:
three concurrent echo sessions both ways, a fourth connecting and closing at once,
then the two forwarding protocols as before.

**Box and limits.** The proxy is the minimal Python one, running in the soak's
own process, so the deltas are *that* proxy's relay cost sharing a box with the
sim; a production Java proxy has its own. All nine runs are busy, so read the
paired deltas and the direction rather than the absolute milliseconds. Spread 200
is the layout that makes the hop measurable; the clustered 200 case above is
measured too, and it says the queue there is the fan-out's.

### Where the hop's 200-mover tail comes from (28 Oct, diagnostic)

**What was traced.** A one-off instrumented copy of the proxy (not committed, not
a baseline record) recorded, per `select` return, the ready-set size and each
event's dispatch gap, and per `recv`/`send` its service time; the numbers below
are filtered to the 10 s loaded window of a 200-bot spread run. Two moving traces
were taken, one at 37.2% idle and one at 22.5%, plus a stationary control on the
same box.

**The relay wakes with a tick, not a packet.** In the 37.2%-idle window the
ready-set was p50 26 sockets, p90 99, p99 200, max 300: every bot's 20 Hz
movement flush (three packets) lands in the same few milliseconds, and the
server's tick sends its clientbound work in the same burst. The loop serves that set one event at a time.
Handling one event costs 0.044 ms at p50 and 0.109 at p90, so a 200-event set is
~20 ms of serial work, and the last probe in it waits for the other 199 to be
relayed first. In that trace the batch's own service was p99 20.36 ms and the
dispatch gap p99 16.90 ms, against a probe p99 of 27.02 ms; in the 22.5%-idle
trace the dispatch p99 was 27.90 ms and the probe p99 91.35 ms. Per-event work is
not the problem — `recv` is p99 0.499 ms and `send` p99 0.301 ms in the clean
trace — the queue is.

**Threads did not remove it because the GIL was the same queue.** The old relay
woke one thread per direction on the same burst, and Python could still run only
one of them at a time. The selector loop runs the same set one at a time on one
thread. The batch is the population's tick alignment; that is why the thread
relay's p99 and the selector relay's sat at the same ~40 ms.

**Not Nagle.** An echo hop (200 sessions, a 64 KiB frame every 2 s per session,
1 Hz probe) with and without `TCP_NODELAY` on the relay's sockets read p99 22.6 ms
without and 32.9 ms with — inside that bench's run-to-run spread and in the wrong
direction, while per-message service stayed in the tens of microseconds. Delayed
ACK is not what the tail is.

**The probe path has a tail of its own.** With the same 200 bots stationary — no
movement burst, so the relay's dispatch p99 fell to 3.15 ms and its batch p50 to 1
— the probe still read p50 28.35 ms and p99 89.66 through the proxy, and p50
24.83 / p99 44.47 direct. That is the probe's own path: the server and the bot
workers appear to add most of a tick's quantization whether or not a hop exists. What the
hop adds when the population moves is the serialization above, which is
consistent with the ~+24 ms the table's p99 shows over direct.

**Reading the table.** The proxy arm's p99 at 200 is the harness relay's serial
work on the tick burst, on top of the probe path's own tail — not a server cost,
and not a property a production Java proxy would necessarily share. The arm's p50
and p90 are the hop's numbers; measuring its p99 below ~40 ms at this population
needs the ready set split, either over several relay loops or by a real proxy.
The harness now has the first: `tests/proxy_live.py` spreads handed-off sessions
over `--relay-loops N` selector loops, each with its own selector, wake socket
and session table; `bench/soak.py --proxy ... --relay-loops N` passes it through
and names the count in the record's `proxy` block, and ctest `proxy-forward`
relays the same echo traffic through one loop and through three. What the split
buys is **not** assumed — CPython's GIL still runs one loop at a time, so this
bounds each loop's ready-set queue instead of adding CPU.The 200-mover p99 re-take with it is still owed, and still wants a quiet box.

### The relay split, measured (28 Oct): what four loops buy at 200 movers

The re-take the diagnostic asked for, on the arm it named: the same 200 spread
movers (256 blocks apart, vd2, void, 10 s, one probe a second), two driver
processes, one run per arm — `direct` as the control, then each proxy at
`--relay-loops 1` and at `--relay-loops 4`. It is not a quiet box either: the
records read load 3.1-4.9 and 72-83% CPU idle, and every one is stamped busy.

<!-- check:numbers
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-direct-mp2-latency-10s.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-bungeecord-loops1-latency-10s.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-bungeecord-loops4-latency-10s.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-velocity-loops1-latency-10s.json
bench/baseline/2026-10-28-i5-4570-200bots-loop-void-spread256-vd2-velocity-loops4-latency-10s.json
-->

| arm | p50 | p90 | p99 | max | within 50 ms | probes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| direct | 3.23 ms | 12.70 ms | 18.88 ms | 19.65 ms | 100.0% | 1994 |
| BungeeCord, 1 loop | 4.66 ms | 13.83 ms | 21.27 ms | 21.65 ms | 100.0% | 1963 |
| BungeeCord, 4 loops | 4.71 ms | 12.97 ms | 20.01 ms | 36.98 ms | 100.0% | 1932 |
| Velocity, 1 loop | 4.87 ms | 16.67 ms | 25.04 ms | 26.93 ms | 100.0% | 2000 |
| Velocity, 4 loops | 6.22 ms | 9.18 ms | 13.88 ms | 14.30 ms | 100.0% | 1992 |

**The 40 ms tail did not follow the loop count, and most of it was the box.**
At this load the *one-loop* arms read p99 21.27 ms (legacy) and 25.04 ms
(Velocity), against the 40.69/39.16 the selectors matrix measured at load
8-20; the same relay, the same population, less ambient. Splitting the ready
set over four loops halved Velocity's tail — p99 25.04 -> 13.88 ms, p90
16.67 -> 9.18 ms — but *raised* its median (4.87 -> 6.22 ms) and left legacy
where it was (21.27 -> 20.01 ms p99, 4.66 -> 4.71 ms p50). Every one of the
1,992-2,000 probes in every arm landed inside 50 ms, so the target is met
regardless; what the split changes is the shape of the top decile. One run per
arm, and the legacy pair's own tick work differing 6.626 -> 10.436 ms between
the two runs, say this is not a controlled A/B: the honest reading is that the ready-set
split is a *possible* tail bound, not a measured one, and the earlier
attribution of the 40 ms p99 to the serial ready set is weakened by a one-loop
arm reading half that on a quieter box.

### Interest management (landed): a mover only reaches the viewers that can see it (item 3, the cheaper half)

§4's latency evidence above ends with the argument for this slice: at 60 clustered
movers the sim was only 5.5% busy while a reply took 54.6 ms p50 to come back, so
the cost of a mover was not the tick work but the *fan-out* — every mover wrote to
every other player. Vanilla does not do that. `ChunkMap.TrackedEntity` tracks an
entity for exactly the clients inside its tracking range (48 blocks for players,
measured between feet positions), sends Remove Entities when a client leaves that
range, and the pairing burst (Spawn Entity + synched data + equipment) when it
enters. The slice is that, and nothing more:

* **`Player::viewers`** — the set of sessions currently tracking this player,
  touched only under `g_players_mutex`, the lock the registry entries already live
  under and which is what makes a broadcast safe (a session erases itself from it
  before its transport dies). A `Player` is located by its `io` under that same
  lock, so no surfacing `Player*` is stored anywhere.
* **`within_tracking_range()`** — squared feet distance against
  `Settings::player_tracking_range` (48, vanilla's value, so the shipped server
  behaves as before this slice).
* **`relay_stance`** runs the transition on the mover's own movement packet,
  which is the only moment a pair's visibility can change: a pair becoming visible
  is announced in *both* directions with the pairing burst, a pair leaving either
  side's range drops the relationship and sends Remove Entities (0x4d), and the
  movement itself is relayed to `me->viewers` only.
* **The first payload of a relationship is absolute.** A fresh viewer's position
  base is the Spawn Entity it just read, while a delta is relative to the relay's
  own base, and the two cannot be mixed on a fresh viewer: the first update after a
  relationship starts is an entity teleport (0x23), and deltas resume behind it.
* **`PLUSMC_PLAYER_TRACKING_RANGE`** (1–32768, default 48) is the same-binary A/B:
  a range wider than the world is the pre-slice fan-out arm, on the same box and
  the same binary, which is what makes the table below a comparison rather than two
  builds. **`tests/join_test.py`** is the wire test (relay inside the range with the
  absolute first payload, Remove Entities at 5000 blocks, no entity packet while
  away, a fresh Spawn Entity + synched data on return, relay resuming), and
  **`bench/botnet.py`/`bench/soak.py`** gained the clientbound traffic counter
  (packets and bytes per bot per second over the loaded window): the fan-out is
  only observable as inbound traffic, and nothing in the harness measured it
  before this slice.

60 movers, `--spread 256` (a 256-block grid, so most pairs sit far outside one
another's 48 blocks), `--view-distance 2`, `--probe-period 1`, 10 s, same binary,
alternating arms, both reps (`bench/baseline/2026-10-13-i5-4570-60bots-loop-void-spread256-vd2-gate*`):

<!-- check:numbers
bench/baseline/2026-10-13-i5-4570-60bots-loop-void-spread256-vd2-gateoff-latency-10s-r1.json
bench/baseline/2026-10-13-i5-4570-60bots-loop-void-spread256-vd2-gateoff-latency-10s-r2.json
bench/baseline/2026-10-13-i5-4570-60bots-loop-void-spread256-vd2-gateon-latency-10s-r1.json
bench/baseline/2026-10-13-i5-4570-60bots-loop-void-spread256-vd2-gateon-latency-10s-r2.json
-->

| arm | clientbound pkt/bot/s | received | p50 | p99 | inside 50 ms | tick work avg | tick busy |
| --- | --- | --- | --- | --- | --- | --- | --- |
| gate off (range 32768) r1 | 3226.0 | 1,986,768 pkts / 20.5 MB | 30.6 ms | 2516 ms | 83.8% | 2.97 ms | 5.9% |
| gate off r2 | 2836.4 | 1,806,792 pkts / 18.7 MB | 39.7 ms | 4513 ms | 58.8% | 3.85 ms | 7.7% |
| gate on (48, shipped) r1 | 2.0 | 1,261 pkts / 18.5 KB | 0.4 ms | 7.3 ms | 100% | 1.68 ms | 3.3% |
| gate on r2 | 2.2 | 1,364 pkts / 20.2 KB | 1.75 ms | 4.5 ms | 100% | 1.44 ms | 2.9% |

Read as two effects and one correction:

* **The fan-out is gone.** 1,986,768 clientbound packets become 1,261: a mover's
  movement no longer reaches a player who cannot see it. In a spread population a
  bot's 20 Hz of movement used to be answered with ~3200 packets/s of other
  players' state and is now answered with 2/s.
* **The responsiveness follows it.** p50 falls from 30.6/39.7 ms to 0.4/1.75 ms and
  p99 from 2516/4513 ms to 7.3/4.5 ms: the reply is no longer queued behind 59
  sockets' worth of broadcast, and because the probe round trip is measured per
  bot, the packets that used to sit in front of it are exactly what the counter
  above counts. Inside the 50 ms target: 58.8–83.8% before, 100% after — the first
  configuration measured in this phase that holds §8's target *while the
  population moves*.
* **The tick cost is the smaller half, which corrects item 3's own argument.**
  Work per tick is 2.97/3.85 ms against 1.68/1.44 ms, so the relay's share drops
  by ~1.3–2.4 ms/tick while the rest of the tick (chunk streaming, worldgen,
  keep-alives) is untouched. At view distance 2 the gate is worth far more in
  latency than in mspt — the reverse of what a fan-out-cost argument predicts.

**The control that is not one.** 60 movers *clustered* at spawn (all pairs within
~3.5 blocks) are all inside one another's 48 blocks, so vanilla fans out there too
and the gate is expected to buy nothing. Measured, it buys nothing usable: both
arms jam (2.7–8.5% inside the target at load 19.6–31.9, the driver reading 0.9–1.6 M
packets in 10 s) and the on/off difference at that load is noise (p50 177/141 ms on
against 106/173 ms off). The cluster is a caveat on the comparison — in a cluster
the *client driver* is the bottleneck — not evidence against the gate. The gate is
a spread-population property, and a clustered population needs the rest of item 3
(region parallelism) rather than a bigger tracking range.

`--view-distance 8` at 60 spread bots is recorded but not usable as a comparison:
both arms are chunk-bound (each bot needs 289 chunks), their counters never reach
the relay phase (17–20 pkt/bot/s), and the off arm's server died once in the
chunk-send path (SIGSEGV, recorded, on a box at load 30+ with four other sessions
building and soaking).

### The tracking boundary itself: hysteresis, and what hovering on the line cost (item 3, cheaper half)

The gate above re-evaluates a pair on the mover's own movement packet. That is
finer than vanilla, which re-evaluates when the tracked entity's chunk section
changes, and the difference is measurable: a player walking along the 48-block
line with ±0.5-block jitter crossed it on *every* packet. `bench/tracking_churn.py`
drives exactly that — two real clients, the hoverer alternating 47.5 and 48.5
blocks from an observer that never moves, one position packet every 50 ms — and
classifies the observer's clientbound stream by packet id, so the pairing traffic
is counted directly rather than inferred:

<!-- check:numbers
bench/baseline/2026-10-14-i5-4570-2bots-hover-void-tracking48-ampl0.5-hyst0-4s-r1.json
bench/baseline/2026-10-14-i5-4570-2bots-hover-void-tracking48-ampl0.5-hyst0-4s-r2.json
bench/baseline/2026-10-14-i5-4570-2bots-hover-void-tracking48-ampl0.5-hyst8-4s-r1.json
bench/baseline/2026-10-14-i5-4570-2bots-hover-void-tracking48-ampl0.5-hyst8-4s-r2.json
-->

| arm | movement packets | exits + re-entries | pairing packets | observer payload | relay packets |
| --- | --- | --- | --- | --- | --- |
| vanilla boundary (hysteresis 0) r1 | 80 | 80 (19.4/s) | 120 | 4855 B | 40 teleports |
| vanilla boundary r2 | 80 | 80 (19.3/s) | 120 | 4855 B | 40 teleports |
| shipped (hysteresis 8) r1 | 80 | 0 | 0 | 785 B | 79 rel moves |
| shipped r2 | 80 | 0 | 0 | 785 B | 79 rel moves |

Under the strict threshold those 80 movement packets — four seconds of a real
client's movement at 20 Hz — produced 40 Remove Entities, 40 Spawn Entity +
synched-data pairs and 40 teleports: a spawn/despawn every 50 ms, and ~6x the
payload traffic for the same movement (4,855 B against 785 B), because every
re-entry re-sends the entity and then an absolute position. With the shipped
margin (`PLUSMC_PLAYER_TRACKING_HYSTERESIS`, 8 blocks: enter at 48, drop at 56)
the count is zero and the relay is ordinary rel moves.

That is the whole justification for the shipped rule not being vanilla's exact
one, and it is measured rather than assumed: **the entry is still vanilla's 48
blocks**, only the drop line moves, and `PLUSMC_PLAYER_TRACKING_HYSTERESIS=0`
restores the strict line for an A/B — which is what the first two rows are. The drop
line follows a *custom* entry range rather than sitting at a fixed 56: the same
probe with `--range 8` keeps the pair to 16 blocks and reports 0 transitions on the
hover that produces 60 without the margin, which is the check an operator moving
the range relies on.
`tests/join_test.py` now also walks a player 70 blocks out and back twice and
counts the boundary events on the wire (one Remove Entities per exit, one Spawn
Entity + synched data per re-entry, and nothing about the entity relayed in
between), and it passes under both thresholds because its assertions are per
crossing rather than per second.

Both scenarios were also run against an ASan+UBSan build of this slice
(`-fsanitize=address,undefined`, `build-a5-asan`, 77 targets): the boundary walk
passes with no sanitizer report at all, and `tests/churn_test.py` — the join/leave
churn plus movement stress, which is the scenario that once found a use-after-free
on a torn-down transport — reports no memory error either. No sanitizer report is
not a clean bill of health (the crash this work started from reproduced only under
a saturated multi-session soak), but the two scenarios that hammer the viewer-set
bookkeeping hardest, the boundary walk and join/leave churn, are clean under
instrumentation.

One thing the ASan run did *not* complete, recorded so it is not mistaken for a
result: `churn_test.py` ends by holding clients through SIGTERM and waiting 20 s
for the drain, and the instrumented server exceeded that wait on this box (killed
at 20 s, no sanitizer report, the churn body having already run). That wait is a
budget rather than a hang: measured directly, the instrumented server holding two
clients exits cleanly in 3.5 s against the release build's 0.1 s, so this is
instrumented teardown cost at the churn test's population, not a stuck drain. The release
build failing the same assertion at the time was the pre-fix `tcp_server.cpp`
(§4, "The load harness found a real crash"); with that fix in the tree
`ctest -R join-churn` passes here in 18.8 s.

### The entity half of the same gate (landed): every entity reaches only the clients tracking it

Interest management above is the *player* half: `Player::viewers` gates the
player relay. Every other entity was still broadcast to every connection —
every `MobSync`, hurt, flag and death packet, every spawn, position sync, fuse,
stack update and bottle throw, rebuilt per recipient inside the player loop — so
a populated world paid O(players × entities) payloads a tick however far apart
they were.
`docs/MOB_VISIBILITY.md` is the whole account; this is the summary and the
numbers.

The mechanics are the same as the player gate, per entity: a viewer set guarded
by the registry lock (one map, `g_tracked_viewers`, shared by every kind),
a pairing burst when a relationship starts, Remove Entities when it ends, an
8-block drop margin over the entry range, `PLUSMC_ENTITY_VISIBILITY=0`
as the pre-slice arm in the same binary, and a shutdown line per kind
(`shutdown: mob tracking: …` and `item`, `orb`, `tnt`, `projectile`, `potion`,
`cloud` with the same `payloads built, client writes (… per payload), …
pairings, peak … viewers` shape) whose write-to-payload ratio no amount of box
load can move. Mobs are swept every tick; items and the four short-lived kinds
every five (an item is static; an arrow or a bottle is usually gone within a
second, and its population never justifies a per-tick players × entities check).
Mobs and item drafts first, then the rest of the relational fan-out: experience
orbs (with the orb half of TakeItemEntity), primed TNT (spawn, fuse and the
blast's despawn), arrows and the three thrown items, thrown potions and their
lingering clouds. Each supplies a pairing builder and its counters to the shared
announce/sweep body. `tests/mob_visibility_test.py`,
`tests/item_visibility_test.py` and `tests/entity_relay_visibility_test.py`
(ctest `mob-visibility`, `item-visibility`, `entity-relay-visibility`) drive the
contract on the wire in both arms, and their red check is
`PLUSMC_ENTITY_TRACKING_RANGE=1000`, which makes the gate inert and fails the
first far-viewer step (the walk-out remove for mobs and items, the far TNT
pairing for the later kinds). The item test's deterministic read, at two
players: about **1.2** client writes per payload gated against **1.9** in the
pre-slice arm (the test asserts both sides of that gap); the relay test reads
about 1.2 for orbs and TNT, 0.46 for an arrow that leaves its firer's own range
and 0.95 for a bottle gated, against 2.00 on every kind pre-slice. Those four
move slightly with the second player's time in range, so that test asserts the
bound (< 1.5) rather than a value.

Four bots on a 128-block grid, view distance 1, generated world seed 42, natural
spawning on, 25 s settle, 8 s window, one binary, alternating arms (on, off, off,
on; `bench/baseline/2026-10-18-i5-4570-4bots-loop-mobvis-spread128-*`):

<!-- check:numbers
bench/baseline/2026-10-18-i5-4570-4bots-loop-mobvis-spread128-on-1.json
bench/baseline/2026-10-18-i5-4570-4bots-loop-mobvis-spread128-off-1.json
bench/baseline/2026-10-18-i5-4570-4bots-loop-mobvis-spread128-off-2.json
bench/baseline/2026-10-18-i5-4570-4bots-loop-mobvis-spread128-on-2.json
-->

| arm | payloads | client writes | writes / payload | pairings | peak viewers | clientbound KiB/s/bot | loaded TPS |
| --- | --- | --- | --- | --- | --- | --- | --- |
| gate on, run 1 | 13,256 | 2,063 | 0.16 | 93 | 4 | 1.3 | 18.41 |
| gate off, run 1 | 11,892 | 42,888 | 3.61 | 0 | 0 | 28.1 | 16.57 |
| gate off, run 2 | 13,059 | 46,544 | 3.56 | 0 | 0 | 41.4 | 20.11 |
| gate on, run 2 | 9,031 | 1,978 | 0.22 | 122 | 4 | 1.5 | 20.08 |

The off arm's ratio is the population: four players, and every payload reaches
all of them. (These records are the mob kind; the bot driver breaks no blocks, so
a `--mobs` scene has no drops to measure and the item kind is quoted from its
wire test instead.) The on arm's is far *below* one because the spawner's own population
radius is 128 blocks while that record's tracking ended at 48, so most simulated
mobs were invisible to everyone — the shape a gate is for. (The measurement
predates the per-type ranges below; a pig's own 160 is now clamped to the
viewer's view distance.) Clientbound traffic follows it
(1.3–1.5 KiB/s/bot against 28–41), and the loaded TPS does not move: at this size
both arms are chunk-generation-bound on a box that was at load 16–69 with other
sessions building, which is why the table's timing columns are printed but not
claimed as a result. The two things this work does *not* have are the ones the
next quiet box owes: a 60/200-mover arm (a spread scene at that size could not
stream its chunks fast enough here to stay at 20 TPS) and a calibrated tick-time
comparison.

### Per-type tracking ranges (landed): each kind at the range vanilla gives it

Ordered item 3's last range-shaped remainder. Every kind used one 48-block
entry range; vanilla gives each entity type its own `clientTrackingRange` and
`ChunkMap` turns it into `clientTrackingRange * 16` blocks, clamped to the
viewer's view distance and measured horizontally (`TrackedEntity.updatePlayer`).
`src/world/entity_tracking_table.h` is that table, generated by
`tools/gen_entity_tracking_table.py` from the 26.2 server's own `EntityTypes`
registrations (158 types, 157 of them overriding the builder's default of 5
chunks); the generator checks the registry order against
`data/vanilla/26.2/entity_types.tsv`, which the mob tables already carry, so a
silent renumbering fails the generation instead of the wire. A pig is tracked at
160 blocks, an item or an experience orb at 96, an arrow at 64, primed TNT and
an area-effect cloud at 160.

The relay now reads the range per track (`entity_tracking_range(type_id)`) in
every announce, sweep and join burst; the range is horizontal, as vanilla's is,
and clamped to `--view-distance * 16`, which is why the existing wire tests —
all at view distance 3 — keep their 48-block expectations without a change. The
8-block hysteresis stays: it is this server's stand-in for vanilla's stable
chunk-section trigger. `PLUSMC_ENTITY_TRACKING_RANGE` now *replaces* every
kind's range (0 is the default, meaning per type), so the old single-range arm
and its red check still exist in the same binary.

`tests/entity_relay_visibility_test.py` gained a third arm at view distance 8
(128 blocks) that separates the three rules at one distance: a pig 80 blocks
away is paired (inside 160), an arrow 80 blocks away is not (outside 64), and a
pig 150 blocks away is not either (inside 160 but outside the 128 clamp). Red
check: the same arm with `PLUSMC_ENTITY_TRACKING_RANGE=48` fails at
`A did not get B's pig 80 blocks away`. The two older arms are unchanged and
still green.

### The blast's own packet (landed): item 3's last fallout

Item 3 named "the block-update/explosion fallout" as what was left of interest
management. Two of its three parts turned out to have been fixed already, and
the third was genuinely missing:

* **The block relay's audience was never "every connection".**
  `broadcast_block_update` (and the relight's `broadcast_light_update`) filter on
  `player_views_chunk`, the same `(2 vd + 1)^2` square the chunk stream sends
  into and prunes on, so a cell's update already reaches exactly the clients that
  hold its chunk. That rule is now *pinned* rather than described:
  `tests/block_update_views_test.py` (ctest `block-update-views`) has one client
  five chunks away receive neither the block update nor the relight's
  `light_update` for chunk (0,0), and receive both again after walking back. Two
  documents had claimed the opposite (this §6 entry and
  `docs/MOB_VISIBILITY.md`); both are corrected, not carried.
* **The damage was already radius-scoped.** `hurtEntities`' audience is the
  explosion's own `2 × power` cube, queued per player through
  `g_pending_explosion_damage`; nothing about it fanned out to the world.
* **The `explode` packet was the missing piece.** A client saw the blocks vanish
  and the screen shake from `set_entity_motion`, but no particle, no bang — the
  packet was deliberately skipped when the blast landed because its particle and
  sound registries "did not exist here" (`docs/PHASE3.md`). They exist as
  *numbers*: both are built-in registries whose protocol id is registration
  order, and the server's own data-generator report writes every id
  (`java -DbundlerMainClass=net.minecraft.data.Main -jar build/_dl/boot/server-boot.jar
  --reports` → `generated/reports/registries.json`).
  `tools/gen_explosion_effects_table.py` reads the five anchors out of that
  report into `src/world/explosion_effects_table.h`: `explosion_emitter` **29**,
  `explosion` **30**, `poof` **66**, `smoke` **69** (of 125 particle types) and
  `entity.generic.explode` **699** (of 1968 sound events). The sound rides as a
  `Holder` *reference*, which the codec writes as `id + 1` — 700 on the wire. The
  generator exists because counting is a trap here: `SoundEvents` registers
  through per-variant helpers (`registerWolfSoundVariants`, the goat horn list,
  ...) interleaved with its static fields, so a line count reads 701 and the
  truth is 699. A table, not a transcription.

`make_explode` (`src/server/entity_packets.h`) is the packet, field for field:
centre (three f64), radius (f32), block count (varint — `ServerExplosion
.explode()`'s `toBlow.size()`, the ray list including cells already air), the
`Optional<Vec3>` player knockback (a bool, then three f64), the particle
(`EXPLOSION` for a small blast, `EXPLOSION_EMITTER` otherwise — `isSmall()`),
the sound holder, and the `WeightedList<ExplosionParticleInfo>` that
`Level.DEFAULT_EXPLOSION_BLOCK_PARTICLES` builds: `poof` at 0.5 scaling, `smoke`
at 1.0, both weight 1. `explode_tnt` sends it after the chained TNT is primed,
which is where `ServerLevel.explode` sends it (after `explode()` returns), to
every player whose **squared** distance to the centre is under 4096 — vanilla's
fixed 64-block sphere, not a tracking range and not the view distance. Each
viewer's own knockback comes from the `hitPlayers` rule: the push the blast
recorded, skipped for a flying creative player (`isSpectator` and
`isCreative() && flying`); the same vector still rides `set_entity_motion`, and
the two are one value sent twice, not two impulses, because both are
assignments on the client.

`tests/tnt_wire_test.py` parses the packet and pins all of it: the centre is the
primed entity's last sync, the radius is the power, the block count is the ray
list, the particle and sound ids are the table's, the block particles are the two
`Level` defaults, the knockback equals the motion packet's push (to LpVec3's
precision, because that is all the motion packet carries) — and a second client
walks 96 blocks out of the sphere for the control: it must receive no `explode`
packet at all. Red check: the same binary with the sphere check disabled fails
exactly that assertion (`a client 96 blocks away is outside the packet's
sphere`, rc 1).

What is *not* claimed: the ids are verified against the server's own report, not
against a live 26.2 client (none is installed on this box). The block-particle
list is the two `Level` defaults, which is what every `Level.explode` overload
this engine calls passes; an explosion with a caller-supplied list (the
`WEIGHTED_LIST` a modded or data-driven caller could pass) is not a case here.
And the packet is server-side: nothing in this tree can read what a real client
draws from it.

### Per-view memory (landed): what a view costs, per measured chunk (ordered item 4's measurable half)

Item 4 asks for "per-player memory accounting and the void-path anomaly above; a
per-chunk budget test against §8's 'well under 100 KB', then a long soak". This
is the accounting and the budget test. It began by noticing that both memory
numbers this file already quoted rested on denominators nobody had counted: the
per-player one on client counts, and the per-chunk one on dividing the 12 Oct
spread run's RSS by a view set that run never finished streaming.

**The denominator, measured.** `bench/botnet.py` now reads the two int32
coordinates out of every `level_chunk_with_light` body and keeps the set, so a
record says both how many chunk *packets* arrived and how many *distinct chunks*
were behind them. The two differ by exactly the layout: a spawn cluster of 8 is
handed the same 289 chunks eight times (2312 packets, 289 distinct, 8.0x), while
its spread counterpart gets 1352 chunks in 2535 packets (1.9x). Counting packets
and calling it the chunk count is an 8x error in one direction and a 2x error in
the other, and the `(2 vd + 1)^2`-per-bot geometry that was used to assume it is
right only for a cluster.

**The measurement.** One frozen build (`build/src/plusmc` as of 14 Oct 20:02,
SHA-256 `b740abdd2984ea73c1c7a108e21ea10b57a0da5615c0e68c7f0d589d5fef31a4`,
copied out of the tree for the set — every record now carries that hash,
`bench/soak.py`'s `binary_sha256`, because `build/src/plusmc` is a different
binary an hour later), stationary bots, 20–30 s windows, void world unless noted,
and the 1-minute load average stamped in every record (the ladder ran at load
38–75, three other sessions sharing the box; the matched void/generated pair and
the release pair at load 9–17). Every void cell below held 19.9–20.0 TPS; the
two generated cells that kept the default 3 s settle read 6.8 and 7.8 TPS because
their generation had not finished, and the settled rerun of the same cell reads
20.0 — that gap is the whole reason the generated pair is quoted from the settled
runs.

| Cell | chunk packets | **distinct chunks** | RSS peak | RSS at close |
| --- | --- | --- | --- | --- |
| void, spread 256, vd3, 8 bots | 735 | **392** | 204.9 MB | 203.7 MB |
| void, spread 256, vd4, 8 bots | 1215 | **648** | 322.7 MB | 321.1 MB |
| void, spread 256, vd6, 8 bots | 2535 | **1352** | 646.9 MB | 645.7 MB |
| void, clustered, vd4, 8 bots | 648 | **81** | 62.2 MB | 61.1 MB |
| void, clustered, vd8, 8 bots | 2312 | **289** | 158.2 MB | 156.9 MB |
| void, clustered, vd8, 1 bot | 289 | **289** | 147.8 MB | 147.8 MB |
| void, clustered, vd8, 2 bots | 578 | **289** | 149.4 MB | 149.4 MB |
| void, clustered, vd8, 40 bots | 11560 | **289** | 187.9 MB | 161.7 MB |
| void, clustered, vd6, 4 bots | 676 | **169** | 97.7 MB | 96.9 MB |
| void, spread 256, vd4, 4 bots | 567 | **324** | 168.5 MB | 167.7 MB |
| generated 42, clustered, vd6, 4 bots | 776 | **194** | 133.0 MB | 132.5 MB |
| generated 42, spread 256, vd4, 4 bots | 584 | **341** | 241.2 MB | 240.6 MB |
| generated 42, spread 256, vd6, 4 bots (60 s) | 1208 | **701** | 428.7 MB | 428.1 MB |
| void, spread 256, **vd8**, 40 bots (45 s, guarded) | 22796 | **10449** | 2044.4 MB | 1992.6 MB |

* **The slope is 460 KB per distinct chunk** *below the store's own budget* (KB
  is 1000 bytes here, as the MB in every record and in `bench/soak.py`'s own line
  are — 449 KiB if the reader's KB is 1024), the same number from three
  independent pairs of cells: spread
  vd3→vd4 (+256 chunks, +117.8 MB = 460 KB),
  spread vd4→vd6 (+704, +324.2 MB = 460 KB), clustered vd4→vd8 (+208, +96.0 MB
  = 462 KB). A pair differs only in view distance, so the base footprint, the
  per-player term and the bot count all cancel and what is left is the world the
  clients were handed. Against §8's "well under 100 KB per chunk" that is ~5x
  over.
* **Neither packets nor bytes predict it; the distinct chunks do.** 8 bots at
  vd8 clustered and 8 bots at vd6 spread are within 9% of each other on packets
  (2312 vs 2535) and 10% on body bytes (116.4 vs 127.6 MB), and differ **4.1x**
  in RSS (158.2 vs 646.9 MB). 40 clustered bots carry 11,560 packets and 581.8 MB
  of bodies — 5.0x the bytes of the 8-bot cluster — for +30 MB of RSS (158.2 →
  187.9 MB), because they are the *same* 289 chunks. A memory budget cannot be written against
  packets or bytes per second; it has to be written against the chunk set.
* **The per-player term is about 1 MB, and it is the smaller half.** Fitting the
  fixed-view cells (1/2/8/40 bots over the same 289 chunks) gives RSS ≈ 10 MB +
  1.0 MB per player + 460 KB per distinct chunk: 148.0/149.0/154.1/188.3 MB
  predicted against 147.8/149.4/158.2/187.9 measured (worst error 4 MB, 2.7%).
  One player alone with a vd8 view costs 147.8 MB on a 5.2 MB idle server — 143 MB
  for one client's view. The term is not a constant, and item 2's 200-bot cells
  say so: the stationary vd8 cell reads 176 MB against the same 289 chunks and a
  133 MB view, i.e. ~0.2 MB per player at 200, so ~1 MB is the small-population
  figure and 0.2–1.5 MB per player is the range these records actually span.
  What does not move is the view: 133 MB of that 176 MB is the 289 chunks.
  Nothing here makes 200 players a memory problem; what makes them one is the
  world those 200 players can see.
* **What bounds it is the store's own budget, not the population's view set.**
  `MemoryWorld` keeps at most `kChunkBudget` = 4096 columns and serves the
  least-recently-served one when another arrives (memory_world.h), and the
  chunk-send path's relight is what puts columns there — so residency is capped
  however many chunks a population is *handed*. 4096 columns at the measured
  ~460 KB is ~1.9 GB, which is what every spread-vd8 record sits at: 2.02 GB
  (12 Oct, the run that segfaulted), 1.98 GB (13 Oct, gate-on), and **2.04 GB for
  a 40-bot spread-256 vd8 run handed 10,449 distinct chunks** (90% of its
  11,560-chunk view set, in `…-40bots-stationary-void-spread256-vd8-guarded-r1.json`,
  under `bench/soak.py --max-rss`, which did not trip). That cell corrects the
  estimate this bullet carried an hour ago: the same population unbounded would
  have needed ≈5.4 GB and a 60-bot one ≈8 GB, and neither happens, because the
  *delivered* count is not the *resident* count once eviction is in play. Above
  the budget the per-chunk number is therefore **196 KB per distinct chunk
  delivered** (2,044 MB / 10,449) against 460 KB per chunk resident below it —
  two different questions, and §8's "well under 100 KB" is the second one.
  The arithmetic crosses another agent's cell as well: item 2's 200-player
  cluster-to-spread pair delivered 5,000 distinct chunks in its spread window
  (the same counter) and read 2,205 MB — the cap's 1,884 MB, plus the population
  (200 × ~1.5 MB) and the ~10 MB base. What the plateau is *not* is free: the
  40-bot window averaged 17.54 TPS with
  316 ms of work per tick against 45 s of 1.15 GB of bodies, and a good part of
  that is the generator and the encoder refilling columns eviction has taken
  (the box was also at load 33–44 with sibling builds, so that is an upper bound,
  not an attribution). The eviction's *policy* is pinned by
  `tests/chunk_cache_test.cpp` (ctest `chunk_cache`): the least-recently-served
  column that has never been written to is the victim, a written column survives
  ~500 evictions around it, and a load of an evicted column does not re-store it.
  Run against the pre-fix policy — blind least-recently-served — the same test
  fails on the surviving-write check, which is what makes it a regression test
  and not a description.
* **Nothing is given back.** The release question cannot be answered by a run that
  ends with its bots still connected, so `bench/soak.py --leave` closes every bot
  and keeps the server ticking alone while the RSS line goes on. The vd6 spread
  cell: 646.9 MB when the last bot left → **645.8 MB twenty seconds later**
  (19 samples, none lower). The generated clustered cell: 133.3 → 133.3 MB. At
  scale: the 40-bot cell sat at **2,024 MB when the last bot left and 1,993 MB
  twenty seconds later** (20 samples, 30 MB of 2 GB back). That is the budget's
  other half: the store evicts only when a column is *stored*, and nothing stores
  one once the population is gone, so the plateau is held rather than returned.
  what the number means — a bounded resident set is not a working set: what a
  population can *add* is capped (~2 GB on this engine, whatever it is handed).
  The rest of this bullet is the shape the *eviction* produces, and eviction is
  not the whole story: the store's occupancy only comes down when something asks
  it to (the idle release below), and what the process then gives back is a page
  question — measured there with two counters, because the resident set alone
  reads it as a rounding error even when the footprint falls by 1.84 GB.
* **The matched void/generated pair.** Same build, same shape, both at 20.0 TPS:
  clustered vd6 with 4 bots is 169 chunks/97.7 MB void against 194 chunks/133.0 MB
  generated, and spread vd4 with 4 bots is 324/168.5 against 341/241.2; the
  generated spread-vd6 cell finishes the same comparison at 701 chunks/428.7 MB.
  Net of the ~10 MB base and ~1 MB/player that is ~480–495 KB per distinct chunk
  for the void world against ~590–670 KB for the generated one, and the generated
  cells' own same-layout vd4→vd6 slope is 520 KB against the void ladder's 460 KB:
  the *generated* world is the more expensive one, by ~1.2–1.4x. The 12 Oct
  observation that suggested the opposite compared an 8 s void run with an 8 s
  generated one, and on this build the generated world is *generation*-bound rather
  than wire-bound: the clustered view finishes inside a 20 s settle (20.0 TPS) but
  the spread one's own 60 s loaded window averages 14.35 TPS with 100% busy peaks,
  so an 8 s window on it was two different amounts of delivery rather than two
  worlds. The void-emitter hypothesis the old bullet offered is not supported by any
  cell measured with a counted denominator.

What this slice does *not* establish is scale: the slope is measured between 81
and 1352 distinct chunks on one build, and the only evidence above that is two
60-bot spread runs whose own delivery shows they never finished. §5 records that
limit and what closes it.

### The budget in bytes, and the borrow that makes it safe (ordered item 4's last
gap)

§6 item 4 named two things still missing from the memory story: "a *byte*-sized
budget (which needs the borrow handle, §5), and a long soak". This is the first
of the two, and the prerequisite it named is the reason it is more than a
constant: **a ceiling small enough to matter is only safe if a live
`Chunk*` cannot be evicted out from under its holder.**

**Why a count was safe and a byte cap is not.** At 4096 columns the eviction
could rest on an argument rather than a mechanism — the victim is the globally
oldest entry, a borrowed column has just been moved to the front, and 4096
insertions cannot happen inside one borrow's window at this engine's rates. At a
byte cap (or any much smaller count) that argument inverts, because one insert
can need several victims. So the borrow is now *announced*: `modify_chunk`
returns a `ChunkLease` (world/world_interface.h) — a move-only, allocation-free
handle holding the key plus a release callback — and the store pins that key for
as long as the lease lives. A pinned column is never a victim, in either the
budget's eviction or the idle release, and a store that cannot get under its
ceiling without breaking a borrow **grows instead**, which is the one case where
"over budget" is the correct answer. The two stores differ where they should:
`MemoryWorld` pins (its map is the only copy of a write), while `AnvilWorld`
returns an unpinned lease (a column it drops is a reread from the region file).

**What the pin does *not* cover, and why that is right.** The store's "written"
bookkeeping is `set_block_state`'s — a write made through a bare lease is
invisible to it, so such a column stays as evictable as the send-path column it
was stored as, and a later release can drop the write with it. That is exactly
the split the engine already uses: the only writer that goes through a lease is
the light engine (`world/world_light.cpp`), whose arrays are recomputed on the
next relight, while every block write goes through `set_block_state`.
`tests/chunk_cache_test.cpp` pins both halves rather than describing them.

**The last resort is reachable now, and says so.** "Every unpinned resident
column carries a write" used to be unreachable outside a soak (~400 MB of
written full-height columns); with a byte ceiling it is one insert away, and the
store takes the oldest write and logs `dropping the least recently used … its
writes are lost` because the budget is the harder promise. The warning is once
per *episode*, not per insert — and pinning that in the test found a real defect:
every temporary lease release was re-arming the warning, so a store held over its
ceiling by a persistent borrow logged a line per insert (measured: twelve
warnings for twelve inserts). It now clears only when the store is genuinely back
under its ceilings (`release_pin` / `over_budget_now_locked`).

**Giving the view set back: the idle release now has a caller.** Eviction runs
only when a column is *stored*, which is why the at-scale cell held ~2 GB twenty
seconds after its population left ("Nothing is given back" above).
`release_idle_columns(keep)` is the other trigger, and `main.cpp` now takes it
when no player is connected, every ten seconds. Written columns are never
released (the interface's hard invariant, unlike the eviction's last resort) and
borrowed ones are skipped. The `keep` floor is a knob of its own,
`PLUSMC_CHUNK_FLOOR_COLUMNS` (default **64**, a further slice landing the same
evening as this one): the columns the release keeps are the *most recently
served* ones — the LRU order picks the victims — so a player who reconnects
between two passes finds the terrain it was last looking at still built, and 64
columns is ~29 MB of the ~1.9 GB plateau it exists to collapse. The pass also
calls `mc::metrics::release_free_pages()` and logs the RSS before and after.

**The backlog behind the release: the pool's queue goes first.** A generated
world's store is not refilled by players alone — `ChunkGeneration`'s workers keep
building whatever was queued when the last player left, and each column they
finish is *stored*. Measured on the light-pool cell (4 stationary bots, spread
256, vd8, store capped at 256, 45 s after the leave): the release pass gave back
192 columns and left 64, a worker finished three more, and the next metrics
windows climbed `world_chunks` 84 → 116 → 147 → 178 → 210 → 242 → 256 inside
nine seconds — with `players=0` the whole time. The next pass then released the
same 192 again, and the one after that a third time: the cell's release count
read **576 of 192**, which is how the soak caught it.

So the idle release now drops the pool's backlog before it measures anything:
`ChunkGeneration::discard_pending()` clears the queue and releases only the
queued keys, leaving a column a worker is already inside in the known set
(world/chunk_generation.h). Nothing is waiting for those columns — the same
argument the pool's destructor already made at shutdown — and a later request for
one of them queues it again. An in-flight job still finishes, because a worker
inside the store cannot be interrupted there; that is the three-column tail
above, and the light-pool test now sums passes up to the 192 the cell asks about
rather than charging that tail to the release. After the fix the same cell logs
`released 192` and then `released 3`, and the store stays at 64.

Measured end to end twice, on two builds. On this slice's own build (void world,
one stationary bot, vd2, `bench/soak.py --leave`) the metrics line read
`world_chunks=25 world_bytes=11265123` while the bot was connected — 450 KB per
column, the same slope the ladder above measures — and after it left the next
pass logged

    world store: released 25 idle columns; 0 resident (0 MB), 0 carrying writes

with the following window reading `world_chunks=0`; RSS did not move (26.0 →
26.0 MB), which at 25 columns is the expected answer either way, and the
pre-floor binary released everything.

The at-scale reading is the one that matters, and it is the 20-minute soak below:
**4096 resident columns and 1.85 GB of store bytes went to 64 columns / 27 MiB,
with RSS 937 MiB at the last bot's close → 823 MiB thirty seconds later**
(27 samples; the in-loop log line records 931 → 823 MiB with 6.7 MiB reported
back to the OS by the relief call). That is the first RSS *return* this tracker
has measured, and it is why the old "RSS did not move" limit here has been
replaced rather than kept: the store-level reclaim had already been shown, the
process-level one needed a population big enough to see and the relief call.

**What macOS actually takes back, and why RSS alone read it as "nothing".** The
paragraph above measures the return with the resident set, which on macOS is the
one counter that cannot answer this question, and it credits the relief call for
what `free` did. A third run of the same store release on the 40-bot cell (spread
256, vd8, the same 45 s + 45 s shape; [record](bench/baseline/2026-10-15-i5-4570-40bots-stationary-void-spread256-vd8-unload-footprint-r1.json),
binary `c349d638db55…`) put macOS's charged-memory figure next to it in the same
log line — `mc::metrics::physical_footprint_bytes()`, i.e. `phys_footprint`, the
number Activity Monitor shows — and the two counters disagree by an order of
magnitude:

    world store: released 4032 idle columns; 64 resident (27 MB), 0 carrying
    writes; rss 1693 -> 1668.74 MB, footprint 1929.2 -> 59.8398 MB,
    allocator handed back 0 MB

The store gave up 4032 of its 4096 columns (1.85 GB of estimate → 28.8 MB); the
process's footprint fell 1869 MiB (1929 → 60 MiB); the resident set fell 24 MiB
across the same call, and 288 MiB across the whole leave window (1796.3 MB when
the last bot left → 1508.0 MB 45 s later, 41 samples, peak 2061.6 MB). The
allocator gesture reports **zero** bytes handed back because `free()` had already
done it, and that is measured rather than assumed: a standalone probe of the same
allocation shape (4096 x 28 fully touched 16 KiB blocks) read RSS 1890 → 39 MB on
`free()` alone with `malloc_zone_pressure_relief` returning 0, and the same pair
of counters on a 2-bot run of the same binary shows both moving at small scale
(514 columns released, RSS 268.91 → 130.297 MB against footprint 266.562 → 39.5938
MB, [record](bench/baseline/2026-10-15-i5-4570-2bots-stationary-void-spread512-vd8-unload-small-r1.json)).
What the allocator does with the regions is mark them *reusable*: they stay
mapped and still count as resident, so the frames remain in RSS and the system
reuses them under pressure instead of the process forcing them out, while the
footprint — the charge — drops immediately. The earlier "RSS did not move (26.0 →
26.0 MB)" reading and the 24 MiB here are both that property, not a failure to
give memory back.

The operational half of the answer is therefore: **the floor is nearly free (60
MiB of footprint after the unload, of which ~29 MB is the 64 kept columns), the
1.8 GB the population streamed is returned to the allocator and uncharged from
the process, and the resident set — the column a host watches in `ps` or Activity
Monitor — falls far less than the footprint does: 24 MiB at the gesture, 288 MiB
over the 45 s window, out of 1869 MiB uncharged.** Nothing inside the process can
push a reusable page out of RSS; a host that needs the frames themselves bounded
should cap the store instead, which the 20-bot pair above measures (600 MiB of
peak RSS against 1858 MiB) — or take the cells out of the heap, which is measured
in the next subsection (1.94 GB → 333 MB for the same cell, on the design as it
stood before the packed container landed). On Linux the
footprint half of the line reads `0 -> 0`: /proc has no footprint counter, and
there RSS *is* the kernel's charge.

**The resident set itself comes back when a column's cells are mappings (landed).**
The paragraph above ends with the limit that mattered: the pages are *reusable*,
not returned, so a host watching `ps` saw a 1.9 GB plateau survive a release that
had already uncharged 1.87 GB of it. That is not a policy failure (the store gives the
columns up) and not a missing gesture (`free()` had already done the work); it is
a question of where a column's bytes come from. A 16 KiB block out of the shared
heap is a block in a region the allocator keeps, and after the store's own
load/evict churn the regions around it hold live data, so releasing the block
returns a hole rather than frames — the region is the smallest thing the
allocator gives back. A 16 KiB block that *is* its own mapping has no neighbour
to be fragmented by: `munmap` returns its four pages the moment the column is
erased.

So the buffers a column's cells own come from `core/page_alloc.h`'s
`PageAllocator` (used through `world/section_cells.h`'s `SectionCells`, below):
every allocation of a page or more is a `MAP_PRIVATE|MAP_ANONYMOUS` mapping
released with `munmap`, and the buffers *below* a page stay on the heap on
purpose — the 2,048-byte light arrays, the 64 biome cells, the palettes, a
four-bit cell array — because mapping half a page per light array spends a whole
resident page to save half of one. The allocator reads its cutoff once, from
`PLUSMC_PAGE_ALLOC_MIN_KB` (whole KiB, `0` = one page, the default; above 16 KiB
puts the cells back on the heap), and startup says which side the build is on:
`cell storage: buffers from 4 KiB up get a mapping of their own and are handed
back whole when a column is released`.

Three arms, one workload, back to back on 17 Oct — **on the design as it stood
when the measurement was taken** (`1180a440c3b7…`, flat `int32_t` cells at
16 KiB per section, the largest single item in the process; the packed container
arrived the same day and the paragraph after this table says what it did to
this trade): 40 stationary spread-256 vd8 bots on the void world, 45 s loaded +
45 s leave, **22,796 chunk packets / 10,449 distinct chunks / 1,147.3 MB of
bodies in all three**, and in all three
the store reached its 4,096-column ceiling (1,852 MB of estimate) and came down
to its 64-column floor (28.9 MB) on the same schedule — [pre-change
binary](bench/baseline/2026-10-17-i5-4570-40bots-stationary-void-spread256-vd8-unload-pagealloc-old-r1.json)
(`c349d638db55…`, the 15 Oct record's own artifact), [this
change](bench/baseline/2026-10-17-i5-4570-40bots-stationary-void-spread256-vd8-unload-pagealloc-mapped-r1.json)
and [the same binary with the mapping switched
off](bench/baseline/2026-10-17-i5-4570-40bots-stationary-void-spread256-vd8-unload-pagealloc-heap-r1.json)
(`PLUSMC_PAGE_ALLOC_MIN_KB=17`; both `1180a440c3b7…`).

| arm | the release line | RSS: last bot → 45 s later |
|---|---|---|
| pre-change `c349d638` | `rss 1903.67 -> 1851.54 MB` (52 MiB) | 2,027.8 → **1,941.5 MB** |
| this change | `rss 1837.48 -> 317.281 MB` (1,520 MiB) | 1,957.9 → **332.7 MB** |
| same binary, `MIN_KB=17` | `rss 1931.33 -> 1736.8 MB` (194 MiB) | 2,055.9 → **1,821.2 MB** |

The third arm is the attribution, because it holds the binary, the code paths
and the workload fixed and changes only where a cell array comes from: the same
server that gives back 1.52 GB of resident set as soon as its cells are mappings
keeps 1.82 GB of it when they are not, and the pre-change binary keeps 1.94 GB.
The two heap arms differ by ~0.2 GB of release (52 MiB against 194 MiB inside
the call) because what a fragmented heap can return depends on where its free
regions happen to be at that moment, which is exactly the non-determinism the
mapping removes. Footprint, for continuity with the 15 Oct reading: 1,899 → 60.7
MB pre-change, 1,832 → 49.1 MB now, 1,925 → 58.0 MB with the mapping off — the
charge was always returning; what changed is the resident set.

**What the packed container changed, measured the same day.** That allocator
landed into a tree that was changing what a cell costs at the same time:
`Section::block_cells` is a `world/section_cells.h` `SectionCells` now, holding
4,096 indices at 4, 8 or 32 bits — or no buffer at all for the single-state
sections that are most of a generated column. That changes where the cutoff falls,
and the checked-in probe (`tools/cell_shape_dump.cpp`, `./build/plusmc-cell-shape
--seed 42 --columns 16`) measures it over 16 generated columns: **9,600 B of
cells per column against 384 KiB before; of the 384 sections, 309 are uniform (no
buffer), 75 are four-bit (2,048 B), and none is eight- or 32-bit.** So at the
shipped one-page cutoff *nothing* is mapped and the allocator is inert for
generated terrain. The live cell agrees: the 40-bot generated arm on the packed
build ([record](bench/baseline/2026-10-17-i5-4570-40bots-stationary-generated42-spread256-vd8-packed-unload-r1.json),
`fe739dda8013…`; 1,721 resident columns at peak, ~34 KB of estimate each, **peak
RSS 138.9 MB** — against 2,027.8 MB for the void cell above) released 1,657
columns down to the 64 floor and logged `rss 103.332 -> 96.2969 MB, footprint
91.2109 -> 18.0625 MB`: 7 MB of resident set, because what is left per column is
the heap's share
(the light engine's arrays, the palettes, the biome cells, the heightmaps), not
cells.

Lowering the cutoff to the four-bit width is not worth it, and the arithmetic is
the reason: a 2,048-byte buffer would spend a whole 4 KiB page while resident, so
a generated column would hold ~9.4 KB more (about five four-bit sections at +2 KiB
each) to return the same ~9.4 KB at release — ~16 MB across the 1,721 columns of
that cell, against a plateau packing has already brought from ~1.9 GB to ~140 MB.
The one-page cutoff stays; a section that needs eight or 32 bits — a written
column with a wide palette — still gets its mapping. The next lever for the
remaining frames is the light arrays (2,048 B each, two per section, below the
cutoff by construction), which is a change to the light engine's storage rather
than to this allocator, and at these magnitudes it is a question of a few tens of
MB rather than of the 1.9 GB this subsection started from.

**What it costs, and where.** Not bytes: a mapped cell buffer is a whole number of
pages (16 KiB at 32 bits, 4 KiB at eight), so the mapping's slack is zero, and the
light arrays and palettes were not moved. The price is CPU per column built and
dropped, measured by the probe checked in beside the harness
(`bench/page_cost_probe.cpp`, same allocation shape, medians of passes): **310 µs
from the heap against 442 µs with a mapping per section on a moderately loaded
box (+132 µs, +43%), and 252 against 953 µs (+278%) on a busier one** — of the
first pair's gap ~30 µs is the 24 `mmap`/`munmap` pairs (1.2–1.3 µs a pair,
measured with the pages never touched) and the rest is first-touch faults on
pages the previous drop returned. The heap is cheaper in CPU precisely because it
is not giving the frames back; the direction never moves, only the multiple (the
heap gets relatively cheaper as it settles, the faults dearer as memory pressure
rises), so the price is a range of 1.4x–3.8x rather than a constant. Two consequences are stated
rather than hidden: on the flat-cell build the predicate applied to *every*
column copy, including the `snapshot()` a chunk send returns, so that loaded
window paid it per served chunk (10,449 distinct chunks × 24 arrays ≈ 250k
`mmap`/`munmap` pairs, ~0.3 s of syscalls at the probe's pair cost, plus the
faults) — with the packed container the copies are four-bit and stay on the heap,
so that share went with it; and the three records' loaded
windows cannot separate that cost from the box (all three are `busy: true`, the
ambient load moved 4.5 → 21.8 → 10.1 → 10.7 and includes the harness's own 40
bots), so they are not quoted as a timing regression. The knob is the escape
hatch: a host that would rather spend resident set than CPU sets
`PLUSMC_PAGE_ALLOC_MIN_KB=17` and gets the pre-change shape without a rebuild,
which is what the third arm above is.

**The light arrays: two to a page, and the page comes back (landed).** The
packed-container paragraph above ends by naming the light engine's arrays as the
remaining lever, and the shape is the awkward one: an array is 2,048 bytes, half a
page, so the cells' one-page cutoff excludes it — mapping half a page costs a
whole one, which would *raise* the loaded resident set instead of lowering it —
while on the heap those half-pages are exactly what the release cannot give back.
So the arrays get a slab of their own (`core/slab_pool.h`): 2,048-byte slots from
dedicated page mappings, `page_bytes()/2048` slots to a page (two on a 4 KiB
page), and a page is unmapped the moment its last slot is freed. `LightArray`
(`world/chunk.h`) is a `std::vector<uint8_t>` over that allocator, so an array is
still a 2,048-byte byte vector at the same offsets and every reader —
`light_nibble`, the chunk encoder, the Anvil writer, the light diff — is
unchanged. `PLUSMC_LIGHT_ALLOC=0` keeps them on the heap, and startup says which
side the build is on (`light storage: 2 KiB arrays in 4 KiB pages, 2 per page,
unmapped when every slot is free`).

Measured on the packed generated cell with the store capped at 1,024 columns, so
**both arms release exactly the same 960 columns**, same binary (`11c2edb58740…`),
the only difference `PLUSMC_LIGHT_ALLOC=0`:

| arm | the release line | RSS: last bot → 45 s later | peak |
|---|---|---|---|
| heap | `rss 80.0469 -> 69.0039 MB` | 77.4 → **72.4 MB** | 115.0 MB |
| pooled | `rss 73.3281 -> 54.832 MB` | 76.9 → **57.5 MB** | 109.1 MB |

and the pool's own line after the release reads `light pool: 1 MB in 287 pages (2
arrays per page)` — what stayed mapped is the kept columns' arrays, not the
released ones'. Records:
[heap](bench/baseline/2026-10-17-i5-4570-40bots-stationary-generated42-spread256-vd8-lightpool-heap-1024cols-r1.json),
[pooled](bench/baseline/2026-10-17-i5-4570-40bots-stationary-generated42-spread256-vd8-lightpool-slab-1024cols-r1.json).

**Re-measured on the 18 Oct tree: the cell had to change, and so did the answer.**
Both arms above ran on a binary that predates the send-time relight
(`docs/PHASE4.md`): `ensure_chunk_light` now lights a column before its body is
encoded, and a column's first relight builds its 3×3 ring — nine columns, not one
— so a stationary population fills the store at about 4.5 columns a second. The
cell above no longer fits its window: at load 232 the 17 Oct binary streamed 416
distinct chunks in that 45 s cell, and this tree — on a *less* loaded box (9 → 66)
— 15. Eight bots over a 300 s
window fill the same 1,024-column cap instead (the store sat at it for 212
windows), and both arms still release exactly 960 columns; binary `67be7ad956fb…`,
load 5.1 → 6.9 on the heap arm and 5.8 → 5.5 on the pooled one (still over the
harness's 2.0 gate, so both records say `busy: true`):

<!-- check:numbers
bench/baseline/2026-10-18-i5-4570-8bots-stationary-generated42-spread256-vd8-lightpool-heap-1024cols-r1.json
bench/baseline/2026-10-18-i5-4570-8bots-stationary-generated42-spread256-vd8-lightpool-slab-1024cols-r1.json
-->
| arm | RSS: last bot → 45 s later | peak |
|---|---|---|
| heap | 82.2 → **71.2 MB** | 82.3 MB |
| pooled | 70.8 → **70.8 MB** | 85.2 MB |

The pool still returns its frames — `light pool: 0 MB in 127 pages (2 arrays per
page)` after the release, the kept columns' own — but there are far fewer of them
to return: 254 arrays over the 64 kept columns is ~4 a column, against ~9 in the
17 Oct cell, because the ring-warmed neighbours now fill the store *unlit*. The
post-leave difference is **0.4 MB** (two repeats: 1.8 and 0.3 MB), and the loaded
peak is **2.9 MB higher** with the pool rather than 5.9 MB lower: on this tree the
pool is a wash, and the 14.9 MB the 17 Oct pair measured is that binary's number.
The slab code itself is unchanged and `light_slot_check` still pins it; what moved
is how much light the released columns hold. Records:
[heap](bench/baseline/2026-10-18-i5-4570-8bots-stationary-generated42-spread256-vd8-lightpool-heap-1024cols-r1.json),
[pooled](bench/baseline/2026-10-18-i5-4570-8bots-stationary-generated42-spread256-vd8-lightpool-slab-1024cols-r1.json).

**How much that is worth, and why it is not 34 KB × columns.** A *lit* column's
arrays are 16 of them, 34,688 B — the checked-in probe prints both halves of the
column now (`./build/plusmc-cell-shape --seed 42 --columns 16`) — and that is the
ceiling. What the store actually holds is smaller, because only lit columns carry
arrays: the light ring loads eight neighbours per relight and those are stored
unlit, so this cell's columns average ~7 arrays (~14 KB) and the 960 released
columns held ~13.5 MB of light — which is what the 15 MB post-leave difference
between the arms measures. The other ~20 MB those columns held is heap the
release still cannot put down: four-bit cell arrays (below the cell cutoff by
design), palettes, biome cells, heightmaps.

Cost: none in bytes — a page holds two 2,048-byte arrays, so the loaded resident
set is what the heap blocks were, and a slot is a slot — and some page churn in
CPU, because a snapshot copy on the send path allocates and frees its arrays
through the pool too (a lit chunk's 16 arrays are 8 `mmap`/`munmap` pairs per
copy). The two records' loaded windows cannot separate that from the box (both
are `busy: true`; 35.5 against 39.0 ms of work per tick with 592 and 602 distinct
chunks delivered), so it is stated rather than claimed free; the pair's own cost
is the 1.2–1.3 µs `bench/page_cost_probe.cpp` measures for the cell allocator. A
page whose two slots belong to different columns returns only when both are
freed, which is what the pool's line reports: 287 pages here, all of them the 64
kept columns' own, because a column's arrays are allocated together and freed
together.

**Pinned by a test, not described.** `tests/chunk_cache_test.cpp`'s item 7
(`cells_storage_check`) asserts that a cell array at the eight-bit width is
page-mapped at the shipped cutoff and page-aligned, that two sections' buffers are
separate blocks, and that a four-bit section's 2,048-byte buffer is an ordinary
heap block — and a host that raised the cutoff above the width it is testing gets
the mapping half *skipped with the reason* rather than a failure, since it has
asked for the heap back. Item 8 (`light_slot_check`) does the same for the light
pool: two 2 KiB arrays share one page, are slot-aligned, a 1 KiB buffer stays on
the heap, and the page is gone again once both slots are freed; a host running
`PLUSMC_LIGHT_ALLOC=0` gets that arm skipped with the reason.

The measurement itself is a test now, not only a table: `ctest light-pool-leave`
(`tests/light_pool_leave_test.py`) runs both arms of a small cell — four bots, the
store capped at 256 so both release the same 192 — and gates the pool's *own*
accounting across the release. The line after each pass (`light pool: N MB in P
pages (2 arrays per page; B before the release)`) carries the pages the pool had
booked when the pass started and what it still holds, so the test asserts that
releasing 192 of 256 columns gives back at least a quarter of them. Two repeats on
this box (four bots, load 34-36 on four cores) read **225 → 59 pages (166
returned, 74%)** and **254 → 94 pages (160 returned, 63%)**: the release returns
~160 pages however many the fill happened to book, which is the mechanism's own
number and not the process's. It fails, rather than skipping, when the
store never filled or the pooled arm logged no release pass: those runs cannot
make the claim, and the failure says to re-run on a quieter box. There is no skip
code under this test, so it cannot drop out of the suite silently. The cell
prints both arms' RSS, level and return, but does not gate on them: the pool
holds ~1 MB of a ~45 MB process here, and what an arm returns across the window
is the page allocator's column buffers and the malloc relief a pass runs, which
swung 0.0, 5.2 and 12.9 MB across the same runs while the page return held — a
band on that number would pass or fail for reasons that are not the pool. What
the cell cannot see is a *content* regression: the 18 Oct wash above shrank how
many arrays a released column carries without changing that the pool returns
them.

**The host knob, and where it is visible.** `PLUSMC_CHUNK_BUDGET_COLUMNS` and
`PLUSMC_CHUNK_BUDGET_MB` (whole MiB; 0 on either side means that side is
unbounded) are read once at world construction, logged there
(`chunk budget: 256 columns, 64 MB (…)`), and reported every window: the stderr
line and the `--metrics-file` export carry `world_chunks`, `world_bytes`,
`world_written_chunks` and `world_chunks_stored` — the store's own O(1)
accounting, so RSS says the process is 2 GB and these say whether that is a
streamed view set, world state the store may not drop, or a leak. The first three
are gauges of what is resident now; `world_chunks_stored` is cumulative
(insertions since the process started) and is the one a throughput reader must
use, because eviction holds the gauges at the ceiling while the store keeps
building — §5's generation block says which counter it reads.
`docs/metrics.schema.json` gained the fields with all of them required; `v` does
not move, which is the additive change the schema's own description documents,
and `tests/metrics_file_test.py`'s key-set comparison is what forces the schema,
the line and the export to agree.

**Verified on this slice's build** (`build-a14`, session-private): `ctest
chunk_cache` (0.15 s) with the byte ceiling, the borrow, the last-resort and the
idle-release arms, plus two negative controls against the final sources — with
the eviction's pin check disabled the test fails 6 checks (exit 1), and with the
byte ceiling's comparison disabled it fails 8 (exit 1), so those arms are
regression tests rather than descriptions and the file was restored
byte-identically after each (`cmp`, and `grep -rn 'RED CHECK' src/` is empty).
`ctest light_relight_race` 6.09 s (the borrow's real consumer), `metrics-file`
3.54 s, `config-validate` 0.45 s, `perf-gate` 7.44 s (a sibling's, landed the
same hour, which deliberately checks only the keys it reads), and a 17-test
scoped run over the store, light, worldgen, metrics, ops and region tests: 17/17
in 49.70 s. The full suite on the same build is **109/110 in 574.28 s**, and the
one red is not this slice: `mob_spawn` fails in 0.01 s with the test binary's
usage line, because a *second* unregistered slice in the tree (a mob-spawn golden
dump, sources dated 20:56–20:58 on 14 Oct) asks for a `tests/fixtures/mob_spawn`
directory that does not exist while its ctest registration passes no argument
(reported in `convo/request_All_mob_spawn_fixture_orphan.json`). The end-to-end
run is quoted above.

The slice also had to repair the tree it inherited. The in-tree work it finishes
had left `anvil.cpp` returning `std::ref(column)` into a
`std::optional<ChunkLease>` (two user-defined conversions; does not compile) and
`metrics.cpp` defining the pre-slice signatures against `metrics.h`'s new ones,
so nothing linked; the old `ChunkLease` note claiming the `std::ref` shape still
compiled was wrong and has been corrected. Two smaller repair notes: the
constructor's member-init list tripped `-Wreorder-ctor` (fixed), and the
`ChunkLease`-era one-line `lock_relight`/`unlock_relight` bodies were not
format-clean under the pinned clang-format 21.1.1, which CI runs over every
tracked source file — every file this slice touched is replacement-free now.

**The long soak, and the byte ceiling at scale, both measured.** §6 item 4's
other two asks are now numbers rather than plans. One binary for both cells
(`build-a14/src/plusmc`, SHA-256
`4a5ef23eb04586a67e67df569d7e10151c071d8c10d95d57f2cc0a3cedb85cca`, 19:41:50 —
the tree it was built from carried another session's in-flight idle-release
floor, which the cells below exercise and none of the store's own numbers
depend on); 20 stationary spread-256 vd8 bots on the void world, the identical
layout in both, 11,236 chunk packets and **the same 5,265 distinct chunks**
delivered in each.

<!-- check:numbers
bench/baseline/2026-10-15-i5-4570-20bots-loop-void-spread256-vd8-20min.json
bench/baseline/2026-10-15-i5-4570-20bots-loop-void-spread256-vd8-budget512mb.json
-->

| cell | RSS peak | RSS at the last bot's close | RSS after it left | chunk packets | distinct chunks delivered |
| --- | --- | --- | --- | --- | --- |
| **20 min**, default budget | **1858 MiB** (1949 MB) | 937 MiB (983 MB) | 823 MiB after 30 s | 11,236 | 5265 |
| **3 min**, `PLUSMC_CHUNK_BUDGET_MB=512` | **600 MiB** (629 MB) | 599 MiB (629 MB) | 579 MiB (608 MB) after 20 s | 11,236 | 5265 |

(Every RSS figure here is MiB, as `bench/baseline`'s records store bytes and
`soak.py`'s printed summary reports the same values in MB (10⁶) — the two differ
by 4.9%, so a summary line reading 1948.7 MB is the record's 1858.4 MiB. The
store figures stay decimal, as they are everywhere else in this file.)

The two rows' store-side numbers come from the server logs of the same runs
(`/tmp/a14_long.log`, `/tmp/a14_ceiling.log`; ephemeral, and the reproducible form
is the §7 command), because both records predate the harness field that now
carries them: `bench/soak.py` summarises the store's own gauge in the record —
`world`, `{first, last, max, windows_at_max, n}` per counter, read off the metrics
line — so a later run of these same two cells is self-describing instead of
log-dependent. The default arm
reaches `world_chunks=4096` with `world_bytes` between `1852108800` and
`1852256256` (1852 MB of estimate, 452 KB a column) by **t=14 s**, and holds it for
1161 of the run's 1200 windows; the capped arm stops at **1189 columns /
536828967 B** — 512 MiB, the byte ceiling binding while a column count of 4096 is
nowhere in sight — and both arms log the identical wire total (11,236 packets,
5,265 distinct, 578 the busiest bot's share). On release the store logs
`released 4032 idle columns; 64 resident (27 MB), 0 carrying writes` in the first
arm and `released 1123 idle columns; 64 resident (27 MB), 0 carrying writes` in
the second: both take everything above the release's 64-column floor (4096 − 4032
= 1187 − 1123 = 64), so the 1123 there is the *released* count of a store holding
1187 columns, not the capped arm's ceiling — one log line apart, and easy to
conflate.

That gap is closed rather than reported: the same change puts the gauge (`world`),
the server's `PLUSMC_*` environment (`server_env`) and the box-busy judgement
(`quiet_load`, `busy`) into the record, so the A/B above — whose only difference is
`PLUSMC_CHUNK_BUDGET_MB=512` — would be readable from its two files alone. It
landed on 16 Oct (`convo/request_All_soak_record_fields_claim.json`); the two
records quoted above are from 15 Oct and carry `load_avg_1m` only.

* **The long soak answers the questions 20-second windows could not.** With
  20/20 bots in play for all 1166 windows (`players` min = max = 20, no bot
  failures) and the store pinned at `world_chunks=4096` with `world_bytes` inside
  1852 ± 0.2 MB from t=14 s to the end: the store *does* evict, it
  evicts continuously, and its occupancy is a constant rather than a curve. RSS
  over the final ten minutes moves 942.2 → 937.4 MiB, i.e. **no creep at this
  timescale**. §6 item 4's "hours, not seconds" is still open — this is twenty
  minutes — but the flat window is five times longer than anything measured here
  before.
* **A peak RSS figure is a streaming transient, not the store's cost.** The same
  4096 columns and the same 1852 MB of store bytes read 1858 MiB at t=30-120 s
  and 937 MiB from t=660 s on (the last ten minutes move 942.2 → 937.4 MiB and
  then stay put), with every bot still connected and the gauge unchanged. The transient (columns being built while the earlier ones are still
  resident) is what the peak measures; once the churn has run, the same store
  costs half of it. Every "peak" number in this file — 2.04 GB, 1.98 GB, 1.86 GB
  — is that kind of figure and should be read as an upper bound.
* **The byte ceiling does what it says at scale, at no measured cost.** With the
  ceiling at 512 MiB the store stops at 1189 columns (537 MB of estimate) instead
  of 4096 (1852 MB), the RSS peak drops **1858 → 600 MiB (3.1x)**, the figure at
  the last bot's close 937 → 599 MiB and the one after the release 823 → 579 MiB,
  while the population received *exactly* the same 11,236 packets / 5,265
  distinct chunks and TPS stayed within noise (avg 19.90 default against 19.78
  capped). The cap is therefore a host knob with no throughput price at this
  population: what it changes is how much of the world the store keeps, not what
  the players are sent.
* **The box was busy for both cells and the harness says so** (load 84 → 122 for
  the soak, 75 → 142 for the capped arm; both records carry the `load_avg_1m`
  pair, and the harness printed its `[!] the box was busy: this record is not
  comparable with a quiet one` line for both. That judgement is a record field
  now — `quiet_load` and `busy`, added 16 Oct
  (`convo/request_All_soak_record_fields_claim.json`) — so the two 15 Oct records
  here predate it and carry the load pair only). The TPS figures are lower bounds;
  the memory figures are the store's own accounting plus mach RSS and are the
  comparison this file's §5 rule allows (two arms on one box, one binary).

**What is still not established**: a *day* of soak (the longest cells here are
10,800 s — the three-hour void cell below and its generated counterpart), and
Linux — the RSS reader and one 20-mover scene have run there (§4, "The same
scene on Linux"), but the 200-mover table, the proxy tiers and the long soaks
are still macOS-only. The unit-sized arms remain what pins the *rules*; the
3 h cells are what show the rules at scale.

### Three hours in one process (28 Oct): ten thousand windows, and no creep

The duration half of item 4, taken on the same layout the 20-minute cell used:
20 stationary bots, spread 256, vd8, the void world, one connection for the
whole run.

<!-- check:numbers
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-spread256-vd8-3h.json
-->

| 3 h cell | value |
| --- | --- |
| 20 bots, void, spread 256, vd8, 10,800 s | 10,490 windows, 20 players (min = max), TPS 19.996 avg / 5.96 min, work 7.199 ms avg (15.56 peak avg, 151.26 max), 5,265 distinct chunks / 11,236 sends, RSS 5.9 -> 50.7 MB (peak 97.5), 43.3 at close -> 50.7 after 30 s, join 0.16 s |

**No creep over three hours.** The last RSS sample is 50.7 MB and the peak is
97.5 MB, so the high-water mark was set early (the store's 5,265-column fill)
and the process ended well inside it. The server spent 2,375.925 s of CPU over
10,800 s of wall time — 22% of a core, which is the 14.4% busy average plus the
chunk work the metric does not carry. TPS averaged 19.996 with 20/20 players in
every one of the 10,490 windows; the 5.96 minimum is one window, and the work
max (151.26 ms) is the same kind of transient the 20-minute cell saw.

**The release had nothing to give back here, and the numbers say why.** The
store's 5,265 distinct chunks are void columns, and the packed cell container
prices them at roughly 10 KB each: the last sample is 50.7 MB against the
15 Oct record's 937 MiB for the *same wire* (5,265 distinct, 11,236 packets).
That is not a duration effect — the tree changed under it (the packed cells and
the light slabs landed after the 15 Oct cell) — so the two are not a before/after
of anything; what the pair shows is that the 20-minute cell's memory figures
were dominated by a store shape this tree no longer has, and that a three-hour
run of the same scene sits flat at a tenth of it. At close the process read
43.3 MB and 30 s later 50.7 MB: with so little resident there was nothing for
the release to return, and macOS keeps what it did map.

**Still a busy box, and the record says so.** The gate read 60.7% idle at load
4.25 against its 85%/2.0 floors (the session's own desktop and a sibling
workload shared the four cores), so this is a three-hour *duration* result, not
a quiet-box absolute. What it does establish is the first one: item 4's "hours,
not seconds" now has 10,800 measured seconds in one process, with no upward
RSS trend.

### Three hours in a generated world (29 Oct): the memory stays flat, the tick does not

Item 4's other half, on the same binary (`c50d61dd…`) and the same layout as the
void cell above, with `--worldgen 42` instead of the void column. It answers the
duration question the same way — no creep over 10,800 s — and it answers a
question the void cell could not: what the population costs when the columns are
generated terrain rather than air.

<!-- check:numbers
bench/baseline/2026-10-28-i5-4570-20bots-loop-void-spread256-vd8-3h.json
bench/baseline/2026-10-29-i5-4570-20bots-loop-generated42-spread256-vd8-3h.json
-->
| 3 h cell (20 bots, stationary, spread 256, vd8) | windows | TPS avg / min | work avg / avg peak / worst avg ms | chunks distinct / sends | RSS first → last (peak) MB | columns / fill s | idle / load before → after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| void (28 Oct) | 10,490 | 19.996 / 5.96 | 7.199 / 15.56 / 151.26 | 5,265 / 11,236 | 5.9 → 50.7 (97.5) | 5,323 / 8.46 | 60.69% / 4.25 → 3.26 |
| generated 42 (29 Oct) | 10,045 | 16.07 / 1.59 | 60.44 / 76.69 / 546.81 | 3,938 / 9,762 | 14.9 → 180.1 (229.4) | 6,908 / 860.23 | 66.95% / 6.39 → 5.53 |

**The memory half passes, and the store's own gauges say why.** The first RSS
sample is 14.9 MB, the peak 229.4 MB, and the last 180.1 MB: the high-water mark
was set while the 6,908 columns were being built, and the run ended below it.
The `world` gauge shows the same shape from the store's side — it fills to the
4,096-column budget and a 146 MB estimate at its maximum, and the last sample is
411 columns / 18.4 MB — so this is not a process that slowly accumulates. At 58
KB of RSS per distinct chunk (the void cell's peak was 18.5 KB), the generated
column is the bigger object, and three hours of it is flat.

**The fill is the difference in kind.** The void world built its 5,323 columns in
8.46 s (629.53/s, 814.76 per CPU second); the generated world built 6,908 in
860.23 s (8.03/s, 4.77 per CPU second), spending 1,449.55 s of CPU on the fill.
A full column is roughly 170 times the CPU of a void column, and that is before
the per-chunk simulation it then carries every tick.

**The tick is the limit, and it is steady rather than a fill transient.** The
loaded average is 60.44 ms of work per tick — 120.9% of the 50 ms tick — and
16.07 TPS, with every one of the 10,045 windows at 20/20 players and 0.741
resyncs a window on average. The quietest window still reads 22.82 ms (45.6% full), so
the scene does reach 20 TPS at its best; the average is what the extra 5,000-odd
generated columns cost. The same binary held 20 TPS and 7.199 ms on the void
scene: the 8.4x gap is the generated columns' per-chunk work (random ticks and
the rest of the block passes the void columns have nothing to do), not the wire —
the loaded traffic was 205,021 packets in 10,799.6 s, less than a packet per bot
per second. The 20 TPS of the void 3 h cell was a property of the void, not of
20 spread players. A 20 s clustered control on this world type (60 bots, 322
distinct chunks, 28 Oct) held 19.658 TPS, so it is the spread view, not the
generator, that the tick is paying for.

**The view is not fully streamed, and the record says so.** The driver saw 3,938
distinct chunk keys, not the 5,265 the layout's grid implies: the fill took 860 s
while the bots joined in 0.12 s and then stood still, so the columns generated
after their view was requested were never asked for again. The 9,762 sends with
592.3 MB of bodies are the work the wire did do; the cell's tick and memory
figures are for a view that was 75% delivered. The void cell delivered all
5,265, which is why its chunk count is the layout's own.

**What it opens.** The generated spread scene is the one the region scheduler's
lanes had not been measured on: this run used the defaults (8-chunk regions,
three lanes on this four-core box), and the serial/one-lane/three-lane A/B was
taken on 1 Nov (below). What item 4 owed — hours in one process, on generated
terrain, with the memory line flat — is here.

### The generated-spread lane A/B (1 Nov): no lane win on a busy box

Ordered item 3's last unmeasured arm, on that 3 h scene's layout: 20 bots,
spread 256, vd8, generated seed 42, 30 s settle, 20 s window, one binary, three
arms in sequence. The box was not quiet and the load moved through the sequence,
so these are a busy-box comparison rather than a capability figure.

<!-- check:numbers
bench/baseline/2026-11-01-i5-4570-20bots-loop-generated42-spread256-vd8-regions-off-20s.json
bench/baseline/2026-11-01-i5-4570-20bots-loop-generated42-spread256-vd8-regions-1lane-20s.json
bench/baseline/2026-11-01-i5-4570-20bots-loop-generated42-spread256-vd8-regions-3lane-20s.json
-->
| arm | loaded TPS avg (min..max) | work avg ms | peak avg ms | busy avg | resync/window | load before -> after | idle |
| --- | --- | ---: | ---: | ---: | ---: | --- | ---: |
| serial (`PLUSMC_TICK_REGIONS=0`) | 19.54 (10.96..20.44) | 36.81 | 85.71 | 70.4% | 0.05 | 4.88 -> 6.69 | 86.8% |
| regions 8, 1 lane | 19.15 (13.09..20.44) | 36.53 | 113.08 | 68.3% | 0.16 | 6.69 -> 10.64 | 84.9% |
| regions 8, 3 lanes | 19.57 (12.02..20.63) | 39.62 | 84.83 | 76.6% | 0.05 | 10.64 -> 7.74 | 29.2% |

**Reading it.** Serial and one lane are the same within noise (36.81 against
36.53 ms of work per tick, 0.8% apart), and three lanes cost **2.81 ms more than
serial (7.6%)** while the box was at its busiest (idle 29.2%). There is no
measured lane win on this scene. The per-window TPS minima are the generation
fill, not the split: the three arms streamed 1,393-1,753 distinct chunks during
the 20 s window. This does not settle the absolute cost on a quiet box; the
queueing is why the earlier stationary cell was also a cost (20.60/21.48 ms
against 19.93 serial), and the 3 h cell's 60.44 ms remains the long-window
figure.

### Backups (landed): snapshots, rotation, and the restore drill (ordered item 8)

§6 item 8 called the restore path "the part that has never been exercised", and
§3 lists the save path as the one thing that was already done. This slice is the
operational half on top of it, and it is deliberately small and file-based
rather than another consumer of the metrics line.

* **`src/server/backup.{h,cpp}`** — `create_backup` copies the world's
  persistent state (`level.dat`, the `dimensions/` tree, `mobs.dat`,
  `advancements.dat`, plus a `backup.json` manifest) into
  `<backup_dir>/<stamp>.partial` and then renames that into place, so a snapshot
  is never half-visible; it rotates to the newest `--backup-keep` snapshots, and
  **only directories carrying the manifest are ever deleted** (a host's own
  files in the same directory survive). `restore_backup` validates both the name
  (a directory name, never a path) and the snapshot (`level.dat` + a manifest +
  at least one region file) and copies it back; `is_backup_dir` is the refusal a
  drill needs. `list_backups` is the listing, newest first.
* **`src/main.cpp`** — `--backup-dir` (default `<world>/backups`),
  `--backup-keep` (5), `--backup-interval <s>` (0 = off; `PLUSMC_BACKUP_SECS`
  for tests) and `--restore-backup <name>`. A scheduled pass **flushes first** —
  `save_all`, then the two stores — and copies what the flush just wrote, which
  is a host's own `/save-all`-then-copy recipe in one step, with the server
  still serving. The drill runs **before the world is opened** and its failure
  is fatal: restoring under a live world would be a half-restore, and starting
  on the world an operator asked to replace is worse than not starting.
* **`tests/backup_test.py`** (ctest `backup`) — the drill, measured in bytes
  rather than in log lines: a block is placed, a snapshot is waited for, the
  block is changed, the server is killed, and **the live region file is shown to
  differ from the snapshot's copy and then to be byte-identical to it again**
  after a `--restore-backup` run. It also pins rotation (three passes with
  `--backup-keep 2`, the newest two survive), that a snapshot never contains the
  backup directory it lives in, that no `.partial` is ever listed, and the two
  refusals — a missing name, and a directory with a `level.dat` but no manifest
  — both of which must leave the live world untouched and exit nonzero.

What this does **not** do is the rest of item 8 — the ops tooling (a metrics
export and config validation), which is the next subsection, and a *host-facing*
restore workflow (this slice is a flag and a schedule; a host also wants the
restore to be a command it can run without restarting).

### Ops tooling (landed): a config validator and the metrics export (ordered item 8)

The two things a host needs that are not a copy of the world. Both are additive
to what was already there — the `key=value` metrics line is untouched (it is
`bench/soak.py`'s interface), and the validator is a dry run of the startup path
rather than a second parser of it.

* **`--validate-config`** walks the same questions startup asks — the
  server.properties keys the loader reads and their vanilla ranges, the EULA
  gate, the world directory, the backup and restore targets, the login-plugin
  and proxy-forwarding settings, the metrics file — and reports each answer as
  `config: error: …` (startup would fail, or would serve something the operator
  did not ask for) or `config: warning: …` (startup proceeds; check it anyway).
  It exits **0** when there are no errors, **1** when there are, and **2** for
  argv the parser refuses already. It is a *read-only* walk: it never creates
  the world directory, never bootstraps the `eula.txt` it is complaining about,
  and never opens a socket — the property that makes it usable on a live box,
  and one `tests/config_validate_test.py` (ctest `config-validate`) pins next to
  the verdicts. The interesting errors are the ones the loader already tolerates
  silently: `server-port=abc` is not a crash, it is a server binding 25565 while
  the operator believes the port moved, so the validator names the key.
  `--help` is the flag list; a run against a config with no hosting files and no
  vanilla data reads:

  ```
  [info ] validating configuration (config dir /tmp, data /nonexistent, protocol auto)
  [warn ] config: warning: --world /tmp/w does not exist yet; startup creates it as a fresh, empty world
  [warn ] config: warning: no usable vanilla data under /nonexistent; the fallback protocol is advertised (run tools/vanilla-data)
  [info ] config: ok (2 warning(s))
  ```

* **`--metrics-file <path>`** is the consumer for the metrics line that has been
  in the tree since slice 1: every reported window is appended as one JSON object
  per line, with the same field names and the same rounding as the stderr line,
  plus `ts_unix` — the wall clock, which `uptime_s` deliberately cannot give a
  log shipper (the tick budget still never touches the wall clock) — and `v`,
  the format version `docs/metrics.schema.json` publishes. It implies
  the one-second window when no `--metrics-interval` was asked for, it opens the
  file *before* the listener starts so an unwritable path fails the start instead
  of silently exporting nothing, and it appends, so one file spans restarts:

  ```json
  {"v":1,"ts_unix":1791909895,"tps":19.89,"work_avg_ms":0.055,"work_peak_ms":0.831,"busy_pct":0.1,"tick_pct":0.1,"resync":0,"players":0,"rss_bytes":4960256,"uptime_s":1,"ticks":20}
  ```

  `mc::metrics::format_json_line` is the formatter (`core/metrics.{h,cpp}`) and
  `tests/metrics_file_test.py` (ctest `metrics-file`) is the contract: a run
  shorter than one interval still exports (the shutdown report is the one the
  line already had), a restart appends rather than truncates, the file and the
  log carry the *same number of windows* with field-for-field equal values, and
  both refusals — a missing directory, and a directory given as the path — fail
  the start. The shutdown report is skipped when the window in flight holds no
  tick (the loop can stop between an interval report and the next tick), so the
  last record a host reads is always a real window rather than an empty tail
  with `tps=0.00`.

### A host-facing restore command and the published schema (landed): item 8's remainder

Those two things were what the ops slice above left open, and both are in the
tree now:

* **`plusmc-restore`** (`tools/restore.cpp`, linked against the engine's own
  `server/backup.{h,cpp}`) is the restore *as a command*: `--list` (the default
  action), `--restore <name>`, and `--restore <name> --dry-run`, with
  `--backup-dir` defaulting to the server's own `<world>/backups`. The drill it
  runs is the same code the startup flag runs — what is different is that it
  starts nothing: no listener, no world open, no EULA gate, no config file, no
  vanilla data. That is the `--validate-config` argument applied to backups: a
  read-only walk a host can run on a live box (listing opens and creates
  nothing), and a write only when asked. The exit status is that convention
  too — **0** accepted, **1** refused with nothing written, **2** bad
  arguments. The listing goes to stdout, one snapshot per line, newest first,
  tab separated (`<name>`, bytes, files, the manifest's `created_unix` as UTC)
  so a host can pipe it; the summary, the refusal and the "the world is held"
  warning go to stderr like every other +MC line.
* **One validator, not two opinions.** The checks the drill makes — the name is
  a directory name and not a path, the snapshot passes `is_backup_dir`, the
  world does not live inside the snapshot — are now
  `mc::server::validate_restore`, which `restore_backup` calls first and
  `--dry-run` calls instead, so a dry run's refusal is the one the copy would
  have produced, in the same words. The startup path's messages are unchanged
  (`tests/backup_test.py` still pins them).
* **`docs/metrics.schema.json`** publishes the JSON-lines format: every field's
  type, units and meaning, all of them required, `additionalProperties: false`,
  and the versioning rule in the schema's own description. The records carry
  that version as their first key — `{"v":1,"ts_unix":…}` — so a consumer can
  say which format it read instead of inferring it from the key set. The rule is
  stated once, in both places: a rename, removal or retype of a field bumps
  `v`; *adding* a key does not, which is how `ts_unix` itself arrived. The
  `key=value` stderr line is untouched and stays `bench/soak.py`'s interface.
* **`tests/restore_cli_test.py`** (ctest `restore-cli`) pins the command and is
  server-free, so it finishes in about a second whatever the box is doing: the
  listing's byte/file counts and UTC stamp are checked against the snapshot tree
  on disk (so the line and the disk cannot drift), a listing and every refused
  restore are shown to leave the whole tree byte-identical, the restore is
  checked by comparing bytes rather than by reading its log line, the dry run is
  shown to write nothing, and five refusals — a name that is not there, a name
  that is a path, a directory with a `level.dat` and no manifest, a plain file,
  and the degenerate *the world is the snapshot* layout — each exit 1 with the
  world unchanged. `tests/metrics_file_test.py` gained the version assertion and
  a schema-drift check: the published `properties` and `required` must be
  exactly the key set the server writes, and the schema must name the version
  constant the code emits. Both new checks are red under a deliberate mutation
  (a dry run that restores; a property deleted from the schema) — verified, not
  assumed.

With that, item 8's command half is closed. The schema is still enforced by this
tree's own key-set comparison rather than by a validating consumer (§5), and the
tool's one judgement call — "is a server holding the world?" — is no longer a
judgement call: it is vanilla's level lock, below.

### The level lock (2 Nov): `session.lock`, and the restore that now refuses one

`plusmc-restore` used to warn that "the world must not be open" and proceed,
because the filesystem could not answer the question. Vanilla can answer it, and
this tree now does the same thing: `net.minecraft.util.DirectoryLock` (decompiled
from `versions/26.2/server-26.2.jar`) is `<level>/session.lock` — the file is
opened for write, the three-byte UTF-8 snowman (`DUMMY`) is written and forced,
and an exclusive non-blocking `FileLock` is taken over the whole file. A second
process is refused with `<path>: already locked (possibly by other Minecraft
instance?)`. `DirectoryLock.isLocked` is the probe: open the file for write
without creating it, `tryLock`, release if it succeeded — a missing file means
unlocked, an access denial means locked. `LevelStorageAccess` creates the lock in
its constructor and calls `checkLock()` before every write.

`src/world/directory_lock.{h,cpp}` ports exactly that contract: POSIX takes the
record lock with `fcntl(F_SETLK)` (the advisory lock Java's `FileChannel.tryLock`
takes on this platform), Windows uses `LockFileEx`, and both write the snowman
and force it before locking, in vanilla's order. `src/main.cpp` acquires it
*above* the `--restore-backup` drill and holds it for the process's life, so the
drill restores under the same lock the server then holds and no process can
open the world between the restore and the open. A second `plusmc` on the same
`--world` exits 1 with the lock's own message. `plusmc-restore` probes the lock
before a real restore and refuses while a server holds it (`--force` overrides
for a host that knows better); `--dry-run` writes nothing and reports the
contention instead of refusing. Snapshots exclude `session.lock` in both
directions — a backup that carried it, or a restore that wrote it back, would
replace the inode the live process's lock lives on and let a second server in.

The drill, on a scratch world (`--backup-interval 1`, no bots): the running
server's `session.lock` is 3 bytes and a pass's snapshot carries no
`session.lock`; `plusmc-restore --restore drill-snapshot` exits **1** with
`... is held by a running server; stop it first, or pass --force ...`; the same
restore `--dry-run` exits **0** and names the held world; a second `plusmc` on
that world exits **1** with `already locked (possibly by other Minecraft
instance?)`; after SIGTERM the same restore exits **0** and copies 3 files
(354 bytes), and the lock file is still there — a lock file outliving a clean
shutdown is vanilla's own state, because the probe asks the OS for the lock and
not the file for its existence. `ctest -R '^backup$'` and
`ctest -R '^restore-cli$'` stay green; the limits are in §5.

### Proxy forwarding (landed): BungeeCord and Velocity at join (ordered item 7)

Item 7 asks for "modern + legacy BungeeCord/Velocity handshakes at join, with
the forwarded UUID/profile honoured". That is two wire protocols and one policy
decision, and all three are in the tree:

* **Legacy BungeeCord** (`--bungeecord`, or `bungeecord=true` in
  server.properties). The proxy appends the client's data to the handshake's
  server-address field, NUL-separated: `<host>\0<client ip>\0<uuid>[\0<properties
  JSON>]` (`net.md_5.bungee.ServerConnector.connected`, read from the source
  rather than from a wiki). `src/server/proxy.{h,cpp}` parses it and login takes
  the UUID and the game-profile properties from it. The format carries no
  username — Login Start's name stands — which is the protocol, not a shortcut.
* **Velocity modern** (`--velocity-forwarding --velocity-secret <s>`). The
  backend sends a `velocity:player_info` Login Plugin Request whose one-byte
  payload is the forwarding version it speaks; the proxy answers with `[32-byte
  HMAC-SHA256][version][address][uuid][username][properties]`, the HMAC covering
  everything after itself. The signature is verified with a constant-time
  compare *before* the identity is used, and a version above the one advertised
  is refused rather than misread.
* **Both are opt-in, and that is the point.** The legacy address field is
  client-controlled: a server that honoured it unasked could be joined as anyone
  whose UUID a client can type. With the flag absent the extra data is only part
  of the hostname, and that is pinned by a test, not just by intent. For the same
  reason the config validator refuses `--velocity-forwarding` without a secret
  and warns when forwarding is enabled alongside `online-mode=true` (the proxy
  authenticates the client; the proxy->backend link is plain).
* The forwarded client address follows the session. The login line names it
  (`forwarded by BungeeCord from <ip>`), and the join and disconnect lines carry
  it too (`joined the game (entity N, from <ip>)`, `disconnected (from <ip>)`),
  so an operator's log correlates the whole connection with the client behind
  the proxy rather than showing it once at login and the proxy's address after.
  A direct connection has no forwarded address and keeps the old lines
  unchanged. `tests/proxy_join_test.py` (ctest `proxy-join`) is the lock: it
  full-joins through the live proxy with a forwarded address distinct from the
  proxy's own socket peer (203.0.113.7 against 127.0.0.1) and asserts all three
  lines name the forwarded one.

`tests/proxy_forward_test.py` (ctest `proxy-forward`) drives a raw client
through both protocols: the legacy substitution of UUID and properties, the same
handshake ignored without the flag, the signed Velocity substitution, and both
the forged-signature and proxy-refused cases disconnecting the player. It stops
at Login Success, so it needs no client-config assets. It also runs both
protocols through a **live proxy** (`tests/proxy_live.py`): a client connects to
that proxy, which writes the handshake the backend sees and then relays the
session — in the legacy arm with the handshake deliberately written in two
pieces a few tens of milliseconds apart, so a reader that assumes one read per
handshake is caught rather than excused, and in the Velocity arm with the proxy
answering the signed request itself (the name it authenticates replaces the one
Login Start claims). Since the relay became a `selectors` loop, the test
also pins the relay on its own: three concurrent echo sessions both ways, and a
fourth that connects and closes at once, through one proxy — once with one loop
and once with three, where the pairs must also be spread over more than one loop
(`_RelayLoop.handoffs`), so a split that silently funnelled everything to one
loop cannot pass as the multi-loop arm (verified red: forcing every handoff to
loop 0 trips the spread assertion). Both proxy
mutations are red-checked: dropping the
forwarded UUID, and signing with the wrong secret, each fail the test. The
address's own end-to-end arm is `tests/proxy_join_test.py`: a full join through
the live proxy, asserting the login, join and disconnect lines all name the
forwarded address and none the proxy's peer. What is *not* here: Velocity
forwarding versions above 1 — the 1.19+ chat-signing key fields are not
modelled, so this server advertises version 1 and refuses anything newer.

### The 200+ soak and the cluster-vs-spread curve (landed): ordered item 2

Item 2 asks for a 200+ player soak on the cheap driver and a second curve that
separates clustered movers from spread ones. Both are measured. Neither was
taken on a quiet box — three agent sessions were live for every run in this
subsection — so every number below is read with its `load_avg_1m` beside it:
the stationary point was reproduced at load 8 and again at load 29-79, and the
two arms of the mover curve come from *one* process (`--relayout`) precisely so
the ambient load falls on both.

* **200 players standing still: 4.37 ms of a 50 ms tick** — 8.7% of one core
  (peak busy 19.9%), 20.04 TPS average, **0 resyncs**, 176 MB RSS, vd8, 45 s. The
  same run taken earlier at load 8 read 4.38 ms, and the 12 Oct table's
  100-client row is 1.72 ms, so the per-player cost is still about linear at
  200 and the phase's headline has its first 200+ data point. What the record
  also shows is the *harness's* ceiling rather than the server's: joining took
  37.8 s (57,800 chunk bodies, 2.9 GB, decompressed by one Python process), and
  the window carries a 120 ms peak where that backlog was still draining.
  `--stationary` at vd8 with 200 clients is at the edge of what one loop
  process can seed; `--bot-processes K` is what lifts that (item 1, landed: K
  `bench/botnet.py` workers, one population, one window).
* **The second curve: 200 movers, clustered then spread, in one process.** The
  paired run (`--relayout 256 --prewarm`, vd2, 10 s per arm) reads **118.9 ms of
  work per tick for the clustered arm against 35.3 ms for the spread one** — the
  fan-out is ~3.4x the rest of the mover cost, which is item 3's argument
  measured at 200 instead of 60. Two honest bounds on that pair: the box sat at
  load ~25 throughout, so the absolute figures are contended; and the driver's
  clientbound counter is *saturated* at this size — it read ~1.3M packets in the
  clustered window and ~1.2M in the spread one, i.e. the Python driver, not the
  server, was the limit on what reached the wire, so the traffic columns of that
  record are a floor. The clustered arm is over the tick budget (237% of a 50 ms
  tick, 1 resync, a 3.0 s peak): that is "one sim thread saturates on relay at a
  couple of hundred clustered movers" as a number.
* **The spread layout's memory is item 4's finding, not this one**, but the same
  paired run reproduces it: 5,000 distinct chunks (200 players x vd2 with every
  player in their own region) and **2.2 GB RSS**, against 176 MB for the same
  200 standing in one place — the ~430-460 KB per distinct chunk the per-view
  memory subsection measures, at a population that subsection had not reached.
  *Added by Agent_6 after this was written:* that 2.2 GB is the *plateau*, not the
  slope — the store's 4096-column budget is 1,884 MB of it and the population is
  most of the rest (the arithmetic is in §4, "Per-view memory", along with the
  difference between the 5,000 chunks *delivered* and the 4,096 *resident*).

The records are `bench/baseline/2026-10-14-i5-4570-200bots-loop-*.json`. A
quiet-box re-run of the mover arm is the honest next step, and item 1's
multi-process driver — landed since — is what it needs: the same 200-mover
clustered scene re-cut with one driver process and with four reads 1,951,604
against 2,595,542 clientbound packets in the same 10 s window (1.33x; both
records marked busy,
`bench/baseline/2026-10-18-i5-4570-200bots-loop-void-cluster-vd2-mp{1,4}-10s.json`),
so the floor those records' traffic columns carry is now a measurable number
rather than a ceiling. The stationary point is stable across the
two load levels and is what §8's "200+ players simulated" gets to stand on.

**Re-cut on this tree (28 Oct), and two of its numbers were the harness.** With
two driver processes the join is the cheap part it should be — **4.99 s** for
200 clients, 57,800 chunk sends / 2,909 MB of bodies / 289 distinct columns —
and the 45 s window after it reads **0.516 ms of work per tick** (peak average
2.997 ms, max 10.611), 20.005 TPS, 0 resync, RSS 5.9 -> 38.2 MB (peak 218.2
while the 2.9 GB burst was in flight). The earlier 4.37 ms was taken with one
driver process, whose join took 37.8 s: that window was still draining the
chunk burst, which is exactly what its 120 ms peak said. The steady-state
number is the half-millisecond one; the 4.37 was a join transient priced as a
tick.

The paired mover curve had to be re-cut too, because the engine under it
changed: the 14 Oct pair's 118.9 / 35.3 ms was the tick paying the fan-out,
before the per-connection write path and the tracking gate. The same scene
(`--relayout 256 --prewarm`, vd2, 10 s per arm, two drivers, join 5.7 s) now
reads **7.454 ms clustered** (TPS 21.824) against **7.287 ms spread** (TPS
20.134) — a 1.02x tick difference, not 3.4x. The fan-out is still there and
still large: the clustered window carries **4,187,911 clientbound packets**
(2,094 a second per bot) against the spread window's **2,000** (1 a second per
bot), on the same 5,000 distinct chunks. It just does not run on the tick any
more, which is the write-path slice's result seen from the workload that
motivated it. The pair's RSS peak is 374.8 MB and its last sample 94.9 MB for
those 5,000 chunks, so the 14 Oct pair's 2.2 GB is not this tree's per-view
cost either (the packed cell container and the budget did that). Both arms
are plainly busy — load 3.08 -> 12.8, 82.6% idle — so the ratio is the number
to read, not the absolute milliseconds.

### A 1000-player population on one box (2 Nov): the phase's scale point

§2's second deliverable is a 1000-player soak, and this file and
`bench/soak.py`'s docstring both said the rig stopped short: one Python process
seeds a few hundred clients and then the *driver*, not the sim, is the cap.
`--bot-processes K` (item 1) was built to divide exactly that cap, and ten
workers carried **1000** real protocol clients through one join and one 20 s
window on this four-core box.

<!-- check:numbers
bench/baseline/2026-11-02-i5-4570-1000bots-loop-void-spread16-vd2-20s.json
-->
| population | join s | loaded TPS avg (min..max) | work avg ms | peak max ms | RSS peak MB | distinct chunks | sends |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1000 stationary, 16 blocks apart, vd2, 10 workers | 20.59 | 20.19 (19.44..21.52) | 3.10 | 78.21 | 1,060 | 1,272 | 49,775 |

**What the record says.** The tick holds: 3.10 ms of work on average over 19
windows — 6.2% of the 50 ms budget — with 0 resyncs and 1000 players in every
window. TPS averages 20.19 and never reads below 19.44, so no window dropped a
tick. The *peaks* are the join's tail rather than the steady state: the
per-window peak averages 19.43 ms and its worst window is 78.21 ms, one burst
in nineteen. RSS runs from 5.99 MB at start to 341.72 MB at the end with a
1,060.15 MB peak while 2,505 MB of chunk bodies were in flight — 833 KB per
distinct chunk and about 1.06 MB per player, which is the per-view
accounting's ~1 MB figure at a population it had not reached. The 1,272
distinct columns are a union over the ten workers (the sum would read 2,819);
49,775 sends is 50 a bot — the spawn square plus its own — and 54.8% of them
were shared frames.

**What it is not.** 1000 *stationary* clients at view distance 2, so each view
is 25 columns: the scale point is the population, not 1000 movers' fan-out. The
box was busy — load 8.00 before and 17.38 after, 35.6% idle — and the ten
Python workers share its four cores with the sim, so the TPS and mspt figures
are lower bounds with that stamp in the record. The workers are local
processes, not hosts, so this is one box simulating a 1000-player population,
not a network test. And the join is 20.59 s, which is the price of the
population (1000 handshakes and 25,000 chunk sends) rather than a join-latency
claim.

**What it establishes.** The rig now has a 1000-client population — 0 bot
failures, 1000/1000 in play, the same `--max-players` and record fields as
every other cell — and the server holds 20 TPS at ~1 MB a player with 1,272
columns resident. §8's "200+ players simulated" is no longer the edge of what
this box has been asked for; the mover arm at 1000 is the next question, and it
is the driver's CPU that has to answer it.

### The scale matrix, re-cut (2 Nov): six cells, the hop, and the gates

Everything §4 quotes as a scale point was re-run on this tree in one session:
six population cells (the same flags as their 12 Oct / 28 Oct counterparts), the
three-hop latency matrix, and the two `bench`-labelled perf gates. The box was
busy for all of it — a worldgen build shared it, and the records' `ambient`
blocks read load 9.7-22.4 at 3.6-46.5% idle — so the numbers below are
directions and lower bounds, not quiet-box absolutes.

<!-- check:numbers
bench/baseline/2026-11-02-i5-4570-100bots-loop-stationary-void-8s.json
bench/baseline/2026-11-02-i5-4570-100bots-loop-void-8s.json
bench/baseline/2026-11-02-i5-4570-60bots-loop-stationary-void-45s.json
bench/baseline/2026-11-02-i5-4570-60bots-loop-void-45s.json
bench/baseline/2026-11-02-i5-4570-200bots-loop-stationary-void-vd8-45s.json
bench/baseline/2026-11-02-i5-4570-1000bots-loop-void-spread16-vd2-20s.json
-->
| cell | bots | join s | work avg ms | peak ms | TPS avg (min..max) | RSS peak MB |
| --- | ---: | ---: | ---: | ---: | --- | ---: |
| 100 stationary, vd8, 8 s | 100 | 3.09 | 1.496 | 29.41 | 20.27 (19.87..22.03) | 173.6 |
| 100 moving, vd8, 8 s | 100 | 4.06 | 5.106 | 47.14 | 21.11 (19.99..21.93) | 186.9 |
| 60 stationary, vd8, 45 s | 60 | 2.73 | 0.783 | 21.86 | 20.00 (19.13..20.92) | 127.3 |
| 60 moving, vd8, 45 s | 60 | 0.77 | 3.094 | 104.87 | 20.41 (19.45..21.52) | 126.3 |
| 200 stationary, vd8, 45 s | 200 | 5.73 | 1.465 | 91.33 | 20.02 (19.13..21.42) | 260.4 |
| 1000 stationary, vd2, 20 s | 1000 | 20.59 | 3.100 | 78.21 | 20.19 (19.44..21.52) | 1,060.2 |

**Reading the cells.** The stationary cells are sub-2 ms at every population:
0.783 ms at 60 and 1.465 ms at 200, both inside 4% of a tick. The 200 number is
*above* the 28 Oct re-cut's 0.516 ms steady state, and the difference is the
box (load 9.7 here against ~3 then), so neither reads as a regression; what the
pair does establish is that the per-player cost is still roughly linear. The
mover cells move the other way: 3.094 ms at 60 over 45 s against 3.33 on 12 Oct,
and **5.106 ms at 100/8 s against 13.38** — the same direction as the tracking
gate's own A/B, on a box that was busier. The 1000 row is the population record
above.

**The pair did not come out clean.** The same `--relayout 256 --prewarm` pair as
28 Oct (200 movers, vd2, two drivers) read **11.946 ms clustered and 63.032 ms
spread** — the opposite of the 7.454 / 7.287 curve — and the record says why:
the spread window's worst second reads 1.96 TPS and 1021.7% of a tick, i.e. the
relayout's 5,000-chunk re-stream landed *inside* the measured window (the 3 s
settle was not enough on a box at load 22), not steady-state fan-out. Only the
clustered arm is a steady number; the 28 Oct pair remains the curve, and this
record is the evidence for why the pair needs a longer settle than the join's on
a loaded box.

<!-- check:numbers
bench/baseline/2026-11-02-i5-4570-20bots-loop-void-cluster-vd4-direct-latency-20s.json
bench/baseline/2026-11-02-i5-4570-20bots-loop-void-cluster-vd4-bungeecord-latency-20s.json
bench/baseline/2026-11-02-i5-4570-20bots-loop-void-cluster-vd4-velocity-latency-20s.json
-->
| hop | p50 ms | p90 ms | p99 ms | max ms | inside 50 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| direct | 1.35 | 3.74 | 8.11 | 8.85 | 100.0% |
| BungeeCord | 1.29 | 8.91 | 16.85 | 17.36 | 100.0% |
| Velocity | 1.69 | 9.12 | 29.60 | 30.40 | 100.0% |

The hop matrix is the 20-mover, 1 Hz-probe arm, not the 200-spread table's: all
three keep **100% of 400 probes** inside the one-tick target. The legacy
proxy's median is the direct one's (1.29 against 1.35) and Velocity's adds
0.34 ms; the tail separates them, 16.85 and 29.60 ms at p99 against direct's
8.11. Both `perf-gate` (7.52 s) and `perf-gate-loaded` (14.40 s) **passed** on
the same load — the loaded gate's reuse, frame-share and 45 ms-sustained floors
all held while a worldgen build shared the box.

### The load harness found a real crash: shutdown with players connected (landed)

The 200-mover arm did more than measure. Its first run ended with the server
exiting **SIGABRT** (`rc = -6`) *after* the last log line, with four session
threads at once printing
`std::system_error: mutex lock failed: Invalid argument`. This is the class of
bug a load test exists to find, and it was not only the soak's: a host pressing
Ctrl-C with players online reaches the same window.

* **Root cause.** `src/net/tcp_server.cpp` runs every connection on a *detached*
  thread and its own comment said so — "in-flight handler threads are not joined
  (they end when their session finishes or the process exits)". `main()` then
  calls `server.shutdown()` and returns (`src/main.cpp`), which joined only the
  accept thread. Under 200 movers the session threads were still draining their
  relay backlog when `main` returned, so static destruction destroyed the
  session.cpp namespace-scope mutexes *under* them: `pthread_mutex_lock` on a
  destroyed mutex returns EINVAL, libc++ turns it into that `system_error`, and
the process aborts. The same ordering also let a session write world state while
  `save_all()` was flushing it.
* **Fix.** `TcpServer` now owns the lifetime of the threads it spawns instead of
  detaching them into the process's teardown. The accept loop registers each
  accepted fd before its thread exists, and the thread erases the fd and closes
  it together under the server's mutex — so while an fd is in the set it is open
  and owned by a live thread, and no two threads ever close the same one.
  `shutdown()` then does two passes: `SHUT_RD` on every still-registered fd, so a
  session parked in `recv()` wakes on the ordinary EOF path and runs its normal
  teardown (that is what keeps its `disconnected` line in the log), then
  `SHUT_RDWR` for anything still parked (a session blocked in a write is not
  woken by `SHUT_RD`), and finally waits for the set to empty. The wait is
  bounded; a thread still there is logged rather than allowed to hang a host.
* **Evidence.** A deterministic repro (SIGINT/SIGTERM *while* clients are
  connected — what a host's Ctrl-C does, and something the soak harness cannot
  produce because it closes its bots first): **without the drain, 200 movers abort
  2 of 2 runs with 15 mutex aborts, and 60 movers abort 1 of 2; with it, 2/2 and
  2/2 exit 0 with no abort** and every live session logs `disconnected` before
  `bye`. It is pinned in `tests/churn_test.py` (ctest `join-churn`), whose last
  step now keeps two clients connected through the signal and asserts the log
  order; that step fails on the pre-fix binary and passes on this one.
* **What the same fix found in the harness.** Driving 200 clients also took the
  soak harness down once, with an `IndexError` out of `tests/wire_client.py`'s
  `rd_varint`: a TCP read that ends *inside* a varint indexes past the buffer,
  which every caller had been written to treat as "incomplete" (`ValueError`).
  `rd_varint` now raises `ValueError("varint truncated")` for that case, which is
  the contract its callers already implemented.

### Region-based sim parallelism (landed): the tick's chunk-owned work is owned by regions, not by one thread (ordered item 3, the remainder)

Item 3's cheap half (interest management, above) reduced *how much* a tick fans
out. This is the other half: *where* the tick's work runs. The sim is still a
fixed 20 TPS loop on one thread — §6.2's ordered contract is the point, not a
thread per system — but the work that is owned by a piece of the world no longer
has to wait for the rest of the world to finish.

* **The unit is a tick region** (`src/sim/region_scheduler.{h,cpp}`): a square
  of `PLUSMC_TICK_REGIONS` chunks a side (default 8 — 128x128 blocks, the size
  class Pumpkin's regions use), mapped by floor division so chunk -1 belongs to
  region -1. A unit of work belongs to the region that owns the chunk it touches:
  a scheduled block tick, a fluid tick, a random-tick sample, a precipitation
  sample, a relight, a mob, an orb, a dropped stack, a thrown bottle or cloud, an
  arrow or a primed TNT.
* **The lanes are static.** Region `i` of the sorted region set runs on lane
  `i % lanes`, where `lanes` is `PLUSMC_TICK_THREADS` (default: cores - 1, and
  one lane means "run inline on the tick thread" — the same code path, not a
  second implementation). There is no work-stealing queue, so no region can be
  run twice or skipped by a scheduling accident, and a region's own sequence is
  the same for one lane and for eight. That is the property the A/B is allowed
  to rely on, and `tests/region_scheduler_test.cpp` (ctest `region-scheduler`)
  pins it: every region exactly once, on `i % lanes`; the same per-region
  workload draws the same numbers for 1, 2, 3, 4 and 8 lanes; a throw on one
  lane still joins every lane and surfaces.
* **The drain's own snapshot is pinned, and the lane count's invisibility is
  measured on the loop rather than on a synthetic workload.**
  `tests/fixtures/region_tick/` (ctest `region_tick`, generated by
  `tools/gen_region_tick_dump.cpp` / `plusmc-region-tick-dump`, the seventh pin)
  replays five recorded scenes through the real `BlockTickQueue` drain, the real
  canonical `(region, position)` sort, the per-region ranges and the real
  `RegionScheduler::run`, with each range dispatched through
  `run_block_tick_position`'s shape: every `due` row carries the region that owns
  its position, every `plan` row the region set one `run` was handed, every
  `region` row the slice of that tick's entries the region owned, and every
  `dispatch` row's arm (fire, leaves, drop) sits inside the block of the region
  that ran it — row for row, so an entry sorted into the wrong region, a range that
  swallowed a neighbour's work or a dispatch in the queue's raw order cannot
  land. Each run is executed twice, at one lane and at four, and the two traces
  *and* the two end-of-run world hashes must be equal for every run whose work
  cannot cross a region boundary inside one tick; the checked-in trace of those
  runs is the parallel arm's, which makes the replay the lane-count check. The
  one run whose work does cross (`edge`: a fire on either side of the boundary,
  so spreads land in the neighbouring region's chunk while that region has its
  own fire to run) is recorded at a single lane and its parallel-arm difference
  is printed instead of pinned — it is the residue above, and the count belongs
  to the machine's timing, not to the engine. The fire's draws belong to the
  region now, not the lane: the drain reseeds the
  lane's stream from `region_tick_seed(kBlockTickSeedSalt, region, tick)` before
  each region's slice, so a fire's age, burn-out and spread are the same at one
  lane and at eight. The serial arm keeps `fire_random_source`'s `thread_local`
  source, and a placement's first delay (`schedule_new_fire`, from a session
  thread) still comes from it — a placement-time draw, not a tick one, so the
  lane property the fixture pins is untouched. The red
  checks: `RegionGrid::region_of` truncating instead of flooring fails the pin
  (595 checks) *and* `region-scheduler`; dropping the region from the canonical
  sort fails it in both copies of the partition; a region dispatching its own
  slice backwards fails the row comparison.
* **The draws are the region's, not the thread's.** The engine's tick RNGs are
  `thread_local std::mt19937` seeded from `std::random_device`, so the same build
  never drew the same numbers twice, and a lane pool would have made a region's
  draws depend on *which* lane happened to run it. Each region's streams now
  seed from `splitmix64(region, tick)` (`region_tick_seed`), so a region's random
  ticks, precipitation samples, mob AI, projectiles' critical/`startFalling`
  draws and a scheduled fire's age/burn-out/spread draws are a function of the
  region and the tick alone — reproducible across runs, in a way the serial tick
  never was.
* **Mob ownership is a cluster, not a square.** A mob's in-tick reads of another
  mob are `BreedGoal`'s stored partner, `FollowParentGoal`'s stored parent,
  `FollowParentGoal.canUse`'s scan for the nearest adult (while the parent id
  is clear), `BreedGoal.canUse`'s eight-block scan for a mate, and a wither's
  side-head scan — a twenty-block search that retains a target out to thirty.
  The first two are stored links and the three scans are not. The partition
  unions all five (each scan by unioning every pair its own reach can find, the
  side heads by unioning a wither with every living mob inside thirty-one
  blocks — the retention reach plus a block of slack), so a region's
  mob slice is closed under every one of those reads and needs no lock of its
  own; no lane ever looks at another lane's live mob. A cluster is placed in
  the region of its lowest-indexed member, so a couple that straddles a
  boundary moves as a unit instead of being split by it.
* **Cross-region effects are deferred and ordered.** A region's work may post a
  scheduled tick only into the fresh block/fluid queue, which the *next* tick
  drains in canonical `(region, position)` order — the queues were already the
  engine's deferred channel, and the region path is what makes their order a
  property of the world rather than of a hash map's bucket layout. Everything a
  mob slice learns leaves through `MobTickReport` and is applied by the serial
  ordered merge: reports concatenated in region order (so the packet order does
  not depend on which lane finished first), children created on the tick thread
  with the next entity id (so ids do not either), and the survivors written back
  into their original slots so the population's order is what it was at tick
  start. What is *not* deferred is a write that crosses a region boundary inside
  one tick — a fire spreading into the next chunk, a leaf's neighbour notice, a
  blast: it lands atomically under the world's own lock, so whether the
  neighbouring region sampled that cell before or after it is timing-dependent.
  An arrow's hit is the same case one layer up: the damage lands under
  `g_mobs_mutex` and the hit's packets go out from the lane that landed it, so
  two arrows into one victim in one tick resolve in lane order rather than in
  population order. That residue is §5's, and it is bounded by the region.
* **Every population that owns a registry is sliced, not just the mobs.**
  Experience orbs and dropped items are partitioned by their own merge coupling:
  the orb scan's box-inflated reach and `ItemEntity.mergeWithNeighbours`'s
  `(0.5, 0, 0.5)` inflation are what the partition unions, bucketed by chunk, so
  a pair that could merge at tick start is never split by a region edge. Thrown
  potions and their clouds, arrows and the three thrown items, and primed TNT
  need no coupling — each reads blocks and the environment's target snapshot and
  reports its impact or blast to the serial merge. The slicer itself
  (`src/sim/region_entities.h`: `EntityClusters`, `make_entity_slice_plan`,
  `restore_entity_slices`) is shared, and ctest `region-entities` pins it: every
  entity exactly once, a coupled pair never split, the slice list in canonical
  order, and the restore an identity for a tick that removed nothing and exactly
  the erased entities otherwise. Each pass's per-slice reports merge in region
  order, which is what makes a batch's packet order, and the order a batch's
  blasts are applied in, a property of the population rather than of a lane. The
  projectiles' two draws (the critical roll, `startFalling`'s per-axis scales)
  come from the region's stream, so their flight is lane-count-independent like
  the mobs' AI.
* **The light drain's budget is two lanes' worth.** `tick_light` takes its
  `kLightChunksPerTick` chunks in the pending set's `(cx, cz)` order, relights
  each on the lane owning its region (a relight is a pure function of the 3x3
  blocks around its centre and writes only the centre's light, so neighbours are
  independent), then sends the packets in that same order after the phase. What
  it does not change is the budget: two chunks a tick, still.
* **What is deliberately *not* region-owned, and why.** The natural-spawn pass
  stays on the tick thread because it reads and *updates* one `SpawnState`: its
  per-category counts and potential-energy charges are running totals every
  candidate chunk answers against, so a per-region copy would let each region
  spend the whole cap and the merge could not put the cap back — the pass's
  outcome is a function of the chunk order vanilla walks. The weather *cycle* is
  one household's state and three whole-level broadcasts (its expensive half,
  the per-chunk precipitation sample, is region-owned), and the furnace/brewing
  loop is one shared live-container list. Those are serial commit points, not
  omissions.
* **One shared win, in both arms.** The chunk-owned passes both walk the same
  view square, and building it (reserve + copy + sort + dedupe of *players x
  (2d+1)^2* coordinates: 17,340 entries at 60 players) was most of a void-world
  tick. It was built twice per tick (once per pass) and is built once now, which
  is also what `ServerChunkCache.tickChunks` does: it collects the ticking chunks
  once and calls `tickChunk` on each, so both halves see the same set.

**What was measured.** Four 8 s soaks at 60 bots on a box shared with sibling
sessions, same binary for the pair (sha `c1d6da20`), recorded with the ambient
load (`bench/baseline/2026-10-14-i5-4570-*`):

| arm (`60 bots, stationary, void, vd8`) | lanes | ambient load | work avg | work peak | TPS |
| --- | --- | --- | --- | --- | --- |
| `PLUSMC_TICK_REGIONS=0` (serial) | – | 73.7 -> 61.4 | 0.88 ms | 1.69 ms | 20.00 |
| `PLUSMC_TICK_REGIONS=8` | 1 | 59.7 -> 55.3 | 0.84 ms | 2.05 ms | 20.00 |
| `PLUSMC_TICK_REGIONS=8` | 3 | 55.3 -> 78.5 | 1.43 ms | 7.54 ms | 20.01 |

The honest reading: **this configuration has nothing to parallelize.** The tick's
own work is 0.84-0.88 ms of a 50 ms budget (1.7%), so the split is inside the
noise and the three-lane arm is *slower* — at load 55-78 the barrier's wakeups
and the world store's own mutex (every block read in every lane goes through it)
cost more than the chunk work they hand out. The spread arm
(`...-spread64-...`, 60 bots at 64-block spacing) is worse than useless as a
measurement: its loaded window is dominated by the chunk-send path on the
session threads and by world generation, and the two records differ by 4x in
traffic because the second run re-streamed its view. What the records are good
for is exactly what they show — the arms are the same binary on the same box,
the parallel arms are *correct*, and the tick these configurations were supposed
to stress is not where their time goes. The two configurations where a region
split can pay — many players in a generated world, and a large mob population —
are exactly the ones this box could not take a quiet measurement of (the
generated arm's loaded window never reached 15 TPS at load 17-39); they are
recorded as not measured rather than as a win.

**The generated arm, with the drain kept out of the window (28 Oct).** The
first attempt at this cell had no settle beyond the stream, so its 8 s window
was the light drain of the just-sent columns, not the steady tick (218 ms of
work, 11.7 TPS, and the harness's "sim is the limit" note). Holding 30 s after
the join and measuring 20 s of steady state gives a readable cell at 60
stationary bots, generated seed 42, vd8, 322 distinct columns delivered:

| arm (`60 bots`, generated 42, vd8, 30 s settle, 20 s) | windows | work avg | work peak avg | TPS avg | TPS min |
| --- | ---: | ---: | ---: | ---: | ---: |
| `PLUSMC_TICK_REGIONS=0` (serial) | 20 | 19.93 ms | 40.622 ms | 19.658 | 13.94 |
| `PLUSMC_TICK_REGIONS=8`, 1 lane | 20 | 20.60 ms | 40.748 ms | 19.653 | 12.99 |
| `PLUSMC_TICK_REGIONS=8`, 3 lanes | 19 | 21.48 ms | 43.332 ms | 19.738 | 15.41 |

The steady tick is 19.93 ms of a 50 ms budget — the first generated-world cell
this file has that holds 20 TPS with 60 players — and the split is a *cost*
there too: 0.7 ms at one lane and 1.6 ms at three, with the barrier and the
store mutex again outweighing the chunk-owned work. That is the same verdict
the void cell reached at load 55-78, now on the configuration that cell could
not reach: not a win, and not because the box was busy. The records are the
`...-generated42-vd8-regions-{off,1lane,3lane}-20s.json` cells, taken at load
3.0-4.2 and 78-82% idle, and each is stamped busy by the gate's 2.5 load /
80% idle floor.

**Reproduce it.**

```sh
# the contract, server-free (a second)
ctest --test-dir build -R '^region-scheduler$' --output-on-failure
# the same-binary A/B: the serial arm, then the parallel arm at one and three lanes
PLUSMC_TICK_REGIONS=0 python3 bench/soak.py --bots 60 --seconds 8 --stationary          --json build/regions-off.json
PLUSMC_TICK_REGIONS=8 PLUSMC_TICK_THREADS=1 python3 bench/soak.py --bots 60 --seconds 8 --stationary --json build/regions-1lane.json
PLUSMC_TICK_REGIONS=8 PLUSMC_TICK_THREADS=3 python3 bench/soak.py --bots 60 --seconds 8 --stationary --json build/regions-3lane.json
# ...and the wire suite runs through the region path by default; the serial arm is
# the same binary with PLUSMC_TICK_REGIONS=0
ctest --test-dir build -R '^(mobs|random-tick-wire|weather-wire|fire-spread-wire|fluid-resume-wire|join)$' --output-on-failure
```

### Perf as a CI gate (landed): the idle half of §8, asserted by a test (ordered item 5)

§5's own bullet said why this did not exist yet: *"The harness is not a ctest … the
CI gate should be designed with the region-parallel sim (item 3) rather than before
it."* Item 3 has landed, so this is that gate — and it is deliberately the half whose
floors survive a shared runner. The loaded curve (movers, latency percentiles, the
per-chunk memory ladder) needs the bot driver and a quiet box and stays
`bench/soak.py`'s job; what a CI runner can hold is the accounting itself.

* **`tests/perf_gate_test.py`** (ctest `perf-gate`, `LABELS bench`,
  `RUN_SERIAL TRUE`) starts one idle server — no bots, no vanilla data, void
  world, `--metrics-file` (item 8's export, so the gate parses records instead of
  scraping the log) — and holds it against four floors from the checked-in
  record: spawn to the `listening on` line (`startup_s_max`; the plan's < 5 s),
  every window's `work_avg_ms` (`work_avg_ms_max`, well below §8's ~45 ms
  *sustained* ceiling because this is a regression detector and not a restatement
  of the target), the fraction of windows at or above `tps_min`
  (`tps_ok_fraction` — a loaded runner legitimately loses a window, it should not
  lose half), and the run's peak RSS (`rss_bytes_max`). Peaks, resync counts and
  the ambient load average are printed and **not** gated: a busy box spikes those
  legitimately, and a gate that fails on them is the flake generator §5 warned
  about.
* **The floors live in the record, not in the test.**
  `bench/baseline/2026-10-15-i5-4570-perf-gate-idle.json` carries `floors` and
  the `reference` numbers it was cut from; a missing or malformed record fails
  the gate loudly rather than skipping it, and re-cutting one is
  `perf_gate_test.py <binary> --record <path>` (which refuses to write a record
  from a run that fails its own floors). Loosening a threshold is therefore a
  reviewable change to the checked-in record instead of a silent edit inside a
  test.
* **It is box-independent by construction.** No bot driver, no soak window, no
  extracted Mojang data (CI's build job never extracts it), ~7 s of server time,
  and one environment knob: `PLUSMC_PERF_GATE_BASELINE` points the gate at a copy
  of the record, which is the test's own red-check hook. `ctest -LE bench` is the
  documented way to skip it on a box that cannot hold even generous floors, and
  `.github/workflows/ci.yml` runs the whole suite, so the gate lands in CI by
  being registered — no workflow change.

**Measured reference** (one build of the 15 Oct tree, ~7 idle one-second windows
at load average 14.8): startup **0.04 s** (0.03–0.17 s across the four verification
runs), work per tick **0.045 ms** average with a 0.65 ms peak, **19.93 TPS** mean
(min 19.67), **4.7 MiB** RSS, **0** resyncs — the same idle shape §4's baseline
table records (0.03–0.09 ms, 5 MB, 19.96 TPS). The recorded floors are ~200x the
measured tick cost and ~1000x the measured window count's headroom on the rate:
this gate is meant to fail on a *sustained* regression, not on one bad window.

**Red-checked before it was trusted.** With `work_avg_ms_max` mutated to 0.001 ms
the gate fails and names the row (`work_avg_ms 0.057 exceeds the floor 0.001 ms
(window uptime_s=1)`); with `tps_min` at 25 it fails on the rate; and a missing
record fails with the re-cut instruction rather than passing vacuously.

### The loaded half: sixteen clustered movers, and the ratio a busy box cannot move (ordered item 0)

The idle gate cannot see the failure that mattered most this week: a server at
20 TPS with nobody moving that collapses when its players walk together (the
write-path fan-out, `docs/WRITE_PATH.md`). `tests/perf_gate_loaded_test.py`
(ctest `perf-gate-loaded`, same `bench` label, `RUN_SERIAL`, ~14 s) is that arm:
sixteen real protocol clients cluster on one spot and keep walking for 12 s while
the `--metrics-file` export is sampled, then the server's shutdown report is read
for the chunk-sharing counters.

Its floors are deliberately two different kinds of thing, because only one kind
survives a shared runner:

* **Loaded windows** (`windows_min`, `tps_min`, `tps_ok_fraction`) and
  `work_avg_ms_max` — the latter is §8's own "mspt never sustained above ~45 ms",
  the only absolute ceiling that is honest without a quiet box to calibrate a
  tighter one on. Peaks, RSS and the ambient load are printed and not gated.
* **Two sharing ratios, read from the server's own log.** `reuse_min` (chunk
  sends served from bytes another connection built) and `frame_share_min` (those
  served from a *shared compressed frame*). Ratios of sends do not move with
  ambient load, and the frame share is the one that catches "compression is back
  in the recipient loop": with `PLUSMC_CHUNK_FRAME_CACHE=0` the total stays at
  89.6 % (a body hit takes over) while the frame share is exactly 0.0 %, so a
gate on the total alone would pass the regression it exists to catch. That
  asymmetry was measured, not assumed, before the second floor was added.

**Measured reference** (16 clustered movers, vd 4, 12 s, flat world, load 3.8-5.6
across three runs): work per tick **4.0–6.3 ms** average with a 29.7–52.4 ms peak,
**20.0 TPS** mean (min 19.7), **82–84 %** chunk reuse of which **78–81 %** were
frames, **38–43 MiB** RSS. The recorded floors are ~7x the measured tick cost and
~0.5x the measured frame share, so it fails on a structural regression rather
than on a busy window.

**Red-checked both ways.** `reuse_min` mutated to 0.99 fails and names the row
(`chunk reuse 84.3% (41 bodies + 1051 frames of 1296 sends) is below the floor
99%`); `PLUSMC_CHUNK_FRAME_CACHE=0` — a real regression, not a threshold edit —
fails on `frame_share_min` with `only 0.0% of chunk sends were served from a
shared compressed frame`. A missing vanilla data root **skips** (exit 77, ctest
reports it as skipped) because a client cannot join without the client config
assets; the first version of this gate "passed" 0-of-16 joins against an absent
root and that is recorded here as the reason the skip exists. A box too loaded
for sixteen clients to join is not that case: once the data root is present,
that run fails rather than skipping, so a loaded runner is a red gate to redo
rather than a quiet pass.

**What it still does not claim:** a calibrated mover curve. Turning "118.9 ms at
200 clustered movers" into a threshold still needs a quiet box and a baseline cut
on it; this gate holds the structure and the plan's sustained ceiling and prints
the rest for a human.

### The mob tick's hot paths (landed): two id lookups and one table walk, digest-identical

Two changes to the mob tick, both of them work removed rather than work
rearranged, and both checked for *identical simulation* before they were kept.

1. **Mate and parent lookup is now a table probe, not a population scan.** Every
   in-love cow resolves its mate and every baby resolves its parent, and both
   were `for (Mob& m : mobs) if (m.entity_id == id)` — O(mobs²) per tick on a
   full server. `MobIndex` (`src/world/mob.cpp`) is built once per `tick_mobs`
   call over two flat vectors (open addressing, `entity_id + 1` so a zero word
   is an empty slot, cleared by `build` so the steady state allocates nothing)
   and is handed to `breed_step`/`follow_parent_step`. The population's order is
   stable for the whole tick — `tick_mobs` erases the dead only at the end — so
   a stored slot stays valid, and a duplicate id keeps the first slot, which is
   what the linear scan returned. It threads the container rather than caching a
   pointer across ticks, because a saved-and-loaded population reorders.
2. **The pathfinder resolves one node slot per expansion, not two.** The A*
   loop did `find(cell)` and then `set(cell, node)` on the same cell — two walks
   of the same probe chain, eight times per expansion. `find_or_insert` returns
   the slot and says whether the search had reached it, so an expansion is one
   walk (the caller skips the write when a cheaper path already owns the cell).
   The growth check moved with it and is unchanged in effect.
3. **The two animal scans are box queries again, not population scans.**
   `BreedGoal.getFreePartner` and `FollowParentGoal.canUse` are
   `level.getEntitiesOfClass` in vanilla, answered from the level's *sectioned*
   entity storage; the port read every mob for each query. The second is the
   expensive one: `FollowParentGoal` drops the parent as soon as it walks inside
   three blocks, then has to find it again on the next full selector tick, so a
   pen of babies and parents re-scans the population every other tick. `MobGrid`
   (`src/world/mob.cpp`) buckets the population into 8-block cells once per
   `tick_mobs` call — a counting sort over reused vectors, so the steady state
   allocates nothing — and answers the same query from the buckets it touches.
   The candidate *order* changes, so both scans now resolve a tie the way the old
   loop did: on the later population index.   Below 80 mobs the grid is not built
   at all (the linear scan is cheaper than the rebuild, and it is the exact
   live-position scan the digest corpus pins) — and a build with
   `PLUSMC_MOB_GRID_OFF` asks for that scan at any population, which is the A/B
   arm below; above it the query is widened a block, because the buckets hold
   the positions from the start of the tick and a candidate that walks into
   range mid-tick is found on the next one.

**Equality first.** A deterministic harness ticks the probe's `follow` scene and
hashes every mob's id, position (to 1e-6), goal and parent id after every tick:
80 mobs for 1200 ticks and 200 mobs for 600 ticks hash **identically** before and
after (the same check style as the pathfinding digest test), and a 4000-search
`find_path` benchmark over a wall world hashes the same 87,085 path cells with
the same per-search `reached` count.

**Cost, on a box this document already calls loaded** (sim, bots and other
builds share it; medians of six interleaved pairs, `bench/mob_tick_probe.cpp`,
400 mobs / 20 players / 3000 ticks): the `follow` scene went from a median
**5893.5 ms to 5501.2 ms** (best pair 5092.8 → 4609.2, about **7 % median / 10 %
best**). The pathfinder change is **within the noise** of a 4000-search
microbenchmark (510.2 → 504.9 µs per search in one pair; later pairs overlapped
while other builds ran) and is kept for the removed lookups, not for a claimed
win. The honest statement is: the O(n²) lookup is gone, the follow scene's cost
drops by roughly the share that lookup held, and nothing about the path
computation changed.

The grid is the large one, measured as a same-binary A/B: `kMinPopulation` is
what switches it on, so the *linear* arm is the same translation unit with the
threshold raised. Three runs per arm, `bench/mob_tick_probe.cpp` at 400 mobs
(800 in `follow`, which adds a parent per baby), 600 ticks, 20 players, all with
`tail -5` of the same probe: **follow 5785 / 5103 / 5148 ns per mob-tick on the
linear arm against 1314 / 1751 / 1426 on the grid arm (3.4–3.9×)**, and **mixed
2265 / 2231 / 2161 against 1595 / 1333 / 1264 (1.5–1.7×)**. `idle`, `stroll` and
`chase` are unchanged (within 5 %), which is what should happen: no animals, no
scan. The absolute numbers are from a box at load average 40–60 and are only
comparable to each other, not to the quieter table above; the ratio is not.

**Where the switch sits.** The threshold itself was a round number until it was
measured. The same translation unit was built twice with only `kMinPopulation`
changed — 0 and a million — and the probe's `follow` scene run at exact animal
populations from alternating processes: one pass per process, ticks sized so a
pass takes about a second (120 000 at 32 animals down to 30 000 at 128), nine to
forty-two paired repeats per population, so drift and load hit both arms alike;
80 was later repeated on a quiet box with passes of about four seconds. The
figure is the median of the per-pair ratios, `grid / linear` (below 1 means the
grid is cheaper):

| animals | 32 | 64 | 80 | 96 | 128 |
| --- | --- | --- | --- | --- | --- |
| grid / linear | 1.14 | 1.03 | 0.94 | 0.93 | 0.89 |
| pairs the grid won | 2/9 | 9/20 | 28/42 | 18/29 | 7/9 |

At 32 the grid is 14 % slower and wins two pairs in nine — the population is
shorter than the ~50 candidates a dense neighbourhood returns, so the rebuild is
paid and nothing is saved. 64 still loses in most pairs (nine of twenty win).
From 80 the pairs favour the grid, so `kMinPopulation` moved from 96 to **80**.
The honest reading of the 80 and 96 rows is that they are the same within noise
(0.94 against 0.93): the switch belongs at the first population whose pairs
reliably favour the grid, not at a value between two indistinguishable points.
80 was first taken while the box sat at load 270 from other builds, so its
absolute milliseconds mean nothing — which is why it was repeated on a quiet box
at load 5–6: eleven pairs read **0.92** and the next eleven read **1.05**, a
coin-flip that is exactly what the pooled 28 of 42 describes, while 64 stayed a
loss in both. The gain at 80 is therefore real but small (a few per cent); the
unambiguous win only starts at 128 (11 %, seven of nine). The digest corpus is
unaffected: its scenes hold 48, 60, 40, 40, 64 and 120 animals, none in 80–95,
so every scene runs the arm it ran before and the pin below stays the pin.

`mob-digest` now pins **`6a0ddc0240aba893`**: the corpus gained a sixth scene,
`pen` — forty in-love pairs and forty calves, 120 animals, the only scene past
the switch, so both animal scans run through the buckets — and the
aggregate was read twice, once with the grid on and once with `kMinPopulation`
raised so the same corpus ran the old population scan. The two numbers were
identical, which is the point: the pen is where the grid's tie-break (later
population index) and its one-block widen are pinned as answers, not argued.
The five scenes that existed before it read the same per-scene digests they did
with the grid off — no animal in them reaches 80, so the switch never fires — and
their previous aggregate `a95145b12f6ea800` is the value the earlier slices pin
in `docs/PHASE4.md`.

**The pen A/B, and the target that runs it.** The scan arm is a build: CMake
compiles `src/world/mob.cpp` a second time with `PLUSMC_MOB_GRID_OFF` and links
that object into a second copy of the digest test
(`plusmc-mob-digest-test-scan`), so `MobGrid` never builds in it and the scan
answers at every population. It is deliberately not an environment variable —
the grid is a production tick path, and a deployed server should have nothing to
turn it off with; `tick_mobs` reads no environment. `ctest -R mob-grid-ab` runs
`tools/check_mob_grid_ab.py` over both binaries, compares every per-scene digest
and the aggregate, and fails on a difference *and* when the binaries do not
report different arms (`mob-digest` prints which one it is), so a define that
stopped being honoured cannot pass as an equivalence. `pen` holds 120 animals,
so the shipped binary builds the grid (the scene spans 72 buckets, well inside
`kMaxCells`) while the scan binary cannot. Both read `pen`
**`bc6971e0f2d1d624`** and the aggregate **`6a0ddc0240aba893`**; the five smaller
scenes agree too, as they must: none of them reaches 80, so they run the scan in
either arm and it is `pen` that carries the claim. The numbers were first read
the long way, from a second build of a copied tree with the constant raised; the
target reads the same table in about a second. That binary is excluded from the
default build (`EXCLUDE_FROM_ALL`), so an ordinary build compiles `mob.cpp`
once, as it always did; asking for it is one target
(`cmake --build <dir> --target plusmc-mob-digest-test-scan`), and until it has
been built `ctest -R mob-grid-ab` reports skipped rather than passed. CI's build
job asks for that target before the suite, and a guard step then fails the job
if the test still reports skipped, so a green gate always means the arms were
compared; the skip belongs to a local tree that has not asked for them.

### The point biome query stops rebuilding the density graph (27 Oct)

`sample` of the tick during a 40-bot join put **2,131 of the main thread's 4,683
samples in `tick_world`**, and 2,130 of those under `spawn_for_chunk` →
`spawn_category_for_position` → the spawn environment's `biome_name` →
`MemoryWorld::biome_name_at` → `WgOverworldGenerator::biome_at_quart` →
`climate_target_at_quart` → `WgDensityGraph::wrap_new`, with `operator new` in
the stacks. The point query was building a fresh marked graph — the whole
8,000-node wrap walk plus its cache arrays — for **every** biome question, and
natural spawning asks one per candidate position. `MemoryWorld::biome_name_at`
also held its world mutex across the sample, so the whole store was serialised
behind it.

A point query does not need the chunk caches. `flat_cache`/`cache_2d` answer at
the cell origin a quart-aligned query sits on, and `cache_once`,
`cache_all_in_cell` and `interpolated` already fall through outside a chunk
(`WgDensityGraph::compute`), so a marker-transparent graph gives the same six
numbers. That graph depends only on the seed: it is now built once per thread
(`PointClimateGraph`, `worldgen_chunk.cpp`) and reused, and the unstored
column's answer is computed outside `mu_` because the generator is immutable and
no graph is shared. `PLUSMC_BIOME_POINT_GRAPH=pre` is the same binary's
per-query arm.

Microbenchmark, one seed, 40,000 point queries, process CPU time and three
repetitions per arm (a scratch probe linked against the pre-change and
post-change `libplusmc-core.a` in one sitting — the box was busy, so wall time
was not usable):

| arm | CPU / query |
| --- | ---: |
| `pre` (marked graph per query) | 16.0, 16.1, 15.9 µs |
| shipped (one graph per thread) | **12.2, 12.1, 12.1 µs** |

**1.32x, 24% less CPU per query.** The remaining 12 µs splits into **8.9 µs of
climate sampling** and **~3.2 µs of `wg_select_biome`'s RTree search** on the
same probe, which is where the next win in this path would have to come from.

What the values rest on: `plusmc-biome-map --seed 42 --origin -256 -256
--blocks 512 512 --y 63` renders a **byte-identical PNG** (16,384 point queries,
`41348d65c4aa1f32f35c8796df08102e` both arms), and `ctest -R worldgen` now asks
`biome_at_quart` for **all 1,536 quart cells of both server-dump chunks** (3,072
queries, every y band included) instead of the first three, checking each against
the game's own biome row. The same test pins `point_climate_graph_builds()`'s
delta at **at most one** for those 3,072 queries; the per-query arm builds 3,072.

**What this is not.** No tick-time number is claimed. The 20-bot stationary cell
this session could take read 1.1 TPS and 1,352 ms of work per tick at load 8–9
(a Minecraft client and the desktop were using the box), so it measures the box.
The *volume* it exposed is the larger lever and is not changed here: that cell
logged 2.6M biome queries in 27 s (1.8M memo misses), because
`collect_spawn_chunks` scans the 8-chunk spawn square around every player while
only the streamed view (4 chunks in that cell) is stored — so the ring the store
does not hold answers from the generator on every attempt. Restricting the candidates to columns the store
actually has would be vanilla's entity-ticking test, but it changes where mobs
spawn, so it is a behaviour decision rather than a free optimisation.

### Natural spawning asks the store, not the generator (27 Oct)

Vanilla's `ServerLevel.canSpawnEntitiesInChunk` is the chunk map's
`FullStatus.ENTITY_TICKING` test: a chunk nobody has loaded cannot tick, so it
cannot spawn. This port answered `can_load_chunk` instead, which is true for
every position a generator world can fabricate — so the pass walked the whole
8-chunk spawn square around each player even when the view held a fraction of
it. The predicate is now `WorldInterface::has_stored_column`: the same question
the stream path asks, answered from the store's own map (at the time a disk
world still answered the default `has_chunk` there — the two disk-world sections
below measure what that cost, and then land the residency override).
`PLUSMC_SPAWN_STORED_ONLY=off` is the same binary's old `can_load_chunk` arm.

The isolated spawn pass, one player, view distance 2 (25 stored columns), the
same 50 ticks and the same per-chunk RNG seeds in both arms, a scratch probe
against the current core library:

| arm | candidate chunks | spawns (50 ticks) | spawns from the unstored ring | CPU per tick |
| --- | ---: | ---: | ---: | ---: |
| `can_load_chunk` (old) | 193 | 14 | **0** | 23.1, 23.1 ms |
| `has_stored_column` | 25 | 13 | **0** | **0.33, 0.33 ms** |

**~70x less spawn-pass CPU**, and the unstored ring never produced a mob in any
run: those attempts drew a surface height of `min_y` (an unstored column reads
as air), landed at y = -63 and failed the placement rules — 193 candidates of
climate sampling for zero spawns. The stored area's own rate is 13-14 spawns per
50 ticks across the two arms, so nothing that could spawn was lost.

Whole-server A/B, three alternating pairs of 20 stationary bots on generated
seed 42 at view distance 4 for 20 s, `--mobs`: work per tick was 1,040.6 /
1,298.0 / 1,166.5 ms on the old arm against 1,137.1 / 1,171.9 / 1,120.5 ms on
the new one — medians **1,166.5 against 1,137.1 (−2.5%)**, loaded TPS 1.06
against 1.14 (of 20), and RTree memo misses 1.61M against 1.46M. The cell is
generation-bound (600-670 columns a window) and the box was at load 6.8-7.2 (a
Minecraft client and the desktop), so the 2.5% is **not** claimed as a tick-time
win; the memo count is the load-insensitive direction. At view distance 8 the
spawn square and the view are the same 289 chunks, so this changes nothing
there; it is a low-view-distance win.

`spawn-wire` (24.4 s), `mobs` (100.6 s), `mob_spawn` and `worldgen` are green on
the new predicate.

### The same predicate against a disk world (27 Oct)

`--world` is the other backend, and `AnvilWorld` does not override
`has_stored_column`: the default answers `has_chunk`, whose
`cached_chunk_locked` **loads** a column it does not hold (`load_locked`, which
reads the region file and caches the result) and then answers. On a disk world
the stored-column predicate is therefore not a residency test at all — it is
`can_load_chunk` minus the ~400 KiB copy — and the two arms are expected to be
the same pass. That is what the soak says.

**The world is real, not generated.** `plusmc-gen-custom-world --chunks 24`
authors 576 columns of plain, lake, mesa, trees and a cave, and a scratch script
re-filed them at chunks -8..15 — patching each record's `xPos`/`zPos` inside the
deflated NBT, because the loader refuses a record whose NBT coordinates disagree
with the slot it is filed under (`anvil.cpp`, "header lied"). The first attempt
without the patch read every column as absent and the pass refused all 51,396
candidates of its first smoke run, which is how the requirement was found. The
bots join at the world spawn, chunk (0,0), so the whole 17x17 spawn square is on
disk: 289 real columns across four region files and no generation anywhere.
Every arm got a **pristine copy** of the world, because a run saves light and
`<world>/mobs.dat` on shutdown — a second smoke run against the same directory
began with the first run's 72-mob population and spawned nothing.

The pass now reports itself: `natural spawn: N mob(s) from P pass(es), C
candidate chunk(s): T tickable, R refused` is a shutdown line
(`src/server/session.cpp`, printed by `main.cpp` beside the entity relays), and
`bench/soak.py` parses it into the record. Six runs — 20 stationary bots, view
distance 4, 20 s loaded window, `--mobs`, arms alternating (on/off, off/on,
on/off). Each row is one run's own record; the arm in the first column is read
from its `server_env`.

<!-- check:numbers
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-on-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-on-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-on-r3.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-off-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-off-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-off-r3.json
-->

| run | mobs created | candidate chunks | refused | work per tick | loaded TPS | RSS peak | server CPU |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| on r1 | 74 | 92,286 | 0 | 3.21 ms | 20.00 | 68.9 MB | 3.38 s |
| on r2 | 78 | 92,490 | 0 | 3.55 ms | 20.02 | 69.3 MB | 3.40 s |
| on r3 | 76 | 92,889 | 0 | 3.09 ms | 20.02 | 69.0 MB | 3.31 s |
| off r1 | 82 | 91,878 | 0 | 3.00 ms | 20.01 | 69.2 MB | 3.41 s |
| off r2 | 79 | 92,694 | 0 | 3.06 ms | 20.00 | 68.8 MB | 3.33 s |
| off r3 | 76 | 89,847 | 0 | 3.40 ms | 19.96 | 69.1 MB | 3.25 s |

**Spawn rate and tick cost hold.** Medians: 76 against 79 mobs created, 3.209
against 3.057 ms of work per tick (the six runs span 3.00-3.55 ms, so the arms
overlap), 20.0 TPS on both, ~3.3 s of server CPU per run on both, and the same
mob-relay traffic (~7,900-8,500 payloads, 20 peak viewers). The 74-82 mobs are
the category cap being filled, not a per-second throttle: the population
saturates in the first seconds and the pass then runs against it, so the totals
are "time to fill" and the arms fill together.

**And the restriction never fires there.** Refused is 0 in all six runs, so both
arms walk the same 289-candidate square and both pull the same non-streamed
columns into the LRU. That pass *is* the tick on this world: ~200 candidate
answers per tick are ~2.5 ms of the 3 ms, and RSS climbs from 7 MB to a ~69 MB
peak as the square is loaded (the streamed view alone is 81 columns). The change
stays a generated-world win, exactly as the section above measured it. Giving the
disk backend the same 81-of-289 square would mean answering **residency** —
`AnvilWorld::has_stored_column` from the cache without `load_locked` — which is a
behaviour change (it decides what a disk world's spawns may see); the section
below lands it and measures it.

**The counters discriminate.** The same line on a generated world (`--generated
42`, 20 bots, view distance 4, 10 s, box at load 8.9) reads `22 mob(s) from 17
pass(es), 3,454 candidate chunk(s): 1,871 tickable, 1,583 refused` — 46% of the
geometric square refused there against 0% on the disk world. That contrast is the
whole difference between the two backends' answers to the same predicate, and it
is why the generated-world win above is real while the disk world is parity.

**Not claimed:** no absolute per-tick number survives this box (CPU 20% idle,
load ~6, a Minecraft client and the desktop on it). The arms are paired and
alternating and each got an identical pristine world, so only the difference is
being read; the records carry each run's own `ambient` sample.

### The disk store answers residency (27 Oct)

This section's predecessor ended on the lever it exposed: on a disk world the
stored-column predicate answered `has_chunk`, which *loads* a column it does not
hold, so the pass still walked - and pulled in - the whole 8-chunk square.
`AnvilWorld` now overrides `has_stored_column` with the residency question: an
LRU residence or the shared dirty object, never a load (`world/anvil.cpp`). That
is what vanilla's `FullStatus.ENTITY_TICKING` means for this store - the columns
the view has loaded, not what the region file could produce.
`PLUSMC_ANVIL_STORED_RESIDENT=off` is the same binary's old lazy answer, and
`tests/world_light_test.cpp` pins the semantics: on-disk-but-not-resident is
false and asking twice does not load it, `has_chunk` does (it is resident
afterwards), a cached miss stays false, and a dirty column is held.

The same composed world and harness as the section above - one pristine world
per arm, arms alternating (resident/lazy, lazy/resident, resident/lazy) - six
runs of 20 bots, view distance 4, 20 s loaded window, `--mobs`:

<!-- check:numbers
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-resident-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-resident-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-resident-r3.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-lazy-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-lazy-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-diskworld-vd4-lazy-r3.json
-->

| arm | mobs created | candidate chunks | refused | work per tick | loaded TPS | RSS peak | server CPU |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| resident r1 | 81 | 88,011 | 34,763 | 2.56 ms | 20.00 | 65.2 MB | 3.75 s |
| resident r2 | 71 | 89,679 | 32,060 | 2.20 ms | 20.01 | 65.6 MB | 3.30 s |
| resident r3 | 76 | 89,625 | 33,979 | 2.79 ms | 20.01 | 65.5 MB | 3.45 s |
| lazy r1 | 73 | 89,430 | 0 | 2.77 ms | 20.02 | 69.3 MB | 3.51 s |
| lazy r2 | 82 | 90,254 | 0 | 2.60 ms | 20.02 | 68.9 MB | 3.66 s |
| lazy r3 | 72 | 92,907 | 0 | 3.15 ms | 20.01 | 68.7 MB | 3.58 s |

**Spawn rate holds; the tick is cheaper in every pair.** The residency arm
refuses ~38% of the square (32,060-34,763 of 88,011-89,679 - the view ring plus
the relight's 3x3 inputs, ~120 columns at view distance 4) and still spawns
81/71/76 mobs against the lazy arm's 73/82/72: overlapping ranges, medians 76
against 73, so nothing systematic is lost, and the counts are the cap filling in
both arms. Work per tick is lower in all three pairs - 2.56/2.20/2.79 ms against
2.77/2.60/3.15 ms, medians **2.56 against 2.77 (-7.6%)** - and the RSS peak is
65.2-65.6 MB against 68.7-69.3 MB (last sample 36.3-38.5 MB against 42.0-42.3
MB). TPS is 20.0 on both sides; server CPU spans 3.30-3.75 s a run on the
resident arm against 3.51-3.66 s on the lazy one, which is the one number whose
pairs disagree in sign, so nothing is claimed of it.

**Why the memory delta is only a few MB.** This authored world's columns are
small: a probe loading the whole 17x17 square through `AnvilWorld` finds 289
columns present at ~21 KB estimated each - 6.2 MB estimated and 11.1 MB of RSS
for the square - so the ~170 columns the lazy arm pulls in beyond the resident
ring are single megabytes here. A vanilla overworld column is ~400 KB, where the
same square is tens of megabytes. The work number is the one that does not depend
on how the world was authored; the RSS direction is real but world-dependent.

The pass's *candidates* are unchanged - the geometric square is still 289 a
player and the global cap still scales by it - only the part of it the world
agrees to tick shrank to the resident set, which is the set vanilla would tick.

**Box and limits:** CPU 51-63% idle, load 8-17 for the six runs (the desk was
busy), so no absolute tick number is claimed; the arms are paired and every run
got an identical pristine world.

### The residency answer on a real world: full-size columns, and the leaf load it had to step around (27 Oct)

**What the authored world could not answer.** Every disk-world number above sits
on a world `plusmc-gen-custom-world` authored: 21 KB columns of plain/lake/mesa
terrain. A played-in column is a different shape — the captured vanilla column
at `tests/fixtures/ow3region` chunk (-2,-1) estimates 57.6 KB — so whether the
residency answer still pays on a real column was still open. The tree holds no
client-generated region larger than that one chunk, so the world came from the
engine's own generator: `tools/gen_real_world.cpp` (new target
`plusmc-gen-real-world`) writes the `WgOverworldGenerator` that `--worldgen`
serves — the one parity-checked against the dumps in `tests/fixtures/worldgen` —
out as Anvil region files: 625 columns (±12 chunks, the 17x17 spawn square
centred on chunk (0,0) so the bots join in the middle of the authored region),
every column relit so it carries the light arrays a played-in column carries.
Per column: **39.1 KB estimated**, against the authored world's 21 KB and the
captured vanilla column's 57.6 KB, and 6.7 KB compressed on disk. The write-out
is reproducible: the landed tool at `--seed 48 --radius 12` rebuilds the world
the records below were taken on byte for byte (all four region files SHA-256
identical, `level.dat` identical).

**The generator hands out every leaf decaying, and that is why the measured
square is treeless.** A probe of the generator itself, no disk in the loop:
seed 42's 5x5 chunks hold 13,509 leaves, **all at `distance=7`** —
`level.setBlock` is what vanilla's worldgen places a tree through, so the leaf
distance walks out from the trunk as the feature lands, and this generator
writes the default state instead. Handed out that way every leaf is
`leaves_decaying` by the engine's own rule (`world/leaves.cpp`: not persistent,
distance 7), its random tick drops it, and every neighbour notification
schedules a distance recompute that re-notifies whether or not it wrote a new
value — the standing schedule load `docs/PHASE3.md` already records for a canopy
whose log is gone, applied to a canopy that never had one. Served to 20 bots at
view distance 4 (one pristine world per arm; the second run is the same world
after the tool's `--settle-leaves` brought the distances to their fixed point —
321,601 leaves, 264,122 writes on the first pass and 0 by the seventh, with
4,454 leaves no log reaches within 7):

<!-- check:numbers
bench/baseline/2026-10-27-i5-4570-20bots-loop-forestworld42-vd4-raw-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-forestworld42-vd4-settled-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-resident-r3.json
-->

| leaf state served | loaded TPS | work per tick | clientbound packets | RSS peak |
| --- | ---: | ---: | ---: | ---: |
| as generated | 0.49 | 2,430.4 ms | 3,931,261 | 54.7 MB |
| settled to fixed point | 1.57 | 987.0 ms | 2,902,228 | 52.1 MB |
| settled at generation, unchanged recompute skipped | 19.97 | 17.01 ms | 580,475 | 52.6 MB |

All three are 20 s windows (the first with `--mobs` off, so the spawn pass is not
a candidate for the cost). The profile is unambiguous: the main thread
spends 57% of its tick in `leaves_scheduled_tick` -> `broadcast_block_update` (a
block update written to each of 20 viewers), and the window is still *climbing*
rather than settling — the distance-7 leaves drop,
each drop reschedules the canopy around it, and the per-second samples run 0.25
-> 1.19 TPS. This was a worldgen divergence, not the store's business — it is
fixed at the source now (*Fixed since* just below); what it meant then was that a
forested square could not carry that A/B, because the number would have been the
leaf machinery's. It carries one now — the table's third row and the forested
A/B in the same section.

**Fixed since: the distance settle.** The generator now lands the distances at
generation. `decorate_generated_chunk` ends with
`settle_generated_leaf_distances` (`world/leaves.cpp`), the same
`LeavesBlock.updateDistance` rule the scheduled tick uses, relaxed to its fixed
point over the column it just decorated, and the decorated stage runs it again
after the structure pieces, so a canopy a piece writes next to is settled too.
The same probe on this tree reads seed 42's 5x5 chunks as 13,057 leaves — not the
13,509 above, because the placer itself moved since (`docs/WORLDGEN_PARITY.md`)
— of which 12,934 sit at the distance the rule gives them and **123 (0.94%)**
stay at 7 because no wood reaches them *through leaves* within the decay
distance. That residual is the rule's own answer rather than the generator's
default: those are exactly the leaves vanilla's random tick drops, and this
engine's drops them now from a canopy that is otherwise not decaying.
`tests/worldgen_feature_test.cpp` asserts it, with a breadth-first walk of its
own over a generated square: every leaf the rule can anchor is settled, and 7 is
left only where nothing can anchor it. Cost at seed 42, median of nine columns on
this box: **~30 ms** per canopy column against ~80 ms for the whole column, ~700
leaves rewritten on a fresh canopy and a ~3 ms confirming sweep. The feature
golden was regenerated with the change and is 585 cells of leaf `distance` and
nothing else, plus the two cells and two ledger fields the tree already owed (a
leaf where a trunk now is, and `blocks_placed` +22 and +12 in the two warm
chunks).

The runtime half the settle could not close has since landed: `leaves_scheduled_tick`
now skips the write *and* the neighbour update when its recompute yields the state
the leaf already had, which is vanilla's own no-op (`LevelChunk.setBlockState`
returns null for an unchanged state, so `Level.setBlock` skips both —
`docs/PHASE3.md` records the rule and the citation). The block-tick golden is the
pin: its `blob` run — two adjacent leaves whose log is gone — used to reschedule
each other forever and now drains at tick 7 (`due` 7, `endPending` 0, no `due` row
in ticks 8-10), while `trunk` is byte-identical and `wood` loses exactly one
unchanged write and the dispatch it used to cascade into. So a generated canopy
now *starts* settled instead of decaying, and a canopy that is notified settles
instead of re-notifying: the leaf machinery is no longer a standing load.

**The first served arm of this table was not a world.** The row that used to sit
there read 20.01 TPS and 1.181 ms, and it was taken on an empty directory: the
rebuild it was meant to serve was cut off mid-generation (the tool writes its
region files at the end), so the server received 81 air chunks — 1,104 B per
chunk body against **63,042-63,565 B** for the same square's real columns (the
two older rows). Its 426,780 packets and 25.4 MB peak were the void's too, and so
was the spawn line that looked like an open question (0 mobs, every candidate
refused, because there was no block to spawn on).

**The measured arm (28 Oct).** Seed 42's square rebuilt and served whole — 625
columns, 20 bots, view distance 4, 20 s, `--mobs`, the resident store arm — reads
**19.97 TPS at 17.01 ms of work per tick** in the least-contended of its six
resident arms (17.0-35.0 ms, median 25.12, over the six; 18.88-20.06 TPS), with
580,475 clientbound packets and a 52.59 MB peak. The tick is 34% full against the
second row's 1,974%. What is left in it is not the leaf paths: the same square
with the spawn pass off reads 15.91 ms, and a 4 s sample of a stationary 20-bot
window puts 27 samples in the random-tick pass and 1-2 in `leaves_random_tick`,
against 573 in `compute_chunk_light` across the lanes. The canopy is a normal
block again.

The square the 27 Oct A/B below measured is therefore **treeless**: seed 48's ±12 chunks are
desert/badlands at the surface (the generator's own biome stage over the square
reads 37,794 desert and 19,104 badlands quart cells at the surface band, plus a
river and a warm-ocean corner), and its ±8-chunk spawn square holds **no leaves
at all** — the 179 leaves the whole region holds sit in the outer ring. A probe
on that world reads 20.0 TPS at 2.8-8.3 ms of work per tick with 72 mobs
created, so what is left is the disk store and the pass. The terrain is
untouched real terrain: sand, terracotta, the river, the caves under them.

**The A/B: six pairs, each pair run in both orders.** Same harness as the two
sections above — one pristine world copy per arm, 20 bots, view distance 4, 20 s
loaded window, `--mobs` — except that the first three pairs run
resident-then-lazy and the three *rev* pairs run lazy-then-resident, because the
resident arm being ahead on every number is also what an order effect looks
like. It is not one: swapping the order does not move the signs. Twelve runs,
one record a row, the arm read from each record's own `server_env`:

<!-- check:numbers
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-resident-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-resident-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-resident-r3.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-lazy-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-lazy-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-lazy-r3.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-resident-rev-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-resident-rev-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-resident-rev-r3.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-lazy-rev-r1.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-lazy-rev-r2.json
bench/baseline/2026-10-27-i5-4570-20bots-loop-mobs-realworld48-vd4-lazy-rev-r3.json
-->

| run | mobs created | candidate chunks | refused | work per tick | loaded TPS | RSS peak | server CPU |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| resident r1 | 70 | 90,672 | 54,183 | 4.325 ms | 20.004 | 46.0 MB | 3.54 s |
| resident r2 | 70 | 90,468 | 52,733 | 3.867 ms | 20.006 | 46.3 MB | 3.37 s |
| resident r3 | 71 | 91,896 | 54,101 | 4.449 ms | 20.018 | 46.0 MB | 3.36 s |
| lazy r1 | 73 | 88,836 | 0 | 4.650 ms | 20.009 | 54.8 MB | 3.96 s |
| lazy r2 | 73 | 89,253 | 0 | 5.172 ms | 19.966 | 55.3 MB | 4.05 s |
| lazy r3 | 71 | 90,885 | 0 | 4.883 ms | 20.017 | 55.1 MB | 4.16 s |
| resident rev r1 | 70 | 90,459 | 53,505 | 4.628 ms | 20.019 | 46.1 MB | 4.16 s |
| resident rev r2 | 73 | 89,448 | 52,898 | 4.527 ms | 20.004 | 45.9 MB | 3.72 s |
| resident rev r3 | 73 | 91,080 | 53,808 | 3.460 ms | 20.027 | 45.9 MB | 4.18 s |
| lazy rev r1 | 71 | 89,865 | 0 | 7.285 ms | 19.993 | 55.1 MB | 4.90 s |
| lazy rev r2 | 72 | 91,080 | 0 | 5.620 ms | 20.014 | 55.3 MB | 4.72 s |
| lazy rev r3 | 75 | 88,038 | 0 | 4.576 ms | 20.030 | 55.1 MB | 4.90 s |

**Everything the small-column sections found holds here, and now the memory
difference arrives.** Refused is 52,733-54,183 of 89,448-91,896 candidates in the
six resident runs (58.3-59.8%, against 38% on the authored world: the LRU holds
the view ring and the relight's inputs, so a bigger column puts more of the
square outside it) and 0 in every lazy run. The spawn rate the pass yields is
within a few mobs of parity — medians 70.5 against 72.5 mobs created, ranges
70-73 against 71-75, and the same category cap filling in both arms. It is not
exactly parity: four of the six pairs put the resident arm 1-3 mobs lower, one
ties and one is +1, which is what a pass that skips a non-resident chunk would
look like at the margin — but that is also the scale of the run-to-run spread of
either arm, so six pairs do not resolve it. Work per tick is lower on the
resident arm in **all six pairs** — 4.325/3.867/4.449/4.628/4.527/3.460 ms
against 4.650/5.172/4.883/7.285/5.620/4.576 ms, medians 4.387 against 5.028 ms,
**-12.7%** — and the RSS peak is lower in every pair by **8.8-9.4 MB**
(45.9-46.3 MB against 54.8-55.3 MB, medians 46.00 against 55.07, **-16.5%**),
with the last sample 33.3-35.6 MB against 43.5-45.6 MB (medians 34.5 against
44.4). Server CPU is 3.36-4.18 s a run against 3.96-4.90 s (medians 3.63 against
4.44), lower in every pair, and TPS is 19.97-20.03 on both sides with the tick
8-10% busy, so the work difference is not a TPS effect and the box had room to
show it.

**Where the ~9 MB comes from.** On this world a column costs enough for the ring
to show. A scratch ladder probe through `AnvilWorld` (idle 2.3 MB; the
81-column view 10.6 MB, ~105 KB a column cold; the square's other 208 columns
20.1 MB, ~47 KB a column marginal; the 289 columns estimate 38.4 KB each) puts
the lazy arm's extra ~9 MB at the ~200-column outer ring it holds resident. The
same ring on the authored world (21 KB columns) was under 4 MB — which is the
whole reason this re-run was owed. The saving scales with what a column costs,
and a real column costs about twice what the authored world's did by estimate
and more than twice by RSS.

**Box and limits.** The twelve runs' own `ambient` samples: CPU 10.6-75.3% idle,
load 6.3-11.3 — the box was busy (other sessions' tests in it) for all of them,
so no absolute tick number is claimed and only the paired differences are read.
Every run got an identical pristine copy of the world, and the reversed-order
half is the order-effect control: the arms' `server_env` values confirm the
order. One world, one seed, one biome family — a real desert square is not every
real square — and the treeless choice is a consequence of the leaf divergence
above rather than a preference, and the reason for it is gone: both halves landed
(*Fixed since* above — the generation-time settle and the scheduled tick's
no-op), so a forested square is no longer a measurement the leaf scheduler owns, and it
carries its own A/B just below. What is *not* claimed: that the residency answer
is a win on *every* real world (it is a win on this one, on the same terms as the
authored world, by a larger margin); and the absolute milliseconds or megabytes
are this box's, with the pairs carrying the comparison.

### The residency A/B on a forested square (28 Oct)

**Why it was owed.** The six-pair A/B above sits on a treeless square because the
leaf machinery owned a forested one; both halves of that are in the tree now
(*Fixed since* above), so the same design was run on seed 42's square. The world
is `plusmc-gen-real-world --seed 42 --radius 12` rebuilt on 28 Oct: 625 columns,
43.7 KB estimated each, 26.7 MB total and 4.9 MB on disk in four region files,
63.6 KB per streamed chunk body. The generator settles each column as it
decorates now, and the tool's world-wide pass still wrote 6,339 leaves on its
first pass and 1,163 more over the next five — the border canopies a later
column's tree crosses into, which a per-column settle cannot see. After it the
square holds 309,873 leaves, 2,660 of them (0.86%) at distance 7 with no wood
within the rule's reach.

**Design, unchanged.** Twelve runs, six pairs, one pristine world copy per arm,
20 bots, view distance 4, 20 s loaded window, `--mobs`; the first three pairs run
resident-then-lazy and the three `rev` pairs lazy-then-resident, so an order
effect would have to survive a reversal of the order. Every record is busy (CPU
0.0-52.2% idle, load 9.21-20.41).

<!-- check:numbers
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-resident-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-lazy-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-resident-r2.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-lazy-r2.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-resident-r3.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-lazy-r3.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-lazy-rev-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-resident-rev-r1.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-lazy-rev-r2.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-resident-rev-r2.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-lazy-rev-r3.json
bench/baseline/2026-10-28-i5-4570-20bots-loop-mobs-forestworld42-vd4-resident-rev-r3.json
-->

| run | mobs created | refused / candidates | work per tick | server CPU | loaded TPS | RSS peak |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| resident r1 | 78 | 27,338 / 86,388 | 21.32 ms | 9.11 s | 20.06 | 53.1 MB |
| lazy r1 | 75 | 0 / 87,458 | 26.87 ms | 9.41 s | 20.01 | 60.5 MB |
| resident r2 | 71 | 26,352 / 80,073 | 26.54 ms | 8.53 s | 19.83 | 52.2 MB |
| lazy r2 | 78 | 0 / 90,894 | 16.83 ms | 10.50 s | 20.00 | 60.4 MB |
| resident r3 | 71 | 29,319 / 89,235 | 17.01 ms | 8.71 s | 19.97 | 52.6 MB |
| lazy r3 | 80 | 0 / 84,153 | 23.71 ms | 9.14 s | 20.00 | 60.8 MB |
| lazy rev r1 | 74 | 0 / 90,513 | 21.21 ms | 9.29 s | 19.76 | 60.7 MB |
| resident rev r1 | 78 | 27,578 / 84,765 | 24.48 ms | 9.07 s | 19.71 | 53.5 MB |
| lazy rev r2 | 74 | 0 / 86,859 | 23.68 ms | 9.15 s | 19.65 | 60.6 MB |
| resident rev r2 | 80 | 25,006 / 75,381 | 35.02 ms | 8.34 s | 18.88 | 52.4 MB |
| lazy rev r3 | 73 | 0 / 92,145 | 20.35 ms | 10.11 s | 19.91 | 61.1 MB |
| resident rev r3 | 71 | 27,126 / 86,814 | 25.76 ms | 8.96 s | 20.01 | 52.4 MB |

**The memory answer holds, the tick answer does not resolve here.** The resident
arm's RSS peak is lower in **all six pairs**, by 7.15-8.70 MB (medians 52.49
against 60.65 MB, **-13.3%**), the same direction as the treeless square's
-16.5% and the same cause: the ~200-column outer ring the lazy arm keeps
resident, and a forest column costs what it costs. Its server CPU is lower in all
six pairs too (medians 8.84 against 9.35 s, **-5.5%**, per-pair 0.22-1.97 s).
Work per tick is **not** read as a win: the resident arm is lower in two pairs
and higher in four, medians 25.12 against 22.44 ms, within-arm ranges 17.0-35.0
against 16.8-26.9 ms. `work_avg_ms` is wall time inside the tick, so a preempted
run inflates it; process CPU is the number that survives that, and it is where
the -5.5% comes from. On the treeless square the same design read -12.7% work,
but that tick was 4.3 ms and this one is 17-27 ms, so the store's share of it is
smaller than the box's own noise.

**Spawn parity, and the refusal is the predicate.** The resident arm refuses
25,006-29,319 of 75,381-89,235 candidate chunks (31-33%) and the lazy arm none,
as before; what the pass then creates is at parity — 71-80 mobs against 73-80,
medians 74.5 both, and the six pairs split three apiece. The seed-48 square read
1-3 mobs lower on four of its six pairs; on this one the difference does not
survive the spread either.

**Box and limits.** All twelve records carry `busy: true`, 0.0-52.2% idle and load
9.21-20.41, so no absolute tick number is claimed and only the paired differences
are read. One world, one seed, one biome family; the forested square is the one
whose tick carries the most besides the store, which is exactly why its work
column is the noisy one. The absolute milliseconds and megabytes are this box's.

### The same scene on Linux (28 Oct): the ops path, and a reader that had to change

The Linux half of §3.5 had been owed since the seam and digest checks landed
their content comparisons: those compare light tallies and block-state digests,
and neither runs the *server*. This does. The tree is built in `ubuntu:24.04`
with gcc 13.3.0 — the same image the two container checks tag and reuse
(`tools/linux-digest.Dockerfile`) — and the whole harness runs inside the
container, server and bots on the container's loopback, so the 4 vCPUs are
shared exactly as they are on the mac. Same flags, same scene: 20 movers, the
void world, view distance 8, 10 s loaded.

<!-- check:numbers
bench/baseline/2026-10-28-i5-4570-macos-20bots-loop-void-10s.json
bench/baseline/2026-10-28-i5-4570-linux-container-20bots-loop-void-10s.json
-->
| same scene (20 movers, void, 10 s) | startup s | join s | idle TPS | loaded TPS | work avg ms | work peak ms | columns | fill s | columns/cpu-s | RSS first / last (peak) MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| macOS clang | 0.09 | 0.20 | 20.00 | 20.02 | 0.415 | 1.196 | 289 | 3.00 | 468.36 | 5.9 / 29.7 (59.3) |
| Linux gcc 13.3.0 (container) | 0.33 | 0.19 | 19.91 | 20.00 | 0.304 | 1.016 | 289 | 3.15 | 649.40 | 13.1 / 34.5 (74.7) |

**What agrees, to the count.** Both arms generated 289 columns in about three
seconds, sent 5,780 chunks (289 distinct, 20.0x reuse, 290.9 MB of bodies),
joined 20/20 with no resync, and held 20.0 TPS: on this scene the engine's
numbers are the scene's, not the platform's. Startup and join are both under
half a second on either side, and the two small differences are the rig rather
than the engine — the container's startup pays for the mounted tree, and its
join is loopback inside the container. Frame reuse from the chunk-sharing line
(90.4% Linux, 82.1% macOS) is the two clients' arrival order, not the platform:
body reuse was 166 against 441 over the same 5,780 sends.

**The RSS path ran for the first time.** The Linux reader
(`/proc/self/statm`, `core/metrics.cpp`) had never executed; it does here, and
reports a first sample ~7 MB higher than mach's (13.1 MB against 5.9) and a peak
of 74.7 MB against 59.3. The like-for-like number is the growth over the run —
21.4 MB against 23.8 MB for the same 289 columns — so the offset is accounting,
not a leak: statm counts every resident page from process start, code and
loader mappings included, and the per-distinct-chunk figure carries the same
offset (259 KB against 205 KB). Neither arm creeps: the last sample is the peak
or within a few MB of it.

**One number the harness was silently dropping.** The generation rate per CPU
second divides the fill by the server's own CPU time, sampled from `ps -o
time=`. Linux's procps prints whole seconds, so a 3.15 s fill read as zero and
`columns_per_cpu_s` came back **null** — the record had no rate at all, and the
soak printed none. `bench/soak.py` now reads `/proc/<pid>/stat` first (clock
ticks, 100 Hz) and keeps `ps` as the macOS fallback; with it the fill is 0.445 s
of CPU for 289 columns (649/cpu-s) against the mac's 0.617 s (468/cpu-s). That
gap is one scene on two compilers in two kernels and is not claimed as a
platform difference; what is claimed is that the denominator now exists on both.

**What the Linux record cannot see.** The container has its own kernel, so its
`/proc/loadavg` is the VM's: the record stamps `busy: false` at load 0.35 while
the host was at 2.66, and its CPU-idle sample is the VM's 100%. Paired arms are
still the only fair comparison on that leg, and its absolute milliseconds are
its own in the same way the mac's are. Also unmeasured on Linux: the 200-mover
scale, the proxy tiers and the multi-hour soaks.

**The arm is reproducible now.** `tools/soak_linux.sh` is the wrapper: it mounts
the checkout at `/src`, builds `plusmc` with `tools/linux-soak.Dockerfile`
(ubuntu 24.04 gcc, plus python3 for the harness) and runs `bench/soak.py` inside
the container. It was exercised on 29 Oct with the short 20-bot scene, and the
content counts are the 28 Oct arm's own:

<!-- check:numbers
bench/baseline/2026-10-29-i5-4570-linux-container-2vcpu-20bots-loop-void-10s.json
-->
| wrapper check, 2 vCPUs (20 movers, void, 10 s) | startup s | join s | loaded TPS | work avg ms | columns | sends | bodies MB | RSS first → last (peak) MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Linux gcc 13.3, container | 3.30 | 0.36 | 20.01 | 0.396 | 289 | 5,780 | 290.9 | 13.3 → 34.2 (74.8) |

The startup (3.30 s against the table's 0.33 s) is **not** comparable: the
Docker VM now reports two vCPUs rather than the four that arm had, and the
mounted tree is read through osxfs. The content counts — 289 distinct, 5,780
sends, 290.9 MB — are the check, and they match the 28 Oct arm's. The wrapper
is what makes the 200-mover, proxy and long-soak cells runnable on the second
platform; running them is the remaining work.

## 5. Honest limits of this tracker and its harness

* **One machine.** Sim and bots share 4 cores. The cheap driver cut the bot
  side's cost a lot (60 moving bots over the same 8 s window and settle:
  11.99 ms -> 8.33 ms of work per tick, and the 45 s steady state is 3.33 ms),
  but it did not remove the sharing, so
  every loaded number here is still a *lower* bound on what the server would do
  alone. A number measured on a loaded box is a comparison between two builds on
  that box, not a capability claim.
* **No 1000-player rig.** §8's 1000-player statement stays a design target: the
  cheap driver made 100 clients measurable on this box, not 1000. Nothing in this
  file extrapolates to 1000 from 100 — the measured curve (0.017 ms per silent
  player, fan-out cost proportional to clustered movers) is what it is, and the
  next step is to measure further rather than to multiply.
* **A contended box cannot be uncoupled from a 200-player run.** Item 2's
  stationary point reproduced across load 8 and load 29-79 (4.38 ms against
  4.37 ms of work per tick), but the mover arm did not: 118.9/35.3 ms is a
  *paired* comparison inside one process and should be read as a ratio, not as a
  capability figure. The Python driver also saturated on the receive side at 200
  movers (its clientbound counter read ~1.2-1.3M packets in each 10 s arm, i.e.
  it, not the server, capped what reached the wire). Item 1's multi-process
  driver is what lifts that, and the same 200-mover clustered scene reads
  1,951,604 packets with one driver process against 2,595,542 with four — 1.33x
  — in the same window (`…-vd2-mp{1,4}-10s.json`, both records busy). The
  mover arm's absolute figures still want a quiet box.
* **The shutdown drain waits, up to a bound.** `TcpServer::shutdown()` force-closes
  the sessions and waits for their threads (10 s per pass, §4). A handler wedged
  in a way the two `shutdown()` passes cannot unblock is logged and left to the
  process rather than hanging a host — the invariant the wait establishes is the
  normal case, not a guarantee against a thread wedged inside the engine.
* **The latency number is a round trip, not an attribution.** Slice 2 measures
  it (§4), and a reply passes through the kernel, the server's connection
  thread *and* this driver's `select` loop — the driver is not subtracted. At 60
  bots it is serving the same sockets that carry the broadcast fan-out, so the
  mover numbers are an upper bound on the server's own share. One bot's 0.3 ms
  p50 bounds the harness's resolution; a quiet box and a second driver process
  are how the two get separated. It is also still a 60-player measurement: §8's
  statement is about 200+, which needs item 2's rig, not this one.
* **The harness is not a ctest — but two small arms of it are.** Item 5 landed
  as `perf-gate` (§4): one idle server, four floors read from a checked-in
  record, no bots. Item 0 added `perf-gate-loaded`: sixteen clustered movers for
  12 s, the plan's sustained-mspt ceiling, and two sharing ratios that do not
  move with ambient load. The rest of the loaded curve still stays outside
  ctest: a 60- or 200-bot soak sharing four cores with three other servers is a
  flake generator, and those numbers live in this file and in `bench/baseline/`.
  What the gates do not cover is a calibrated mover curve — that needs the quiet
  box (§5's first two bullets) before any threshold from it is worth freezing.
* **A decorated `--worldgen` store has little to give back after a leave.** The
  feature stage places leaves and grass, the random-tick pass writes to them,
  and `release_idle_columns` may not evict a column that carries writes (its in-
  memory map is the only copy). On the 4-bot / 256-column cell, **223-231 of 256**
  resident columns carry writes after four minutes, so the idle release reports
  **0 released** where the carved arm reports all 192. That is a policy
  consequence, not a light-pool regression: `light-pool-leave` therefore runs
  its arms on the carved stage (`PLUSMC_WORLDGEN_STAGE=carved`) and a decorated
  generated world's store stays at its cap until the process ends. Returning
  those columns needs a decision this tracker does not make: persist a written
  generated column before eviction, or let a regenerable world drop simulated
  writes. (§4's light-pool numbers were all taken on the carved store.)
* **Only one scene is measured on Linux.** §3.5 put scale/ops validation on
  Linux first, and the server now has one 20-mover scene there (28 Oct, §4):
  the RSS reader (`/proc/self/statm`) runs, the tick/chunk/generation counts
  match the mac's, and the per-CPU-second rate is read from `/proc` rather than
  from Linux's whole-second `ps`. The 200-mover table, the proxy tiers and the
  multi-hour soaks are still macOS-only, so those numbers stay quoted as this
  box's rather than as platform-independent.
* **The level lock is advisory, and its POSIX probe is per-process.** The server
  holds vanilla's `DirectoryLock` on `<world>/session.lock` for its whole life
  and `plusmc-restore` refuses a held world (§4, "The level lock"), which closes
  the "cannot tell whether a server is holding the world" limit this file used
  to record. What it does not become: the lock is advisory, so a program that
  never opens it can still write the world; POSIX record locks are per-process,
  so `is_locked` must not be called by the holder (closing the probe's
  descriptor would drop the lock that process holds) and the API says so; a
  crash leaves `session.lock` behind with no lock in it, which is why the probe
  asks the OS rather than trusting the file's existence; and nothing here proves
  record-lock semantics over a network filesystem, where the mount decides.
  `--force` exists for the host who knows the holder is not writing — the tool
  cannot prove that, only offer to proceed.
* **A snapshot's copy window is visible on disk.** `<stamp>.partial` exists
  while a pass copies the world, and on a loaded box that window is wide enough
  to hit: at load 46 the drill test read it as a snapshot in two runs out of
  three, in two different ways — a `.partial` passes `is_backup_dir` for the
  moment between its manifest being written and the rename, and a listing taken
  before the rename can name a directory that is gone by the time it is read.
  Both are the test's own races (the pre-change binary failed the same way, so
  it is not the ops work); its helpers now exclude `.partial` exactly as
  `list_backups` does and read the snapshot set after the server stops rather
  than while a pass may still be writing. The drill has since run green 16 times
  at that same load, with one red left in the stretch that was not captured in
  enough detail to attribute — the read-before-stop race above, which is why it
  was closed too. The property a host should rely on is the rename: a snapshot
  appears in a listing exactly once, when it is complete — not when the copy
  starts.
* **The metrics schema is enforced by this tree, not by a consumer.**
  `tests/metrics_file_test.py` compares the schema's `properties`/`required`
  with the key set the server writes, which catches drift between the published
  schema and the code — but nothing in the tree validates a record *through* the
  schema, so the first consumer that does (a log shipper, a dashboard) is
  unproven against it until it runs against a real file.

* **Interest management's win is a spread-population property, and its numbers are
  one box's.** The gate saves nothing where every pair is already inside 48 blocks,
  and the clustered control at the same size was driver-bound in both arms rather
  than a quiet comparison. The A/B above is 60 bots on a 256-block grid, at load
  18–35 shared with four other sessions; the traffic counter is the client's view of
  what it received, not what the server wrote; the gate does not touch the tab
  list, chunk streaming or mobs; and the vd8 pair is recorded as unusable. One crash
  from a saturated run named the viewer-set lookup in `relay_stance`, in the same
  stretch that produced a hash-table crash in the chunk-send path in the other arm;
  both are reported to the open ASan/TSan window rather than claimed fixed, and the
  same class of crash appears in sibling sessions' runs on this box.

* **The drop margin is a deliberate deviation from vanilla's exact rule.** The
  relay's granularity is one movement packet where vanilla's is a chunk-section
  change, so the shipped gate keeps a tracked pair out to 48 + 8 blocks while a
  new pair still enters at 48; §4's churn probe is the evidence, and
  `PLUSMC_PLAYER_TRACKING_HYSTERESIS=0` is the strict-line arm. What the margin
  does *not* change is that a crowd standing just inside 48 blocks is tracked by
  everyone there — that is the honest content of "48 blocks", and it is why the
  measured win needs a spread population rather than a cluster.

* **The budget is a count *and* a byte ceiling now, and the eviction under
either is only as safe as the store's borrow rule — which is why the borrow
handle had to land with the byte cap.** `ChunkBudget{columns, bytes}` defaults to
4096 columns with no byte ceiling;
`PLUSMC_CHUNK_BUDGET_COLUMNS` / `PLUSMC_CHUNK_BUDGET_MB` set either (0 = that
side unbounded), and the store reports its occupancy every window
(`world_chunks`/`world_bytes`/`world_written_chunks`). So the memory story still
has two regimes rather than one law: 460 KB per distinct chunk up to the budget
(measured between 81 and 1352 chunks on one build, and crossed by the 40-bot cell
at 10,449 delivered / ~1.9 GB resident), and a plateau above it. What changed is
what the plateau and the small caps rest on: `modify_chunk` returns a
`ChunkLease` that pins the column for as long as the caller holds it, a pinned
column is never a victim, and a store that cannot get under its ceiling without
breaking a borrow grows instead. What the unit-sized arms could not
establish was any measured effect of the byte ceiling at scale, and that closed
late on 15 Oct: §4's two-cell table runs the same 20 bots, the same layout and
one binary against the default budget and against
`PLUSMC_CHUNK_BUDGET_MB=512`, where the ceiling moves the store (4096 columns /
1852 MB of estimate → 1189 / 537 MB) and the RSS peak (1858 → 600 MiB) while the
wire carries the identical 11,236 packets and 5,265 distinct chunks. What remains safe to change is the policy the
eviction picks with, and `tests/chunk_cache_test.cpp` pins it: a written column
(the world's only copy of that write, since MemoryWorld has no region file) is
not evicted while a regenerable one is resident — but with a *byte* ceiling the
last resort (every unpinned resident written, so the oldest write is dropped and
logged) stops being unreachable, which the same test now pins explicitly.
* **The long soak is hours now, and the flat line is the point.** Item 4 asked
  for one with the RSS line as its evidence. The 20-minute cell (15 Oct) gave
  the shape — the store does evict, occupancy is a constant rather than a
  creep, and a population's *peak* RSS is a streaming transient about twice the
  steady cost of the same store — and the **3-hour** cell (28 Oct) gives the
  duration: 10,800 s in one process, 10,490 one-second windows, 20/20 players
  throughout, TPS 19.996 avg (5.96 min), 7.199 ms of work per tick, and an RSS
  high-water mark of 97.5 MB set early, with the last sample 50.7 MB. The
  release had almost nothing to return at that footprint (43.3 MB at the last
  bot's close), which is the store being small rather than the release failing.
  The **generated-world** half landed on 29 Oct: the same 10,800 s and layout
  with seed 42, 10,045 windows, 20/20 throughout and no upward RSS trend
  (14.9 → 180.1 MB, peak 229.4), but 16.07 TPS and 60.44 ms of work per tick —
  the first cell here where the tick, not the memory, is the limit (§4). What
  is still not established is a quiet box (the 3-hour runs read 60.7-66.95%
  idle at load 4.25-6.39), and the 20-minute cell's 937 MiB belonged to a store
  shape the packed cells replaced, so the footprints are not a before/after.
* **The records name a `/tmp` path.** The 14 Oct set ran against a frozen copy of
  `build/src/plusmc` outside the tree, so that path is gone after a reboot; the
  durable identity is `binary_sha256`, which every record now carries, and the cell
  names in §7 are what re-derives the file.

* **The numbers check is a staleness detector, not a proof.**
  `tools/check_phase5_numbers.py` walks every table carrying a `check:numbers`
  anchor and fails when a quoted number cannot be derived from its record
  (identity, or the KB/MB scaling a byte count is quoted in, at the precision the
  table prints). It catches a row copied from an earlier run, the wrong arm, or a
  typo — and it is red under a deliberate mutation, verified by changing one cell
  and watching it name that row and record — but it does not catch a number that
  happens to coincide with another value in the same record, and only the tables
  with an anchor are covered (two today).
* **No sanitizer report is not a clean bill of health.** The ASan/UBSan runs in §4
  are two single-process wire scenarios, not a 60-bot saturated soak. The crash
  that motivated them reproduced only under that load, so its cause stays open
  here rather than being closed by the absence of a report.
* **The region split has no measured win, and the residue it does have is real.**
  §4's arm pair is 0.84-0.88 ms of a 50 ms tick in the only configuration this
  box could measure, so it is a correctness slice with a quoted *structure* and
  not a quoted speedup; the spread arm is dominated by the chunk-send path the
  split does not touch. The generated (worldgen) arm that could not be measured
  at load 17–39 has since been taken with the join drain kept out of the window:
  60 stationary bots on generated seed 42 at vd8 read 19.93 ms of steady work
  (19.658 TPS) serial against 20.60 at one lane and 21.48 at three — the split
  costs 0.7–1.6 ms on the configuration it was meant for, so the verdict is
  "measured, and it is a cost", not "unmeasured". Two further limits belong to the design rather than to the box:
  a write that crosses a region boundary inside one tick (a fire spreading, a
  leaf's neighbour notice, a blast, an arrow's hit on a mob) lands under the
  world's own lock, so whether the neighbouring region sampled that cell before
  or after it is timing-dependent — bounded by the region and recorded here
  rather than removed;
  and a catch-up batch of more than one sub-tick creates a bred child *after* the
  batch in the region arm where the serial arm puts it in front of the next
  sub-tick, which is indistinguishable at the one sub-tick per call every steady
  state has and is a real difference in a batch.

## 6. Ordered remaining work

1. ~~**A cheap bot driver** so the bot side stops competing with the sim.~~
   **Done** (`bench/botnet.py`, `--engine loop`, plus `--stationary`), and its
   remainder — drive more than one process's worth of bots so the *harness*
   stops being what caps a 200+ mover run — is **done too**.
   `bench/soak.py --bot-processes K` spawns K `bench/botnet.py` workers that
   share one population and one wall-clock window (the parent computes the
   absolute window stamps once and hands them to every worker through its `--go`
   file, and the spread grid's origin and width are global, so K workers lay
   their bots out on the cells a single fleet would have used). The workers are
   told to carry their chunk keys: `chunks_distinct` is a set **union** over the
   K processes (`--keys`), never a sum, because a chunk delivered to two
   processes is still one chunk; each record now carries `bot_processes` (1 on
   the single-process path) and, for K > 1, `workers` and `bots_per_worker`, so
   a multi-process record cannot be read as a single-process one.

   Evidence, driver-side (the number is what the driver managed to read, which
   is the thing K exists to lift): the 14 Oct pair's clustered 10 s window read
   **2,102,181** clientbound packets with four workers
   (`bench/baseline/2026-10-14-i5-4570-200bots-loop-void-cluster-to-spread256-vd2-pair-mp4-10s.json`),
   against the **~1.2–1.3M** the single-process driver capped at in the same
   scene. Re-cut on this tree, same scene (200 movers, clustered, vd2, void,
   10 s): **1,951,604** packets with `--bot-processes 1` against **2,595,542**
   with `--bot-processes 4` — **1.33x** — both arms on the same day, the box at
   load 16.1 -> 14.7 and both records `busy: true`
   (`bench/baseline/2026-10-18-i5-4570-200bots-loop-void-cluster-vd2-mp{1,4}-10s.json`).
   What it is **not**: cross-host. The workers are local processes on the
   server's own box (no cross-host transport, so item 1's "several machines" is
   not what this is), and it does not quiet the box — the server still shares
   its cores with K Python drivers, so its numbers stay lower bounds with the
   load stamp in them. The mover arm's quiet-box re-cut is still owed (§4, §5).
   Reaching **1000 clients** is no longer the gap: ten workers carried 1000
   stationary clients through a 20.59 s join and a 20 s window at 20.19 TPS /
   3.10 ms (§4, "A 1000-player population"); the 1000-*mover* arm is the
   remaining scale question, and the driver's CPU is what has to answer it.
   **Done.**
2. ~~**200+ player soak** on that driver, and a second curve separating
   clustered movers from spread ones.~~ **Done** (§4, "The 200+ soak and the
   cluster-vs-spread curve": 200 standing still at 4.37 ms/tick and 20.04 TPS
   with 0 resyncs, and a paired 200-mover run reading 118.9 ms of work per tick
   clustered against 35.3 ms spread). Item 1's multi-process driver — the piece
   that kept 200 *movers* saturating the Python bot side before the server — is
   landed (§6 item 1: same scene, 1,951,604 packets read with one driver process
   against 2,595,542 with four). **Re-cut 28 Oct** on this tree: the pair at load
   ~3 with two drivers reads **7.454 ms clustered against 7.287 ms spread** (the
   fan-out moved off the tick with the per-connection write path; the clustered
   window still carries 4,187,911 packets against 2,000), and the stationary cell
   reads **0.516 ms** after a 4.99 s join, which is the steady state the old
   4.37 ms was hiding behind a 37.8 s join. Both still busy (63.6/82.6% idle,
   load 3.1), so the **quiet box** remains. **S.**
3. ~~The cheaper half of the same idea: **interest management**~~ — **landed**
   (§4, "Interest management"): a mover's movement reaches only the viewers inside
   vanilla's 48-block tracking range, which took 1,986,768 clientbound packets down
   to 1,261 and a spread population's reply from 30.6 ms p50 / 83.8% inside the
   target to 0.4 ms / 100% in the same-binary A/B, plus a hysteresis on the drop
   line because the per-packet check flapped where vanilla's chunk-section check
   does not (§4, "The tracking boundary itself").

   The **entity half of the same gate is landed** (§4, "The entity half of the
   same gate"): every entity's packets go only to the clients tracking it, on
   one viewer map shared by all kinds. Mobs were first, then item drops, then the
   rest of the relational fan-out — experience orbs, primed TNT, arrows and the
   three thrown items, thrown potions and their lingering clouds — each with a
   pairing builder over the same announce/sweep body. The item and transient
   sweeps run at five ticks (static or short-lived populations); mobs at one.
   Per-type ranges are **landed** too (`world/entity_tracking_table.h`, generated
   from the server's own `EntityTypes` table; §4, "Per-type tracking ranges").
   The **block-update/explosion fallout** is closed as well: the block relay's
   chunk-viewer audience was already the code and is now pinned
   (`tests/block_update_views_test.py`, ctest `block-update-views`), the damage
   was always radius-scoped, and the blast's own `explode` packet — particles,
   sound, block particles and the per-player knockback, with the registry ids
   read from the server's report — is sent to vanilla's 64-block sphere and
   pinned by `tnt-wire` (§4, "The blast's own packet"). The item is **done**;
   the entity passes the region scheduler does not own yet are the paragraph
   below, not this one.

   ~~**Region-based sim parallelism** (§6.2)~~ — **landed** (§4, "Region-based sim
   parallelism"): `src/sim/region_scheduler.{h,cpp}` partitions the world into
   tick regions, runs each region's chunk-owned work and its mob slice on a lane,
   seeds every region's RNG from `(region, tick)` so the lane count is invisible,
   and applies what crosses a boundary through the deferred block/fluid queues and
   the serial ordered merge; `PLUSMC_TICK_REGIONS` / `PLUSMC_TICK_THREADS` are the
   same-binary A/B, and ctest `region-scheduler` is the contract (every region
   once, on `i % lanes`; lane-count independence; a lane's failure surfaced).
   The **entity and light passes are owned now too**: experience orbs and dropped
   items (partitioned by their own merge coupling — a pair that could merge at
   tick start is never split by a region edge), thrown potions and their
   lingering clouds, arrows and the three thrown items, and primed TNT (no
   coupling: each reads blocks and the environment's snapshot and reports its
   blast to the serial merge), plus the light drain, whose budget's two chunk
   relights run on the lanes and whose packets still go out in the set's
   `(cx, cz)` order. The sliced populations share `src/sim/region_entities.h`
   (cluster, slice, restore) and ctest `region-entities`; their per-slice reports
   merge in region order, so the packet order is a property of the population
   rather than of a lane. Two passes stay on the tick thread **by design**: the
   natural-spawn pass reads and updates one `SpawnState` whose per-category counts
   and potential-energy charges are running totals every candidate chunk answers
   against (a per-region copy would let each region spend the whole cap), and the
   weather *cycle* is one level's state machine plus three whole-level broadcasts
   — its per-chunk precipitation sample was already region-owned. The furnace and
   brewing container loop shares the same reason: one live-container list. The
   generated arm that had no number now has one (28 Oct, §4): 60 stationary bots
   at vd8 read **19.93 ms** of steady work serial against **20.60 / 21.48 ms** at
   one and three lanes, 19.658 TPS — the split is a measured *cost* on the
   configuration it was meant for, not an unmeasured hope. What is left is a
   **quiet box**, so the same arms can be quoted as absolutes rather than as
   ratios on a box that read 78-82% idle. The generated **spread** scene
   has now been measured against the lane count (1 Nov, §4): serial 36.81 ms,
   one lane 36.53 ms, three lanes 39.62 ms on a busy box, so there is no lane
   win on that scene to quote — only the quiet-box re-cut remains. **XL.**
4. **Per-player memory accounting** and the void-path anomaly above — the
   accounting, the anomaly's direction, the budget test and the at-scale cell are
   **done** (§4, "Per-view memory": ~1 MB per player, **460 KB per distinct chunk
   resident** against §8's "well under 100 KB", **196 KB per distinct chunk
   delivered** above the store's 4096-column budget, and a view the process never
   gives back). The eviction policy under that budget is pinned by
   `tests/chunk_cache_test.cpp` (a written column is not the victim). The
   byte-sized budget and the borrow handle it needed are **done too** (§4, "The
   budget in bytes", landed with `PLUSMC_CHUNK_BUDGET_COLUMNS` /
   `PLUSMC_CHUNK_BUDGET_MB`, a pin on every lease, the same three numbers on the
   metrics line, and the idle release wired to the one moment a server knows
   nothing is watching).   Both remaining asks now have their
   first numbers (§4's table): a **20-minute** soak (1200 s, 1166 windows, no
   creep, the store flat at its cap) and the byte ceiling **at scale**
   (`PLUSMC_CHUNK_BUDGET_MB=512`, the same 5,265 chunks delivered, RSS peak
   1858 → 600 MiB, TPS unchanged within noise). The duration landed too (§4's
   three-hour cell: 10,800 s, 10,490 windows, 20/20 throughout, no creep, a
   97.5 MB high-water mark and 50.7 MB at the end), and the **generated-world**
   half landed on 29 Oct (§4, "Three hours in a generated world"): 10,800 s,
   10,045 windows, 20/20, RSS 14.9 → 180.1 MB (peak 229.4) with no upward
   trend, but **16.07 TPS** and 60.44 ms/tick — the first cell where the tick,
   not the memory, is the limit — and 3,938 of the 5,265 view chunks streamed.
   What is left is a quiet box. **S.**
5. ~~**Perf as a CI gate**: a `bench`-labelled ctest with generous floors (a TPS
   floor, an mspt ceiling, a startup ceiling) plus the baseline record checked
   in, so a regression fails a build instead of a paragraph.~~ **Done** (§4,
   "Perf as a CI gate": `tests/perf_gate_test.py`, ctest `perf-gate` with
   `LABELS bench` and `RUN_SERIAL`, floors + reference in
   `bench/baseline/2026-10-15-i5-4570-perf-gate-idle.json`; red-checked under a
   mutated floor and against a missing record). What is left of the item:
   nothing on the idle side — the loaded side is item 2's rig, and §5 records
   what the gate deliberately leaves to it. **S.**
6. ~~**Join/response latency** measured from a real client round trip (a command
   whose reply is observable), reported per tcp tier.~~ **Done as far as one box
   can** (`--probe-period`, the table in §4): a real ping/pong round trip, with
   the join's own wall time already reported separately. The per-tcp-tier part
   **landed on 28 Oct** (`--proxy bungeecord|velocity`, §4's "per-tier round
   trip" and "At 200 movers"): at 20 movers the hop adds 0.7-0.8 ms at p50 and
   every probe stays inside 50 ms; at 200 spread movers it adds 3.1 ms at p50
   (5.01 → 8.15/8.16 ms) and 95.0-100% of probes stay inside, after the proxy's
   thread-per-connection relay was replaced by one selectors loop (that layout
   read +6.5 ms with the threads). The 200+ rig is there (`--bot-processes`) and
   the table is at 200; a diagnostic trace puts the remaining p99 in the
   relay's serial handling of each tick's ready set, not in the server (§4).
   The harness can now split that set (`tests/proxy_live.py --relay-loops N`,
   `bench/soak.py --proxy ... --relay-loops N`), with the loop count in the
   record; the re-take is done (28 Oct, §4): four loops halved Velocity's p99
   (25.04 → 13.88 ms) but raised its p50 (4.87 → 6.22), legacy's tail did not
   move (21.27 → 20.01), and every probe in all five arms stayed inside 50 ms.
   One rep per arm, so that is a shape change at load ~4, not a controlled win —
   and the earlier 40 ms p99 did not reproduce on a one-loop arm here. What is
   left is a quiet box. **S.**
7. ~~**Proxy forwarding** — modern + legacy BungeeCord/Velocity handshakes at
   join, with the forwarded UUID/profile honoured.~~ **Done** (`--bungeecord`,
   `--velocity-forwarding`/`--velocity-secret`; §4, "Proxy forwarding"). The
   live proxy is here too now (`tests/proxy_live.py`, which the `proxy-forward`
   ctest runs the server behind for both protocols), so a second TCP hop exists
   for item 6 to report a tier over. The soak driver is pointed through it now
   (§4's "per-tier round trip"), and the forwarded address follows the session's
   join and disconnect lines, with `proxy-join` full-joining through the proxy to
   pin it. Nothing is left. **S.**
8. **Ops**: ~~backup rotation + restore drill~~, ~~a config validator and the
   metrics export~~, ~~a host-facing restore command and the published JSON-lines
   schema~~ — **landed** (§4, "Backups": `--backup-interval`, `--backup-keep`,
   `--restore-backup` and the `backup` ctest, which compares the region file's
   bytes across the drill; "Ops tooling": `--validate-config` and
   `--metrics-file` with the `config-validate` and `metrics-file` ctests; "A
   host-facing restore command": `plusmc-restore` with the `restore-cli` ctest,
   and `docs/metrics.schema.json` for the exported lines; graceful shutdown
   existed as a signal handler but *not* as an ordering — item 2's soak found it
   aborting under load, see §4, "the load harness found a real crash"). Nothing
   of the item is left to build; the level lock closed the "restore into a live
   world" judgement call on 2 Nov (§4, "The level lock"), leaving §5's
   advisory-lock limits. **S.**
9. **Re-measure on Linux** (§3.5) and only then quote numbers as
   platform-independent. **Partly done.** The content checks are Linux-
   validated: the light seam on native x86_64 and emulated aarch64 (22-27 Oct),
   the decorated columns' digests on both, and now the server itself on one
   20-mover scene (§4, "The same scene on Linux"): the `/proc/self/statm` RSS
   reader runs for the first time, 289 columns / 5,780 sends / 20.0 TPS match
   the mac, and the generation rate's CPU denominator needed a `/proc/<pid>/stat`
   fallback in `bench/soak.py` before it existed on Linux at all. The wrapper
   for the second-platform scenes is `tools/soak_linux.sh` (§4, §7), exercised
   with the same short scene; the 200-mover table, the proxy tiers and the long
   soaks are still macOS-only measurements, so those stay quoted as this
   box's. **S.**

Not Phase 5, listed so the boundary is explicit: the remaining worldgen
application (Phase 4 scope, §1), the native plugin API (Phase 6), and the
converter/bridge/legacy-client phases.

## 7. How to reproduce everything in this file

```sh
cmake --build build -j                       # Release build, as measured here
build/src/plusmc --offline-mode --data data/vanilla --metrics-interval 1
# steady state, the two halves of the curve (the loop engine is the default)
python3 bench/soak.py --bots 60 --seconds 45                 --json build/soak-long-60.json
python3 bench/soak.py --bots 60 --seconds 45 --stationary    --json build/soak-long-still-60.json
python3 bench/soak.py --bots 60 --seconds 8                  --json build/soak-steady-60.json
python3 bench/soak.py --bots 60 --seconds 8 --stationary     --json build/soak-still-60.json
python3 bench/soak.py --bots 100 --seconds 8                --json build/soak-steady-100.json
python3 bench/soak.py --bots 100 --seconds 8 --stationary   --json build/soak-still-100.json
# ordered item 2: the 200+ scale point, and the clustered-vs-spread mover curve
python3 bench/soak.py --bots 200 --stationary --view-distance 8 --seconds 45 \
  --json build/soak-still-200.json
python3 bench/soak.py --bots 200 --view-distance 2 --relayout 256 --prewarm --seconds 10 \
  --json build/soak-200-pair.json
# ...and its 1000-player population: ten bot processes, 1000 stationary clients
# on a 32x32 grid 16 blocks apart, view distance 2 (25 columns a view), void
# world. The workers share the box, so read the record's `busy` stamp.
python3 bench/soak.py --bots 1000 --stationary --spread 16 --view-distance 2 \
  --seconds 20 --settle-after-join 8 --bot-processes 10 \
  --json build/soak-1000.json
# a long soak stopped with Ctrl-C still writes the window it measured (and the
# server log), then exits 130; the record carries `interrupted` and
# `interrupted_after_s`
ctest --test-dir build -R '^soak-interrupt$' --output-on-failure
# the shutdown drain: the server is signalled with clients still connected
ctest --test-dir build -R '^join-churn$' --output-on-failure
# ordered item 7: both proxy protocols, including the two arms that run the
# server behind a live proxy (tests/proxy_live.py writes the handshake the
# backend sees and signs the Velocity request itself). Its CLI is the same
# proxy by hand, in front of a server someone else started:
ctest --test-dir build -R '^proxy-forward$' --output-on-failure
# ...and the forwarded address at the ops surface: a full join through the live
# proxy whose forwarded address is not the proxy's own peer, asserting the
# login, join and disconnect lines all carry it (needs the client-config assets)
ctest --test-dir build -R '^proxy-join$' --output-on-failure
python3 tests/proxy_live.py --backend-port 25565 --mode bungeecord \
  --uuid fedcba9876543210fedcba9876543210 --split-handshake
# ...and item 6's per-tier table: the same probe with the hop in it. The proxy
# is started by the harness (in-process) and each bot gets its own forwarded
# UUID; the record's `proxy` block names the mode and both ports.
python3 bench/soak.py --bots 20 --view-distance 4 --seconds 20 --probe-period 1 \
  --json /tmp/latency-direct.json
python3 bench/soak.py --bots 20 --view-distance 4 --seconds 20 --probe-period 1 \
  --proxy bungeecord --json /tmp/latency-bungeecord.json
python3 bench/soak.py --bots 20 --view-distance 4 --seconds 20 --probe-period 1 \
  --proxy velocity --json /tmp/latency-velocity.json
# ...and at 200 movers, spread so no movement packet has a viewer and the hop
# is what the probe measures (the clustered 200 population is fan-out-bound
# before any proxy: §4's 470.8 ms p50 direct control)
python3 bench/soak.py --bots 200 --bot-processes 2 --spread 256 --view-distance 2 \
  --settle-after-join 15 --seconds 10 --probe-period 1 --json /tmp/latency-200-direct.json
python3 bench/soak.py --bots 200 --bot-processes 2 --spread 256 --view-distance 2 \
  --settle-after-join 15 --seconds 10 --probe-period 1 --proxy bungeecord \
  --json /tmp/latency-200-bungeecord.json
python3 bench/soak.py --bots 200 --bot-processes 2 --spread 256 --view-distance 2 \
  --settle-after-join 15 --seconds 10 --probe-period 1 --proxy velocity \
  --json /tmp/latency-200-velocity.json
# ...and the re-take the p99 diagnosis asked for: the same arm at one relay loop
# and at four, per tier. One run per arm; the record's `proxy.relay_loops` names
# which layout it was, and `--relay-loops 1` is the layout the per-tier table used
python3 bench/soak.py --bots 200 --bot-processes 2 --spread 256 --view-distance 2 \
  --settle-after-join 15 --seconds 10 --probe-period 1 --proxy bungeecord \
  --relay-loops 1 --json /tmp/latency-200-bungeecord-loops1.json
python3 bench/soak.py --bots 200 --bot-processes 2 --spread 256 --view-distance 2 \
  --settle-after-join 15 --seconds 10 --probe-period 1 --proxy bungeecord \
  --relay-loops 4 --json /tmp/latency-200-bungeecord-loops4.json
python3 bench/soak.py --bots 200 --bot-processes 2 --spread 256 --view-distance 2 \
  --settle-after-join 15 --seconds 10 --probe-period 1 --proxy velocity \
  --relay-loops 1 --json /tmp/latency-200-velocity-loops1.json
python3 bench/soak.py --bots 200 --bot-processes 2 --spread 256 --view-distance 2 \
  --settle-after-join 15 --seconds 10 --probe-period 1 --proxy velocity \
  --relay-loops 4 --json /tmp/latency-200-velocity-loops4.json
# item 4's two 3-hour cells: 20 stationary bots, spread 256, vd8, one process
# (the void one and the generated one differ only in --generated 42)
python3 bench/soak.py --bots 20 --seconds 10800 --stationary --spread 256 \
  --view-distance 8 --json bench/baseline/2026-10-28-i5-4570-20bots-loop-void-spread256-vd8-3h.json
python3 bench/soak.py --bots 20 --seconds 10800 --stationary --spread 256 \
  --view-distance 8 --generated 42 \
  --json bench/baseline/2026-10-29-i5-4570-20bots-loop-generated42-spread256-vd8-3h.json
# ...and the same scenes (or the 200-mover / proxy arms) on Linux gcc, in a
# container: the checkout is mounted, plusmc is built there and bench/soak.py
# runs inside it. It defaults to the generated 3 h cell; the short arm is the
# 28 Oct re-cut. --image TAG reuses an already-built toolchain image on a host
# whose Docker cannot reach a distro package index.
tools/soak_linux.sh --json /tmp/linux-20bots-void-10s.json -- \
  --bots 20 --seconds 10 --view-distance 8
# the worldgen path, and the old threaded engine for comparison
python3 bench/soak.py --bots 20 --generated 42              --json build/soak-worldgen.json
python3 bench/soak.py --bots 60 --seconds 8 --engine threads --json build/soak-threads-60.json
# packet -> response latency (slice 2; the probe is off unless asked for)
python3 bench/soak.py --bots 1  --seconds 5  --probe-period 0.2            --json build/soak-latency-floor.json
python3 bench/soak.py --bots 60 --seconds 45 --probe-period 1               --json build/soak-latency-movers-60.json
python3 bench/soak.py --bots 60 --seconds 45 --stationary --probe-period 1  --json build/soak-latency-still-60.json
python3 bench/soak.py --bots 20 --seconds 8  --probe-period 1               --json build/soak-latency-20.json
# item 3's last fallout: the block relay's audience and the blast's own packet.
# block-update-views needs no knob (the assertion is directional); tnt-wire's
# step 6 parses the explode packet and its 64-block control client.
ctest --test-dir build -R '^block-update-views$|^tnt-wire$' --output-on-failure
# the table is generated from the server's own report, never hand-counted:
#   java -DbundlerMainClass=net.minecraft.data.Main \
#        -jar build/_dl/boot/server-boot.jar --reports
#   -> build/_dl/boot/generated/reports/registries.json
python3 tools/gen_explosion_effects_table.py
# item 3's cheaper half: interest management — a same-binary A/B of the gate
# (48 = vanilla and the shipped default; 32768 = the pre-slice arm, every mover
# relaying to every other player). soak.py starts the server, so the env var
# reaches it by inheritance.
PLUSMC_PLAYER_TRACKING_RANGE=32768 python3 bench/soak.py --bots 60 --seconds 10 \
  --spread 256 --view-distance 2 --probe-period 1 --json build/gate-off.json
python3 bench/soak.py --bots 60 --seconds 10 \
  --spread 256 --view-distance 2 --probe-period 1 --json build/gate-on.json
# ordered item 3's other half: region-based sim parallelism. The contract is
# server-free; the three soaks are one binary, three arms (serial, one lane, three
# lanes) and the ambient load each was taken at is in the record.
ctest --test-dir build -R '^region-scheduler$' --output-on-failure
PLUSMC_TICK_REGIONS=0 python3 bench/soak.py --bots 60 --seconds 8 --stationary                        --json build/regions-off.json
PLUSMC_TICK_REGIONS=8 PLUSMC_TICK_THREADS=1 python3 bench/soak.py --bots 60 --seconds 8 --stationary  --json build/regions-1lane.json
PLUSMC_TICK_REGIONS=8 PLUSMC_TICK_THREADS=3 python3 bench/soak.py --bots 60 --seconds 8 --stationary  --json build/regions-3lane.json
# ...and the generated cell the void pair could not be: 60 bots on seed 42 at vd8,
# 30 s of settle so the stream's light drain is outside the window, 20 s measured
python3 bench/soak.py --bots 60 --generated 42 --stationary --view-distance 8 \
  --settle-after-join 30 --seconds 20 \
  --json bench/baseline/2026-10-28-i5-4570-60bots-loop-generated42-vd8-regions-off-20s.json
PLUSMC_TICK_REGIONS=8 PLUSMC_TICK_THREADS=1 python3 bench/soak.py --bots 60 --generated 42 \
  --stationary --view-distance 8 --settle-after-join 30 --seconds 20 \
  --json bench/baseline/2026-10-28-i5-4570-60bots-loop-generated42-vd8-regions-1lane-20s.json
PLUSMC_TICK_REGIONS=8 PLUSMC_TICK_THREADS=3 python3 bench/soak.py --bots 60 --generated 42 \
  --stationary --view-distance 8 --settle-after-join 30 --seconds 20 \
  --json bench/baseline/2026-10-28-i5-4570-60bots-loop-generated42-vd8-regions-3lane-20s.json
# ...and every wire test above runs through the region path by default; the serial
# arm is the same binary with PLUSMC_TICK_REGIONS=0
# the relight's two-phase commit, on both stores: the version protocol's own
# contract (MemoryWorld and AnvilWorld arm of world_light), the write-between-
# copy-and-commit retry, and the four-thread shape (light_relight_race)
ctest --test-dir build -R '^world_light$|^light$|^light_relight_race$' --output-on-failure
# ...and the microbench: the two-phase arm against the in-lock one it replaced,
# 20 relights best-of-3 per arm in one process, allocs/op and B/op exact
# (the links the bench's own header lists)
/usr/bin/c++ -I src -O2 -g -DNDEBUG -std=c++20 -DHAVE_KINDS_AT -DHAVE_CAN_LOAD \
  tools/bench_world_reads.cpp build/src/libplusmc-core.a \
  -L/usr/local/opt/openssl@3.6/lib -lz -lcrypto -lssl -o /tmp/bench_world_reads
/tmp/bench_world_reads commit
# the end-to-end cells: 60 stationary bots, void control then generated with the
# warm pass on twice and off twice. --wait-quiet SECONDS + --quiet-load LOAD is
# the harness's own quiet-box gate; without a genuinely free box the records
# carry `busy: true` and the load they ran at, and are read as a busy-box A/B
python3 bench/soak.py --bin build/src/plusmc --engine loop --bots 60 --seconds 8 \
  --spread 32 --view-distance 8 --wait-quiet 20 --quiet-load 1.0 \
  --json bench/baseline/2026-10-18-i5-4570-60bots-loop-stationary-void-spread32-8s-busy-r1.json
python3 bench/soak.py --bin build/src/plusmc --engine loop --bots 60 --seconds 8 \
  --spread 32 --view-distance 8 --generated 42 --wait-quiet 20 --quiet-load 1.0 \
  --json bench/baseline/2026-10-18-i5-4570-60bots-loop-stationary-worldgen42-spread32-8s-warmon-busy-r1.json
PLUSMC_LIGHT_WARM=off python3 bench/soak.py --bin build/src/plusmc --engine loop \
  --bots 60 --seconds 8 --spread 32 --view-distance 8 --generated 42 \
  --wait-quiet 20 --quiet-load 1.0 \
  --json bench/baseline/2026-10-18-i5-4570-60bots-loop-stationary-worldgen42-spread32-8s-warmoff-busy-r1.json
# the light footprint's before/after: 35,328 B of arrays per lit generated
# column and 43 slab pages for 16 of them, against 4,480 B and 18 (uniform
# arrays hold no buffer; docs/PHASE5.md's derived-light section)
./build/plusmc-cell-shape --seed 42 --columns 16
# the biome search's A/B, one binary: off is the cold search, on is the memo
# (three paired reps of the same 16 columns; the tests pin that the answers are
# identical either way)
PLUSMC_BIOME_MEMO=off ./build/plusmc-cell-shape --seed 42 --columns 16
./build/plusmc-cell-shape --seed 42 --columns 16
# ...and the quart memo in front of it: the surface rules ask the biome source at
# the quart cell covering the block, so a column asks one cell up to 64 times.
# The served carved column (`plusmc-bench-column`), user CPU seconds for 32
# columns (16 x 2 reps), arms alternating on one binary
PLUSMC_BIOME_QUART_MEMO=off /usr/bin/time -p ./build/plusmc-bench-column --columns 16 --reps 2
/usr/bin/time -p ./build/plusmc-bench-column --columns 16 --reps 2
# ...the carve stage's second chunk (off builds it cold, as this used to) and the
# heightmap rebuild's per-map walks, the two later arms. The bench prints which
# arms a run used; unset is the current behaviour
PLUSMC_CARVE_CHUNK_REUSE=off /usr/bin/time -p ./build/plusmc-bench-column --columns 32 --reps 2
/usr/bin/time -p ./build/plusmc-bench-column --columns 32 --reps 2
PLUSMC_HEIGHTMAP_SINGLE_WALK=off /usr/bin/time -p ./build/plusmc-bench-column --columns 32 --reps 2
# both together: the pre-change served column against the current one
PLUSMC_CARVE_CHUNK_REUSE=off PLUSMC_HEIGHTMAP_SINGLE_WALK=off \
  /usr/bin/time -p ./build/plusmc-bench-column --columns 32 --reps 4
/usr/bin/time -p ./build/plusmc-bench-column --columns 32 --reps 4
# the 22 Oct arms: the light region (the big one), the heightmap top hint, the
# generator's shared rule tree and the biome fill's shared chunk. Every one is
# on unless the variable says off, so the second command is the pre-change
# column on the same binary.
/usr/bin/time -p ./build/plusmc-bench-column --columns 32 --reps 4
PLUSMC_LIGHT_REGION=off PLUSMC_HEIGHTMAP_TOP_HINT=off \
  PLUSMC_SURFACE_RULES_CACHE=off PLUSMC_BIOME_CHUNK_REUSE=off \
  /usr/bin/time -p ./build/plusmc-bench-column --columns 32 --reps 4
# ...and the same light pass against the relight it approximates (the probe's
# tallies must be identical with the region on and off)
./build/plusmc-light-seam
PLUSMC_LIGHT_REGION=off ./build/plusmc-light-seam
# the server's own stage: decorated (carved + features), and the single light
# pass it now runs instead of one on the carved column plus one after features
/usr/bin/time -p ./build/plusmc-bench-column --decorated --columns 8 --reps 2
PLUSMC_DECORATED_SINGLE_LIGHT=off \
  /usr/bin/time -p ./build/plusmc-bench-column --decorated --columns 8 --reps 2
# end to end: the store's pool, same frozen binary, arms alternating through the
# environment. The box is shared, so read stored columns per server CPU second
# (the `generation` block's `cpu_s`), not TPS; the records carry the load and
# `busy_reasons` so a quiet-box pair can be compared against them later.
PLUSMC_LIGHT_REGION=off PLUSMC_HEIGHTMAP_TOP_HINT=off \
  PLUSMC_SURFACE_RULES_CACHE=off PLUSMC_BIOME_CHUNK_REUSE=off \
  PLUSMC_DECORATED_SINGLE_LIGHT=off \
  python3 bench/soak.py --bin /tmp/plusmc-soak --bots 20 --stationary --generated 42 \
  --spread 128 --view-distance 4 --seconds 30 --settle 3 --settle-after-join 3 \
  --json bench/baseline/2026-10-22-i5-4570-20bots-loop-stationary-worldgen42-spread128-vd4-pre-busy-r1.json
python3 bench/soak.py --bin /tmp/plusmc-soak --bots 20 --stationary --generated 42 \
  --spread 128 --view-distance 4 --seconds 30 --settle 3 --settle-after-join 3 \
  --json bench/baseline/2026-10-22-i5-4570-20bots-loop-stationary-worldgen42-spread128-vd4-shipped-busy-r1.json
# ...and the memo's own cost, which no wall clock on this box can state: user
# seconds for a fixed 32 columns, arms alternating, in each build (`real`
# spanned 50.9-207.1 s for that same work; the reps of an arm agreed to 1%,
# though the release arm was run three times and the -O2 one four)
for rep in 1 2 3 4; do
  for build in build-relight build-buffy; do
    PLUSMC_BIOME_MEMO=off /usr/bin/time -p ./$build/plusmc-cell-shape --seed 42 --columns 32
    /usr/bin/time -p ./$build/plusmc-cell-shape --seed 42 --columns 32
  done
done
# the end-to-end cell with a throughput instead of a duration: the record's
# `generation` block (columns/s, columns per CPU second, the per-second series)
# is read off the server's own one-second `world_chunks` gauge. Six cells, arms
# alternating; the quiet half of the gate waits on the box's idle share, because
# a sibling soak's duty cycle dips the load average between its cells without
# being idle (that is how the first attempt measured six "quiet" cells at load
# 50-187)
PLUSMC_BIOME_MEMO=off python3 bench/soak.py --bin build-relight/src/plusmc --engine loop \
  --bots 30 --seconds 45 --generated 42 --spread 128 --view-distance 8 \
  --wait-quiet 600 --quiet-load 1.0 \
  --json bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memooff-busy-r1.json
python3 bench/soak.py --bin build-relight/src/plusmc --engine loop \
  --bots 30 --seconds 45 --generated 42 --spread 128 --view-distance 8 \
  --wait-quiet 600 --quiet-load 1.0 \
  --json bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memoon-busy-r1.json
# item 4's measurable half: the view the server is holding, counted off the wire
python3 bench/soak.py --bots 8  --stationary --spread 256 --view-distance 3 --seconds 20 --json /tmp/a6-vd3.json
python3 bench/soak.py --bots 8  --stationary --spread 256 --view-distance 4 --seconds 20 --json /tmp/a6-vd4.json
python3 bench/soak.py --bots 8  --stationary --spread 256 --view-distance 6 --seconds 20 --json /tmp/a6-vd6.json
python3 bench/soak.py --bots 1  --stationary --view-distance 8 --seconds 20 --json /tmp/a6-still-1.json
python3 bench/soak.py --bots 40 --stationary --view-distance 8 --seconds 20 --json /tmp/a6-still-40.json
# the release question: every bot leaves, the server keeps ticking, the RSS goes on
python3 bench/soak.py --bots 8 --stationary --spread 256 --view-distance 6 --seconds 20 --leave 20 --json /tmp/a6-leave.json
# the matched generated arm of the void/generated pair
python3 bench/soak.py --bots 4 --generated 42 --stationary --view-distance 6 --seconds 30 --settle-after-join 20 --json /tmp/a6-gen.json
# the at-scale cell: 40 spread view-distance-8 bots, handed ~10.4k chunks, capped
# at 2 GB by the store's 4096-column budget; --max-rss is the ceiling it ran under
python3 bench/soak.py --bots 40 --stationary --spread 256 --view-distance 8 --seconds 45 --settle-after-join 12 --max-rss 6500 --leave 20 --log /tmp/a6-server.log --json /tmp/a6-atscale.json
# the store's own budget and the policy its eviction picks with (server-free)
ctest --test-dir build -R '^chunk_cache$' --output-on-failure
# the byte ceiling, the borrow handle and the idle release: the same test's three
# newer arms (byte-bounded residency, a pinned column surviving a flood, the
# last-resort write drop, and release_idle_columns keeping written and borrowed
# columns); the pin/borrow path's other consumer is the relight test
ctest --test-dir build -R '^chunk_cache$|^light_relight_race$' --output-on-failure
# the host knob, said out loud at startup and reported every window
PLUSMC_CHUNK_BUDGET_COLUMNS=256 PLUSMC_CHUNK_BUDGET_MB=64 \
  build/src/plusmc --offline-mode --data data/vanilla --metrics-interval 1
# ...and the idle release: one bot joins, leaves, and the server keeps ticking
# (--leave holds it open past the run); watch for `world store: released N idle
# columns` and world_chunks returning to 0
python3 bench/soak.py --bots 1 --seconds 6 --view-distance 2 --leave 14 \
  --log /tmp/a14-server.log --json /tmp/a14-idle-release.json
# ...and the at-scale unload, with the floor and the two page counters: the same
# 40-bot cell, and `PLUSMC_CHUNK_FLOOR_COLUMNS=0` for the no-floor arm. Watch the
# `world store: released N idle columns; ... rss A -> B MB, footprint C -> D MB,
# allocator handed back E MB` line after the last bot leaves (64 kept columns is
# the default floor; the 2-bot cell in the records beside it is the small-scale
# contrast, where both counters move)
PLUSMC_CHUNK_FLOOR_COLUMNS=64 python3 bench/soak.py --bots 40 --stationary \
  --spread 256 --view-distance 8 --seconds 45 --settle-after-join 12 \
  --max-rss 6500 --leave 45 --log /tmp/a17-atscale.log \
  --json bench/baseline/2026-10-15-i5-4570-40bots-stationary-void-spread256-vd8-unload-footprint-r1.json
# where a column's cells come from, and the same-binary A/B that attributes the
# return: the pre-change binary as the control, the flat-cell build twice --
# mapped (the default) and with PLUSMC_PAGE_ALLOC_MIN_KB=17 putting the cells
# back on the heap. Identical workload; the release line's RSS falls by ~1.5 GB
# in the middle arm and by a few hundred MB in the last, and the leave-window
# RSS ends at ~0.33 GB against ~1.8-1.9 GB. (On the packed-cell build that
# followed, a void column's sections are uniform and own no cell buffer, so the
# default arm shows the heap shape; the records name both binaries by hash.)
python3 bench/soak.py --bin build-a14/src/plusmc --bots 40 --stationary \
  --spread 256 --view-distance 8 --seconds 45 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-17-i5-4570-40bots-stationary-void-spread256-vd8-unload-pagealloc-old-r1.json
python3 bench/soak.py --bots 40 --stationary \
  --spread 256 --view-distance 8 --seconds 45 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-17-i5-4570-40bots-stationary-void-spread256-vd8-unload-pagealloc-mapped-r1.json
PLUSMC_PAGE_ALLOC_MIN_KB=17 python3 bench/soak.py --bots 40 --stationary \
  --spread 256 --view-distance 8 --seconds 45 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-17-i5-4570-40bots-stationary-void-spread256-vd8-unload-pagealloc-heap-r1.json
# the price of the mapping, in the store's own column shape, server-free
clang++ -O2 -std=c++17 bench/page_cost_probe.cpp -o /tmp/page_cost_probe \
  && /tmp/page_cost_probe 512 5
# and what a generated column's cells cost now that they are packed, and how many
# of those bytes reach the allocator's cutoff on this build (none: the widths are
# uniform or four-bit); the same tool lights the columns through MemoryWorld and
# relight_world_chunk and prints the light half (16 arrays, 34,688 B per lit
# column) plus the pages the pool left mapped
./build/plusmc-cell-shape --seed 42 --columns 16
# the light arrays' own cell: the store capped at 1,024 columns so both arms
# release exactly the same 960 (the default 4,096 cap makes the two arms fill to
# different occupancies, which is not a comparison); watch the release line, the
# `light pool: N MB in M pages` line after it, and the leave-window RSS.
# The 40-bot/45 s form is the 17 Oct pair, taken before the send-time relight
# landed: on this tree it releases nothing (the store reaches ~55 of 1,024
# columns in 45 s), so the current pair uses eight bots and a 300 s window.
PLUSMC_LIGHT_ALLOC=0 PLUSMC_CHUNK_BUDGET_COLUMNS=1024 python3 bench/soak.py \
  --generated 42 --bots 40 --stationary --spread 256 --view-distance 8 \
  --seconds 45 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-17-i5-4570-40bots-stationary-generated42-spread256-vd8-lightpool-heap-1024cols-r1.json
PLUSMC_CHUNK_BUDGET_COLUMNS=1024 python3 bench/soak.py \
  --generated 42 --bots 40 --stationary --spread 256 --view-distance 8 \
  --seconds 45 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-17-i5-4570-40bots-stationary-generated42-spread256-vd8-lightpool-slab-1024cols-r1.json
PLUSMC_LIGHT_ALLOC=0 PLUSMC_CHUNK_BUDGET_COLUMNS=1024 python3 bench/soak.py \
  --generated 42 --bots 8 --stationary --spread 256 --view-distance 8 \
  --seconds 300 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-18-i5-4570-8bots-stationary-generated42-spread256-vd8-lightpool-heap-1024cols-r1.json
PLUSMC_CHUNK_BUDGET_COLUMNS=1024 python3 bench/soak.py \
  --generated 42 --bots 8 --stationary --spread 256 --view-distance 8 \
  --seconds 300 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-18-i5-4570-8bots-stationary-generated42-spread256-vd8-lightpool-slab-1024cols-r1.json
# the packed build's own unload cell, whose release line is quoted in §4
python3 bench/soak.py --generated 42 --bots 40 --stationary --spread 256 \
  --view-distance 8 --seconds 45 --leave 45 --max-rss 6500 \
  --json bench/baseline/2026-10-17-i5-4570-40bots-stationary-generated42-spread256-vd8-packed-unload-r1.json
# item 4's long soak (20 min) and the byte ceiling at scale: one binary and one
# layout (20 stationary spread-256 vd8 bots), two arms differing only in the
# budget and the window -- the record's `world` gauge now carries the store's
# occupancy (4096 cols / 1852 MB against ~1189 cols / 512 MiB; the two 15 Oct
# records predate that field and carry the metrics line only) and the `world
# store: released N idle columns` line follows the last bot's leave
PLUSMC_CHUNK_BUDGET_MB=512 python3 bench/soak.py --bots 20 --stationary \
  --spread 256 --view-distance 8 --seconds 180 --max-rss 3000 --leave 20 \
  --log /tmp/a14_ceiling.log \
  --json bench/baseline/2026-10-15-i5-4570-20bots-loop-void-spread256-vd8-budget512mb.json
python3 bench/soak.py --bots 20 --stationary --spread 256 --view-distance 8 \
  --seconds 1200 --max-rss 3000 --leave 30 --log /tmp/a14_long.log \
  --json bench/baseline/2026-10-15-i5-4570-20bots-loop-void-spread256-vd8-20min.json
# ...and the duration cell on this tree: three hours, one process
python3 bench/soak.py --bots 20 --stationary --spread 256 --view-distance 8 \
  --seconds 10800 --max-rss 3000 --leave 30 --log /tmp/soak-3h-server.log \
  --json bench/baseline/2026-10-28-i5-4570-20bots-loop-void-spread256-vd8-3h.json
# the clustered control: no win where every pair is already in range
python3 bench/soak.py --bots 60 --seconds 10 \
  --view-distance 2 --probe-period 1 --json build/gate-cluster.json
# the tracking boundary itself: what a hover on the 48-block line costs, with the
# strict vanilla line and with the shipped drop margin (48 + the hysteresis)
python3 bench/tracking_churn.py --hysteresis 0 --seconds 4 --json build/churn-strict.json
python3 bench/tracking_churn.py                --seconds 4 --json build/churn-hyst8.json
# the disk store's residency A/B: one binary, the arm read from
# PLUSMC_ANVIL_STORED_RESIDENT, a pristine world copy per arm, and the pairs run
# in both orders (the 27 Oct treeless square is seed 48; the 28 Oct forested one
# is seed 42, rebuilt with the generator's own settle -- ~4 min for 625 columns)
./build/plusmc-gen-real-world --out /tmp/realworld42 --seed 42 --radius 12
for res in on off on off on off; do
  rm -rf /private/tmp/run-world && cp -R /tmp/realworld42 /private/tmp/run-world
  PLUSMC_ANVIL_STORED_RESIDENT=$res python3 bench/soak.py \
    --world /private/tmp/run-world --bots 20 --view-distance 4 --seconds 20 --mobs \
    --json /tmp/residency-$res.json
done
# the docs' quoted numbers against the records they came from
python3 tools/check_phase5_numbers.py
# the seam pin CI runs: the probe's structural claims, then the tallies against
# the recorded baseline (~30 s here, no server needed)
python3 bench/seam_track.py \
  --against bench/baseline/2026-10-21-i5-4570-light-seam-3seeds-r2.json --fail-on-change
# ordered item 5: the perf CI gate -- one idle server, four floors read from the
# checked-in record, ~7 s; `-LE bench` is the way to skip it on a loaded box
ctest --test-dir build -R '^perf-gate$' --output-on-failure
ctest --test-dir build -LE bench --output-on-failure
# re-cut the baseline record (measures, prints the table, writes the record; it
# refuses to write one from a run that fails its own floors)
python3 tests/perf_gate_test.py build/src/plusmc \
  --record bench/baseline/2026-10-15-i5-4570-perf-gate-idle.json
# the gate's own red check: point it at a mutated copy of the record
PLUSMC_PERF_GATE_BASELINE=/tmp/mutated-record.json python3 tests/perf_gate_test.py build/src/plusmc
# ordered item 0: the loaded arm -- 16 clustered movers, ~14 s, needs the
# extracted vanilla data (a client cannot join without it; without it: SKIP 77)
ctest --test-dir build -R '^perf-gate-loaded$' --output-on-failure
python3 tests/perf_gate_loaded_test.py build/src/plusmc \
  --record bench/baseline/2026-10-17-i5-4570-perf-gate-loaded.json
# its red check is a real regression, not a threshold edit: sharing off
PLUSMC_CHUNK_FRAME_CACHE=0 python3 tests/perf_gate_loaded_test.py build/src/plusmc
# Phase-5 ops: a snapshot every five minutes, and the restore drill
build/src/plusmc --offline-mode --data data/vanilla --world /tmp/w --backup-interval 300 --backup-keep 5
build/src/plusmc --offline-mode --data data/vanilla --world /tmp/w --restore-backup 20261012T201530Z
ls /tmp/w/backups                    # newest first; each holds backup.json + the world
ctest --test-dir build -R '^backup$' --output-on-failure   # the drill, byte-for-byte
# Phase-5 ops: the dry run, and the JSON-lines metrics export
build/src/plusmc --validate-config --config-dir /tmp/host --data data/vanilla --world /tmp/w
echo $?                              # 0 = valid (warnings allowed), 1 = refused config, 2 = bad argv
build/src/plusmc --offline-mode --data data/vanilla --metrics-file /tmp/metrics.jsonl
ctest --test-dir build -R '^config-validate$|^metrics-file$' --output-on-failure
# Phase-5 ops: the same drill as a command, with no server running, and the schema
build/plusmc-restore --world /tmp/w                          # list: name, bytes, files, UTC
build/plusmc-restore --world /tmp/w --restore 20261012T201530Z --dry-run
echo $?                              # 0 = usable, 1 = refused (nothing written), 2 = bad argv
build/plusmc-restore --world /tmp/w --restore 20261012T201530Z   # the copy itself
ctest --test-dir build -R '^restore-cli$' --output-on-failure    # the command, server-free
python3 -m json.tool docs/metrics.schema.json > /dev/null        # the schema those lines match
```

The `bench/baseline/2026-10-14-i5-4570-*stationary*.json` records are the ladder
of §4 ("Per-view memory"): the spread256-vd3/4/6 cells, the clustered controls,
the 1/2/40-bot fixed-view cells, the matched void and generated-42 pairs, the two
`…-leave20…` cells, the 60 s settled rerun of the generated spread-vd6 cell, and
the at-scale `…-40bots-stationary-void-spread256-vd8-guarded-r1.json` run. Two
more re-run the small and the at-scale cell against the build that carries the
store's eviction policy (`…-8bots-stationary-void-spread256-vd6-20s-evictpolicy-r1.json`
and `…-40bots-stationary-void-spread256-vd8-guarded-leave20-evictpolicy-r1.json`),
which is what says the policy left the slope where it was (646.6 MB against 646.9
MB on the same cell before it). Every one carries
`chunks.distinct` (the counted denominator) and `binary_sha256` (the frozen
build); the 13 Oct `…-stationary-…` records are the same cells on the previous
build and agree with them to within 2 MB (0.5 MB or less on every cell but the
40-bot cluster), which is what makes the slope a property of the engine rather
than of one binary. The one cell that does *not* agree is the generated spread-vd6
one, and it is the delivery caveat in miniature: the 14 Oct 30 s cell streamed
507 of its 701 chunks (330.6 MB), because a generated spread view takes ~45 s of
generation to arrive at all, while the 13 Oct 60 s run and the 60 s rerun recorded
here both finished it (428.5 and 428.7 MB, 1208 packets each); the 60 s settled
rerun, `…-worldgen42-spread256-vd6-60s-settle20-r1.json`, is the row the table
above quotes.

The `bench/baseline/2026-10-12-i5-4570-*latency*.json` records are those runs
(the 1-bot floor, 20 bots, and the 60-bot moving/stationary pair quoted in §4),
plus `…-20bots-loop-void-8s-no-probe.json` / `…-probe-1s.json`, the pair that
shows the probe does not move the tick numbers, and the `…spread256…` records
behind the chunk-count finding and the crash report described in
`convo/request_All_chunk_stream_light_crash.json`.

The `bench/baseline/*.json` files are exactly these commands' output, including
the flat-sleep before-run and the threaded-engine runs that the correction above
is about, which is what makes the before/after checkable rather than anecdotal.

The harness asserts only what it can: all bots reached play, the server exited
cleanly, and no bot saw an EOF. The TPS/work numbers are reported, and the only
judgement it makes for you is a printed note when a loaded window falls below 15
TPS. `docs/PHASE1.md`'s manual acceptance runbook stays the human half of the
suite and is unaffected by any of this.

## The store lock, split into build and use (17 Oct, session `buffy`)

The review's ordering put "decouple relight and generation from the store lock"
first because two locks mask everything downstream: a relight held the store's
mutex across its whole borrow-and-write, and a miss inside that window
(``modify_chunk`` with a generator, up to nine columns per relight) built whole
columns under it. Every other connection queued behind a fill it had no part in.

The change is a split, not a rewrite — the exclusion still covers every *use* of
a live column, which is what the three chunk-stream SIGSEGVs required
(`light_relight_race_test`). Three pieces:

* `MemoryWorld::modify_chunk` is now the same two phases `set_block_state`
  always had: find-and-pin under the mutex, build outside it on a miss,
  publish-or-lose and pin under it again (`store_or_find_locked`). A build that
  loses the race is dropped, never stored twice, and the lease still cannot be
  evicted between publish and pin because both happen under one hold.
* `WorldInterface::ensure_chunk_stored` builds a column and hands nothing out.
  `MemoryWorld` implements it with those same two phases; the default (borrow
  and drop, under the ring's own `has_chunk` condition, so a void world still
  fabricates nothing) serves worlds with no cache of their own.
* `world_light.cpp`'s `warm_light_region` runs that over the 3x3 the ring is
  about to borrow, *before* `RelightExclusion`, so a player's first view is nine
  builds that do not serialise the process and nine pins afterwards. Nothing
  borrowed or built by the warm pass is read, so the exclusion's contract is
  unchanged — and `light_relight_race_test`'s deterministic contract check
  (which fails if the relight borrows outside the exclusion) still passes
  untouched, because the warm path is a store-internal build, not a borrow.

What was **not** decoupled in that pass, deliberately: the ~7 ms
`compute_chunk_light`, because it read live neighbour columns and there was no
per-column content version in the inner world to make a
compute-then-commit-if-unchanged protocol sound. The next section is that
version and that commit; landing the commit without it would have traded a stall
for stale light.

Verified on `build-buffy` (Release, `-O3 -DNDEBUG`): `light` 1.22 s, `worldgen`
15.18 s, `worldgen-feature` 1.46 s, `world_light` 0.27 s, `light_relight_race`
16.15 s (contract *and* the 4-relighter/2-reader shape), `chunk_cache` 0.12 s,
`worldgen-wire` 2.79 s — 7/7. A paired A/B of the generation half was run and is
**inconclusive**: the two arms came out 298.1/302.2 ms against 314.8/293.7
ms/tick at 60 bots, i.e. inside the noise, on a box whose load average wandered
from 10 to 58 with sibling builds during the hour, and whose 39.4 ms/tick cell
from forty minutes earlier could not be reproduced by either arm of the same
tree. No record from that hour was filed: a number taken at load 58 says nothing
about the engine. The cell that isolates this change and should be run on a
quiet box — `--generated 42` (fresh terrain, so the warm pass is on every
column) against the same shape on `--world` void, with `join_s` and the loaded
window read separately:

```
python3 bench/soak.py --bin build/src/plusmc --engine loop --bots 60 --seconds 8 \
  --generated 42 --spread 32 --view-distance 8 --quiet-load 1 --json /tmp/decouple-$(date +%s).json
```

## The relight's commit: per-column versions, and where the mutex is held

(`WorldInterface::chunk_content_version` in world/world_interface.h,
`MemoryWorld`'s version map in world/memory_world.cpp, `capture_light_inputs` /
`light_inputs_current` in world/world_light.cpp)

The entry above left `compute_chunk_light` under the exclusion because it read
live neighbour columns: releasing the mutex around a read of another thread's
`SectionCells` is a data race whatever a version check does afterwards. The fix
is not to loosen that rule, it is to stop reading live columns:

* **the version.** `MemoryWorld` mints one per resident column
  (`next_content_version_`, never reused) and moves it on every write that
  lands, after the write, under the same mutex the relight's exclusion takes.
  Eviction drops the entry, so a rebuilt column mints a fresh number and a
  relight holding the old one can never match — a regenerable column rebuilds to
  the same blocks, but the relight cannot know that, and re-copying is cheap
  next to serving light for a column that is no longer the one it read. A world
  that does not implement the hook answers 0, which the relight reads as "do it
  the old way"; both stores that ship today implement it (`AnvilWorld` below).
* **the copy.** Under the exclusion, `capture_light_inputs` copies the nine
  columns' light *inputs*: packed block cells, palettes and heightmaps. Not the
  light arrays, not the biomes, not the block entities — a `Chunk::snapshot()`
  would carry all three (17 light arrays per column is the expensive half, which
  is exactly what `LightRegionRing` exists to avoid). Uniform sections copy no
  buffer at all, so most of a generated column is free.
* **the compute.** `compute_chunk_light` runs against the private copy with the
  exclusion released. Nothing it touches is reachable from another thread.
* **the commit.** Under the exclusion again, all nine versions are re-read. If
  they match, the centre's light arrays are copied in and the diff comes back;
  if not, a write landed in the region while the compute ran, the result is
  stale (not torn), and the region is copied again. Three attempts, then the
  original in-lock compute as the guaranteed-progress arm. Nine versions and not
  one, because a write in a *neighbour* changes the light this chunk computes
  while leaving this chunk's own version alone.

**What it costs, and what it buys.** `tools/bench_world_reads.cpp`'s new
`commit` mode (`/tmp/bench_world_reads commit`): a generated 24-section column
at seed 42 with its 3x3 region stored and already lit, 20 relights per pass,
best-of-3, both arms in one process so the machine's mood is shared:

| arm | wall per relight | under the exclusion | allocs | bytes |
|---|---:|---:|---:|---:|
| in-lock (the path it replaced) | 5.02 ms | 6.11 ms | 425 | 400 KB |
| two-phase (now) | 5.79 ms | **0.26 ms** | 751 | 546 KB |

The light hash is identical between the arms (8927041786728144479), which is the
correctness half; the cost is +0.77 ms and +146 KB of copying, and the buy is a
**23x shorter hold** on the one mutex every connection's world access needs.
Re-measured on 18 Oct after the copy reuse below, on a box whose load wandered
(4-17 at run time), the same mode reports two-phase **417 allocs/op and 400 KB**
against the in-lock arm's 424 and 400 KB — the reuse removes almost all of the
copy half — with the lock hold at 0.17-0.44 ms against the in-lock arm's
4.8-6.8 ms, a **15-20x shorter hold**, and the identical light hash. The
wall time is the number that does not improve — worth saying plainly, because
the reason to do this was never per-call latency, it was that a join's first
relight used to serialise every other thread behind ~6 ms of flood fill.

**The on-disk store answers the same hook.** `AnvilWorld` keeps a version map
beside its LRU, minted on a resident column's first ask, moved by every
`set_block_state` after the write lands (under the same recursive mutex the
relight's exclusion takes), and erased by `evict_lru_locked`. A column that is
not resident — a cached miss, or a coordinate the region file does not hold —
answers 0, and the relight warms it through the interface's default
`ensure_chunk_stored` and asks again; an evicted column that is re-read from disk
mints a fresh number, so a relight holding the old copy can never match. The
fixture column in `world_light_test` is the check that the fast path is live
(`chunk_content_version != 0`), that a relight does not move it (light is not a
light *input*), that a write does (twice, to two different numbers), and that
eviction and absence both drop it to 0.

**The copy is reused across relights.** The scratch copy is per thread, and the
version's contract is exactly "this column's inputs have not moved since version
V" — so a slot whose `(cx, cz, version)` is the one it was copied with is still a
faithful copy of it and is not copied again. A builder standing still re-lights
the same seven-to-nine columns over and over: the centre moves with each write,
the eight neighbours usually do not, and the eight are exactly the bytes the
first relight already copied. A slot is re-copied in full when either half of
that identity moves, so the optimisation is invisible to the protocol: the
commit still checks all nine versions, and a stale copy can only ever be a copy
the versions still vouch for.

`light_relight_race_test` pins the protocol three ways: the versioned arm
produces byte-identical light *and* the identical `LightChange` mask to the
in-lock arm on the same scene; a write injected between the copy and the commit
forces a retry, and the light that lands is the light of the *new* blocks (a
stale commit leaves the removed glowstone's 15 behind, and the check would see
it); and a clean relight reads exactly 18 versions (9 copy + 9 commit), which is
how the test knows the two-phase arm really ran instead of quietly falling back.
The four-thread concurrent shape still passes, with its idempotence invariant
(a relight of unchanged blocks moves no light) intact.

`PLUSMC_LIGHT_WARM=off` turns the warm pass off for the A/B arm, the same shape
as `PLUSMC_WRITE_LOCK=global` in session.cpp, so "before the warm pass" can be
measured on the same binary rather than against a rebuild.

**End-to-end, on a box that was not quiet.** The cell (`60 bots, stationary,
spread 32, vd8, 8 s window, settle 6`, `build-relight/src/plusmc`):

| arm | ambient 1 min load | join (60) | loaded TPS | work avg | distinct chunks in window |
| --- | --- | ---: | ---: | ---: | ---: |
| void, warm on (control) | 63.9 -> 51.4 | 3.85 s | 20.00 | 3.88 ms | 945 |
| generated 42, warm **on**, r1 | 64.4 -> 85.8 | 4.74 s | 20.00 | 2.62 ms | 7 |
| generated 42, warm **on**, r2 | 57.0 -> 61.9 | 2.04 s | 20.00 | — | 8 |
| generated 42, warm **off**, r1 | 43.1 -> 49.9 | 2.92 s | **0.14** | **6962.6 ms** | 12 |
| generated 42, warm **off**, r2 | 72.6 -> 60.8 | 0.40 s | **2.17** | — | 142 |

Records: `bench/baseline/2026-10-17-i5-4570-60bots-loop-stationary-void-spread32-8s-control.json`,
`…-worldgen42-spread32-8s-warmon-r1.json`, `…-warmon-r2.json`,
`…-warmoff-r1.json`, `…-warmoff-r2.json`. Every one of them
says "the box was busy: this record is not comparable with a quiet one" in its
own `load_avg_1m` — sibling sessions were running 120- and 200-bot soaks and
builds throughout, and the 1 min load never fell below 20 for the hour. **This is
not the quiet-box number** the entry above asked for; it is a busy-box A/B, and
read as such:

* the warm-off arm is not noisy, it is *collapsed*, and it repeats: 0.14 TPS
  (one loaded window, ~7 s in a single tick) and 2.17 TPS in the second run,
  against 20.00 TPS in both warm-on runs. That is the store mutex serialising
  the tick behind fresh-region generation — the exact pathology the warm pass
  exists to prevent — and both collapsed runs are at ambient loads the warm-on
  runs also saw (57-85), so the direction is not ambient noise.
* with warm on the generated cell ticks like the void control (20.00 vs 20.00
  TPS, 2.62 vs 3.88 ms), which is the claim the change was for: the generated
  world's problem is no longer the tick, it is how long the *streaming* of a
  fresh view takes, and that runs on session threads. Both generated arms
  streamed 7-142 distinct chunks in their window against the void control's
  945, so the window is the join storm, not steady state — the TPS comparison
  between the warm arms is a comparison of *whether the tick survives the
  storm*, which is exactly the question, but neither generated arm is a
  steady-state generated-world number.
* join time does **not** isolate this. It is "all bots reached play", not "all
  bots had their view", and on this box it moved 3.85 s to 28.5 s between two
  runs of the *same* configuration as ambient load moved. The streaming column
  above is the honest proxy, and it says the generated cell is still waiting on
  generation — a session-thread cost, not a tick cost.

The quiet-box cell is still worth running when the box is free; the command is
the one in the previous section plus `PLUSMC_LIGHT_WARM=off` for the before arm.
Until then, the microbench's lock-hold number (0.26 ms against 6.11 ms) is the
part of this change that is measured under controlled conditions.

### The on-disk store and the copy reuse, and a second busy-box pass (18 Oct)

(`AnvilWorld::chunk_content_version` / `content_store_token` in world/anvil.cpp,
the per-slot copy identity in world/world_light.cpp,
`tests/world_light_test.cpp`'s `-- AnvilWorld's light-input versions`)

Two changes this pass, both aimed at the relight path's cost rather than its
protocol:

* **`AnvilWorld` answers the version hook too.** A version is minted on a
  resident column's first ask, moved by `set_block_state` after the write lands,
  dropped by `evict_lru_locked`, and 0 for a cached miss or a coordinate the
  region file does not hold — so an on-disk world now takes the same two-phase
  commit the in-memory store does, and only falls back to the in-lock compute
  when a column is genuinely absent. `world_light_test` pins the five cases:
  absent answers 0 and does not mint, resident answers non-zero, a read or a
  relight leaves it (light is not a light *input*), a write moves it (twice, to
  two fresh numbers), and eviction drops it to 0 until the column is re-read.
* **The copy is reused across relights.** The scratch is per thread, so capture
  can ask whether a slot's `(cx, cz, version)` is the one it was copied with and
  skip the copy when it is — the version's contract is exactly that those inputs
  have not moved. The identity includes a process-unique `content_store_token`,
  because two stores mint versions from independent counters and a thread can
  serve more than one world (a test does); a store that answers 0 disables the
  reuse. Measured in `commit` mode: two-phase **751 -> 417 allocs/op** and
  **546 KB -> 400 KB** per relight (in-lock: 424 and 400 KB), light hash
  unchanged at 8927041786728144479, exclusion hold 0.17-0.44 ms against the
  in-lock arm's 4.8-6.8 ms.

**The cells, again on a box that was not quiet** (1-min load 31-74, sibling
sessions and a client throughout; `--wait-quiet 20 --quiet-load 1.0` is the
harness's own gate, and every record says `busy`):

| arm | ambient load | join (60) | loaded TPS | work avg | sends in window |
| --- | ---: | ---: | ---: | ---: | ---: |
| void, warm on (control) | 49.9 -> 44.3 | 7.00 s | 20.03 | 3.09 ms | 28352 (945 distinct) |
| generated 42, warm **on**, r1 | 37.0 -> 64.1 | 2.12 s | 19.99 | 0.72 ms | 60 |
| generated 42, warm **on**, r2 | 50.5 -> 74.0 | 2.32 s | 20.01 | 0.68 ms | 60 |
| generated 42, warm **off**, r1 | 53.9 -> 44.4 | 0.36 s | **0.97** | **2491.7 ms** | 1797 (34 distinct) |
| generated 42, warm **off**, r2 | 37.0 -> 31.7 | 0.46 s | **1.62** | **565.8 ms** | 649 (14 distinct) |

Records: `bench/baseline/2026-10-18-i5-4570-60bots-loop-stationary-void-spread32-8s-busy-r1.json`,
`…-worldgen42-spread32-8s-warmon-busy-r1.json` / `-r2.json`,
`…-warmoff-busy-r1.json` / `-r2.json`. What they add over the 17 Oct pass:

* the warm-off collapse **repeats a second time on a different day and a
different load window**: 0.97 and 1.62 TPS against 20.0 and 20.0 with the warm
pass on, with the warm-off windows covering only 1-2 metric seconds because the
tick itself took seconds. The direction is no longer a single-hour event; the
warm pass is what keeps the generated world's tick at 20 TPS while fresh regions
arrive.
* the generated arms still stream almost nothing inside the measured window
  (0-34 distinct chunks against the void control's 945): the window is the join
  storm, and at 60 bots the session threads spend it generating. A 4-bot sanity
  cell (`--bots 4 --view-distance 4 --generated 42`, load 5.1 -> 6.2) streams 76
  chunks / 19 distinct at 20.0 TPS, so the pipeline is fine — what the 60-bot
  generated window measures is generation throughput, not the tick.
* these are **not** the quiet numbers. A second attempt later the same day
  (frozen binary, `--wait-quiet 900 --quiet-load 1.0` per cell) never saw the
  1-min load below 28 — sibling sessions ran soaks and builds throughout — so the
  gate expired and those runs were busy too and were not filed. The genuinely
  quiet cell still needs a box with no sibling sessions; the command is the one
  above, and the harness will file `busy: false` when it finally gets one.

### Derived light: a uniform array holds no buffer (18 Oct)

(`LightArray` in world/chunk.h, the write-out in world/light.cpp, the sizing in
`Chunk::estimated_bytes`, and `tools/cell_shape_dump.cpp`'s light half)

The memory item the 17 Oct list ranked first, landed in its smaller half: a light
array whose every cell is the same level — the open-air sky of a generated column
is one repeated byte, and it was the majority of the arrays a lit column held —
is now stored as *the level* and no buffer at all. Readers are untouched:
`size()` is still 2,048 and `data()`/`begin()`/`end()` answer a pointer into a
process-wide table of the sixteen uniform patterns, so the chunk encoder, the
light-update encoder, the Anvil writer and `light_nibble` take the same bytes
they always took and allocate nothing. The write path is `assign_from`, which
re-detects uniformity (and reuses a non-uniform buffer in place, so a steady-state
relight still allocates nothing); the write-out's full-sky branch produces a
uniform array directly instead of filling 2 KiB. Equality is nibble-wise, so a
section that changed representation but not content does not move the relight's
diff (`world_light`'s idempotence check).

Measured (`tools/cell_shape_dump.cpp --seed 42 --columns 16`, same tool, same
seed, before -> after):

| | before | after |
| --- | ---: | ---: |
| light bytes held per lit generated column | 35,328 B (17 arrays) | **4,480 B (16 arrays, 14 uniform)** |
| slab pages left mapped by 16 lit columns | 43 | **18** |
| slab pages left mapped by 4 lit columns | 43 | **3** |

The wire is unchanged by construction and by test: `encode-fixture`,
`encode-ow3`, `encode-global`, `container` and `custom-world` all pass, so the
streamed body bytes are identical — what shrank is the server's own footprint,
not the client's view. `commit` mode after: 393 allocs/op and 399 KB per relight
(the in-lock arm 400 and 399 KB), light hash 8927041786728144479 unchanged, and
the exclusion hold down to 0.033 ms against the in-lock arm's 3.8 ms in the same
session. The block half has its first exact piece (2 Nov): only the section bands the
block flood actually reached have their block layer written out; every other
band is reset, so a region with no emitter and every band out of reach skip the
4,096-cell scan for a layer that can only be zero.
The sky-derived half remains future work (and is a rewrite); this is the storage
half plus the per-section block fast path.

### Profiling the join storm, and the biome memo (18 Oct)

A `sample` of a 30-bot generated join storm (the window the earlier cells could
not measure) put the cost where it hurts: `BiomeIndex::search` — the port of
`Climate.RTree` in world/worldgen_biome.cpp — **112,346 samples** against
`WgImprovedNoise::sample_and_lerp`'s 27,154 and `WgDensityGraph::compute`'s
24,585 in the same 10 s. A generated column asks 1,536 biome questions, and the
search was re-run cold for each one.

The fix is a per-thread memo of the pure function's answer: the search is
deterministic by construction (the file deliberately omits vanilla's
history-dependent `lastResult`), so a hit is the exact cold answer — no tie can
move, which is why every fidelity dump (`worldgen`, `worldgen-feature`,
`worldgen-wire`) still passes. The memo is bounded (16,384 targets, dropped when
full) and has an A/B arm, `PLUSMC_BIOME_MEMO=off`, so "before" can be measured on
the same binary. The first pass paired wall clocks (three reps, alternating
arms, 16 generated columns each): `cell-shape` 116.7/106.8/57.2 s with the memo
off against 72.9/43.1/56.3 s with it on. That is a direction and not a bound,
because `real` on this box is the neighbours' number — the same off-arm work has
been timed at 50.9 s and at 207.1 s in one sitting — so the instrument was
changed to the work itself: `time`'s **user** seconds for a fixed 32 generated
columns, alternating arms, one binary.

| build | arm | user CPU for 32 columns | per column |
| --- | --- | ---: | ---: |
| `build-relight` (`-O3 -DNDEBUG`) | `PLUSMC_BIOME_MEMO=off` | 49.18 / 49.47 / 49.62 s (3 reps) | 1.54-1.55 s |
| `build-relight` | memo on | 19.57 / 19.68 / 19.71 s (3 reps) | 0.61-0.62 s |
| `build-buffy` (`RelWithDebInfo`) | off | 54.40 / 54.50 / 54.57 / 54.82 s (4 reps) | 1.70-1.71 s |
| `build-buffy` | memo on | 20.04 / 20.18 / 20.21 / 20.84 s (4 reps) | 0.63-0.65 s |

**2.5x** the CPU per column for the cold search in the release build and **2.7x**
in the `-O2` one, with the reps of an arm spanning 1.01x (both arms, release) and
1.04x (both arms, `-O2`) — an arm separation no wall-clock pair on this machine
managed (`real` for those same runs: 50.9-207.1 s off, 20.1-98.7 s on, which is
the whole argument for the CPU number).

The end-to-end cell then needs a throughput rather than a duration, and
`bench/soak.py` records one now: a `generation` block read off the server's own
one-second `world_chunks` gauge (`core/metrics.h`) — columns generated per second
over the fill, per **CPU second** over the fill (the CPU share is sampled beside
the metrics lines, so the idle tail after every view is full stays out of the
denominator), the per-second series itself, and the tick rate while it ran. A
join time states the effect of a throughput, not the throughput: a cell that
finishes sooner because it generated less reads as an improvement.

Six cells of the plan's shape (30 bots, generated seed 42, spread 128, view
distance 8, 45 s held) ran while the box was shared with sibling soaks; every
record carries the load it ran at, and both arms are lower bounds:

<!-- check:numbers
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memooff-busy-r1.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memoon-busy-r1.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memooff-busy-r2.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memoon-busy-r2.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memooff-busy-r3.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-memoon-busy-r3.json
-->

| cell | load before -> after | columns generated | columns/s | while generating | per CPU-s | tps min | mspt |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| off r1 | 28.26 -> 77.21 | 32 | 0.65 | 0.97 | 0.28 | 19.11 | 0.96 |
| on r1 | 14.15 -> 75.98 | 84 | 1.73 | 1.76 | n/a | 17.87 | 1.59 |
| off r2 | 13.03 -> 112.89 | 38 | 0.77 | 0.97 | 0.29 | 19.06 | 0.81 |
| on r2 | 50.86 -> 144.70 | 62 | 1.26 | 1.28 | n/a | 18.76 | 0.89 |
| off r3 | 74.43 -> 105.43 | 31 | 0.63 | 0.97 | 0.29 | 19.92 | 0.95 |
| on r3 | 69.50 -> 187.09 | 67 | 1.36 | 1.36 | n/a | 17.72 | 1.40 |

Read as a pair rather than as absolute rates — the two arms' cells do not share a
load, which is what a shared box costs — the direction is the CPU measurement's:
rather more than twice the columns per second generated with the memo on, against
0.28-0.29 columns per CPU second for the three off cells. The on cells have no
CPU column because in those three runs the sampler's last reading preceded the
fill's last column; the sampler now reads once more on the way into shutdown, so
the arm has that number too. Also worth reading in the table: `tps min` is
*lower* with the memo on (17.72-18.76 against 19.06-19.92) — a faster generator
keeps more of the box's cores busy inside the same 50 ms tick, which is the
memo's cost model and not a regression in the sim.

The genuinely quiet half of this cell — 1-minute load below 1.0, no compiler
running, the CPU's own idle share above 75%, held across three checks 20 s apart,
and then the harness's own `--wait-quiet` again — was armed at 12:40 and was
still waiting at 14:08 (4,500 s), with the idle share at 12-16% and a Minecraft
client and sibling soaks in the busy list. So there is still no uncontended
end-to-end pair in this log. What the two arms' separation does not depend on is
the CPU-second column above and the `cell-shape` table before it.

That gate now lives in `bench/soak.py` rather than in the shell script that
drove this one experiment, because the load average alone is what mislabelled
the first six cells: a sibling soak is a duty cycle, so the average dips between
its cells while the CPU is still busy. `--wait-quiet` now requires the kernel's
own idle share (`--quiet-idle`, default 85%), the load average (`--quiet-load`),
and *no* build tool or sibling soak/sim above one percent of a core in the
process table, held for `--quiet-hold` samples 20 s apart — and every record
carries that sample as `ambient` (`load1`, `idle_pct`, `blockers`) with
`busy_reasons`, so a cell cannot be filed as quiet on the load half alone.

### Generating ahead of the view, off the session thread (18 Oct)

(`world/chunk_generation.h`, installed by `main.cpp` for `--worldgen`, and the
stream path in `session.cpp`)

The join storm above is a generation storm. At 0.6-1.7 stored columns/s with
14-34 distinct chunks on the wire in a 45 s cell, the sessions were not slow at
sending: every path that *needed* a column built it on whichever thread needed
it — the session thread streaming the chunk, and then the 3x3 ring its light
pass borrows. Thirty joins therefore spent their connection threads building
the same 289-column spawn square over and over, each blocked on its own build,
and the store's own build rate was whatever those blocked threads happened to
overlap to.

The pool is a work queue and N threads (three here: cores - 1, capped at 4).
A session *asks* — `request(cx, cz)` queues the column and its ring, nearest
first — and the workers call `WorldInterface::ensure_chunk_stored`, which
builds outside the store's lock and publishes under it. Nothing is decided in
the pool: generation is a pure function of `(seed, cx, cz)`, so a column built
there is byte-identical to an inline one, and the first ask for a column the
store already has is answered by the store (`Stats::already`) rather than
queued. The stream path sends only columns whose whole ring is stored, so the
light pass never builds on a session thread; the send path falls back to the
inline build only when a request is dropped (a full queue) or a bounded wait
expires. `PLUSMC_GEN_THREADS=0` is the inline arm on the same binary.

Shape: 30 bots, seed 42, spread 128, view distance 8, 45 s, two cells per arm,
alternating. The box was contended throughout (idle 0-63%, load 15-121), so all
four records are `busy: true` with their reasons; the per-CPU-second column is
the form that does not depend on the neighbours.

<!-- check:numbers
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-genpool-off-busy-r1.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-genpool-off-busy-r2.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-genpool-on-busy-r1.json
bench/baseline/2026-10-18-i5-4570-30bots-loop-worldgen42-spread128-genpool-on-busy-r2.json
-->

| cell | load before -> after | stored columns | columns/s | per CPU-s | tps min | mspt | chunks (distinct) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| inline r1 (`GEN_THREADS=0`) | 15.41 -> 120.52 | 76 | 1.53 | n/a | 19.11 | 1.37 | 956 (32) |
| inline r2 | 60.32 -> 74.14 | 78 | 1.58 | 0.58 | 19.12 | 1.22 | 1020 (34) |
| pool r1 | 120.52 -> 62.61 | 1101 | 22.35 | 10.97 | 9.70 | 9.61 | 10967 (886) |
| pool r2 | 74.14 -> 39.01 | 1599 | 32.99 | 11.99 | 14.42 | 9.69 | 12201 (1330) |

Read as pairs: **14-21x the stored columns per second** and **19-21x per CPU
second** (0.58 against 10.97 and 11.99), with the wire carrying 26-39x the
distinct chunks. The off arm's per-CPU cell for r1 is missing for the reason the
memo table's on cells were: the sampler's last reading preceded the fill's last
column.

What the pool's own shutdown line adds (it is in each record as
`generation_pool`): 3,045 asks accepted per storm, **1,486-1,525 answered
"already stored"** — thirty sessions asking for the same square build it once —
0 dropped, 0 failed, and 1,408-1,927 still queued when the bots left. That last
number is the honest limit of this slice: the pool is now the bottleneck, not
the session threads, so its thread count (and the per-column CPU cost above it)
is where the next win is.

What it costs: the tick. `tps min` is 9.70-14.42 with three generating threads
against 19.11-19.12 inline, on a box already at load 74-121 — three threads and
the sim on one machine is the trade, and the loaded-window average still holds
19.74-19.87 TPS (mspt 9.6-9.7 against 1.2-1.4) because the tick is never *late*
for a whole window, only for the seconds the pool saturates. A host that would
rather keep the tick than the join can set `PLUSMC_GEN_THREADS=1`.

**Was it the memo's hits?** Yes, and each record now says so. The pool cells ask
`BiomeIndex::search` 32.1M/2.0M (94.1%) and 45.7M/2.9M (93.9%) times — hits
against cold searches — holding 16,747 and 46,199 entries across four threads,
with 122 and 177 refills. That is ~20,000-30,000 answers per built column and
~1,800-2,900 cold searches: the R-tree is not getting cheaper per search, it is
not being run. The line's per-thread tail says where those entries live, which
is the part an aggregate hides — a 4-bot cell shows `threads
15097e@94.3% 1846e@94.4% 886e@94.3% 235e@94.4%`: one warm memo doing most of
the work and three cooler ones following it, not a cold walk that got cheap. The inline cells are the same property from the other side:
2.29M/120.7k (95.0%) across 2 threads in r1 and 69.7M/3.65M (95.0%) across **31
threads** in r2, with the per-thread memos summing to 210,598 entries against
the pool's 16,747-46,199. So the pool also bounds the memo's memory: the entries
multiply with the number of threads that generate, and the pool keeps that at
four.

Two bugs the measurement found, both fixed before these cells were filed:

* **Shutdown drained the queue.** A 45 s storm left ~1,500 accepted columns
  queued, and the destructor joined the workers only after building all of them
  — a 45 s cell took 72 s to exit, generating columns nobody would read. The
  destructor now discards what has not started (generation is pure, and nothing
  is waiting) and joins the one column per worker that is already inside the
  store; the same cell now tears down in ~5 s (52-53 s total).
* **The spawn burst's wait was per column.** `wait_for_ring(..., 15000)` once per
  column is seventy minutes for a view-distance-8 square if the pool is wedged,
  which is a hang wearing a bound. A 60 s budget now caps the whole burst, with
  the 15 s per-column wait inside it — short enough to bound a wedged pool, long
  enough that a contended one does not fall back to inline builds (an earlier
  attempt with a 15 s total budget did exactly that: the pool built 367 columns
  while thirty sessions generated their own copies of the square).

A note on what `generation.columns` counts, because the two numbers differ by
25x in the inline arm: it is the store's *cumulative* `world_chunks_stored`
(`core/metrics.h`), so it counts columns that were stored; `column builds` on
the shutdown line counts every `generate_chunk`, including the generated reads
the inline light pass and spawn scan make and never store (2,072 builds against
76 stored in inline r1). The table's rate is stored columns, which is the
throughput a player waits for; the builds number is the work it cost.

That counter was added because the earlier form of this block read the
*resident* gauge (`world_chunks`), which a budget breaks: a store pinned at its
1,024-column ceiling would report 1,024 columns generated however much it had
actually built, and one evicting every second would report a fill of zero. The
cumulative counter is never decremented by eviction, the idle release or
`clear()`, so a cell near a chunk budget now reads the same rate as an
unbounded one doing the same work. The block still falls back to `world_chunks`
for a server that predates the key, and records which series it read as
`generation.counter`, so an old cell and a new one are not silently compared.
`column builds` remains the other side of the ledger: how much work a stored
column cost.

### The same quart cell 64 times: a per-chunk biome memo (21 Oct)

The memo above answers the *search*; it does not stop the *question* from being
asked. `SurfaceSystem` asks `MultiNoiseBiomeSource` at the quart cell covering
the block it is about to rewrite, so the 4x4x4 blocks of one cell ask the
identical question up to 64 times, and every ask re-runs `cachedClimateSampler`'s
six router reads before the memo above can answer at all. The surface pass walks
most of a column's stone, so those reads are a large share of what building a
served column costs.

`WgNoiseChunk::biome_at_quart` is now that memo: a 512-slot direct-mapped table
on the chunk object, keyed by the three quart coordinates, in front of
the per-thread target memo (`world/worldgen_chunk.h`). The slot is chosen by a
hash of the coordinates and the stored coordinates are compared, so a collision
is a miss and a recompute, never another cell's answer. The surface stage's
`biome_at_quart` callback (`surface_chunk_inputs`) points at it, which is also
the callback the carve stage's re-top uses, so both share the column's answers.
The memo is per chunk, so it dies with the column and needs no eviction or lock.

A/B arm `PLUSMC_BIOME_QUART_MEMO=off`, same binary, arms alternating. The cell is
`tools/bench_column.cpp`'s served path — `fill_generated_carved_chunk`, 16
columns x 2 reps, so 32 columns per run — measured in `time`'s **user** seconds
because wall on this box is the neighbours' number (the same runs' `real`
spanned 5.0-9.9 s):

| arm | user CPU for 32 served columns | per column |
| --- | ---: | ---: |
| `PLUSMC_BIOME_QUART_MEMO=off` | 2.03 / 2.03 / 2.03 s (3 reps) | 63.4 ms |
| memo on | 1.44 / 1.45 / 1.44 s (3 reps) | 45.1 ms |

**1.41x** the CPU per served column with the memo bypassed (**29%** less with it
on), and the reps of an arm agreed to 0.2% and 0.4%. The wall `best` per column
over the same runs was 220.6-305.1 ms off against 146.2-202.4 ms on at a load of
56-262, which is direction only; the CPU number is the one that repeated.

Memoising a pure function's answer cannot move a cell, and the fixtures say so:
`plusmc-worldgen-test` still passes all **152,191** checks — 12 surface chunks and
2 carved chunks state-identical, the carved bridge's 28 moved columns included —
and `plusmc-heightmap-test` passes.

### One downward walk for a column's heightmaps (21 Oct)

`recompute_column_heightmaps` is the other per-column cost that was paid once per
map: each heightmap walked the column on its own, and on a fresh column its
stored entry is 0, so every map started at the top of the section stack and
walked down through the tens of air cells above the surface — three walks of up
to 384 cells, each cell a packed palette read and two state compares
(`is_opaque_for`). The walk is now one pass from the highest start bound: each
map resolves at its first opaque cell and drops out, an unchanged palette key is
compared once for every map, and a column whose surface did not move is found at
its stored entry rather than above it. The predicate per map is untouched, so the
answers are the ones the separate walks produced; `plusmc-heightmap-test` and the
generated columns' heightmap pins in the worldgen fixtures (including the carve's
28 moved surface tops) are the check.

A/B arm `PLUSMC_HEIGHTMAP_SINGLE_WALK=off`, which restores the per-map walk
(each map's own loop, one `get_state_at` and one `is_opaque_for` per cell per
map, same start bound and same predicate), on the same binary. 64 served columns
per run (`plusmc-bench-column --columns 32 --reps 2`), `time`'s **user** seconds,
three pairs:

| arm | user CPU for 64 served columns | per column |
| --- | ---: | ---: |
| `PLUSMC_HEIGHTMAP_SINGLE_WALK=off` | 4.56 / 4.54 / 4.53 s | 71.0 ms |
| combined walk | 4.33 / 4.32 / 4.29 s | 67.4 ms |

**3.6 ms less CPU per served column** (5.1% of the before column), and the arms'
own spread was 0.7% and 0.9%. `plusmc-worldgen-test` passes all 152,191 checks
with this arm off as well, carved fixtures and the bridge's 28 moved tops
included, which is the state-identical claim rather than an argument about it.

### One `NoiseChunk` per column: the carve stage carries the surface stage's (21 Oct)

`fill_carved_chunk` used to run `buildSurface` over one `WgNoiseChunk` and then
build a *second* one for `applyCarvers` — the aquifer the carver asks at every
cell it replaces. That is not the game's shape (`applyCarvers` is handed the same
`NoiseChunk` `buildSurface` just wrote) and it was not free: the second chunk
re-wraps the router (its flat caches sample and fill eagerly), allocates the
aquifer's 16 x 12 x 16 lattice and its surface-sampling caches, and starts its
caches cold, so the cells the noise fill had already asked the aquifer are asked
again. The surface stage's chunk is now carried into the carve stage: one
chunk, one router, one aquifer, one biome memo per column
(`world/worldgen_chunk.cpp`; the two halves are `fill_surface_with` and
`carve_with`).

It is the same answer, not an approximation: every read either stage makes is a
pure function of the position (the aquifer's status and preliminary-surface
memos are keyed by position; the flat caches are keyed by quart cell), and the
stateful density markers fall through for a point context
(`worldgen_density.h`), which is the context both stages use. The A/B arm
`PLUSMC_CARVE_CHUNK_REUSE=off` builds the second chunk exactly as before, on the
same binary. 64 served columns per run, user seconds, ABBA ordering (two pairs,
four runs an arm):

| arm | user CPU for 64 served columns | per column |
| --- | ---: | ---: |
| `PLUSMC_CARVE_CHUNK_REUSE=off` | 4.41 / 4.41 / 4.46 / 4.44 s | 69.2 ms |
| carried chunk | 4.34 / 4.37 / 4.34 / 4.33 s | 67.9 ms |

**1.3 ms less CPU per served column** (1.9%); the arms' spread was 1.1% and
0.9%. Most of the saving is the second chunk's construction, which the noise
fill and surface rules have already paid for once: the aquifer's status cache is
only warm where the fill asked (density <= 0, the air and fluid column), so the
deep cells a carver rewrites still compute their own fluid status — that half
was never in the surface stage's path and does not move.

Re-run on the relinked `plusmc-bench-column` once the tree settled and the box
was quieter (same 64 columns, four alternating pairs): 3.00 / 2.99 / 2.96 /
2.98 s off against 2.94 / 2.89 / 2.92 / 2.91 s on — 1.05 ms per column, 2.3%.
The absolute cost is lower on an idle box; the direction and the size of the win
are the same, and each arm's own spread stayed under 1%.

The two changes are additive, which is the check that neither is measuring the
other: both arms off is the pre-change column (`PLUSMC_CARVE_CHUNK_REUSE=off
PLUSMC_HEIGHTMAP_SINGLE_WALK=off`), 128 columns per run, two pairs:

| served column | user CPU for 128 columns | per column |
| --- | ---: | ---: |
| before (both arms off) | 9.13 / 9.13 s | 71.3 ms |
| after (both on) | 8.50 / 8.56 s | 66.6 ms |

**4.7 ms less CPU per served column, 6.6%** — 1.3 + 3.6 = 4.9 ms from the two
tables above, inside the run-to-run spread. The absolute per-column numbers are
larger than the quart-memo table's 45.1 ms because the box was busier during
these runs (a game client on one of its four cores plus sibling builds); the
ratios within a table are the measurement, and the wall clock on this box is the
neighbours' number.

Verification for both: `plusmc-worldgen-test` passes with either arm off or
both (`152,191` checks, the 12 surface and 2 carved fixture chunks
state-identical, the bridge's 28 moved tops), `plusmc-heightmap-test` passes
with its arm off, `tests/worldgen_wire_test.py` passes against the freshly
linked server (blocks, heightmaps, biomes, sky light, keep-alive, SIGTERM), and
the bench target was rebuilt to completion in `build-buffy2` (the relink earlier
blocked by sibling builds).

### A project-wide bug sweep (22 Oct)

Ten failures came out of one full `ctest` run, and the sweep around them found
four defects no fixture had caught. All are fixed and verified; the list is here
because each one is a class, not an incident.

- **`WgState::name` is a `const char*`, and two compares treated it as text.**
  `cfg.b.name != "minecraft:air"` (the lava lake) and `cfg.b.name ==
  "minecraft:nether_wart_block"` (the huge fungus) compared *pointers* against a
  literal. They answered correctly only because the compiler pooled the two
  string constants in one translation unit — `-fno-merge-constants`, LTO or
  another toolchain would have changed what the generator places, with no test
  to notice (the fixtures pass either way, because the pooled pointer happened
  to be the same one). Both now compare contents.

- **The redstone settlement fed a wire's power back in as its neighbour's
  *source*.** `update_redstone_area`'s `source_signal` used `emitted_toward`,
  which hands a wire its own power; `redstone_wire_power` then took the max of
  that and the decremented adjacent value, so removing a source left the run at
  14 instead of decaying to 0 (`redstone_test.cpp:86`: the wire at (1,0,0) kept
  its strength after the block was erased; the memo of the world's *old* values
  is what hid it on the way up). Wire neighbours are now skipped in
  `source_signal`: only the `adjacent` array, which decrements, carries
  wire-to-wire power. `plusmc-redstone-test` passes.

- **Twenty-three expressions drew twice from one generator without sequencing
  the calls.** `rng.next_int(8) - rng.next_int(8)` is ordered by the compiler,
  not the standard — clang left to right, gcc right to left — so the same seed
  would decorate differently on Linux. Every feature-scatter site now goes
  through `draw_difference(rng, a, b)`, which states the order once:
  `tools/check_rng_order.py` is clean (432 draws, no hits) and the worldgen
  fixtures still pass all 152,191 checks, i.e. the order on clang is the one the
  fixtures were captured with. The checker was over-reporting the other way,
  too: a draw in an `if (...)`/`while (...)` clause and a draw in the body were
  treated as unsequenced, which the standard orders; its control parentheses now
  count as a full-expression boundary, so the 23 hits above are the real ones.

- **Dead code the warning sweep found.** `-Wunneeded-internal-declaration` on
  `kCellsPerLong` in `world/chunk.cpp` meant the generic `unpack_cells` template
  had no instantiation left at all: the Anvil loader moved to
  `SectionCells::assign_packed` and left the old path, its helper and the
  `set_cell` pair it used (`section_cells.h`) behind. `plugin_host.cpp`'s
  `log_level_name` was the same story. All removed; `plusmc-core` now compiles
  with zero `-Wall -Wextra` diagnostics into a clean tree (`build-buffy-warn`).

Two test defects came with them, not product ones. The mob pen's six cows spawned
at `0.5 + (i % 3) * 3.0`, which puts the third column at x = 6.5 — inside the
two-high rim the same test documents as |x| = 6 — so `inside` failed on the first
tick and the stroll loop (whose condition is `inside`) stopped before it could
walk; three columns at `* 2.5` keep all six in the interior, and the pen now
passes on its own terms. And `advancement_wire_test.py`'s two `--worldgen` joins
asserted the first advancement flush inside a fixed 2 s window while the server
was still streaming its view square (~30k chunk packets; the flush arrived at
18 s on this box). The wait is now `drain_until(CB_UPDATE_ADVANCEMENTS)`; the
assertion on what the flush carries is unchanged.

And `skeleton_arrow_test.py` billed one arrow for the run's whole damage: it read
`took = 20.0 - healths[-1]`, but by the time it took its reading three arrows had
landed (the point-blank one of step 2 on its very first tick, before the
teleport), each for 4.0 with natural regeneration between them — 9.667 is three
4.0 hits minus 2.333 of regeneration, not a double hit. The server deals exactly
4.0 per arrow, and a genuine repeat would meet the player's ten-tick
invulnerability window (`survival.cpp`). Every `set_health` the test receives now
records the drop from the previous packet and step 4 waits for the next entry,
so one arrow is one assertion; three consecutive runs read 4.0.

Also verified in the sweep: the frame-reader fuzz driver (ASan + UBSan) ran
60,000 inputs with no crash; `plusmc-worldgen-feature-test` (366 checks),
`plusmc-worldgen-test` (152,191), `plusmc-heightmap-test`, `plusmc-mob-test`,
`plusmc-redstone-test`, `world_light`, `craft`, `redstone-wire`,
`skeleton-arrow-wire` and `advancement-wire` all pass. One failure is left open:
`projectile-wire`'s summon step expects the zombie on the ring's +2 and reads +1
at that spot, because `mob_place` nudges a blocked spawn to the nearest free cell
that has a floor (the documented behaviour since the walled-corridor fix) and
that cell is occupied in this seed's terrain. `light-pool-leave` (a five-minute
soak) was not re-run once the box's load average reached 186 with sibling
builds.

### The column's own blocks, read as palettes: the light pass stops copying a state per cell (22 Oct)

Generation-time sky light had the chunk it was lighting and read it the slow way.
`fill_generated_sky_light` passed `compute_chunk_light` two callbacks:
`env.get_block`, which returns `BlockStateKey` **by value** — two `std::string`s,
and their heap buffers once a name is past the small-string limit — for every one
of the ~98k cells the flood asks, and `env.height`, a heightmap decode per column
query. The engine already has the faster path: when `env.region` is set,
`kind_at` reads a chunk cell through `cell_index_at` (palette entry index) and a
per-section table of `light_kinds`, built once per palette entry instead of per
cell, and `height_at` reads the column's heightmap directly. The generation pass
is the one caller with the chunk in hand and it was not using it.

The chunk now hands the engine a `LightRegion` with its own column in the centre
slot and the eight ring slots null (a null slot reads as air, the same answer the
callbacks gave outside the chunk). `centre_only` stays set, so the halo columns
are still marked unmodelled rather than "open sky": the result is the same pass,
cell for cell. A/B arm `PLUSMC_LIGHT_REGION=off` is the callback path, on the
same binary.

**The measurement.** `plusmc-bench-column`, 128 carved columns per run
(`--columns 32 --reps 4`; the bench's stage is `fill_generated_carved_chunk`,
while the server's store now goes one stage further and decorates, where the
light pass runs twice and the same saving applies), `time`'s **user** seconds
(the box is shared and wall is the neighbours' number), three alternating pairs:

| arm | user CPU for 128 columns | per column |
| --- | ---: | ---: |
| `PLUSMC_LIGHT_REGION=off` | 8.64 / 8.61 / 8.66 s | 67.5 ms |
| region (shipped) | 5.77 / 5.66 / 5.77 s | 44.8 ms |

**22.7 ms less CPU per carved column, 34%** — the arm's own spread was 0.3% and
1.9%. Measured on its own at 32 columns, the light region is 2.11/2.12 s against
1.47/1.48 s: 20.0 ms per column, 30%. The rest is the two smaller changes below,
and the numbers sum inside the pairs' spread.

**It is the same light, not approximately the same.** `plusmc-light-seam` run with
the arm on and off reports the same tallies field for field — **7,362,527 of
7,372,800** sky cells agreeing (**7,363,599** block), 0 brighter, 0 above a
surface, 0 inside an opaque block, max −14, and the same **5,258 edge / 5,015
interior** split of the 10,273 dim cells — across the same 75 columns and the
same three seeds. The two arms differ only in how a block is read, so the pins in
`tools/light_seam.h` and the record CI compares against are this run's, and
`world_light`'s generated-vs-relight checks pass with either arm. (Those are the
22 Oct tallies; the tree moved afterwards and the pins and the record were
re-recorded together on 28 Oct — see *The seam pin, re-recorded* below.)

### A column's heightmaps start where its blocks end (22 Oct)

The combined heightmap walk already starts each map at `max(stored, changed_top)`
— the previous answer and the highest cell a write reached — but a generated
column's maps are *fresh*, so `stored` is 0 and the walk started at the top of the
section stack (`height`), through every air cell above the terrain. A bulk writer
walked every cell it wrote, so it knows each column's highest non-air cell, and no
heightmap answer can be above it (the answer is an opaque cell, hence non-air).
`Chunk::rebuild_after_bulk_write` now takes those per-column tops and
`recompute_column_heightmaps` uses them for the fresh-column case: the search
starts at the highest cell that can possibly answer instead of at 384.

The hint is exact by that argument, and `plusmc-worldgen-test` (152,191 checks,
the carved fixtures and the bridge's 28 moved tops included) and
`plusmc-heightmap-test` pass unchanged; `tests/worldgen_wire_test.py`'s heightmap
entries are the same `768` per chunk (see the pre-existing wire note below).A/B arm `PLUSMC_HEIGHTMAP_TOP_HINT=off` passes `nullptr`, which is the old full-stack
start. 64 carved columns per run, three pairs: **1.49 / 1.49 / 1.49 s** off
against **1.46 / 1.45 / 1.45 s** on — **1.0 ms less per column, about 2%**.
(The first version of the hint was invisible because it only applied when
`stored != 0`; a fresh column never is, which is why the fresh-column branch is
what this change is.)

### Two more graphs removed per column (22 Oct)

Two smaller pieces from the same review, both exact by construction and both
kept even though the clock barely sees them:

* **The surface rule tree is built once per generator, not twice per column.**
  `build_overworld_rules` allocates a few hundred immutable condition and rule
  nodes from static data, and `buildSurface` and the carver's re-top context each
  built their own copy. `WgOverworldGenerator::surface_rules()` builds it once
  (lazily, with `std::atomic_load`/`store` so the generator stays copyable and the
  generation pool can share it) and passes it to both stages; the tree holds only
  positional factories, no per-chunk state. A/B arm
  `PLUSMC_SURFACE_RULES_CACHE=off` builds both per column. 128 columns, two
  pairs: 5.76 / 5.80 s off against 5.73 / 5.73 s on — **0.4 ms per column
  (~0.6%)**, consistent in direction and too small to call more than that.
* **The biome fill reads the terrain stages' chunk.** `fill_biome_chunk` wrapped
  a third density graph over the same chunk-local caches for its 1,536 climate
  samples, after the noise, surface and carve stages had already built and warmed
  one. `fill_carved_chunk_with_biomes` keeps that chunk alive through the biome
  fill (`chunk.biome_at_quart`, the same memo the surface rules use); headless
  arm `PLUSMC_BIOME_CHUNK_REUSE=off` builds the separate graph. The cell order
  and quart coordinates come from one `fill_biome_cells`, so the two arms cannot
  drift. Measured: **within the run-to-run noise** (5.73 against 5.72–5.73 s per
  128 columns); it is kept for the graph it no longer builds, not for a claim.

The equivalent evidence for the tree and the biome cells is the same fixture
run: `plusmc-worldgen-test` passes all **152,191** checks with either arm off and
with both, and `plusmc-heightmap-test` passes with its hint off.

**The decorated column no longer lights itself twice.** The store's stage is
`fill_generated_decorated_chunk`, and `fill_from_codes` ran the sky-light pass on
the carved column, applied the features over it, then ran the pass again on what
the features left. Decoration reads blocks, biomes and heightmaps; it never asks
for light, so the first pass was computed and then overwritten. It is now skipped
when the stage is `kDecorated` (A/B arm
`PLUSMC_DECORATED_SINGLE_LIGHT=off` restores the double pass).
`plusmc-worldgen-feature` passes either way. 16 decorated columns per run, two
pairs: 1.04 / 1.02 s off against 1.02 / 1.00 s on — **~1.2 ms per column**, about
2% of a decorated column (the feature pass dominates it).
`plusmc-bench-column --decorated` is the arm that measures it; the carved table
above is not that column.

### End to end: the pool stores ~1.5x the columns per CPU second (22 Oct)

The bench above is server-free, so the last question is whether the store's
generation pool sees the saving. It does, and the end-to-end ratio is the
bench's. The cell is 20 **stationary** bots on a 128-block spread, generated
seed 42, view distance 4, a 30 s window after a 3 s join settle, one frozen
binary (`/tmp/plusmc-soak`, SHA-256 `72c8f3f1…`), arms alternating ABBA through
the same binary's environment (`pre` = all five arms off, `shipped` = defaults):

| arm | stored columns | fill s | columns/s | server CPU s | **columns per CPU-s** | distinct chunks |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| pre r1 | 251 | 40.33 | 6.22 | 36.91 | **6.80** | 115 |
| pre r2 | 210 | 39.53 | 5.31 | 30.78 | **6.82** | 111 |
| shipped r1 | 399 | 41.12 | 9.70 | 38.15 | **10.46** | 243 |
| shipped r2 | 546 | 37.39 | 14.60 | 50.54 | **10.80** | 333 |

**1.54–1.59x the stored columns per server CPU second**, and the arms' own
spread is 0.3% and 3.2%. That is the same effect the bench measured: 34% less
CPU per carved column predicts 1.52x, and the pool (which builds the decorated
stage) delivers it. The distinct-chunk column follows the rate — a faster
builder hands the sessions more of their view inside the same window.

**What these cells are not.** The box was at **0.0% idle** with a sibling build
running `clang` on every core throughout (records `busy: true`, load 63–168,
`busy_reasons` naming the compilers), so the loaded TPS (0.67–0.88), work per
tick (1.4–2.1 s) and columns/s are the *box's* numbers, not the server's; only
the ratio of stored columns to the server's own consumed CPU seconds is read
here. A first attempt at 24 bots / view distance 6 was thrown away rather than
filed: load went to 338, the loaded window read 0.1 TPS and 5.1 s of work per
tick, and that record measures the neighbours. The quiet-box cell this file
already owes for the worldgen path is still owed; these four records are the
paired busy-box evidence in the meantime
(`bench/baseline/2026-10-22-i5-4570-20bots-loop-stationary-worldgen42-spread128-vd4-{pre,shipped}-busy-r{1,2}.json`).

**What was red, and why it was not this work.** `tests/worldgen_wire_test.py`
was red when this section was written: the server's store fills columns through
`fill_generated_decorated_chunk` (`memory_world.cpp`), while the test compares
against the **carved** dumps, so the first difference it reported was a
decorated ore (`minecraft:deepslate_redstone_ore`) where the carved fixture has
`minecraft:deepslate`. It reproduced on the same binary with every arm this
change adds set to `off`, which is what made it pre-existing rather than a
regression here. The store now honours `PLUSMC_WORLDGEN_STAGE=carved`
(`MemoryWorld::generate_chunk`), serving the parity stage from the same binary —
unset is the decorated world a player joins — and the test is green again (27
Oct: both chunks' 98,304 blocks, heightmaps and biome cells match the carved
dumps, and the join's seed matches `obfuscateSeed(42)`). `world_light` is green
too: its seam pins were re-measured on the decorated column and are recorded
with the 22 Oct baseline (see the seam section below).

### The chunk's own I/O: the body encoder, the record reader, and the 4 KiB quantum (22 Oct)

The column measurements above are generation. This is the other end: what a
column costs when it is sent, when it is read back from disk, and what it
occupies there.

**The body encoder did three passes where one is enough.** `encode_chunk_body`
(the packet a client's chunk arrives in) walked each section's 4,096 cells to
build a rank-mapped `std::vector<int32_t>`, then `pack_cells` walked *that* into
longs, and a section whose cells are all one value (most of a generated column's
sections) paid the same 4,096-cell loop as a mixed one. It is now one pass: the
palette's rank table is applied while the packed word is written, the counts the
section header carries come out of the same loop, and a `SectionCells::uniform`
section is a repeated word and a multiply — it is not read at all. The bytes are
unchanged: the 4-column body hash is the same `dcd65e048d9329c6` over the same
251,137 bytes with both encoders, and `encode-fixture`, `encode-global`,
`encode-ow3`, `chunk_cache` and `worldgen-wire` pass.

| step, per column (`plusmc-bench-chunk-io wire`, min of 10) | before | after |
| --- | ---: | ---: |
| `encode_chunk_body` | 1.192 ms | **0.351 ms** (3.4x) |
| zlib, default level | 0.929 ms / 4,193 B | **0.464 ms / 4,350 B** (level 4, 2x the speed, +3.7% bytes) |
| both, per chunk sent | 2.121 ms | **0.815 ms** (2.6x) |

The compression level is now 4 rather than zlib's 6, because the send path is
where a chunk's cost lands and the level is what is left of it after the
encoder. `PLUSMC_WIRE_ZLEVEL=1..9` is the arm; the measured ladder on the same
bodies is 1: 0.244 ms / 5,100 B, 2: 0.271 / 4,971, 3: 0.346 / 4,871, 4: 0.464 /
4,350, 5: 0.627 / 4,261, 6: 0.929 / 4,193, 9: 6.662 / 4,129. Level 1 is another
0.2 ms and +17% bytes; level 9 is 14x the CPU for 1.3% fewer bytes than level 4.
The frame cache (`session.cpp`) is what makes this a per-column cost rather than
a per-recipient one: the second player to want a column re-sends the compressed
frame with no encode and no deflate at all.

**Packing no longer divides per cell (3 Nov).** The single-pass encoder still
computed `i / per_long` and `i % per_long` for all 98,304 cells of a body, and
reloaded the per-palette count pointers on every cell. Both are carried forward
now — a word index and `slot` counter in the packing loops, and the section
counts accumulated in locals — so the inner loop has no integer division and no
aliasing reload. The bytes are unchanged (`encode-fixture` and the 49-column
save comparison see identical output); on the same bench and box, min of 10:

| per column | before | after |
| --- | ---: | ---: |
| `encode_chunk_body` | 0.317 ms | **0.198 ms** (−37%) |
| direct record writer (`save`) | 0.218 ms | **0.106 ms** (−51%) |

The wire body is 60,509 B and deflates to 4,661 B at the default level; the
protocol's minimum bit widths (4 bits per block cell, 1 per biome cell) put the
block sections at ~49 KiB before palettes, so this is a CPU change, not a
smaller-wire one. Reusing the per-thread deflate stream in place of a
`compress2` call per frame measured flat on this box (0.463 → 0.458 ms/frame,
within noise), but it keeps the ~256 KiB stream allocation out of the steady
state; `PLUSMC_FRAME_ZSTREAM=off` is the one-shot arm.

**A cold column no longer builds a tree to throw away.** `parse_nbt_to_chunk`
ran the generic `nbt::parse` over the whole record and then walked the resulting
`nbt::Value` for the dozen fields a chunk has: a vector and a string per tag, for
a 58 KB payload, to fill a column 4,096 cells at a time. `parse_chunk_nbt_direct`
(`world/chunk.cpp`) reads the same record through a bounds-checked cursor
straight into the `Chunk` — the palette canonicalization, the `assign_packed`
unpack and the random-tick recount are the same calls — and skips a field it
does not know by its declared length, so a newer format's addition is not a
parse failure. It is also the narrower reader: anything it does not model fails
and `parse_nbt_to_chunk` retries on the tree path, so the tree is still the
safety net rather than dead code. The two agree on **50 records: the 49
generated columns of the bench and every record in the vanilla fixture region
file**, field for field (heights, palettes, cells, light, entities).

| per record, (`plusmc-bench-chunk-io read`, min of 10) | tree | direct |
| --- | ---: | ---: |
| parse only | 0.219 ms | **0.122 ms** (1.8x) |
| cold read (inflate + parse) | 0.362 ms | **0.252 ms** (1.44x, inflate alone 0.123) |

That is 30% off the one thing a player waits for when walking into terrain the
store does not hold, and it is flat in the record's tag count rather than in its
cells.

**The disk format itself will not give up 10%.** The record is already
palette-packed and deflated, so the only levers are what to store and how hard
to compress, and both were measured on 49 decorated columns
(`plusmc-bench-chunk-io disk`, one region record per column, `[u32 len][u8 2]`
plus zlib at 6):

| variant | compressed | sectors (4 KiB each) | per column on disk |
| --- | ---: | ---: | ---: |
| full | 4,818 B | 80 | 6.53 KiB |
| no heightmaps | 4,549 B (-5.6%) | 79 | 6.45 KiB |
| no uniform-15 sky arrays | 4,637 B (-3.8%) | 78 | 6.37 KiB |
| no sky light at all | 4,277 B (-11.2%) | 74 | 6.04 KiB |

The number to read is the second one: a record is `ceil((bytes + 5) / 4096)`
sectors, our average payload sits at 4.8 KB, and **no combination of the optional
parts moves a record below 4,096 bytes** — dropping *all* the sky light (which
the client renders, so it is not optional) is the only one that saves sectors at
all, and it saves 7.5%. zlib 9 is 1.1% of bytes for 14x the save CPU (31 ms per
column), which the sector quantum then erases. The honest conclusion is that the
per-column disk cost of this format is the 4 KiB sector, not the compressor: the
column is 4.8 KB and the file charges 6.5 KiB for it. Nothing was changed here
for a number the format cannot deliver; what a save *can* get cheaper is the
serializer's own tree, which is the same shape of win as the reader's and is not
attempted in this slice.

**What this does to a tick.** The send path compresses under `stream_mu` and
`drain_chunk_stream` holds it for a batch of up to nine columns, which is the
window the sim loop can wait on when it relays to that session. Nine columns at
the old 2.12 ms are 19 ms of lock; at 0.81 ms they are 7.3 ms — the same batch,
under half the worst-case stall, and that is the consistency half of this
change: nothing about the tick's shape moved, the work inside the window halved.
The 154 ms join peaks recorded above are a different (generation-side) story and
are not claimed to have moved.

Reproduce: `./build/plusmc-bench-chunk-io wire|read|disk`. The box was shared
while these ran (load 6-19), so each number is a minimum over 10 repetitions
rather than a mean, and the before/after pairs for the encoder were taken by
linking the same probe against the pre-change and post-change `libplusmc-core.a`
in one sitting.

### Sky light at generation, off the send path (18 Oct)

(`world/generated_chunk.cpp`; the prototype and its numbers lived in a scratch
checkout, this section is the ported form)

The join storm's other half is the light pass. A generated column's sky light is
a function of terrain the generator has already computed, yet the send path
discovered it the expensive way: `ensure_chunk_light` built the column's whole
3x3 ring (`warm_light_region`) and ran a nine-column relight before encoding one
body — nine generations and a flood fill to send one column. That is why the
cell below moved 15 distinct chunks in 45 s: every send stalled on its own ring,
and the pool's build rate was whatever the blocked session threads overlapped to.

`fill_from_codes` now writes each section's sky arrays before returning. It does
it by running the engine's own sky pass over the column — `compute_chunk_light`
with `centre_only`, so the ring is unmodelled instead of being read as fully open
air: the same per-column source rule and the same flood. That is what lights an
overhang's underside, a cave mouth and a shaft's floor, all of which a height
shortcut reads as 0. `chunk_has_light` is therefore true for every generated
column and `ensure_chunk_light` returns on its first line: one generation plus a
store hit per column sent, no ring, no relight.

The first port did it differently: 15 above the column's own surface, 0 below,
with a border cell shaded to 14 against the neighbour's height (four neighbour
heights off the generator's *noise* stage). The shading was removed on 21 Oct —
it wrote light into solid blocks and every uncached neighbour height was a
16x16x384 noise fill — and the own-height rule that replaced it was itself
replaced the same day by the centre-only pass, which is exact wherever the light
comes from the column's own terrain. The send-path win in the 18 Oct table below
is the ring and the relight, which every version skips.

Same cell as the pool's own table (40 stationary spread-256 vd8 bots, seed 42,
45 s, 1,024-column cap), one binary each side. Both records are `busy: true`; the
off arm ran at load 85-138, the on arm at 3.7-7.9.

<!-- check:numbers
bench/baseline/2026-10-18-i5-4570-40bots-stationary-generated42-spread256-vd8-skylight-off-1024cols-busy-r1.json
bench/baseline/2026-10-18-i5-4570-40bots-stationary-generated42-spread256-vd8-skylight-1024cols-busy-r1.json
bench/baseline/2026-10-18-i5-4570-40bots-stationary-generated42-spread256-vd8-skylight-1024cols-busy-r2.json
-->

| arm | load before -> after | distinct chunks | sends | tps min | rc |
| --- | --- | ---: | ---: | ---: | ---: |
| off (send-time relight) | 85.85 -> 137.61 | 15 | 566 | n/a | 0 |
| **on, r1 (light at generation)** | 3.66 -> 7.92 | **663** | 12,003 | 19.46 | 0 |
| on, r2 (same binary, busier box) | 12.54 -> 18.07 | 289 | 11,560 | 19.92 | 0 |

19-44x the distinct chunks in the same window, with the tick never starved
(`tps min` 19.46-19.92) and the store still inside its 1,024-column cap. The
two on arms are the same binary on a box at different loads (3.7-7.9 against
12.5-18.1), and the 15 is far below either; the off arm's record is from earlier
the same day, before the pool and relight edits that landed between the two
binaries. The ported tree passes the six focused ctests (`light`, `world_light`,
`light_relight_race`, `chunk_cache`, `worldgen`, `chunk_generation`) and the
`worldgen-wire` integration test (blocks, heightmaps and biomes still match the
vanilla dumps; both light layers are present now — the sequence's sky light, and
a block layer once the served column became the decorated one, whose lava and
glowstone have to reach a client lit; the carved fixture chunks hold no emitter,
so their block layer stays all-zero).

**What the border step cost (18 Oct, the neighbour half).** In the scratch (same
cell, own-height-only against own+neighbours): 607 distinct against 324, because
a neighbour height that is not cached is a noise-stage fill of that chunk, and
there is no height-only generator entry point to ask — `fill_surface_chunk`
builds the whole 16x16x384 code array, so the noise stage is the cheap one.
Uncached per-column sampling collapsed the same cell to 5 distinct chunks. That
cost is why the step is gone as of 21 Oct: the fill asks for no neighbour height
at all, so a `heights_at(cx, cz)` entry point is no longer needed for it.

**Limits.** The pass is exact for the column's own terrain and blind to the ring:
light that enters across a chunk border from a neighbour's source is missing, in
both layers (a neighbour's torch or lava lights this column in the engine's
answer and not in the generated one). The seam benchmark prices the sky half:
across 75 columns it is 10,050 of 7,372,800 sky cells (0.14%), 5,181 of them on
a cell of the chunk's edge and 4,869 deeper in where the spill had up to 14
blocks of reach.

The seam is now measured rather than assumed, at two scales, and both measure the
column the server actually stores: the decorated one (surface rules, carvers and
the feature stage). `world_light_test`'s *generation-time sky light against the
engine's own relight* generates two columns (the two chunk positions the worldgen
fixtures pin, not their carved blocks), relights each over its eight generated
neighbours, and walks both layers cell for cell. On those two: **196,145 of
196,608 sky cells agree; 463 are too dim and none is too bright.** The ocean
column is 167 cells short (117 on the edge, 50 further in, at most 3 levels) and
the land column 296 (139 and 157, at most 8): all of it light a neighbour's
source spills in across the border, which a pass with no ring cannot see. The
ocean used to be exact when the measured ring was all water; the decorated ring
is not, so a neighbour's obstruction and the feature stage's emitters now stand
within the 15-block reach, and the pinned number moved with the store's stage
rather than with the light engine. Block light is dimmer on both (1,621 and 107
cells) for the same reason: generation lights the column's own emitters and
stops at its border, so anything the ring holds is missing from its answer. The
numbers are pinned in `tools/light_seam.h`, so a generator or light-engine
change that moves them has to move them deliberately.

`plusmc-light-seam` (`bench/light_seam.cpp`, the same measurement) is the
many-column version: a 5x5 chunk grid for each of seeds 42, 7 and 2026. Across
those 75 columns **7,362,750 of 7,372,800 sky cells agree (0.14% differ)**, 0
disagreements are at or above a surface, and none is too bright; the per-seed
error is 0.28%, 0.00% and 0.13%. The tally splits the 10,050 dim cells by where
they are: **5,181 on a cell of a chunk's edge** — where the ring's light crosses
first — and **4,869 in the interior**, the spill that reached up to 14 blocks in.
That split is the reason the grid is 5x5 rather than 3x3: with 25 columns per
seed the interior half is sampled across enough terrain to read, instead of
turning on whether a single border-adjacent cave exists. Block light misses the
ring the same way — 9,294 cells disagree, all of them dimmer (max 14), 4,069 on
the edge and 5,225 inside — because the pass seeds and floods the column's own
emitters but nothing a neighbour holds.
The run is recorded in
`bench/baseline/2026-11-01-i5-4570-light-seam-3seeds-r2.json`, and
`bench/seam_track.py` re-runs it and diffs a new measurement against the newest
record field by field. The probe exits nonzero when a structural claim breaks
(no light at generation, a run in which the two sides agree on every cell, which
a relight that never computed would also produce, a disagreement above the
surface, a brighter cell anywhere, invented block light); moved counts are
printed as deltas rather than held fixed here, because a deliberate generator
change is supposed to move them. `tools/check_light_seam_linux.sh` is the same
measurement in a container — native x86_64 gcc, or `--arch arm64` cross-compiled
and run under qemu — compared against the `SEAM_BASELINE` the workflow names, so
the local check and CI share a pin; the platform check below records what that
leg measured on 27 Oct.

In CI the record is a hard pin. `.github/workflows/ci.yml` runs
`bench/seam_track.py --fail-on-change` against the `SEAM_BASELINE` record, so a
moved total — a layer field, or one seed's own split, which a swap between two
seeds can move while the aggregates stay equal — or a run that measures a
different set of columns fails the build, after the probe's own structural claims
have had their say. A deliberate
generator change re-records the baseline with
`python3 bench/seam_track.py --save` and moves `SEAM_BASELINE` to the new file:
two edits a reviewer can see, rather than a count that drifts. Both layers are
pinned; they are light levels, not timings, and the check below measured that
they reproduce across compilers instead of assuming it.

**Platform check (22-23 Oct, the 5x5 record).** The record above was re-measured
off the development machine: the same source, Release, in an `ubuntu:24.04` gcc
13.3.0 container — native x86_64, and cross-compiled for aarch64 and run under
Docker Desktop's arm64 emulation (qemu; 5,197 s for the 75-column probe).

The first run reproduced the sky layer digit for digit on both legs and came up
16 block-light cells short on both. The decorated columns differed too: seed
2026 (1,-2) had a geode displaced by a cell (1,028 cells swapping
`calcite`/`smooth_basalt`/`amethyst_block`/`tuff`), and seed 42's ring neighbour
(0,3) — which the relight reads and the 5x5 grid does not measure — carried the
same shift. It was a lifetime bug in this port, not a platform difference:
`place_geode` builds its `WgNormalNoise` from a stack-local `double
amplitudes[1]`, while `WgPerlinNoise` kept only a raw pointer to that array. The
noise is sampled after the block closes, so it read whatever occupied the stack
slot next — intact for clang, reused by gcc, which moved the shell one cell.
`WgBlendedNoise::init` had the same pattern with all-ones lists (sixteen octaves
for the two limits, eight for the main noise), latent only while those slots kept
their 1.0s. `WgPerlinNoise` now copies the list into a `std::vector<double>` it
owns, so neither noise can read past its array.

The macOS pin does not move with the fix, so the 22 Oct record stands. On Linux
x86_64 the re-run is the record field for field, both layers — 7,362,527 sky
agree, 10,273 dim (5,258 edge, 5,015 interior), 9,201 block dim — and
`seam_track.py --fail-on-change` prints `no total moved`. The 75 decorated
columns' block-state digests also agree with the macOS ones (0 of 75 differ),
which is the check the geodes now pass. The emulated aarch64 leg was measured
before the fix and not re-run then; re-run on the 23 Oct tree, it matched. The
same script's `--arch arm64` cross-compiles the probe with gcc 13.3.0 and runs
it in an arm64 container under qemu, and all 75 columns matched the pin — the
aggregate was `5b5074c79bb33cd8`, the value x86_64 produced, and the leg took
about thirteen minutes on this box (most of it the probe, at ~6.7 s a column). What the 22 Oct
run saw on that leg was the geode's borrowed array, the same bug.

Re-run on 27 Oct, the arm64 leg builds and probes in about a dozen minutes (six
each, with the cross toolchain image cached) and its 75 columns are **identical
to the host build's, all of them** — the aggregate is `28fb001d7091859d` under
gcc 13.3.0 and the same value under macOS clang. That is the property the leg
exists to check, and it holds: the geode's fixed array no longer depends on
which stack the noise reads. It is *not* the 23 Oct pin's aggregate, though.
Six columns of seed 42 — (0,1), (0,2), (1,0), (1,1), (1,2) and (2,0) — differ
from the 23 Oct record, and the host build differs at exactly those six and no
others, so the drift is the tree, not the emulation. The record was written
before the decoration work now in the tree: the files that decide a decorated
column (`worldgen_feature.cpp`, `worldgen_biome.cpp`, `worldgen_surface.cpp`,
`worldgen_density.cpp`, `worldgen_noise.cpp`, and the fossil, loot and
structure-piece modules) were all edited on 23-25 Oct, after it. Two candidates
were ruled out rather than assumed: turning the fossil kind off leaves all 75
columns unchanged, and no structure start intersects the six chunks. With that
work settled — `worldgen_feature_test` is green again once its two stale table
pins caught up with the generated table, 567 templates and a two-chunk reach —
the pin was re-recorded the same day as
`bench/baseline/2026-10-27-i5-4570-column-digest-3seeds-r2.json`, aggregate
`28fb001d7091859d`. The six columns above are the new values, and both records
now agree with the new pin column for column, macOS clang and emulated aarch64
gcc alike. `COLUMN_BASELINE` in `ci.yml` moves with the file: the same two
visible edits as `SEAM_BASELINE`.

The light seam's aarch64 re-run was owed when this section's platform check was
written, and **27 Oct** it was done and fixed in place:
`tools/check_light_seam_linux.sh --arch arm64` cross-compiles
`plusmc-light-seam` with the same aarch64 gcc and runs it under qemu on the grid
the record was cut on, and the measurement reproduces the 22 Oct record field for
field — 7,362,527 sky cells agree, 10,273 dim (5,258 on the chunk edge, 5,015
interior), 9,201 block dim, the engine's relight moving sky light in 47 of 75
columns, 0 disagreements above the surface, 0 brighter cells — and it matches a
same-day native run on the same terms, `no total moved` in both directions. The
16-cell block-light shortfall the 22 Oct run saw on that leg was the borrowed
array too. The leg is far more expensive than the digest's: 4,307 s (72 minutes)
under qemu against 52 s native, ~80x, which is why the script prints the estimate
before it starts.

That run is the `tools/check_light_seam_linux.sh` form: the seam's container
check, with `--arch amd64|arm64` and no `--record`, streams the tree into
`ubuntu:24.04` gcc 13.3.0, builds the probe there, runs it, and compares the
measurement with `SEAM_BASELINE` read from the workflow — the pin CI uses, so the
local check cannot drift from the job. `--tree DIR` measures another checkout and
`--record FILE` another record; the file it produces is compared through
`bench/seam_track.py --measurement`, and that form (a match passes, a moved tally
fails only under `--fail-on-change`, a different column count is a shape change,
and junk or a file with no tallies is refused rather than compared as an empty
measurement) is covered by `tests/light_seam_track_test.py`
(`ctest -R light-seam-track`).

Both container checks share their toolchain images
(`tools/linux-digest.Dockerfile`, `tools/linux-digest-arm64.Dockerfile`) and tag
them with the Dockerfile's own hash (`plusmc-linux-toolchain:deps-*`,
`arm64-cross-*`, `arm64-run-*`). A repeat run therefore reuses the image without
touching the network — including across a Docker Desktop restart, which is what
empties BuildKit's cache and made a rebuild fetch the archive again — and an
edited Dockerfile builds a new tag instead of silently reusing an old image.

`.github/workflows/container-checks.yml` runs both checks on both legs — native
and, with `docker/setup-qemu-action`, emulated aarch64 — weekly, on demand
(`workflow_dispatch`), and on a pull request labelled `container-checks` (the
label a pin-changing PR carries, so the second platform's word is available
before the merge), not on every push: the emulated seam alone is 72 minutes on
this box, and every push already compares the same values from the build matrix. The job keeps the record the script wrote when a leg fails and uploads it
as an artifact, so the moved columns or tally fields are readable from the run
rather than only from the log.

### The seam pin, re-recorded (28 Oct): the tree moved, the pins move with it

The 22 Oct record above was reproduced by both container legs on 27 Oct; by the
28 Oct session it no longer matched the tree. `world_light` was red on its two
pinned columns, and `plusmc-light-seam` read **7,362,750** sky agrees against
**7,362,527** — `dimmer` 10,273 -> 10,050, `border` 5,258 -> 5,181, `interior`
5,015 -> 4,869. The sky change is all in the *dimmer* direction, so the pinned
pair's deficits shrank rather than grew. The block layer did not move at all
(7,363,599 agree, 9,201 dim, 4,029 edge, 5,172 interior, field for field), so
the terrain and the block-light answer are the same and what moved is the sky
light the generation fill writes. The last generator edits before the probe was
rebuilt (27 Oct 17:10) are `generated_chunk.cpp` and `worldgen_feature.cpp` at
16:47 and `leaves.{h,cpp}` at 16:57/17:05; the pins did not move with them.

Re-recorded deliberately, as the re-recording paragraph above says a generator
change should be: one native 75-column run (63 s) is saved as
`bench/baseline/2026-10-28-i5-4570-light-seam-3seeds-r2.json` in the record form
`bench/seam_track.py --save` writes, `SEAM_BASELINE`
in `ci.yml` moves to it, and `tools/light_seam.h`'s two pinned tallies move in
the same change — the ocean column (0,0) 98,135 -> **98,137** agree (169 -> 167
dim; 117 edge, 52 -> 50 interior) and the land column (-1,-1) 97,991 -> 98,008
(313 -> 296; 151 -> 139 edge, 162 -> 157 interior). Neither `kPinnedMaxDimmer`
(8) nor either block pin moves, because neither moved.

The emulated aarch64 leg was re-run on this tree before the pins moved, in 15
row slices (one 5-chunk row of each seed's 5x5 grid per probe run — each its own
JSON, so an interruption costs a slice rather than the 75-column measurement):
75/75 columns measured, the two rows holding the pinned columns exiting nonzero
because of exactly those two tallies, and the union of the slices identical
field for field — every tally, per column and per seed — to one native
75-column run on the same tree. Against the new record it prints `no total
moved` under `--fail-on-change`, as do the native re-run and the Linux x86_64
container leg (`tools/check_light_seam_linux.sh`, whose probe now exits 0 with
2/2 pinned columns matching and reads the same 7,362,750), and `world_light` is
green. The per-seed split is now 42: 6,768 dim (3,523 edge, 3,245 interior), 7:
6 (6, 0) and 2026: 3,276 (1,652, 1,624).

CI now checks that agreement on every push rather than waiting for a manual
probe. Each build runner (ubuntu gcc, ubuntu clang, macOS clang) writes
`plusmc-column-digest`'s 75-column record — one digest per decorated column,
over every block state — and uploads it; the `column-digest` job downloads the
three records and runs `tools/compare_column_digests.py --baseline` over them
with the `COLUMN_BASELINE` record
(`bench/baseline/2026-11-01-i5-4570-column-digest-3seeds-r2.json`), failing on a
missing column, a different shape or a digest that moved. The recorded baseline
is the other half of the check: three runners that all move together still
agree with each other, so every record is also compared with the pin
(`COLUMN_BASELINE` in `ci.yml`) and drift from it fails on its own. A
deliberate generator change re-records with
`./build/plusmc-column-digest --json bench/baseline/<new record>.json` and moves
`COLUMN_BASELINE` to it — the same two visible edits as `SEAM_BASELINE`. The
golden decoration dump and the seam pin hold the values on this tree; the digest
job holds both their agreement between compilers and their agreement with the
recorded values, which is what a same-machine golden cannot see: the geode bug
above passed every macOS test and every Linux test, and only the two records
side by side exposed it. The comparator has its own test
(`tests/column_digest_test.py`, `ctest -R column-digest-compare`), which feeds it
identical, moved, missing, extra, duplicate and differently shaped records, and
the case the pin exists for — every record agreeing with every other and none
matching the baseline — so a guard that stopped noticing either kind of
difference could not leave CI silently green.

The pin was exercised on the second platform the day it was recorded, and that
check has a local form rather than only a CI one:
`tools/check_column_digests_linux.sh` streams the working tree into
`ubuntu:24.04`, builds `plusmc-column-digest` there with gcc 13.3.0 (the
ubuntu-gcc runner's toolchain, `tools/linux-digest.Dockerfile`) for linux/amd64,
and compares its record with the pin — all 75 columns, the two records differ
only in their `compiler` line. `--arch arm64` is the same check on the emulated
leg: the probe is cross-compiled with Ubuntu's aarch64 gcc
(`tools/linux-digest-arm64.Dockerfile`) and run in an arm64 container. Neither
leg builds in the checkout: the tree is copied in as a stream and the record
(or, for aarch64, the probe itself) is written to the run's temporary
directory, so the tree is untouched and no project directory has to be shared
with Docker. The toolchain images are tagged with their Dockerfile's hash — see
the seam check above for what that buys — so a repeat run only recompiles. The
control is
the geode bug above: the same tool with
`WgPerlinNoise` put back to borrowing the caller's amplitude array — which is
what `HEAD` has — drifts from the pin at exactly one column, seed 2026 (1,-2),
the column the container probe found by hand. The digest check catches the
divergence under gcc, not only as a hand-measured tally.

`worldgen_feature_test` now pins the exact tally of the geode it finds (460
smooth basalt, 442 calcite, 453 amethyst block, 33 budding amethyst, 443 hollow
cells) beside the shape checks it already had. It runs under gcc and clang in CI,
so a geode that moves again fails there rather than only in a platform probe.

The earlier check (21 Oct, the 27-column record) reproduced its block tally too —
**1,010 block dim** on both — because that record predates the decorated store.

**Shutdown, and why this port waited for the pool's fix.** With this change the
send path streams a column per generation, so the pool is asked for ~8,000
columns a cell and leaves a backlog: the recorded SIGINT finds 7,875-8,135
accepted-but-unstarted columns queued. The pool's original teardown (set `stop_`,
then join) built every one of them before the process could exit — all three
workers sat in `ensure_chunk_stored -> fill_from_codes` at +2, +12 and +30 s after
SIGINT at 200-260% CPU, the main thread in `~ChunkGeneration -> join`, and the
harness's 20 s wait expired on a server that had already logged `bye` (three
consecutive cells ended `server_rc -9`). With the destructor's `queue_.clear()`
(the fix in the section above) the same cell exits in 0.5 s and the harness
records `server_rc 0`; only the pool file differs between the two builds. That is
the whole reason this change could not be ported earlier: it was never the light
that kept the process alive, it was the backlog nobody was waiting for.

### The seam pin and the column pin, re-recorded (1 Nov): the structure landing

The 28 Oct record held until the tree after it landed. `plusmc-light-seam` now
reads **7,363,506 of 7,372,800** block cells agreeing where the record held
7,363,599 — 93 fewer — and every moved cell is on the *dimmer* side (9,201 ->
9,294; 4,029 -> 4,069 on a chunk edge, 5,172 -> 5,225 in the interior). The sky
layer is field for field identical, so terrain and the generation fill's sky
answer did not move. Only five of the 75 columns moved at all, all in the block
layer: four gained dim cells and one lost one, and two of them had agreed in
every cell before (seed 7 at (1,1): 0 -> 48 dim; seed 42 at (2,-1): 0 -> 12). A
column that gains dim-only block cells while its sky is unchanged is what a
light-emitting piece in a neighbouring column does: the generation fill is
`centre_only`, so it never sees a neighbour's torch, while the relight builds the
ring and does.

That is the structure work arriving: `35cfa9e` brought the rest of the piece
builders after the 28 Oct record, and `3a10a00` corrected the outpost start gate
(`Structure.isValidBiome` now samples the stub `JigsawPlacement` returns at
`bottomY`, not the source chunk's centre — `docs/PHASE4.md`'s outpost section).
Starts the old gate rejected now generate, and their pieces stand in columns the
record measured without them. The decorated-column digests moved with the same
landing and are not a light question: 64 of the 75 columns differ from the 27 Oct
digest record (the block content changed; the lighting only moved in five).

Re-recorded deliberately, both pins in one change:
`bench/baseline/2026-11-01-i5-4570-light-seam-3seeds-r2.json` and
`bench/baseline/2026-11-01-i5-4570-column-digest-3seeds-r2.json`, with
`SEAM_BASELINE` and `COLUMN_BASELINE` in `ci.yml` moving to them. The light
record was measured from a clean `c2ab2b5` worktree in 106 s; the digest record is
the same tree's 75-column run, and it compares clean against itself. The two
pinned columns in `tools/light_seam.h` do not move (`--fail-on-change` reports
2/2 pinned columns, 0 mismatches), so the test's own pins stay put.

The re-record was checked against the runners rather than assumed: the push that
exposed the drift (ubuntu-gcc, ubuntu-clang and macOS-clang) each measured the
same 7,363,506 block agrees, 9,294 dim, 4,069 edge and 5,225 interior, seed for
seed (42: 2,453,679 block agree; 7: 2,455,645; 2026: 2,454,182), which is the
record saved here. The Windows job does not run the seam comparison, but its
decorated columns are part of the digest job's four-record comparison.

## Where the next wins are, in order (17 Oct)

Ranked by what this session's measurements say, not by what would be nice. The
write path is deliberately absent: per-connection outbound writes and chunk-frame
sharing landed in session.cpp from a sibling session during this work (the
`PLUSMC_WRITE_LOCK=global` A/B arm is that change's own), so re-ranking it here
would be guessing at someone else's numbers.

1. **Derived light, instead of stored light arrays.** *Started 18 Oct:* uniform
   arrays no longer hold a buffer, which took a lit generated column from 35,328 B
   of light to 4,480 B with the wire bytes unchanged (the section above). What
   remains is the stronger form: sky derived from the motion-blocking heightmap
   for the sections above it, block light zero wherever a section has no emitter
   in reach — which would make most of a relight's flood a memset and let the
   slab pool go. The block half landed 2 Nov (untouched sections reset and skip
   the write-out); the sky-derived half remains. Measure: `commit` mode's
   ms-per-relight, and the same soak cells' RSS.
2. ~~Generate ahead of the view, off the session thread.~~ **Landed 18 Oct**
   (`world/chunk_generation.h`, the section above): the join storm's stored
   columns go from 1.53-1.58/s inline to 22.35-32.99/s on three pool threads,
   19-21x per CPU second, with 886-1,330 distinct chunks streamed against 32-34.
   What remains is narrower than the item was: the pool is now the bottleneck
   (1,408-1,927 columns still queued when a 45 s cell ends), so the next levers
   are its thread count, the per-column cost underneath it, and a request form
   that carries the player's velocity so the pool builds where the view is going
   rather than only where it is. Measure: the same `generation` block, with
   `queued` at the end of the cell as the backlog's size. A 2 Nov follow-up fixes
   the discard path inside this item: an idle-server `discard_pending` was also
   dropping the known key of a column a worker was already building, so a join in
   that window could queue that column again. Queued keys are now released and
   in-flight keys stay known; `tests/chunk_generation_test.cpp` pins the one-build
   result.
3. ~~Narrow the relight's input copy.~~ **Landed in the copy reuse** (18 Oct):
   the scratch is per thread, so a slot whose `(cx, cz, version)` is the one it
   was copied with is not copied again — the version's contract is exactly that
   its inputs have not moved — and the measured allocs/op fell from 751 to 417
   (the in-lock arm's 424) with bytes from 546 KB to 400 KB, hash unchanged. The
   remaining copy is the first relight of a region and the one column a write
   actually touched, which is the floor for a protocol that must not read live
   columns outside the exclusion. A narrower copy (only sections at or above the
   region's minimum surface, known after the heightmaps) would still trim that
   floor, since the flood reads hardly any of the deep sealed cells — but the
   reuse has already taken the repeated-relight half, so this is now a smaller
   win than it was.
4. **Incremental light updates.** `kLightChunksPerTick` is 2, and each relight is
   ~5.8 ms of flood fill *on the tick thread* even now — 11.6 ms of a 50 ms
   budget for a server that is merely being written to. Vanilla re-lights a 3x3
   region of light sections per change; the whole-chunk recompute is the larger
   half of this module's documented approximation. This is a bigger change than
   anything above, and it is the one that pays at 60+ bots with active builders.
   Measure: work peak in the existing 60-bot moving cells with a block placed per
   tick per player.
   **Landed 2 Nov.** The 5x5 delta (centre 3x3 plus one halo chunk, all
   committed) is wired into `tick_light`. Source-stable edits are replayed by
   the removal/increase passes. An edit that moves its column's sky source
   rebuilds the arena's whole sky layer from the live columns, so the column's
   solar run and the cells it fed are exact; block light stays incremental.
   The blocker in both earlier attempts was the arena's origin:
   `RegionStore::min_y` is a **section index**, and the delta used it as a world
   y, so every source scan stopped at y = -4 and the world below it was
   invisible. The section-index fix (`min_block_y = min_y * 16`) is what made
   the source move work. The 100-round drill — source-up, source-down, a removed
   top, several moved columns, repeated edits and y = -64 — reports **93 delta
   runs, 13 structural refusals and zero mismatches** across all nine target
   chunks. A source move pays a 25-chunk sky rebuild rather than a whole-chunk
   fallback; that cost is not measured at 60 bots, so no speedup is claimed.
5. ~~**Chunk body cache sized to a view.**~~ **Landed 17 Oct**
   (`docs/WRITE_PATH.md`, "The cap is one view"): the default is 384 entries /
   6 MiB — one view plus its overlap — against the old 64 / 512 KiB, chosen on a
   four-arm sweep of 24 clustered movers where frame reuse went **45.3% →
   60.6%** for 7.6 MB of RSS and the last 128 entries bought 2.2 points. The
   2.3-3.2% body reuse the control record showed was the old cap holding fewer
   bodies than a single view, exactly as this item said. What remains is not a
   cap: a second viewer behind the first is free while both fit one view's
   bodies, and the two-view arm (512 / 8 MiB) measured 2.2 points for 2.3 MB and
   was not taken.
