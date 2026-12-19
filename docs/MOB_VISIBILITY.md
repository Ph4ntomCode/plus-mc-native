# Entity visibility: a mob, a drop or a flying arrow reaches only the clients that track it

Phase 5's interest management gave players a viewer set: `Player::viewers`, the
sessions inside that player's 48-block tracking range, maintained on the mover's
own movement packet (`docs/PHASE5.md` §4). The other entities were left out of
it. Every `MobSync`, hurt animation, shared-flags byte, death event and villager
word the tick produced was written to **every** connection, and each packet was
rebuilt once per connection inside the player loop:

```cpp
for (const auto& p : g_players)
  for (const MobSync& s : syncs)
    write(*p.io, p.threshold, make_entity_position_sync(...));
```

Item drops had the same shape, at a larger population: every broken block, every
mob's loot and every thrown stack was spawned to every connection (built per
recipient), and every position or stack change was written to every connection,
whatever the distance.

That is O(players × entities) *payloads* per tick — the same shape the chunk
stream had before the write path, and what a profile of a populated world leaves
behind once the chunk and player fan-outs are fixed. Vanilla does not do this:
`ChunkMap.TrackedEntity` keeps a viewer set per entity, sends
`ServerEntity.sendPairingData` (Add Entity, then the synched words) when a
relationship starts, Remove Entities when it ends, and nothing in between to
anyone outside the set.

This document covers the entity half of that gate. Two kinds were the first
slices: **mobs** and **item drops**. The rest of the relational fan-out joined the
same map afterwards: **experience orbs**, **primed TNT**, **arrows and the three
thrown items**, and **thrown potions with the lingering clouds they leave**.
Every kind now has a viewer set, a pairing burst and a sweep, and the entity
relay sends each movement packet on the ticks its type's
`EntityType.updateInterval()` names rather than on every tick the entity moved
(§ "The per-type sync rate"). The translated T0/T1 mob path has its own writer
and is not part of that rate — see "What is not modelled".

## What changes on the wire

The packets are the same packets; what changes is who receives them and when a
relationship begins or ends.

| event | before | now |
| --- | --- | --- |
| an entity moves / is hurt / changes flags / changes its stack / its fuse or cloud radius changes | sent to every player | sent to the entity's viewers |
| an entity dies, is discarded, is picked up or expires | event + Remove Entities to every player | to the entity's viewers, then the set is dropped |
| a mob is summoned (`/summon`, a natural spawn, a birth) or an item is dropped | pairing burst to every player | to every player inside the entry range; each becomes a viewer |
| a player joins | every live entity, whatever the distance | the live entities inside the entry range only, each recorded |
| a player walks out of range | updates kept coming | one Remove Entities, then nothing |
| a player walks back in | (nothing — it never left) | the pairing burst again, then updates |
| a player disconnects | (nothing) | removed from every tracked entity's viewer set before its transport dies |

Ordering is unchanged: per player, the batch is written in the same sequence as
before (movement syncs, hurt animations, flags, death events, the remove packet,
births and growths, villager data, the trade burst; for drops, position syncs,
stack updates, then removes). The pairing burst keeps the order
`sendPairingData` uses — Add Entity, `DATA_BABY_ID` when a mob is a child, the
health word and villager words for a mob, the stack's synched data for an item.

A birth is paired by the same sweep that pairs everything else: the child is in
the population the tick copied, so it gets Add Entity + `DATA_BABY_ID` + health
the first time it is seen, and the parents' heart burst goes to the parent's
viewers.

## The mechanism

`src/server/session.cpp`:

* **`g_tracked_viewers`** — `entity id -> {Stream*}`, shared by every tracked
  kind (entity ids are global and never reused, so one map is unambiguous). It
  is guarded by `g_players_mutex`, the same lock, and the same teardown
  invariant, as `Player::viewers`: a session removes itself from the registry
  *and* from every viewer set before its transport is destroyed
  (`drop_registry_entry` -> `forget_tracked_viewer_locked`), so a stream in the
  map is always writable.
* **`MobTrack` / `ItemTrack` / `OrbTrack` / `TntTrack` / `ProjectileTrack` /
  `PotionTrack` / `CloudTrack`** — the entity's own fields (position, velocity,
  type, health, baby bit, villager data; item id and count; an orb's value; a
  fuse; an arrow's crit and in-ground words; a bottle's contents; a cloud's
  radius, waiting flag and colour), copied out under the kind's registry lock
  (`g_mobs_mutex`, `g_items_mutex`, `g_orbs_mutex`, `g_tnt_mutex`,
  `g_thrown_mutex`, `g_potions_mutex`). The lock order is entities -> players,
  which is what lets the sweeps run with only the registry lock held.
* **`announce_tracked_locked` / `sweep_tracked_viewers_locked`** — the body the
  four later kinds share, parameterised on a track (anything with an id and a
  position) and a builder for that kind's pairing burst. Mobs and items keep
  their own copies (written before a third kind existed and verified since); the
  shared body is what makes an arrow cost a twelve-line builder rather than a
  fourth copy of the viewer loop.
* **`announce_mob_locked` / `announce_item_locked`** — a new entity: every
  player inside the entry range is added to its set and sent the pairing burst,
  built once.
* **`sweep_mob_viewers_locked`** — once per world tick, every mob against every
  player. A relationship starts when either side comes into range and ends when
  either side leaves, so a mob that stands still while a player walks up is still
  paired, and a player who walks away from an idle mob still sees it despawn.
  Vanilla re-evaluates tracked entities once per tick too.
* **`sweep_item_viewers_locked`** — the same rule, every **5 ticks** (250 ms)
  rather than every tick. An item is static once it lands and its population is
  the largest of any kind, so an every-tick players × items distance check would
  trade a fan-out cost for a worse idle cost. A quarter of a second is the delay
  a player who walks up to a drop can see; vanilla's own item update interval is
  20 ticks. The four later kinds ride the same **5-tick** clock
  (`kTransientSweepTicks`): they are short-lived (an arrow's flight, a 4-second
  fuse, a bottle's one tick) or static (a cloud), and a quarter-second to pair a
  newcomer is the same delay the item gate already accepts.
* **The fan-outs** build each packet once (position sync, hurt, flags, death,
  growth, villager data, trade burst; item syncs and stack updates; an orb's
  syncs, despawn and TakeItemEntity; a TNT position sync and fuse change; an
  arrow's position sync and in-ground datum; a bottle's syncs and its impact's
  Remove Entities; a cloud's radius/waiting data) and then write it to the
  entity's viewers only. The gone entities leave in one Remove Entities per
  viewer, carrying only the ids that viewer actually tracked.
* **`send_live_mobs` / `send_live_items` / `send_live_orbs` / `send_live_tnt` /
  `send_live_projectiles` / `send_live_potions`** pair a joining client with the
  live entities inside its range and record the relationships. The join burst is
  range-gated too: a client that has logged in but not sent a position is tracked
  where it logged in, so `tests/tnt_wire_test.py` walks its mid-fuse viewer to
  the scene before reading the pairing.

### The per-type sync rate

The viewer set decides *who* is told; a type's `EntityType.updateInterval()`
decides *how often*. Vanilla's `ServerEntity.sendChanges` gates its move/rotate
block on `this.tickCount % this.updateInterval == 0`, with two escape clauses:
`hasImpulse`, and a dirty synched datum, which forces the block early. The
builder defaults the interval to 3, and a type overrides it: an arrow, a
spectral arrow, an experience orb and a dropped item 20; a snowball, an egg, an
ender pearl, a potion, a wither skull and primed TNT 10; the allay and the
player 2; a cloud `Integer.MAX_VALUE`, i.e. no stream at all (it is the one such
type this engine carries; frames, paintings and the rest have no relay here).

Before this slice the relay sent a moved entity's position every tick, so the
per-type *ranges* were ported (`world/entity_tracking_table.h`) but not the
rates. Each kind now filters its movement syncs through
`entity_sync_due(type, last_tick)` (`world/entity_update_interval.h`) before it
builds the packets: a mob on its own type (3, the allay 2), an orb, a drop, an
arrow on 20, a thrown item, a bottle or a wither skull on 10. `last_tick` is the
batch's final server tick, so every entity of one type shares a phase; vanilla's
phase is its per-pairing `ServerEntity.tickCount`, which is a fixed offset
between two entities and not something the wire shows. The rate, which is what
the type asks for, is the port.

Two kinds are deliberately not filtered:

* **Primed TNT.** Its fuse is a synched datum written every tick, so vanilla's
dirty-data clause forces `sendChanges` — position included — every tick too. Its
10 is in the table, but applying it to the movement packet would be a
divergence, not a port.
* **The player relay.** See "What is not modelled" below.

Movement only: stack counts, the TNT fuse, an arrow's in-ground datum, the
shared-flags byte and a cloud's radius are synched data, not positions, and are
built and sent on whichever tick they change. A projectile sync that carries a
changed in-ground datum is kept whatever the interval says, which is vanilla's
`dataDirty` escape written out.

A gate on fresh movement alone would still miss the position an entity comes
to rest at: a report's `moved` list names only the entities that moved on *that*
tick, so an entity that walks through tick 19 and stops is absent from tick 20's
list, and the gate would never send the position it stopped at — a drop that lands between multiples of 20 would sit mid-air on the
client for its whole life. `schedule_movement_syncs` keeps the latest unsent
sync per entity and sends it on the entity's next due tick, which is vanilla's
`ServerEntity` comparison against its last sent position written as state; the
entry is dropped when a later move replaces it or the entity is removed, and it
cannot outlive the entity by more than one interval. The unit test covers the
keep/drain pair, and `entity_relay_visibility_test.py` checks it end to end:
two dirt drops fall from eight and ten blocks, each rest position reaches the
client within one interval of that drop's last falling sync (the check allows
0.5 s of scheduling slack), and the item line's `kept` count is at least one.
The last check matters because a landed item's residual motion also produces
fresh syncs; without the count, a filter-only relay could pass the timing test
by accident.

The values come from the vanilla source, not the 26.2 probe: `updateInterval` is
`EntityType.Builder` code and the probe's `entity_types.tsv` has no column for
it. They are taken from `EntityTypes.java` (1.21.11, cross-checked against
1.20.1, where every override is identical) with the builder's default of 3 for
everything else. `tests/entity_update_interval_test.cpp` (ctest
`entity-update-interval`) pins the ids against `protocol/ids.h` — so a registry
renumbering cannot silently give arrows the item interval — and the rule to
tick 0 being due, every multiple after it, and nothing in between. The
end-to-end half is `tests/entity_relay_visibility_test.py`: both of its arms run
the default gate and assert an arrow's spawn window carries at most one position
sync for it, where the pre-rate relay sent one per tick.

### Ranges and hysteresis

Tracking uses vanilla's own per-type range: `EntityType.clientTrackingRange()`
chunks times 16 blocks, read from the 26.2 server's `EntityTypes` table into
`src/world/entity_tracking_table.h` by `tools/gen_entity_tracking_table.py` (158
types, 157 of them overriding the builder's default 5 chunks). A pig is paired
at 160 blocks, an item and an experience orb at 96, an arrow at 64, primed TNT
and an area-effect cloud at 160. As in `ChunkMap.TrackedEntity.updatePlayer` the
range is clamped to the viewer's own view distance (`--view-distance` × 16), so a
160-block range does not pair across chunks the client never streamed, and the
distance is horizontal — y is not part of the check, so a mob in a cave under a
player is still tracked.

A pair that is already tracked is kept out to 8 blocks further
(`PLUSMC_ENTITY_TRACKING_HYSTERESIS`, default 8). The margin is the same
protection the player gate needed: the sweeps run at tick granularity, and an
entity hovering on a single threshold would spawn and despawn repeatedly, paying
a pairing burst for every flip (`docs/PHASE5.md` §4, "The tracking boundary
itself"). Vanilla has no such margin because its trigger is the entity's chunk
section, which does not flap; the hysteresis stands in for that stability.

`PLUSMC_ENTITY_TRACKING_RANGE` replaces every type's own range with one number.
The default is now "per type" (0 means that); setting 48 reproduces the
single-range behaviour this file was first measured under, and it is the red
check for the third arm of `tests/entity_relay_visibility_test.py`. The mob-era
names (`PLUSMC_MOB_TRACKING_RANGE`, `PLUSMC_MOB_TRACKING_HYSTERESIS`,
`PLUSMC_MOB_VISIBILITY`) are still read as aliases, so the checked-in records
keep reproducing.

### The A/B arm

`PLUSMC_ENTITY_VISIBILITY=0` (or its `PLUSMC_MOB_VISIBILITY` alias) restores the
pre-slice fan-out **in the same binary**: every player is treated as a viewer of
every entity, the spawn and join paths send to everyone, and the sweeps do not
run. That is the arm every measurement below compares against; a gate whose
absence produces the same packets is a gate nobody has shown to do anything.

The two ranges are server-wide rather than per-session (`SessionSettings`) because
the sweeps run on the tick thread, which has no session to read settings from;
`src/main.cpp` publishes them once at boot.

`PLUSMC_ENTITY_SYNC_RATES=0` is the same idea one axis over: it restores the
pre-rate relay — a moved entity's position every tick — in the same binary, and
leaves the *audience* untouched. The two knobs are orthogonal, so the trajectory
wire tests that read one position sync per tick (`projectile_wire_test.py`,
`skeleton_arrow_test.py`, `item_pickup_test.py`) select the pre-rate arm
explicitly, and an A/B of the rates is two runs of one build.

## The deterministic numbers

Every queueing measurement on a shared box is a function of the box, but these
are not. The server prints one line per kind at shutdown, next to the
chunk-sharing line:

```
shutdown: mob tracking: 13256 payloads built, 2063 client writes (0.16 per payload), 93 pairings, peak 4 viewers
shutdown: item tracking: 35 payloads built, 38 client writes (1.09 per payload), 8 pairings, peak 2 viewers, 300 kept
shutdown: orb tracking: 70 payloads built, 140 client writes (2.00 per payload), 0 pairings, peak 0 viewers
shutdown: tnt tracking: ...
shutdown: projectile tracking: ...
shutdown: potion tracking: ...
shutdown: cloud tracking: ...
```

(The last four plus `cloud` are printed only when that kind built a payload.
The mob and item samples are the gated arm (four and two viewers, and the
item's kept count is non-zero); the orb line is the pre-slice arm, where every
payload reaches both players and no set is maintained.)

The lines print after `server.shutdown()` has drained the sessions, so the
payload and write counts are one snapshot of a stopped system. Reading them as
two separate loads while a producer was still running could print a write count
that belonged to a payload count not yet read; the relay test once printed 5
payloads against 8 writes under the old ordering.

* **payloads built** — packets constructed this process, plus pairing packets
  (each pairing burst counts as 2, + the baby word, + the villager words; an
  item burst is 2).
* **client writes** — how many times a payload was handed to a connection.
* **pairings** — relationships started, one per viewer that entered a set.
* **peak viewers** — the largest viewer set any entity of that kind held. It is a
  running maximum over the process, so for a soak it includes the join window,
  when every client is still at spawn.
* **kept** (item line only) — movement syncs the scheduler stored for a later
  due tick: the kept-sync path itself. Zero on `PLUSMC_ENTITY_SYNC_RATES=0`.
  The relay test's gated arm asserts at least one, because a landed item's
  residual motion can also supply a fresh sync on a due tick.

`writes / payloads` is the number the gate changes. One entity seen by one
player is 1.0; a broadcast to *N* players is *N*. A ratio *below* one is also
meaningful: a payload built for an entity whose viewers all left (or that was
never seen by anyone) is work the gate avoided. `bench/soak.py` parses the mob
and item lines into `mob_tracking` and `item_tracking`, the five later kinds into
`entity_relays` keyed by kind, and prints each in the summary.

## The wire tests

`tests/mob_visibility_test.py` (ctest `mob-visibility`) drives the mob contract
with two clients on the flat capture world, natural spawning off:

1. A summons a pig; A and B (two blocks away) both get Add Entity and the health
   word.
2. B walks 70 blocks away. B gets exactly one Remove Entities for the pig; A,
   still beside it, gets none.
3. B stands still out of range: no second remove, no re-add.
4. B walks back: the pairing burst again, health word included.
5. B walks away and stays away; A summons a second pig. A sees it, B does not.

Then the whole script runs again with `PLUSMC_MOB_VISIBILITY=0`, where the same
steps must produce the pre-slice stream: no remove on the way out, no second
pairing on the way back, and the far summon reaching B as well. Both runs read
the server's shutdown line: the gated one must report a peak of two viewers and
at least four pairings, the pre-slice one a peak of zero.

`tests/item_visibility_test.py` (ctest `item-visibility`) is the same script for
a dropped stack, using a real `ServerboundPlayerActionPacket` DROP_ITEM:

1. A is given a stone and drops it; A and B both get Add Entity (entity type 71)
   and the stack data that follows.
2. A steps three blocks back, outside the one-block pickup reach, so the stack
   stays on the ground.
3. B walks 70 blocks out: exactly one Remove Entities for the item, none for A.
4. B stands still: no flap. B walks back (inside the range, outside the pickup
   reach): Add Entity + stack data again.
5. B leaves; A drops a second stone. A sees it, B does not.

and the same two arms, with the gated run reporting a peak of two viewers, four
pairings and about **1.2** client writes per payload against the pre-slice arm's
**1.9** (two players, so the pre-slice ratio is the population; the gated one is
below it because the far viewer is no longer written to). The test pins both
sides of that gap (`< 1.5` gated, `>= 1.8` pre-slice), so the ratio is an
assertion and not just a printed line.

`tests/entity_relay_visibility_test.py` (ctest `entity-relay-visibility`) is the
same contract for the four later kinds, in two arms:

1. A primes a TNT block beside a summoned pig; A gets Add Entity + fuse data, B
   (70 blocks east) gets neither that spawn nor a position sync for the id. B
   walks to 25 blocks and the sweep pairs it (Add Entity + the fuse it has left),
   then walks out and is told to remove it exactly once. A has walked 14 blocks
   clear in the meantime, so the blast kills the pig but A is outside the
   eight-block pickup range.
2. The orbs the pig leaves reach A (still inside 48 blocks) and not B. B walks to
   30 blocks: paired with the orb; walks out: removed.
3. With B far, A fires a full-draw arrow and throws a splash potion. A sees each
   Add Entity with its synched data and every position sync for the id; B's
   stream contains neither id. The arrow's own window also pins its **type
   rate**: its `EntityType.updateInterval` is 20 ticks, so it carries at most
   one position sync for it — the pre-rate relay would have sent one per tick.
4. Two blocks break above the floor (eight and ten blocks up) and their dirt
   drops fall. Each drop's rest position (y = -60, on-ground) arrives within
   one interval (plus 0.5 s of scheduling slack) of that drop's last falling
   sync: the kept-sync path, not just the rate. The drops start a few ticks
   apart and fall different heights, so
   their landing ticks differ mod 20 by more than zero and less than 20; at
   least one is the between-ticks case. The item line's `kept` count must be at
   least one, which a filter-only relay cannot produce.
5. `PLUSMC_ENTITY_VISIBILITY=0` runs the same scene and the far player must see
   all four spawns (and no view is ever removed from it).

Both arms read five shutdown lines (the four later kinds plus `item`): gated,
each kind stays under 1.5 client writes per payload (the arrow measures 0.46
because it flies out of A's own 48-block range and the sweep stops sending it);
pre-slice, each is at or above 1.8 with a peak of zero.

**Red check.** `PLUSMC_ENTITY_TRACKING_RANGE=1000` (or the `PLUSMC_MOB_…` alias)
makes the gate inert without changing the arm; all three tests then fail on their
first far-viewer assertion — the mob and item tests at
`walked out of range but was never told to remove …`, the relay test at
`B, 70 blocks away, was told about the primed TNT` (exit 1). That is the check
that they measure the gate and not the scene.

**The block relay's audience, which is a different rule.** Every block write ends
in `broadcast_block_update` (and a relight in `broadcast_light_update`), and its
audience is not a tracking range: it is the clients that hold the chunk
(`player_views_chunk`, the square `stream_chunks` sends and prunes on), because a
client that was never sent the chunk has nothing to apply the update to.
`tests/block_update_views_test.py` (ctest `block-update-views`) pins it at view
distance 3 with two clients: a `/setblock` in chunk (0, 0) reaches both (the
control that the relay works at all); the next one — air, so the relight has a
diff to send — after B walks to chunk (5, 0) reaches A and not B, for the block
update *and* the chunk's light update; and the next after B walks back reaches B
again. It reads the cell (and the light packet's chunk), not the window, so an
unrelated update cannot stand in for the one the command wrote. There is no knob
for this one — the assertion is directional, and its failure mode (a fixed-range
broadcast that reaches a client which never received the chunk) is exactly what
the relay was fixed away from.

## The measurement

`bench/baseline/2026-10-18-i5-4570-4bots-loop-mobvis-spread128-{on,off}-{1,2}.json`
— 4 bots on a 128-block grid (`--spread 128`), view distance 1, generated world
(seed 42), natural spawning on (`--mobs`), 25 s settle, 8 s loaded window, one
binary (SHA-256 `93310ec3…`), alternating arms (on, off, off, on). Every record
carries its load average; they were taken at load 16–69 on a box shared with
other sessions, and the timing columns are quoted as *not* a result.

| arm | payloads | client writes | writes / payload | pairings | peak viewers | clientbound KiB/s/bot | loaded TPS |
| --- | --- | --- | --- | --- | --- | --- | --- |
| gate on, run 1 | 13,256 | 2,063 | 0.16 | 93 | 4 | 1.3 | 18.4 |
| gate off, run 1 | 11,892 | 42,888 | 3.61 | 0 | 0 | 28.1 | 16.6 |
| gate off, run 2 | 13,059 | 46,544 | 3.56 | 0 | 0 | 41.4 | 20.1 |
| gate on, run 2 | 9,031 | 1,978 | 0.22 | 122 | 4 | 1.5 | 20.1 |

Read it as two statements:

* **The ratio is the gate.** Off, a payload goes to 3.6–4.0 connections on
  average — four players, once the join window is over. On, most payloads go
  nowhere at all: the natural spawner places mobs up to 128 blocks from a player
  (its own population radius), while that record's tracking ended at 48, so a
  large share of the mobs being simulated were not visible to anyone. That is the
  intended shape, and it is why the payload totals differ between runs and the
  ratio does not. (The record predates the per-type ranges, where a mob's own 160
  is clamped to the viewer's view distance instead.)
* **The traffic follows it.** Clientbound traffic per bot is 1.3–1.5 KiB/s with
  the gate and 28–41 KiB/s without — 20–30x — for the same scene and population
  count. The loaded TPS is unchanged (both arms are chunk-generation-bound at
  this size), so this is a traffic result, not a TPS one. Both numbers predate
  the per-type sync rates (§ "The per-type sync rate"): a mob's movement now
  goes out every third tick, so a mob-populated scene's clientbound traffic is
  lower than this record. The ratio shape, the deterministic columns and the
  wire tests do not depend on it.

The item line has no soak record of its own: the bot driver does not break blocks
or drop stacks, so a `--mobs` scene produces no items to measure. Its numbers are
the wire test's above — deterministic, and the same ratio shape at two players.
The same is true of the four later kinds: the bots earn no experience, prime no
TNT, fire no arrows and throw no potions, so their numbers are the relay test's.
Gated, at two players: about **1.2** writes per payload for orbs and TNT, **0.46**
for the arrow (it flies out of its firer's own range, after which its payloads
reach nobody) and **0.95** for the bottle; pre-slice every kind reads **2.00**.
Those four were taken under the single 48-block range that preceded the per-type
table. Unlike the mob and item lines they move a little with how long the second
player stays inside the range, which is why the test asserts the bound (< 1.5)
rather than a value.

Not claimed:

* **No TPS or mspt win.** At four bots the tick is dominated by chunk generation
  (the work column reads ~50 ms in both arms) and the box was at load 16–69 with
  other sessions compiling; any timing difference here is noise. A 60/200-bot
  arm was attempted and abandoned: at a 128-block spread with view distance 2 the
  server could not stream the requested chunks fast enough to keep the population
  moving at 20 TPS, and a 12-bot attempt fell to 1.2–2.0 TPS with the bots barely
  receiving anything. A meaningful mover-scale A/B needs the quiet box review
  item #0 still owes.
* **No quiet-box calibration.** Every record is stamped `busy: true`. The
  deterministic columns above do not move with load; the latency and tick columns
  would.

## What is not modelled

* **Chunk-section granularity.** Vanilla re-evaluates a tracked entity when its
  chunk section changes; the sweeps are per tick (mobs) or per five ticks
  (items), which is finer in time and coarser in trigger. The hysteresis covers
  the flip either way.
* **Spectators.** Vanilla tracks everything for a spectator; the sweeps treat
  every player the same way.
* **Explosion fallout.** The blast's cells are block updates, so they ride the
  block relay rather than this gate: their audience is the clients that hold the
  chunk (`player_views_chunk`), not each cell's tracking range. Its damage is the
  explosion's own 2×power radius, queued per player. Its particles and sound are
  the separate `explode` packet and are not entity relays at all; that packet is
  **landed** too (`make_explode`, `world/explosion_effects_table.h`, sent to
  every player within vanilla's fixed 64-block sphere — `distanceToSqr(center)
  < 4096` — and pinned by `tnt-wire`'s step 6, where a client 96 blocks away
  gets none). The block
  relay's audience is pinned by `tests/block_update_views_test.py` (ctest
  `block-update-views`): a client five chunks away gets nothing for a command's
  cell, and its updates come back when it re-enters the chunk. It used to be
  described here as "going to every connection"; that was never the code — the
  relay has been chunk-viewer gated since the interest-management slice — and
  the test exists so the rule cannot drift back.
* **The five-tick lag.** An arrow that enters a standing player's range is paired
  up to 250 ms later; a mob's sweep would pair it on the next tick. Vanilla has
  no such lag (its tracked-entity check is per tick), which is the cost of not
  running a players × entities check for kinds that are usually gone in a second.
* **The player relay's 2-tick interval.** `EntityType.updateInterval` for a
  player is 2 and it is in the table, but the player-to-player relay
  (`relay_stance`) is delta-encoded and runs on the mover's own movement packet:
  dropping one would leave every viewer at the position before it until the
  player moved again. Vanilla can gate because `ServerEntity` runs on the server
  tick and keeps a last-sent anchor per tracked entity; this relay keeps the
  anchor (`relay_x/y/z`) but has no per-player flush to fall back on, so it
  still relays every movement packet. Porting it needs that flush, not more
  table data.
* **The translated (T0/T1) mob relay.** The canonical relay above is not the
  only writer of mob positions: `track_mobs` sends a translated client an
  absolute position sync for every nearby mob at join and on each of that
  client's movement or rotation packets. It is driven by the player's packet
  clock, not the server tick, and
  it sends mobs that did not move at all — a coarser relay than even the
  pre-rate canonical one. Gating it needs the same per-player flush the player
  relay does, so this slice leaves it alone; a translated client still sees one
  position per movement packet. What this document measures is the canonical
  relay's rate.
* **Passenger ranges.** Vanilla widens a vehicle's range to the widest of its
  passengers (`TrackedEntity.getEffectiveRange`); this engine has no passengers.
