# Phase 9 — legacy clients (translation tiers)

**Status: started — T1 status negotiation, 1.21.11 login/configuration and the
774 play entry; T0 26.1–26.1.2/26.2 (775/776) login/configuration and
translated play entry (canonical terrain with per-version block/biome/item/
entity ids, movement, chat, inventory, block placement/breaking, item
drops/pickup, nearby-mob pairing, translated-peer player tracking,
bidirectional translated/canonical player visibility, canonical-player synched
data and equipment, and player/crafting-table/container/smithing/stonecutter/
enchanting-table/anvil/merchant menus) are implemented. The four modelled item components — damage, enchantments, potion
contents and armour trims — are projected too, potion display colours/names are
preserved, and opaque components are forwarded with target type ids. T0 still
lacks full entity metadata and reverse-direction synched data beyond the skin
mask; T1 now serves translated 1.21.11 terrain, a real player inventory, block
placement/breaking, item drops/pickup, nearby item/mob/player tracking and the
level's world clock and rain, but still lacks projected item-component patches
(blocked on 1.21.11 `data_component_type` registry ids this tree does not have),
full entity metadata and trading.**

This phase maps older clients onto the canonical 26.3 / protocol 777 simulation. The
tier boundaries and packet/semantic work are defined in `docs/PLAN.md` §5.2 and
`docs/VERSION-MATRIX.md`; this tracker records what each slice actually serves.

## 1. Tier model

| Tier | Client range | Protocols | State in this tree |
|---|---|---|---|
| T0 | 26.1–26.3 | 775–777 | canonical 26.3 for 777; 26.1–26.1.2/26.2 login/configuration and translated entry (real terrain, own block/item/entity ids, translated damage/enchantment/trim/potion components, opaque components, inventory, menus, placement/breaking, drops/pickup, nearby mobs, translated-peer player tracking, bidirectional canonical/translated player visibility, canonical-player synched data/equipment, movement, chat) for 775/776 |
| T1 | 1.20.5–1.21.11 | 766–774 | status for all; 1.21.11 login/configuration, translated terrain, play entry, movement, chat, inventory, placement/breaking, drops/pickup and nearby item/mob/player tracking (774); item-component patches and full entity metadata still pending |
| T2–T9 | 1.20.4 and older | ≤765 | classified as unsupported for now |

`src/translation/tier.h` is the single release table. It deliberately contains
only release protocols: development snapshots use synthetic numbers
(`≥ 0x40000000`) and are not translated.

## 2. T1 slice 1 — entry and status

A T1 client checks the status response's `version.protocol` against its own
before it will attempt login. The old server advertised 776 unconditionally, so
a 1.20.5–1.21.11 client saw the server as incompatible. The first slice fixes
that boundary:

- handshake protocol → `translation::Tier` classification;
- status responses for 766–774 advertise the client's own protocol and the
  tier's display name (`1.20.5` through `1.21.11`), while 777 keeps the
  operator's `--version-name`;
- T2 and older protocols keep the canonical advertisement, so they are shown as
  incompatible rather than falsely compatible;
- a T1 login attempt for 766–773 is refused with a tier-aware reason naming T1
  and the supported 1.21.11 boundary, instead of falling through to a 26.3
  login decode;
- development snapshots (including the current 26.4 snapshots, whose protocols
  are synthetic `>= 0x40000000`) are refused with a snapshot-specific reason.

`ctest -R status-t1` boots the server and exercises every T1 protocol (766, 767,
768, 769, 770, 771, 772, 773, 774), the canonical 777 path, the T2 refusal to
advertise compatibility, ping/pong, the refusal on 766–773, and the
development-snapshot refusal.

## 3. T1 slices 2–5 — 1.21.11 login, configuration, terrain and translated play

Minecraft 1.21.11 (protocol 774) is the first T1 release with a real translated
entry path:

- **Packet ids are generated, not transcribed.** The 1.21.11 server's
  `reports/packets.json` produces
  `src/translation/t1_packet_ids.generated.h` (all states, `T1` prefix) with
  `tools/gen_protocol_table.py`. `src/translation/t1_wire.h` is the typed
  profile the session branches on.
- **Login Success has the 774 shape.** It is UUID + name + a properties array
  and stops there. The live 1.21.11 capture is 21 bytes for a three-character
  offline name: 16-byte UUID, name, empty properties count. It has **no** 26.3
  session id; the test consumes the body exactly, so an added field fails.
- **Configuration uses 1.21.11's data.** `data/vanilla/1.21.11/clientconfig`
  was captured from a vanilla 1.21.11 server: 23 synchronized registries and a
  29,649-byte Update Tags payload. They are not relabelled 26.3 data, whose
  registry set and wire order differ.
- **The 774 ids differ from 777.** Brand is `0x01`, registry data `0x07`,
  feature flags `0x0c`, tags `0x0d`, Known Packs `0x0e`, Finish Configuration
  `0x03` (the same names still resolve through the T0 table for canonical
  clients).
- **Play entry uses 774 ids.** After Finish Configuration the server sends
  Join Game (`0x30`), the load-start game event, a full view-distance batch of
  translated terrain, the initial player position and a keep-alive. The chunk
  bodies use 1.21.11's advertised biome order and block-state ids generated from
  its own `reports/blocks.json`: 29,671 canonical states match exactly, and the
  remaining 6,052 map to a close older state rather than void.
- **Inventory and interaction use 1.21.11 ids.** Item stacks are projected
  through `t1_registries.generated.h`, generated from the release's
  `reports/registries.json` (1,505 items, 157 entity types and 25 menu types).
  The translated connection receives its 46-slot player menu, mapped hotbar
  stacks, container clicks and menu opens. Block placement maps the canonical
  placement state through the T1 block table; breaking sends a mapped block
  update, an item-entity spawn with a target item stack, and pickup returns the
  translated stack to the player menu. The component patch is intentionally
  empty for now: item ids and counts are projected, but 1.21.11's older
  component codecs are not yet modelled.
- **The level's clock and weather reach 1.21.11.** A translated viewer is not a
  canonical `Player`, so the level-wide broadcasts never reached it: the client
  sat at its own midnight and never saw rain. Play entry now sends 1.21.11's Set
  Time (`gameTime`, `dayTime`, `tickDayTime`) and, when the level is raining,
  the start-raining / rain-level / thunder-level Game Events before the first
  chunk. A `/time` change fans out to translated viewers in that same shape,
  and the weather tick's rain events fan out through each release's own Game
  Event id. 26.x's `clockUpdates` map is **not** sent to a translated viewer:
  26.1/26.2 keep the canonical map path until their own capture pins the
  holder ids, so only 774 uses the pair-of-longs shape.
- **Movement and chat use 774 layouts.** Serverbound Set Player Position (`0x1d`),
  Position and Rotation (`0x1e`), Rotation (`0x1f`) and Movement Flags (`0x20`)
  carry the 1.21.11 flags byte (`0x01` on ground, `0x02` horizontal collision).
  Crossing a chunk boundary re-centers the chunk cache and streams a fresh
  view-distance batch around the new chunk. Chat (`0x08`) is fanned out as
  `system_chat` (`0x77`) to T1 peers and through the canonical broadcast path;
  the 774 signature tail is accepted but not verified. T1 `/time` and
  `/weather` dispatch through the engine's command handler and return 774
  `system_chat` feedback; other commands receive an explicit refusal until
  their translated play layouts exist.
- Canonical 777 sessions keep their existing login, configuration and play
  path unchanged.

`ctest -R t1-config` drives the real socket: handshake, Login Start, exact
Login Success decode, Login Acknowledged, brand/feature flags/Known Packs
exchange, 23 registry listings, 29,649 tag bytes, Finish Configuration, the
774 play entry (Join Game, load-start event, translated chunk batch whose
sections must contain non-air terrain, and initial position), the 46-slot
inventory with its mapped stone stack, placement and breaking of a known block,
an item-entity spawn with 1.21.11 item metadata, pickup back into the hotbar,
a movement across a chunk boundary that must stream a full batch around chunk
`(4, 0)`, a chat message that must return as a 774 `system_chat` line, the world clock at
play entry (1.21.11's `gameTime`/`dayTime`/`tickDayTime` Set Time), a `/time
query daytime` command and its 774 feedback, `/time set 0` and `/time set 1000`
each arriving as a Set Time carrying that value, `/weather rain 100` arriving as
the start-raining Game Event, and the explicit refusal of an unsupported command.

## 4. T0 26.1/26.2 entry

26.1–26.1.2 (775) and 26.2 (776) share the 775/776 packet table but split on
two shapes: 26.1 Login Success has no session id and Join Game ends after the
secure-chat byte; 26.2 appends both. Each release gets its own captured
clientconfig (28/29 registries, 32,316/35,203 tag bytes) and its own known
pack. Protocol 775 advertises 26.1, 26.1.1 and 26.1.2 and then sends the tags
for the minor version the client selected. `tests/t0_config_test.py` drives
26.1, 26.1.1, 26.1.2 and 26.2 through status, login, the selected
configuration, Join Game, a real-terrain chunk batch, a chunk-boundary move
and chat; it decodes every section and requires non-air terrain whose block and
biome ids are inside the target release's registries.

The chunk path now re-encodes the canonical 26.3 columns through
`src/translation/t0_content.cpp`: block states are mapped by name/properties
(32,366 exact for 26.2, 29,873 exact for 26.1.2; 26.3-only states fall back to
a close older state) and biomes use the client's selected configuration order.

Items and entity types are built-in registries, not synchronized configuration
registries. `tools/gen_content_translation.py` reads each official server's
`reports/registries.json` and writes `src/translation/t0_registries.generated.h`:
1,537/1,506 items and 158/157 entity types map exactly for 26.2/26.1.2. A
canonical entry absent from the target release writes no item/entity rather than
a wrong id.

Item components are projected by name/id, not copied: `minecraft:potion_contents`
moves from component 53 to 51 and `minecraft:trim` from 58 to 56 in both target
releases, while damage and enchantments stay at 3 and 13. Enchantment, potion,
mob-effect and trim registry ids are re-mapped from the same generated header.
The payload shapes are unchanged from 26.3 and are written with target ids;
components the target cannot represent are dropped. Components the engine does
not interpret are forwarded opaquely: the type id is remapped and the value
bytes are preserved, so a display component such as `enchantment_glint_override`
survives translation. A component absent from the target registry is dropped.
The payload is not transcoded, so a component that embeds a registry id (for
example one naming an attribute, item or block tag) can still refer to the
canonical id; registry-independent payloads are the byte-identical case.

The translated play layer now owns a small canonical `Inventory` and projects it
onto the vanilla 46-slot player menu (`container_set_content`). It handles the
hotbar selection, block placement through the canonical block-state/placement
rules, survival block breaking, block drops as translated item entities, and
item pickup with `take_item_entity`/`remove_entities`. Nearby canonical mobs are
paired to the translated viewer by name-mapped entity type and receive position
syncs; item entities use the target item-entity type id (71 in both releases,
not canonical 72).

T0 peers also see each other. Each translated connection records its login UUID
and stance in the translated peer registry; a joining T0 client gets
`player_info_update` ADD_PLAYER plus an `add_entity` of the target release's
player type for every T0 peer, existing peers get the newcomer's pair, movement
broadcasts `entity_position_sync`, and disconnect sends `remove_entities` plus
`player_info_remove`. The info packet uses only the stable ADD_PLAYER action,
not the release-specific gamemode/listed/hat actions. A T1 connection remains
chat-only and is never paired.

Canonical 26.3 players are visible to a T0 viewer in the other direction. A T0
join snapshots the canonical registry after pairing existing T0 peers; a
canonical join after that broadcasts Player Info ADD_PLAYER and the target
release's player-type Add Entity to every T0 peer. Canonical movement and
teleports relay absolute `entity_position_sync`, and a canonical disconnect sends
`remove_entities` plus `player_info_remove` to the translated viewers that had
the player paired. The translated registry records the canonical ids it has
already paired, so a concurrent T0 join snapshot and canonical join cannot
double-spawn one entity. The in-world pairing is gated by
`Settings::player_tracking_range`; an existing pair uses the wider
`player_tracking_drop_range`, so movement around the boundary cannot thrash
spawn/despawn. Player Info stays global, as it does for canonical players: a
range exit removes only the entity and a range entry resends the proxy burst
without resending the tab entry. Canonical synched data and equipment are
projected to the target release: the pairing burst carries the skin-layer mask,
shared/item-use flags, health, status effects, absorption and all six equipment
slots. Later flag, health, effect, absorption and equipment changes relay as
translated `set_entity_data` and `set_equipment`, so crouching, sprinting, using
an item, damage, effects and held/armour stacks update after the join.

The reverse direction is now implemented with a canonical-side proxy. A T0 join
announces its translated peer to every canonical player already in play; a
canonical join snapshots the translated peers already registered. Each canonical
viewer records the translated peer's global Player Info entry and its in-world
proxy in separate sets (`translated_info` and `translated_peers`), mirroring
`LegacyPeer::canonical_info`/`canonical_players`, so the two join paths cannot
double-send either half. The viewer gets Player Info ADD, the 26.3 player-type
Add Entity, full synched data (shared/item-use flags, health, effects, ambience,
absorption and the skin-layer mask) and Set Equipment for all six slots.
Movement relays as an absolute `entity_position_sync`; range exit sends only
`remove_entities`, range entry resends the proxy/property/equipment burst, and a
T0 disconnect sends `remove_entities` plus `player_info_remove`. Canonical-side
`LegacyPeer` mirrors of the T0 session's health, effects, absorption, flags and
inventory are refreshed from `PlayState` before every translated play iteration
and published only to viewers currently tracking the proxy.

The translated window layer reuses the canonical menu layouts and click rules,
but writes every packet with the 775/776 ids and target item/component ids. A
right-click on a crafting table or a container opens `open_screen` and the full
`container_set_content`; the player inventory is window 0 and carries the 2x2
crafting grid, the crafting table is menu 12 with its 3x3 grid, and a chest is
`generic_9x3`. Pickup/place/merge/swap, shift-click, player-menu 2x2 crafting,
crafting-table result derivation and container closes are handled. Furnace and
brewing-stand data slots are sent with `container_set_data`. Container contents
are marked dirty for persistence on every click and on close; the crafting
grid and carried stack are returned to the player when a menu closes, matching
vanilla's `CraftingMenu.removed`/`doCloseContainer` behaviour.

The window set also includes the enchanting table (menu 13) and anvil (menu 8).
The table derives three offer costs from nearby bookshelves, consumes lapis and
experience, applies the selected enchantment and resyncs the experience bar.
The anvil repairs or combines two same-item inputs, derives the level cost and
charges it when the result is taken. Merchant offers restock when the world day
advances, and closing either menu returns its inputs to the player. The
translated play entry sends the canonical `commands` tree, so translated clients
highlight and complete the same command surface as canonical sessions. The
bridge behind that tree currently dispatches only `/time` and `/weather`; other
translated commands receive an explicit system-chat refusal.

`tests/t0_config_test.py` now exercises all four clients through inventory
content (including damage, enchantment, trim, potion and opaque components), placement,
the returned block update, breaking, the item-entity spawn and metadata,
pickup, and the refreshed inventory. The same synthetic client exercises the
enchanting-table and anvil menus, merchant restock across a day boundary, and
requires the translated play-entry command tree. It also drives `/time query`,
`/weather clear` and an unsupported-command refusal on the 775/776 command
packet, and uses `/time set 0` for the day boundary. Each case also opens a
second translated client: both sides must receive the other's player info and
player-type Add Entity, the first client must see the second's movement sync
and leave burst, and the peer must see the main player's pairing. Before that
second peer joins, a canonical 26.3 client joins, moves and leaves: the running
T0 client must see the canonical pair dynamically, the later T0 peer must see
the same pair in its join snapshot, and both must see the movement, command
teleport and leave packets. The canonical pairing is also decoded for the
skin-layer mask and for a live Set Equipment update after a canonical `/give`
and carried-slot switch. In the reverse direction the canonical connection must
see the running T0 client's Player Info, player-type Add Entity, full synched
data (health 20, skin mask) and Set Equipment, then live sneak-flag set/clear and
a hotbar switch; after the second T0 peer joins it must also see that peer's
proxy and movement teleport, and a fresh canonical observer must see the peer's
remove burst when it disconnects. Moving the canonical client out of range must
remove its proxy from the T0 client and remove both T0 proxies from the
canonical client; moving back must respawn them without resending the global
Player Info entries. It synthesises the wire bytes, so it cannot catch a codec
shape the real client rejects.

`tests/real_client_smoke_test.py` is the opt-in companion: it launches a
**supplied** 26.1/26.2 client jar against `plusmc`, validates the jar's own
`version.json` protocol (775/776), and requires the client to join and stay in
play for a settle period. Supply the jar through `PLUSMC_CLIENT_JAR` or
`--client-jar`; with no jar the test skips with CTest exit 77. A supplied jar
that is unreadable, unsupported, missing libraries, or that disconnects during
play fails the test. The harness uses the cached Mojang libraries/natives under
`data/vanilla/_cache/real-client/<version>/` by default. It passes
`--test-t0-menus` to the server, which force-opens the translated
enchanting-table and anvil screens after the client enters play; the client
must stay connected through both opens and the close, so the run proves the
real client accepts those menu packets. The single-client arm does not click
slots and does not cover crafting/container clicks, mob metadata, animations or
plugin events.

Supplying a 26.3 jar through `PLUSMC_CANONICAL_CLIENT_JAR` (or
`--canonical-jar`) switches the harness to the two-client arm. The server runs
with `--test-t0-visibility`; a real 26.1/26.2 client joins first and a real
26.3 client second. The translated session logs the player pair in both
directions (`canonical_sees_t0` and `t0_sees_canonical`), teleports itself 100
blocks up — outside both `player_tracking_range` and
`player_tracking_drop_range` — and back, and logs the pair at each instant. The
harness asserts both pair bits are set for `near` and `back`, and both clear
for `far`, with both real clients still connected, so canonical↔translated Add
Entity, full synched data, Set Equipment and Remove Entities are all accepted
by real clients across a real range transition. The 26.3 libraries are not
committed; the harness uses
`data/vanilla/_cache/real-client/26.3/libraries` by default
(`--canonical-libraries`/`--canonical-natives` override).

All four T0 releases have been exercised end to end with real clients:
**26.1, 26.1.1 and 26.1.2 (protocol 775)** and **26.2 (protocol 776)**. Each
26.1.x release also has its own captured configuration assets and synthetic
`t0-config` run, so a real launch is not substituting one minor version for
another. The smoke is opt-in: CTest invokes it, but without a supplied jar it
skips (exit 77) instead of running, so a default test run does not exercise a
real client.

## 5. Not done

This slice does **not** claim full T0 survival. Still required for T0:

1. **Remaining menus:** none of the modelled menus remain. The player,
   crafting-table, storage-container, smithing-table, stonecutter,
   enchanting-table, anvil and merchant screens (including window packets and
   container clicks) are implemented for T0.
2. **Complete entity coverage:** player-vs-player tracking between translated
   T0 peers and bidirectional canonical/translated player visibility, including
   range gating and reverse synched data (health, effects, absorption, flags and
   equipment), are implemented; mob metadata, animations and
   canonical/translated item visibility across both populations remain.
3. **World side effects:** neighbour/redstone updates and plugin events for
   translated placement and breaking.

This slice does **not** claim a T1 client can play. Play entry is not a join;
still required:

1. **The rest of T1 play:** the player inventory, drops/pickup, nearby
   item/mob/player tracking, the world clock and weather are served; full entity
   metadata and the remaining 774 play layouts, then the same for 766–773, are
   not.
2. **Content mapping:** item data-component evolution and per-release registry
   drift between 1.20.5 and 1.21.11. **Blocked for 1.21.11:** the projected
   component patch needs that release's `data_component_type` registry ids (the
   id per component name); the captured 1.21.11 configuration carries only the
   clientconfig enchantment and trim lists, not that registry, so the patch stays
   empty and no id is invented. The seam is ready: `t1::write_item_stack` writes
   count, item and an empty patch, and filling an id table from a real
   `reports/registries.json` is the only missing input — the per-component
   encoders the T0 path already uses then emit the patch.
3. **Feature policy:** degrade or hide 26.x-only content, with an explicit
   default and per-feature override.
4. **Old-client fixtures:** real 1.20.5 and 1.21.11 play captures, so layout
   work is pinned against clients rather than inferred.

The 26.3 canonical content refresh is separate from T1 translation. Packet ids,
block states, item/block-item tables, recipes, biomes, damage, enchantments,
trims, living entity types and mob ids were regenerated for 26.3; worldgen,
advancement and loot parity remain where the canonical refresh left them.

## 6. Commands

The suite runs whatever binaries are already in the build tree, so rebuild
before reading a failure: a binary older than the source it is testing reports a
regression that is not in the tree. Both earlier failures in this phase were
exactly that — `translated-entity-sync-774` was built before the T1 interact
handler landed, and `client-picking`'s test source was edited a minute after its
binary was built; both passed unchanged once rebuilt. `cmake --build` also
re-runs configure, so a test added to `CMakeLists.txt` is registered before
`ctest` lists it.

```sh
cmake -S . -B build-phase9 -DCMAKE_BUILD_TYPE=Release   # first time
cmake --build build-phase9 -j8
ctest --test-dir build-phase9 -j4 --output-on-failure
```

The full suite on this tree, rebuilt first as above, is 217 tests: **214 passed,
0 failed, 3 skipped**, 1418.85 s of wall clock at `-j4`. The three skips are the
project's own asset/client-gated tests (`scene-texture-parity`, `mob-grid-ab`,
`real-client-smoke`), so every test that can run here passes. The translated
seams were green on the same run: `translated-entity-sync-774` 22.17 s
(including its T1 trading arm) and `plugin-load` 251.33 s.

The focused runs below use the same tree; rebuild it first after a source change.

```sh
# Every T1 status protocol, plus the 766–773 refusal path.
ctest --test-dir build-phase9 -R status-t1 --output-on-failure

# 1.21.11 login/configuration and play entry.
ctest --test-dir build-phase9 -R t1-config --output-on-failure

# 26.1/26.2 login/configuration and translated play entry.
ctest --test-dir build-phase9 -R t0-config --output-on-failure

# The three-dimension preview smoke against each prepared local asset tree.
# Both tests are registered only when the tree exists, and each pins
# PLUSMC_ASSETS so it cannot use the other release's assets.
ctest --test-dir build-phase9 -R preview-smoke --output-on-failure

# Opt-in real client: supply a 26.1/26.2 jar; without one the test skips.
PLUSMC_CLIENT_JAR=/path/to/client-26.2.jar \
  ctest --test-dir build-phase9 -R real-client-smoke --output-on-failure

# The canonical status/ping regression.
ctest --test-dir build-phase9 -R status-ping --output-on-failure
```

## 7. Exit criterion for T1

T1 is complete when a vanilla 1.20.5 and a vanilla 1.21.11 client can join the
same canonical 26.3 world, receive configuration and chunks, move, chat and
leave, with the packet suite covering every T1 protocol and the unsupported
content policy documented. Login/configuration-only support does not satisfy
that gate.
