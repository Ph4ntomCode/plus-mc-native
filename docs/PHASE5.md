# Phase 5 — Scale & ops (tracker)

`docs/PLAN.md` §11 gives Phase 5 one line: *"Region-based sim parallelized;
1000-player soak tests; proxy forwarding; autosave/backups; ops tooling; perf
targets (§8) met in CI"* — size XL. This is the phase's tracker, and it starts
where §8 says it has to: **with measurement**. Every target in that section is a
number a running server has to produce ("steady 20.0 TPS", "mspt never sustained
above ~45 ms", "200+ players simulated", "stable long-run RSS"), and before this
file existed none of them was measured anywhere — the loop did not even record
what a tick cost.

**Status: started.** Slice 1 (the server measures itself, and the clock is
right), the load harness, slice 2 (packet → response latency, ordered item 6)
and ordered item 7 (proxy forwarding) are in the tree; the ordered list below is
the rest.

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
| 4 | redstone/fluids/pistons/TNT/projectiles, full combat, mobs + breeding + villagers, spawning, advancements/stats/scoreboards, structures & worldgen from vanilla JSON; **Tier B green, Tier C ≥ 90% measured** | **gate met, scope open** | `tier-b-gate` passes with one named exception (raid/boss basics — this engine has no fight for them); `tier-coverage` measures **100.0%** item- and category-weighted, so the ≥90% half is met with room. Open *inside* the phase's own scope: the **application** of the remaining worldgen feature kinds, and the carver and structure pieces (their registries are carried, nothing carves or builds). Named in `docs/PHASE4.md` row by row and in `convo/request_All_carvers_and_structures.json`. |
| 5 | this file | **started** | §4 below. |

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
  `--mobs`, `--view-distance`, `--stationary`, `--engine`, `--json`.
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
`ChunkGeneration::discard_pending()` clears the queue and the queued-or-in-flight
set (world/chunk_generation.h). Nothing is waiting for those columns — the same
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
store capped at 256 so both release the same 192 — and fails when the pooled arm
does not end at least `--min-advantage-mb` below the heap (0.0 by default: the
pool may not end higher, which is the property the knob exists for). It skips
(77) when the store never filled, so a loaded box is not a red suite. It cannot
see a *content* regression: the 18 Oct wash above shrank the advantage without
changing what the pool returns, so this gate is a floor under the knob, not a
guard on the cell.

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

**What is still not established**: hours of soak (the 20-minute flat window is
not a day), and Linux — the RSS reader's `/proc/self/statm` path is still
item 9's. The unit-sized arms remain what pins the *rules*; the two cells above
are what show the rules at scale.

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
  the start.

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
  so a host can pipe it; the summary, the refusal and the "the world must not be
  open" warning go to stderr like every other +MC line.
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

With that, nothing in item 8 is missing. What stays is judgement, recorded in
§5: the tool cannot know whether a server is holding the world, and the schema
is enforced by this tree's own key-set comparison rather than by a validating
consumer.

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
* The forwarded client address is kept and logged (`forwarded by BungeeCord from
  <ip>`), so a host's log shows the real client instead of the proxy. It is not
  plumbed anywhere else yet, because there is no ban list or connection HUD here
  to consume it.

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
Login Start claims). Both proxy mutations are red-checked: dropping the
forwarded UUID, and signing with the wrong secret, each fail the test. What is
*not* here: the forwarded address in any ops surface, and Velocity forwarding
versions above 1 — the 1.19+ chat-signing key fields are not modelled, so this
server advertises version 1 and refuses anything newer.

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
  sample, a mob.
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
  to the machine's timing, not to the engine. The same file records where the
  serial arm's draw bargain does not hold: `fire_random_source` hands a fire the
  lane's `thread_local` RNG rather than a region stream, so the fire's draws in
  this arm are lane-dependent where the random-tick, precipitation and mob passes
  all seed from `region_tick_seed`; the fixture draws them from
  `region_tick_seed(region, tick)` and says so in its header and meta, which is
  what keeps the A/B a comparison of one simulation rather than of two. The red
  checks: `RegionGrid::region_of` truncating instead of flooring fails the pin
  (595 checks) *and* `region-scheduler`; dropping the region from the canonical
  sort fails it in both copies of the partition; a region dispatching its own
  slice backwards fails the row comparison.
* **The draws are the region's, not the thread's.** The engine's tick RNGs are
  `thread_local std::mt19937` seeded from `std::random_device`, so the same build
  never drew the same numbers twice, and a lane pool would have made a region's
  draws depend on *which* lane happened to run it. Each region's streams now
  seed from `splitmix64(region, tick)` (`region_tick_seed`), so a region's random
  ticks, precipitation samples and mob AI are a function of the region and the
  tick alone — reproducible across runs, in a way the serial tick never was.
* **Mob ownership is a cluster, not a square.** A mob's in-tick reads of another
  mob are `BreedGoal`'s stored partner, `FollowParentGoal`'s stored parent, and
  `BreedGoal.canUse`'s eight-block scan for a mate — that last one the only read
  that is not a stored link. The partition unions all three (the scan by
  unioning two in-love animals of the same class inside the breed range), so a
  region's mob slice is closed under every one of those reads and needs no lock
  of its own; no lane ever looks at another lane's live mob. A cluster is placed
  in the region of its lowest-indexed member, so a couple that straddles a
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
  That residue is §5's, and it is bounded by the region.
* **What is deliberately *not* region-owned yet.** The orb, dropped-item, potion,
  projectile and primed-TNT passes, the natural-spawn pass, the weather *cycle*
  (one household's state and three broadcasts) and the light drain stay on the
  tick thread: they are the tick's serial commit points, and each of them reads
  or writes global state that no region owns. They are the next slice of item 3,
  not an oversight — the scheduler is the shape they plug into.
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
root and that is recorded here as the reason the skip exists.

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
* **Only macOS is measured.** §3.5 puts scale/ops validation on Linux first, and
  the RSS reader has a Linux path (`/proc/self/statm`) that has never run — it
  needs a Linux box before any of this is quoted as cross-platform.
* **`plusmc-restore` cannot tell whether a server is holding the world.** It
  warns and proceeds, because "in use" is not visible from the filesystem: the
  ordering the *server* can enforce is the startup drill's (`--restore-backup`
  before the world is opened), and a host that runs the command against a live
  world gets the half-restore any file copy would. Its dry run answers "is this
  snapshot usable?", not "is now a safe moment?".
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
* **The long soak is 20 minutes, not hours.** Item 4 asked for one with the RSS
  line as its evidence, and §4's table now has it: 20 stationary spread-256 vd8
  bots, 1200 s, 1166 windows, 20/20 players throughout, the store pinned at its
  4096-column cap from t=14 s, RSS flat (942.2 → 937.4 MiB) over the last ten
  minutes. That settles three things the 20–30 s windows could not — the store
  does evict, occupancy is a constant rather than a creep, and a population's
  *peak* RSS is a streaming transient about twice the steady cost of the same
  store. What is still not established is creep over *hours*, a process-lifetime
  high-water mark, and the same cells on a quiet box (the soak ran at load
  84–122). The release does now return RSS at scale: 937 MiB at the last bot's
  close → 823 MiB thirty seconds later, with the store back to its 64-column
  floor.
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
  split does not touch, and the generated (worldgen + mobs) arm could not be
  measured at all at load 17-39 without reaching a TPS the harness can read a
  tick out of. Two further limits belong to the design rather than to the box:
  a write that crosses a region boundary inside one tick (a fire spreading, a
  leaf's neighbour notice, a blast) lands under the world's own lock, so whether
  the neighbouring region sampled that cell before or after it is
  timing-dependent — bounded by the region and recorded here rather than removed;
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
   What it is **not**: a 1000-player rig; the workers are local processes on the
   server's own box (no cross-host worker transport, so item 1's "several
   machines" is not what this is); and it does not quiet the box — the server
   still shares its cores with K Python drivers, so its numbers stay lower
   bounds with the load stamp in them. The mover arm's quiet-box re-cut is
   still owed (§4, §5). **Done.**
2. ~~**200+ player soak** on that driver, and a second curve separating
   clustered movers from spread ones.~~ **Done** (§4, "The 200+ soak and the
   cluster-vs-spread curve": 200 standing still at 4.37 ms/tick and 20.04 TPS
   with 0 resyncs, and a paired 200-mover run reading 118.9 ms of work per tick
   clustered against 35.3 ms spread). Item 1's multi-process driver — the piece
   that kept 200 *movers* saturating the Python bot side before the server — is
   landed (§6 item 1: same scene, 1,951,604 packets read with one driver process
   against 2,595,542 with four), so what is left of the item is the **quiet
   box**: that pair was taken at load ~25. **S.**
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
   What is left of the item: **the entity passes it does not own yet** — orbs,
   dropped items, potions, projectiles, primed TNT, the natural-spawn pass, the
   weather cycle and the light drain all still commit on the tick thread — and a
   **quiet box** for the measurement, because every arm this session took ran at
   load 17-80 and the only configuration it could read a tick out of has nothing
   to split (§5). The headline is now structure and correctness; its number is
   still owed. **XL.**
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
   1858 → 600 MiB, TPS unchanged within noise). What is left is duration rather
   than capability: hours instead of twenty minutes, and a quiet box. **S.**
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
   the join's own wall time already reported separately. What is left of it: a
   quiet box, a 200+ player rig, and per-tcp-tier reporting — the proxy it needs
   (item 7) now exists (`tests/proxy_live.py`), so what is missing there is the
   driver pointed through it rather than the second tier itself.
   **S–M.**
7. ~~**Proxy forwarding** — modern + legacy BungeeCord/Velocity handshakes at
   join, with the forwarded UUID/profile honoured.~~ **Done** (`--bungeecord`,
   `--velocity-forwarding`/`--velocity-secret`; §4, "Proxy forwarding"). The
   live proxy is here too now (`tests/proxy_live.py`, which the `proxy-forward`
   ctest runs the server behind for both protocols), so a second TCP hop exists
   for item 6 to report a tier over. What is left of the item: the soak driver
   pointed through that proxy for the per-tier numbers, and the forwarded
   address wired into whatever ops surface wants it. **S.**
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
   of the item is left to build; §5 records the two things this shape cannot
   enforce for a host. **S.**
9. **Re-measure on Linux** (§3.5) and only then quote numbers as
   platform-independent. **S.**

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
# the shutdown drain: the server is signalled with clients still connected
ctest --test-dir build -R '^join-churn$' --output-on-failure
# ordered item 7: both proxy protocols, including the two arms that run the
# server behind a live proxy (tests/proxy_live.py writes the handshake the
# backend sees and signs the Velocity request itself). Its CLI is the same
# proxy by hand, in front of a server someone else started:
ctest --test-dir build -R '^proxy-forward$' --output-on-failure
python3 tests/proxy_live.py --backend-port 25565 --mode bungeecord \
  --uuid fedcba9876543210fedcba9876543210 --split-handshake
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
# the clustered control: no win where every pair is already in range
python3 bench/soak.py --bots 60 --seconds 10 \
  --view-distance 2 --probe-period 1 --json build/gate-cluster.json
# the tracking boundary itself: what a hover on the 48-block line costs, with the
# strict vanilla line and with the shipped drop margin (48 + the hysteresis)
python3 bench/tracking_churn.py --hysteresis 0 --seconds 4 --json build/churn-strict.json
python3 bench/tracking_churn.py                --seconds 4 --json build/churn-hyst8.json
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
session. The full derived-light step (sky derived from the heightmap, block light
gated on an emitter bit) remains future work; this is the storage half, which is
what the RSS number was about.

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

**What is red, and why it is not this work.** `tests/worldgen_wire_test.py`
fails on this tree with all of the arms above switched off: the server's store
now fills columns through `fill_generated_decorated_chunk` (`memory_world.cpp`),
and the test compares against the **carved** dumps, so the first difference it
reports is a decorated ore (`minecraft:deepslate_redstone_ore`) where the carved
fixture has `minecraft:deepslate`. It reproduces on the same binary with every
arm this change adds set to `off`, which is what makes it pre-existing rather
than a regression here. `world_light` is green again: its seam pins were
re-measured on the decorated column and are recorded with the 22 Oct baseline
(see the seam section below).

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
ring the same way — 9,201 cells disagree, all of them dimmer (max 14), 4,029 on
the edge and 5,172 inside — because the pass seeds and floods the column's own
emitters but nothing a neighbour holds.
The run is recorded in
`bench/baseline/2026-10-28-i5-4570-light-seam-3seeds-r2.json`, and
`bench/seam_track.py` re-runs it and diffs a new measurement against the newest
record field by field. The probe exits nonzero when a structural claim breaks
(no light at generation, a run in which the two sides agree on every cell, which
a relight that never computed would also produce, a disagreement above the
surface, a brighter cell anywhere, invented block light); moved counts are
printed as deltas rather than held fixed here, because a deliberate generator
change is supposed to move them.

In CI the record is a hard pin. `.github/workflows/ci.yml` runs
`bench/seam_track.py --fail-on-change` against the `SEAM_BASELINE` record, so a
moved total — or a run that measures a different set of columns — fails the
build, after the probe's own structural claims have had their say. A deliberate
generator change re-records the baseline with
`python3 bench/seam_track.py --save` and moves `SEAM_BASELINE` to the new file:
two edits a reviewer can see, rather than a count that drifts.

**Platform check (21 Oct, the earlier 27-column record).** That record was not a
property of one machine. The same source, built Release in an `ubuntu:24.04` gcc
13.3.0 container (x86_64) and cross-compiled for aarch64 and run under qemu-user,
reproduced it count for count: both report **2,618,586 of 2,654,208 sky cells
agreeing, 35,622 dim, 1,010 block dim, 20/27 columns where the relight moved
light, and 0 pinned mismatches**, and `bench/seam_track.py`'s own comparison
printed `no total moved` against the record for each. The arm64 leg was emulated
(qemu-user, 1,530 s for the probe), so it speaks for the compiled binary rather
than for native arm64 hardware; the x86_64 leg was native Linux.

That check predates the 5x5 grid, the centre-only pass and the decorated store, so
it does not cover the record above: the 22 Oct record has been measured on the
development machine only. CI re-runs it on its Linux and macOS legs with
`--fail-on-change`, which is the cross-platform check for this record. Nothing in
the tally is machine-dependent — it counts light levels, not time — but this
record has not been through a second compiler yet, and an emulated arm64 leg
would have to be rebuilt to say that it had.

### The seam pin, re-recorded (28 Oct): the tree moved, the pins move with it

By the 28 Oct session the 22 Oct record no longer matched the tree: `world_light`
was red on its two pinned columns, and `plusmc-light-seam` read **7,362,750** sky
agrees against **7,362,527** — `dimmer` 10,273 -> 10,050, `border` 5,258 ->
5,181, `interior` 5,015 -> 4,869. The sky change is all in the *dimmer*
direction, so the pinned pair's deficits shrank rather than grew. The block layer
did not move at all (7,363,599 agree, 9,201 dim, 4,029 edge, 5,172 interior,
field for field), so the terrain and the block-light answer are the same and what
moved is the sky light the generation fill writes. The last generator edits before
the probe was rebuilt (27 Oct 17:10) are `generated_chunk.cpp` and
`worldgen_feature.cpp` at 16:47 and `leaves.{h,cpp}` at 16:57/17:05; the pins did
not move with them.

Re-recorded deliberately, as the re-recording paragraph above says a generator
change should be: one native 75-column run (63 s) is saved as
`bench/baseline/2026-10-28-i5-4570-light-seam-3seeds-r2.json` in the record form
`bench/seam_track.py --save` writes, `SEAM_BASELINE`
in `ci.yml` moves to it, and `tools/light_seam.h`'s two pinned tallies move in
the same change — the ocean column (0,0) 98,135 -> **98,137** agree (169 -> 167
dim; 117 edge, 52 -> 50 interior) and the land column (-1,-1) 97,991 -> 98,008
(313 -> 296; 151 -> 139 edge, 162 -> 157 interior). Neither `kPinnedMaxDimmer`
(8) nor either block pin moves, because neither moved.

The emulated aarch64 leg was re-run on this tree before the pins moved, in 15 row
slices (one 5-chunk row of each seed's 5x5 grid per probe run — each its own
JSON, so an interruption costs a slice rather than the 75-column measurement):
75/75 columns measured, the two rows holding the pinned columns exiting nonzero
because of exactly those two tallies, and the union of the slices identical field
for field — every tally, per column and per seed — to one native 75-column run on
the same tree. Against the new record it prints `no total moved` under
`--fail-on-change`, as do the native re-run and an `ubuntu:24.04` gcc 13.3.0
container leg (whose probe exits 0 with 2/2 pinned columns matching and reads the
same 7,362,750), and `world_light` is green. The per-seed split is now 42: 6,768
dim (3,523 edge, 3,245 interior), 7: 6 (6, 0) and 2026: 3,276 (1,652, 1,624).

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
   slab pool go. Measure: `commit` mode's ms-per-relight, and the same soak
   cells' RSS.
2. ~~Generate ahead of the view, off the session thread.~~ **Landed 18 Oct**
   (`world/chunk_generation.h`, the section above): the join storm's stored
   columns go from 1.53-1.58/s inline to 22.35-32.99/s on three pool threads,
   19-21x per CPU second, with 886-1,330 distinct chunks streamed against 32-34.
   What remains is narrower than the item was: the pool is now the bottleneck
   (1,408-1,927 columns still queued when a 45 s cell ends), so the next levers
   are its thread count, the per-column cost underneath it, and a request form
   that carries the player's velocity so the pool builds where the view is going
   rather than only where it is. Measure: the same `generation` block, with
   `queued` at the end of the cell as the backlog's size.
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
5. **Chunk body cache sized to a view.** `kChunkBodyCacheEntries` is 64 and
   `kChunkBodyCacheBytes` 512 KiB against a 945-chunk populated set in the
   control record; the recorded 2.3-3.2% body reuse is that mismatch, not an
   absence of reuse (frame reuse is already 27-45%). Two views' worth of bodies
   would fit the second viewer behind the first with no encode at all. Measure:
   `chunk sharing` in the record and the loaded window's CPU.
