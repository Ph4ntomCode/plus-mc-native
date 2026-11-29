# Phase 9 — legacy clients (translation tiers)

**Status: started — T1 status negotiation, 1.21.11 login/configuration and the
774 play entry; T0 26.1–26.1.2/26.2 (775/776) login/configuration and
translated play entry (canonical terrain with per-version block/biome/item/
entity ids, movement, chat, inventory, block placement/breaking, item
drops/pickup, nearby-mob pairing, translated-peer player tracking,
bidirectional translated/canonical player visibility, canonical-player synched
data and equipment, and player/crafting-table/container/smithing/stonecutter/
enchanting-table/anvil/merchant menus) are implemented, and a translated edit
runs the canonical world side effects — the neighbour fan-out, the redstone hook
and both plugin block events, with a plugin's veto restoring the cell and
keeping the held stack (`translated-plugin-block-774`, `-776`). The four modelled item components — damage, enchantments, potion
contents and armour trims — are projected too, potion display colours/names are
preserved, and opaque components are forwarded with target type ids. Mob
synched data now rides the mob pairing on T0 (health, and the baby bit when the
mob has one), and swing animations fan out in both directions — canonical to
translated and translated to canonical — through the one shared play path
(`translated-entity-sync-774`, `-776`). Items are one population for both kinds
of client now: a translated break's drop is a canonical `ItemEntity`, a canonical
drop is projected to the translated peers, a take is reported to both sides, and
held stacks are mirrored both ways (`translated-item-visibility-774`, `-776`).
T1 now serves translated 1.21.11 terrain, a real player inventory, block
placement/breaking, item drops/pickup, nearby item/mob/player tracking, the
level's world clock and rain, and item-component patches: 1.21.11's
`data_component_type` ids are generated from that release's own data-generator
report (`tools/gen_t1_item_components.py`), damage/enchantments/potion
contents/armour trim are projected like the canonical and T0 paths (so
`potion_contents` goes out as 49, not the canonical 53, and `trim` as 54, not
58), and a *component 1.21.11 does not have* is dropped instead of being sent
under a canonical id (`translated-item-components-774`; `t1-config` decodes the
same projection out of the real play inventory, one stack per component plus an
opaque one). T1 mob synched data is served too: 1.21.11's synched-data indexes
and serializer ids are read out of that release's own bytecode
(`tools/gen_t1_mob_metadata.py` → `t1_mob_metadata.generated.h`), so a paired
mob's health goes out at index **13** (26.3 puts it at 9, where 1.21.11 reads the
effect-particle list) with the float serializer, and the baby bit at 16
(`translated-entity-sync-774`, `-776`). A villager's `VillagerData` rides the
same burst: 1.21.11's `Villager` value is index **18**, not 26.3's 19, because
`AbstractVillager` appends its unhappy counter first — and that release's
`Villager` defines exactly one value, so there is no finalized word to follow
it. The payload is the same `type, profession, level` triple, with both registry
ids re-mapped by name from both releases' own data-generator reports
(`tools/gen_t1_villager_registries.py`). Living-entity effects ride it too: the
`DATA_EFFECT_PARTICLES` list is index **9** on 1.21.11 (26.3 has it at 10, and
26.3's 9 is health) and the ambience byte index 10, both measured from the same
bytecode, and the particle ids inside the list are the tier's own —
`minecraft:entity_effect` is 21 on 1.21.11, 28 on 26.x, and the omens are
111/112, 113/114 and 120/121 against 26.3's 123/124
(`tools/gen_particle_ids.py`, from each release's data-generator report). That
generator also caught a canonical bug: `effect_particles` had 26.2's omen ids
baked in, so a 26.3 client drew `vault_connection`/`dust_pillar` for a raid or
trial omen (`translated-entity-sync-774`, `-776`). Trading is served on 774
too: a villager right-click opens 1.21.11's merchant screen (menu 19, its
name-mapped id), the offers go out in that release's own `merchant_offers`
codec, and `select_trade`, `container_click` and `container_close` run through
the translated window layer, with the take recorded against the offer's own use
count (`translated-entity-sync-774`). The use key is served too: 1.21.11's
`use_item` in air starts a consumable's use, the 20 Hz use tick finishes it, the
held stack resyncs (a drunk potion leaves its glass bottle), the granted effect
rides that release's `update_mob_effect`, and the player's own health, food and
saturation reach the client as `set_health` — a translated connection is not a
canonical `Player`, so nothing else on this server ever wrote that word. Creative
mode is served on 774 as well: `/gamemode` owns a per-connection mode and sends
that release's change-game-mode Game Event and Player Abilities, and the creative
screen's `set_creative_mode_slot` is projected back into canonical ids
(`translation/item_stack_read.*` with 1.21.11's reverse maps) before it reaches
the same player menu. `t1-config` puts a damaged, enchanted sword through that
packet and requires the same item, damage and enchantment ids back, then places
without consuming the stack, breaks without a drop, and finds a survival write
refused. What T1 still lacks is the remaining 774 play layouts, and then
766–773.**

This phase maps older clients onto the canonical 26.3 / protocol 777 simulation. The
tier boundaries and packet/semantic work are defined in `docs/PLAN.md` §5.2 and
`docs/VERSION-MATRIX.md`; this tracker records what each slice actually serves.

## 1. Tier model

| Tier | Client range | Protocols | State in this tree |
|---|---|---|---|
| T0 | 26.1–26.3 | 775–777 | canonical 26.3 for 777; 26.1–26.1.2/26.2 login/configuration and translated entry (real terrain, own block/item/entity ids, translated damage/enchantment/trim/potion components, opaque components, inventory, menus, placement/breaking, drops/pickup, nearby mobs, translated-peer player tracking, bidirectional canonical/translated player visibility, canonical-player synched data/equipment, mob synched data, swing animations in both directions, one item population with drop/take visibility both ways, movement, chat) for 775/776 |
| T1 | 1.20.5–1.21.11 | 766–774 | status for all; 1.21.11 login/configuration, translated terrain, play entry, movement, chat, inventory, placement/breaking, drops/pickup, nearby item/mob/player tracking, item visibility both ways, projected item-component patches against 1.21.11's own `data_component_type` ids, and mob synched data (health, baby bit, a villager's `VillagerData`, the effect-particle list and its ambience byte) against that release's own synched-data indexes and particle ids read out of its bytecode and reports, and villager trading (the merchant window, its offer codec, the trade selection, the take and the offer's use count), and the use key (a consumable's use tick and its completion, the granted effect as `update_mob_effect`, and the player's own `set_health`) (774) |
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
  translated stack to the player menu. The component patch is projected too:
  `t1::write_item_stack` sends 1.21.11's own `data_component_type` ids from
  `t1_item_components.generated.h` (damage, enchantments, potion contents, trim,
  plus the opaque pass-through), and drops a component the release does not
  have rather than renaming it. `t1-config` pins both halves of that contract on
  the inventory path: the starter stone carries no components at all (the config
  path adds none of its own), while the starter pickaxe, sword, chestplate,
  potion and paper arrive with exactly the damage, sharpness, trim, potion and
  glint-override payloads the server put on them. The earlier `added == 0`
  assertion predated the projection and was replaced by per-component decoding
  plus those exact per-slot expectations, not by a weaker check.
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
- **Trading uses 1.21.11's own shapes.** A right-click on a villager arrives as
  1.21.11's `ServerboundInteractPacket` — `[varint entity][varint ActionType]
  [payload][bool]`, where the action is that enum's ordinal and INTERACT (0)
  carries only the hand — not 26.x's hand/location/flag layout, so the two tiers
  decode separately. An ATTACK and the off hand are refusals, as they are on T0.
  The open screen names menu 19 through `translated_menu_id`, and
  `merchant_offers` (0x32) carries the same `MerchantOffers` composition 26.x
  uses: each cost is `[item][count][empty DataComponentExactPredicate]`, the
  result is an `ItemStack`, then the out-of-stock boolean, `uses`, `max_uses`,
  `xp`, `special_price_diff`, the `price_multiplier` float and `demand`, with
  `level`, `xp`, `showProgress` and `canRestock` after the list. Both offer
  classes (`dvl` offer, `dvj` item cost) were read out of 1.21.11's own
  obfuscated server jar, which pinned the widths as well as the order: the item
  ids and counts are varints, the five counters are `writeInt`, and the tail is
  two varints and two booleans. `select_trade` (0x32 serverbound) is a single
  varint offer index, and the take is the ordinary translated
  `container_click`.
- **The use key uses 1.21.11's own shapes.** A right-click in air arrives as
  `ServerboundUseItemPacket` (`akf`), `[varint hand][varint sequence][f32
  yRot][f32 xRot]` — the canonical `handle_use_item` decodes the same
  composition, but its completion ends in canonical writers, so the translated
  wire finishes the consume itself. The use runs on vanilla's 20 Hz clock
  (`LivingEntity.updateUsingItem`) rather than on the client's packets, and a
  `player_action` RELEASE_USE_ITEM stops it where it is. The completion shrinks
  the stack, applies the item's remainder (`use_remainder` — a potion leaves its
  glass bottle), resyncs the menu, and sends the drink's own effect as
  1.21.11's `update_mob_effect` (`ahv`: `[varint entity][varint effect][varint
  amplifier][varint duration][u8 flags]`, all read out of that class; effect ids
  are id-identical between the two releases). The player's own status bar is
  `set_health` (`agu`: `[f32 health][varint food][f32 saturation]`), sent once
  after the entry's position handoff and again whenever one of the three numbers
  moves — the guard is `ServerPlayer.doTick`'s own. Refused by name, rather than
  silently dropped or half-applied: the shield, the bow and the throwables (each
  needs a clientbound layout this slice does not send — the using-item metadata,
  the draw's release, a projectile spawn), an item whose `on_consume_effects` is
  a world action, a drink whose effect instance lands after the drink (the T0
  tiers have no measured effect layout), and an off-hand use. Food is gated by
  `Player.canEat` exactly as vanilla, and a translated state has no hunger tick
  yet, so a food item is refused in practice until a survival tick lands; a
  food-free consumable is served now (`translated-entity-sync-774`).
- **Creative mode reaches a translated client.** `/gamemode` used to be one of
  the commands the narrow translated dispatcher refused; a translated
  connection now owns a mode of its own (`PlayState::translated_gamemode`) and
  `/gamemode <mode>` sends the two clientbound packets a real client acts on —
  the change-game-mode Game Event (event 3) and Player Abilities — in that
  release's own ids, then answers with the same `Set own game mode to ...`
  feedback a canonical session gets. Every translated interaction path reads
  `current_gamemode(legacy_state)` rather than the server's `--gamemode` flag:
  the creative break, the placement/consume rules, the click layer's creative
  flag, the food check's spectator/creative exemption and the peer's tab-list
  entry. A targeted `/gamemode <mode> <player>` is still refused, because
  another player's state is owned by that player's own session.
- **The creative inventory works.** 1.21.11's and 26.1/26.2's `set_creative_mode_slot`
  (`[short slot][ItemStack]`) is decoded on the translated wire and applied to
  the connection's own player menu, under vanilla's
  `if (player.hasInfiniteMaterials())` gate — so a survival client cannot
  conjure a stack with it. Because the client sends the stack in *its* release's
  item and data-component ids, the write goes through a reverse projection
  (`translation/item_stack_read.{h,cpp}` with each tier's reverse maps): the
  item, the four modelled components (damage, enchantments, potion contents,
  armour trim) and every registry id inside them are mapped back by name, an
  opaque component keeps its bytes under its canonical type, and an item the
  canonical registry cannot name refuses the write instead of guessing. The
  accepted slot is echoed back to the player menu in the client's own ids.
  Negative slots are the creative screen's `Player.drop`; slots 1..4 land in the
  player menu's 2x2 grid and re-derive the result. A placement or break that
  follows a slot write leaves the stack alone, and a break in creative produces
  no item entity.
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
The creative arm drives `/gamemode creative` and requires the change-game-mode
Game Event (value 1) and Player Abilities (`0x05`, the vanilla speeds) in 774
ids plus the `Set own game mode to Creative` reply; a `set_creative_mode_slot`
carrying a damaged, enchanted diamond sword then has to come back through
`container_set_slot` as the same 1.21.11 item, damage and enchantment ids (the
item and the sharpness holder are the ones the earlier inventory decode read,
so the echo proves the reverse map rather than a hardcoded id); the 2x2
craft grid is written through the same packet, where four stone cells have
to recompute the result slot to the four-brick result and clearing them has
to empty it again; a stone stack
written into hotbar 0 places a block, is not consumed, and a break of that block
is instant and spawns no item entity; a negative slot drops the submitted stack
as an item entity carrying that item and count, which is the screen's
throw-it-out action rather than a slot write. That drop spawns at the thrower, so
reach is only observable with a second player, and the arm runs one: a second
translated 774 connection joins, and the thrower sidesteps four blocks in the
same socket write as the throw (the server drains buffered frames before it
reads again, so no idle sweep can land between them). The peer, four blocks away, must
take nothing; walking onto the drop it must receive `take_item` under its own
entity id and the count, the removal, and an inventory resync in which the two
sit in a slot of their own beside its full stone stack — while the thrower is
told the same take under the peer's id and is sent no inventory at all. Reach and
attribution are therefore both on the wire, and the drop is proven usable rather
than merely spawned. The arm is also one of the suite's slowest wire tests, so it
has been run under contention: on the 223-test tree `ctest -j32` passed it on
every run (341.13 s and 209.67 s before the server binary was rebuilt, 439.69 s
and 442.04 s after), which is the check that its bounds are waits for the server's
own records rather than sleeps that a loaded box can outrun. The arm restores the floor block the break removed before
throwing: the placement had been mid-air with the terrain 137 blocks below, so a
drop there fell past every player and the reach check would have passed for the
wrong reason; `/gamemode survival` restores the
abilities and a creative slot write is then ignored, so the gate is the
connection's mode and not the packet. That last check only counts the exact
stack it sent — a damaged sword in a count the starter kit never holds — so a
resync arriving in the same window cannot pass for the write.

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

The reverse direction — a translated client writing into its own inventory,
which the creative screen's `set_creative_mode_slot` does — goes through
`src/translation/item_stack_read.cpp`: the legacy
`[count][item][added][removed]` stack is read back into a canonical `ItemStack`,
with damage, enchantments, potion contents and trim decoded and every registry
id inside them mapped back by name through the same generated tables, and opaque
components kept as raw bytes under their canonical type id. An item the
canonical registry cannot name refuses the write instead of writing a guessed
stack, and a count of zero clears the slot. A modelled component whose payload
does not read in full is dropped on its own, like an unknown one, rather than
discarding the whole write. `tests/item_stack_read_test.cpp` pins the reader
directly: an opaque component keeps its type and bytes, count 0 clears, an
unknown item and a body that ends mid-stack refuse, a damaged component with an
empty value and an enchantment list that ends mid-entry are dropped while the
stack still reads, an enchantment the canonical registry cannot name is skipped
without losing the rest of the component, and the T0 reader picks its tables
from the protocol it is given.

The translated play layer now owns a small canonical `Inventory` and projects it
onto the vanilla 46-slot player menu (`container_set_content`). It handles the
hotbar selection, block placement through the canonical block-state/placement
rules, survival block breaking, block drops as translated item entities, and
item pickup with `take_item_entity`/`remove_entities`. The pickup sweep is
`Player.aiStep`'s, run once per translated tick: the translated play loop is
woken by a frame, so it waits at most one vanilla tick (50 ms) for one —
`mc::net::Stream::wait_readable`, answered by `Connection` from `select` — and
spends an idle wait on that sweep. Frame-driven pickup alone was a real bug — a
drop whose 10-tick pickup delay outlived the client's last movement packet was
never taken, which is what stalled `t0-config` (only keep-alives arrived after
the block break) and dropped `t1-config`'s connection at the same step. The new
idle path is covered by sanitizer runs: ASan+UBSan `t0-config` and `t1-config`
both pass with no report, and a TSan build of the same two tests passes with no
thread warning (the only harness change needed was scaling the test's wall-clock
deadlines through `PLUSMC_TEST_SLOWDOWN`, because a sanitized server is an order
of magnitude slower — the waits are deadlines, not assertions).

The canonical session had the same hole from the other side. Its player clock is
`tick_survival_on_packet`: the survival tick advances when a recognised
serverbound packet arrives, which is the 20 Hz player tick for a real client
because a vanilla client sends one packet per game tick. A client that goes
quiet therefore stops its own tick — a drop under its feet is never taken, an
effect never expires, regeneration never lands, the pickup delay never finishes
— until the next frame. That is not vanilla (the server ticks the player whatever
the client sends), and it showed up as `translated-item-visibility-774`'s
"the canonical player never took the translated drop" in a full suite: the bot
teleported onto the drop and then stayed silent. The play loop now waits at most
50 ms for a frame and spends the idle window on the same
`tick_survival_on_packet` call the packet path uses (the clock already converts
elapsed wall time into whole ticks, so a quiet second is twenty ticks, not one),
followed by the two mirror publishes. Sessions on `PLUSMC_SURVIVAL_CLOCK=packet`
keep the packet clock exactly as before, so a test that counts ticks is never
handed extras for keeping quiet. Nearby
canonical mobs are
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

`tests/translated_entity_sync_test.py` pins the entity half of that bridge on
both translated wires (`translated-entity-sync-774`, `-776`). The scene puts a
summoner on a `/setblock` floor — the spawn column is air here, so a summoned
mob otherwise falls out of the world before it can be tracked — summons a cow
and lists it; the translated peer then walks to the cow's own reported position
so the pairing sweep runs from a known point. The pairing must carry the cow's
`set_entity_data` health word in the tier's own packet id and the tier's own
index: 9 with the float serializer on T0 (26.1/26.2 share 26.3's order) and
**13** on T1, where 1.20.5 moved health past the arrow and stinger counts and
index 9 is `DATA_EFFECT_PARTICLES` — the 774 arm also asserts that no word claims
the canonical index, so a table that kept 26.3's numbering fails instead of
handing the client a float where it reads a particle list. Animations are
exercised in both directions: a
canonical `punch` must reach the translated peer as its own `animate` naming the
translated client's canonical entity id, and a translated `swing` must reach the
canonical observer as 26.3 `animate` naming the proxy entity id it was given.
Both arms were also run against a control build with the three wirings disabled
(`notify_legacy_animation`, the translated `swing` branch and the T0 metadata
block) and failed there (`the translated 774 client never saw the canonical
swing`, `a T0 peer got no mob metadata at all`), so the pair pins the seam rather
than the scene. The T1 index was pinned the same way: with the generated table's
`kHealthIndex` reverted to 26.3's 9 and the tree rebuilt, the 774 arm fails with
"the cow's health word (index 13, float 10.0) never arrived for 774" and the
seized packet `02 09 03 41200000 ff` (index 9, float 10.0) in the message;
regenerating the header byte-identically turns it green again — two consecutive
runs at 13, with 776 still at 9.

`tests/translated_item_visibility_test.py` closes the item half of that item
(`translated-item-visibility-774`, `-776`). The scene is absolute — `/tp` puts
the canonical bot on a stone floor the test builds at y=199 around 0,0, and the
drops are dirt, so both `/setblock ... destroy` and a bare-handed break produce
one — and each behaviour is asserted on both sides of the wire: (A) a canonical
drop reaches the translated peer as its own Add Entity (item entity type 71) plus
Set Entity Data with count 1 and the tier's own dirt id (55 on 26.2, 28 on
1.21.11); (B) a translated break's drop reaches the canonical observer as Add
Entity type 72 plus Set Entity Data with canonical dirt 55; (C) the translated
take sends `take_item_entity` and Remove Entities to that client while the
canonical viewer gets Remove Entities for the same id, and the canonical player's
own take sends the canonical `take_item_entity` while the translated peer gets
Remove Entities; (D) after the pickup the canonical observer sees the picked-up
dirt in the translated proxy's main hand, and when the canonical player selects
a slot holding dirt the translated peer sees it in that tier's id. Control run:
with the five relay calls disabled (`notify_legacy_item_spawned`, the tick's
data/removal pair, and `drain_item_pickups`' removal/data pair) both arms fail
(`the canonical drop never reached the translated 776 peer`); restored, they
pass.

A translated break's drop spawns with no pickup delay, deliberately. A
translated session has no player tick: its only pickup attempt is a movement
packet, so a drop still counting down vanilla's ten ticks when the client stops
moving could never be collected — break a block at your feet, walk off, and the
drop stays there forever. Vanilla's tick would retry; without one, the drop is
takeable from the moment it lands, which is also what the pre-slice legacy drop
did. Canonical block drops keep their delay, because `drain_item_pickups` runs
on the player tick. This is what `t0-config` and `t1-config` caught: both place,
break and walk onto the drop in one go, and both hung in their pickup loop until
the delay was dropped (`t1-config` 1.21.11 and `t0-config` 26.1/26.2 now pass).
The canonical half of the scene has the mirror-image lesson: this server drains
a player's queued pickups on its survival clock, which a packet advances, so the
canonical bot re-teleports itself while it waits for the take — a bot that stood
still after one `/tp` queued the pickup and never resolved it.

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
2. **Entity coverage:** player-vs-player tracking between translated T0 peers
   and bidirectional canonical/translated player visibility, including range
   gating and reverse synched data (health, effects, absorption, flags and
   equipment), are implemented. Mob synched data rides the mob pairing on both
   wires: health as a float at index 9 on T0 and at index **13** on T1, the baby
   bit at index 16 when set, and swing animations fan out in both directions
   (`translated-entity-sync-774`, `-776`). The T1 indexes are not hand-written:
   since 1.20.5 a synched value has no literal index, so
   `tools/gen_t1_mob_metadata.py` reads the `Builder.define` order out of
   1.21.11's own obfuscated server jar (through Mojang's server mappings for the
   same release) and the serializer ids out of `EntityDataSerializers`'
   initializer, into `t1_mob_metadata.generated.h`; that is also why 1.21.11's
   health is 13 and not 26.3's 9. The chain the tool walks now reaches
   `AbstractVillager` and `Villager`, which is what makes a villager's
   `VillagerData` sendable: its index is inherited bookkeeping, not a constant to
   remember. 1.21.11 puts it at **18** — the release is *older* than 26.3 yet
   the value lands one slot earlier, because 26.3 appends `AGE_LOCKED` to
   `AgeableMob` and a second `Villager` accessor (`DATA_VILLAGER_DATA_FINALIZED`)
   that 1.21.11 does not have. So T1 gets one word where T0 gets two, and the
   generator's measurement of `Villager` defining exactly one value is the fact
   that says so. The payload's registry ids are mapped by name from both
   releases' reports (`tools/gen_t1_villager_registries.py`), and a type or
   profession 1.21.11 does not have drops the word instead of naming another
   villager. Like health, this is the pairing burst only: a career rise is a
   canonical fan-out and a paired translated peer keeps the level it was paired
   with.
   **Living-entity effects are done on both wires as well:** the pairing burst
   carries `DATA_EFFECT_PARTICLES` (index 10 on T0, **9** on T1) and
   `DATA_EFFECT_AMBIENCE_ID` (11 / **10**), when the mob has a visible effect —
   an empty list is the synched default and vanilla's pairing sends nothing for
   it. Both indexes come out of `t1_mob_metadata.generated.h`. The particle ids
   inside the list are the tier's own, because `minecraft:particle_type` is a
   built-in registry that differs per release: `entity_effect` 28 on 26.2,
   21 on 1.21.11, omens 120/121 vs 111/112 (and 26.1 at 21/113/114), all read
   from each release's own data-generator report by
   `tools/gen_particle_ids.py` into `particle_ids.generated.h`. A particle the
   release does not have drops the whole word rather than shorten the list.
   That generator also found the canonical side wrong: `effect_particles` had
   26.2's omen ids baked in, so a 26.3 client was told `vault_connection` /
   `dust_pillar` where it should draw `raid_omen` / `trial_omen` — a
   `static_assert` now ties `world/effect.h`'s constants to the generated
   canonical triple.
   **Item visibility is done for both populations:** there is one item
   population (`g_items`), a translated break's drop goes into it, a canonical
   drop is projected to the translated peers, spawn/data/removal and the take
   reach both sides, and held stacks are mirrored
   (`translated-item-visibility-774`, `-776`). **Item components are done on
   both wires:** T1's patch is filled from 1.21.11's own
   `data_component_type` ids (`translated-item-components-774` covers damage,
   enchantments, armour trim, potion contents and the drop of a 26.3-only
   component).
3. **World side effects:** done. A translated write runs the neighbour fan-out
   and the redstone hook (`t0-place-neighbour-wire-775`/`-776`,
   `t0-neighbour-wire-775`/`-776`, `t1-neighbour-wire`, `t1-place-neighbour-wire`),
   and both plugin block events fire at the canonical veto point — read the
   block, fire, cancel or write — on **both** translated wires: 1.21.11 (774,
   T1) and 26.1/26.2 (775/776, T0). A denial leaves the cell and the held stack
   alone and corrects the client's prediction in that tier's own block-state
   numbering (`translated-plugin-block-774`, `translated-plugin-block-776`).
   Both arms were run against a control build with the two event calls disabled
   and failed there (`the denied translated placement never reached the log`),
   so the tests pin the seam rather than the scene.

This slice does **not** claim a T1 client can play. Play entry is not a join;
still required:

1. **The rest of T1 play:** the player inventory, drops/pickup, nearby
   item/mob/player tracking, the world clock and weather are served, as is a
   paired mob's synched data (health, baby bit, a villager's `VillagerData`, the
   effect-particle list and its ambience byte) in that release's own indexes,
   and villager trading is served inside the same window layer (the merchant
   screen and its offer codec, `select_trade`, the take and the offer's use
   count) and the use key (the consume tick, its completion, the granted effect
   and the player's own `set_health` word), as are `/gamemode` (a per-connection
   mode with the Game Event/Player Abilities pair) and the creative screen's
   `set_creative_mode_slot` with its reverse item-stack projection; the
   remaining 774 play layouts, then the same for 766–773, are not.
   An effect
   that lands *after* the pairing is not resent — the boundary health and the
   villager data share.
2. **Content mapping:** item data-component evolution and per-release registry
   drift between 1.20.5 and 1.21.11. **1.21.11 is unblocked:** the ids are
   generated from 1.21.11's own data-generator report
   (`java -DbundlerMainClass=net.minecraft.data.Main -jar <server.jar> --reports
   <dir>`, the jar being the cached one whose sha1 matches Mojang's `server.jar`),
   merged with the captured client-config enchantment/trim lists, by
   `tools/gen_t1_item_components.py` into `t1_item_components.generated.h`
   (122 canonical components, 102 exact, 20 absent; damage 3, enchantments 13,
   potion contents 53→49, trim 58→54). `t1::write_item_stack` now projects them
   the way the canonical and T0 writers do, sends nothing for a component 1.21.11
   lacks, and forwards opaque components with remapped type ids. Every payload
   registry (`potion`, `mob_effect`, `enchantment`, `trim_material`,
   `trim_pattern`) happens to be id-identical between 26.3 and 1.21.11, so the
   maps there are protective rather than corrective. Still open for 1.20.5–1.21.10
   (766–773), which have no report captured in this tree; and the opaque payloads
   are forwarded, not transcoded, so a component that embeds a canonical
   registry id can still name the canonical entry — the same caveat as T0.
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
`ctest` lists it. Building the server and `plusmc-client` alone is not a full
build: `client-stream`, `client-picking`, `client-entities` and `client-inventory`
are four separate executables (`plusmc-client-*-test`), and `ctest` reports them
as `Not Run` until `cmake --build` has created them — a 32-way run before that
recorded all four as failures with no test output at all.

```sh
cmake -S . -B build-phase9 -DCMAKE_BUILD_TYPE=Release   # first time
cmake --build build-phase9 -j8
ctest --test-dir build-phase9 -j4 --output-on-failure
```

The latest full suite is 223 tests, on `build-buffy` (the server binary from the
Nov 27 rebuild; no source change since): **219 passed, 3 skipped, 1 failed**,
1554.92 s of wall clock at `-j32` against a load average near 90 from other
work on the box. The failure was starvation rather than a check —
`breeding-scene-soak` could not get one fed pair of nine to breed in trial 8
(213.63 s), and passes alone (131.73 s) — and `wither-fight`, whose waits are now
bounded, passed at 30.15 s. An earlier `-j32` run of this tree lost
`protocol-robustness` its SIGTERM grace (57.22 s), `metrics-file` its sampling
window (9.21 s) and `advancement-wire` its join flush (95.58 s) with a load
average near 70; each passes alone (101.92 s, 3.76 s and 93.25 s at `-j1`). One
`-j32` run of this tree was green — **220 passed, 3 skipped, 0 failed**,
1485.43 s — but it is not reproducible: four later `-j32` runs of the same tree
lost 8, 16, 9 and 4 tests, two of them started from a quiet box (`load1` 10.79
and 9.91) because a 32-way run is its own load, and only `advancement-wire` and
`protocol-robustness` were red in all four (both green alone). The record is
"Four `-j 32` runs, none green" in `docs/PHASE14.md` §3, so the 1485.43 s figure
is the one green 32-way sample, not the suite's current 32-way behaviour. The
three skips are the project's own asset/client-gated tests
(`scene-texture-parity`, `mob-grid-ab`, `real-client-smoke`). The waits that
starved under load now end on progress rather than elapsed time: the canonical
take in `translated-item-visibility-774`, `t1-config`'s batch after the creative
move and `wither-fight`'s shield, bar and volley waits read the server's own
world-tick count from its `--metrics-file` export, so a busy box extends the
wait instead of failing it and only a stall (that count not moving) ends it;
`wither-fight` does not count keep-alives as progress, so its 60 s keep-alive
cannot mask a dead world loop. `breeding-scene-soak`'s birth wait had the same
fixed-window shape — a fed pair got 90 s of wall clock, which trial 8 spent
while the world ticked — and now runs on that clock too: `BIRTH_STALL = 60 s`
with no fresh tick record and no non-keep-alive packet, and `BIRTH_TICKS = 600`
as the ceiling in the same count, with a feed counting only once the server
returns the `ENTITY_EVENT_LOVE` heart burst and one re-list/re-feed if a heart
is missing. Its 60 s stall bound was proved, not inferred: on a one-trial soak
both feeds were confirmed, the server was `SIGSTOP`ped before the wait built its
clock, and the wait returned after 60.3 s with `child=None`, `clock.stalled()`
true and 0 elapsed ticks, printing `NO birth after 60.3s (the world clock
stopped)`; `SIGCONT` after 62 s resumed the server, which advanced its tick
count, flushed autosave and shut down cleanly, the trial reported as a miss
(rc 1), not a hang. `weather-wire`'s control spread, its cauldron
fill and `fire-spread-wire`'s spread watch keep a 300 s load-sized bound, with step 5
watching for as long as the control actually took. The `-j4` run is green at 223
tests (220 passed, 3 skipped, 1485.63 s) with `t1-config` at 327.66 s,
`light-pool-leave` 288.79 s, `plugin-load` 252.54 s, `soak-cycles` 38.40 s,
`weather-wire` 27.96 s, `translated-item-visibility-774` 24.92 s and
`fire-spread-wire` 7.12 s. The 222-test tree ran 1324.46 s with `t1-config` on
its old reach arm and `soak-cycles` on the join burst's quiet window, and the
four largest per-test moves between the runs are `t1-config` 184.04 -> 327.66 s
(+143.62), `soak-cycles` 254.9 -> 38.40 s (-216.50), `plugin-load` 243.96 ->
252.54 s (+8.58) and `light-pool-leave` 287.51 -> 288.79 s (+1.28), with
`weather-wire` 25.97 -> 27.96 s (+1.99) the next largest: a net -61.03 s of
work. The wall clock still rose 161.17 s, so the difference is not any test's
added time: at `-j4` the total is the makespan of the four slots, and a test's
delta moves it only as far as that test sits on the longest slot. `t1-config`'s
143.6 s is the largest single delta, not the explanation, and the 216.5 s
`soak-cycles` no longer spends only shortens the run where it was on that path.
History: a `-j4` attempt on `49b6f68` lost `translated-item-visibility-774` (248
pokes over 90.3 s while `plugin-load` ran; alone 24.62 s), a second `-j4`
attempt lost `t1-config`'s 60 s batch wait (alone 122.63 s), and a `-j3` run of
the unfixed tree was green at 1440.61 s.
Serialising the heavy tests is not the fix for that oversubscription: marking
them with ctest `PROCESSORS 2` was measured twice and rejected. The 17 tests of
40 s or more ran 1820.31 s at `-j4` against 1324.46 s unconstrained, and marking
only the four longest (`plugin-load`, `light-pool-leave`, `soak-cycles`,
`t1-config`) still ran 1533.70 s. The per-test time sums barely moved (3479 s to
3429 s) and fell to 3155 s once `t1-config`'s rewritten test was excluded, so
the loss was scheduling rather than slower work: the unconstrained opening wave
clears the four longest in about 290 s, while pairing them needs about 530 s,
and the ~220 s that `soak-cycles` alone saves under four-way load cannot repay
that. Do not re-run the experiment.

`soak-cycles`' 254.9 s in that 222-test run is not the reply or teardown
window: instrumented under four concurrent servers its join plus settle ran
0.87–3.64 s per cycle, the daytime reply 0.31–0.55 s and the leave line 0.04 s,
all far inside their bounds. The phase that does grow is the join burst `settle`
reads: on the same box while it carried other suites' servers, one cycle spent
16.14 s there (50.3 s over ten cycles, with `SETTLE_SECONDS` raised so nothing
truncated), and ten such cycles plus startup is the only path to the 254.9 s
figure — the reply still peaked at 1.81 s and the leave line at 0.05 s. That
wait no longer runs on a clock at all: `LiveBot.join` reads the burst through
Chunk Batch Finished (0x0B) and
raises on a stalled burst, so the test asserts that packet is behind the client
before sending a command rather than waiting on a window it could truncate.
Re-runs are 12–20 s for the whole test against 30 s with the old quiet-window
read. The shared `settle` the protocol tests use keeps its 20 s cap: its 0.4 s
quiet window is the progress bound that ends a normal drain, and the cap only
stops a stream that never goes quiet, which `LiveBot.join` has already ruled
out by the time `join()` calls it. `START_SECONDS`, `REPLY_SECONDS`,
`LEAVE_SECONDS` and `TERM_SECONDS` stay load-sized through
`PLUSMC_TEST_SLOWDOWN`.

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
