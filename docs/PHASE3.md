# Phase 3 — Content depth (tracker)

Phase-3 outcome (PLAN §11): all block/item registries from data; inventories,
containers, crafting (recipe engine), furnaces, XP/levels, death/respawn;
combat/damage/armour basics; hunger; status effects; enchantment basics.
**Gate: Tier A green** (§3.1 — join/spawn, movement, chat, blocks place/break,
day cycle, drops, inventories, containers, crafting, furnaces, XP/levels,
death/respawn, commands).

Everything here is validated the same way Phases 1–2 were: against the
**decompiled 26.2 server/client codecs** for wire layouts, against the vanilla
**data generator's reports** for registries, and against a real client where a
client is the only honest judge.

## Ground truth established (26.2 / protocol 776)

- **The packet id table is authoritative, and it is not the obvious one.** The
  clientbound ids come from `GameProtocols.CLIENTBOUND_TEMPLATE`'s registration
  order, which interleaves *common*, *cookie* and *ping* packets
  (`CommonPacketTypes.*` / `CookiePacketTypes.*` / `PingPacketTypes.*`) with the
  `GamePacketTypes.*` ones — 141 entries in total, ids 0x00–0x8c. Reading only
  the `GamePacketTypes` lines gives ids that are off by however many common
  packets precede that entry: `game_event` looks like `0x23` when it is really
  `0x26`, and serverbound `set_carried_item` looks like `0x2e` when it is really
  `0x35`. Every id in `src/protocol/ids.h` and the serverbound table in
  `protocol/packet_table.cpp` was re-verified against the full ordered list; all
  match (a `block-interact` regression test now sends the real `0x35`).
- **Text components on the wire are network NBT**, not JSON strings:
  `NbtIo.writeAnyTag` = `u8 tag id` + payload, root name omitted. The one
  exception is the login-state disconnect (`ByteBufCodecs.lenientJson`). See the
  fix note in `docs/PHASE2.md` and `Writer::component_text`.
- **Container packets** (the ones Phase 3 builds on):
  | packet | dir | id |
  |---|---|---|
  | `container_close` | CB | 0x11 |
  | `container_set_content` | CB | 0x12 |
  | `container_set_data` | CB | 0x13 |
  | `container_set_slot` | CB | 0x14 |
  | `set_cursor_item` | CB | 0x60 |
  | `open_screen` | CB | 0x3b |
  | `set_player_inventory` | CB | 0x6c |
  | `set_equipment` | CB | 0x66 |
  | `set_health` | CB | 0x68 |
  | `set_experience` | CB | 0x67 |
  | `damage_event` | CB | 0x19 |
  | `hurt_animation` | CB | 0x2a |
  | `update_attributes` | CB | 0x83 |
  | `update_recipes` | CB | 0x85 |
  | `recipe_book_add` | CB | 0x4a |
  | `update_mob_effect` | CB | 0x84 |
  | `remove_mob_effect` | CB | 0x4e |
  | `container_button_click` | SB | 0x10 |
  | `container_click` | SB | 0x11 |
  | `container_close` | SB | 0x12 |
  | `container_slot_state_changed` | SB | 0x13 |
  | `pick_item_from_block` | SB | 0x24 |
  | `place_recipe` | SB | 0x27 |
  | `recipe_book_change_settings` | SB | 0x2e |
  | `recipe_book_seen_recipe` | SB | 0x2f |
  | `rename_item` | SB | 0x30 |
  | `set_carried_item` | SB | 0x35 |
  | `set_creative_mode_slot` | SB | 0x38 |
  | `swing` | SB | 0x3f |
  | `use_item_on` / `use_item` | SB | 0x42 / 0x43 |
  | `attack` | SB | 0x01 |
- **Item attributes are code-only — they are *not* in any data file.** In
  1.20.5+ an item's stack size, durability, food and tool data exist only as
  data components built in code. `RegistryComponentsReport` writes them out
  (`reports/minecraft/components/item/<name>.json`) next to
  `RegistryDumpReport`'s ids (`reports/registries.json`), so both come from one
  generator run. That is where the item table comes from — see
  `tools/gen_item_table.py` and `data/vanilla/26.2/item_components.tsv`.
- **The client's chunk cache is centred by a packet** (`set_chunk_cache_center`)
  and silently drops arrivals outside `center ± radius`; it must be re-sent
  whenever the player's chunk changes (fixed in `stream_chunks`, `docs/PHASE2.md`).

## Milestones

| # | Milestone | Outcome | Status |
|---|---|---|---|
| A | **Item registry + inventory model** | `tools/gen_item_table.py` regenerates the full item table with stack size / durability / armour / nutrition / flags from the generator reports; `ItemStack`, `ItemRegistry`, `Inventory`; block placement, breaking and `/give` operate on real stacks; serverbound `set_carried_item` selects the hotbar slot | **done** |
| B | **Window protocol** | Container menus: `open_screen`, `container_set_content`, `container_set_slot`, `set_cursor_item`, `container_close` out; `container_click` (pick / shift / swap / throw / drag / clone), `set_creative_mode_slot`, `container_button_click` in; the 46-slot player inventory menu is created and synced at join | **done** |
| C | **Block containers + block entities** | Chests/barrels/furnaces and friends: per-position container state carried through the Anvil `block_entities` list so it persists, `open_screen` on use, per-viewer sync | **done** |
| D | **Recipe engine + crafting** | Load the 1585 `recipe/*.json` (`crafting_shaped`/`shapeless`/`transmute`, `smelting`/`blasting`/`smoking`/`campfire_cooking`, `stonecutting`, `smithing_transform`/`trim`); crafting-table menu with a derived result slot; auto-craft matching | **done** (core + D2 recipe book) |
| E | **Furnaces + XP/levels** | Smelting tick with fuel burn and XP yield, `set_experience`, `/xp`, level display; XP orbs | **done** |
| F | **Survival loop B: health, hunger, damage, armour, death/respawn** | `set_health`, `update_attributes`, `damage_event`, `hurt_animation`, `entity_event`, `respawn`; damage types from `data/minecraft/damage_type`, armour points from the item table, fall/drowning/starvation; `/kill`, `/damage` | **done** |
| G | **Status effects + enchantment basics** | `update_mob_effect` / `remove_mob_effect`, effect registry from data, `/effect`; enchantments from `data/minecraft/enchantment` with `/enchant` (the table itself lands in Phase 4) | planned |
| H | **Tier A gate** | A scripted scenario suite covering the Tier-A list end-to-end, run in CI | planned |

Sequencing note: A and B are the foundation — nothing else in Phase 3 (or the
plugin phases) can be honest without a real inventory, because every container,
recipe and durability interaction is expressed as slot mutations.

## Milestone A — item registry + inventory model

### What landed

- **`tools/gen_item_table.py`** regenerates `src/world/item_registry.h` from the
  vanilla data generator's reports and writes the flattened extraction to
  `data/vanilla/26.2/item_components.tsv` (that tree is gitignored like the rest
  of the extracted data — it is regenerated, and the tool's `--tsv` mode rebuilds
  the header from it without a generator run). The header previously carried
  only `{name, id}`; it now carries `max_stack_size`, `max_damage`, `armor`,
  `nutrition` and a flags byte (block / food / damageable / has-tool).
- **Ids are unchanged.** The regenerated table matches the old header's
  name→id mapping for all 1537 items, so nothing downstream shifts.
- **`item-table` unit test** pins the invariants the engine branches on: dense
  ids, unique names, `1 ≤ max_stack_size ≤ 99`, every damageable item stacks to
  1, and spot values (diamond/netherite tools, armour points, food nutrition,
  the 16-stack family, the 1-stack oddballs).
- **`ItemStack` / `ItemRegistry` / `Inventory`** (`world/item.*`,
  `world/inventory.*`): the stack value type with durability, the runtime
  registry over the generated table, a container with vanilla's `add()`
  ordering (selected slot, then any stack with room, then the first empty slot),
  and — importantly — the two slot numberings the wire mixes up, as named
  constants with mapping helpers (41-slot player inventory, 46-slot player
  menu, with armour head-first in the menu and feet-first in the inventory).
- **The item stack wire codec**, in both directions: the trusted non-delimited
  patch we send, and the *delimited* one the client sends, where each component
  value is byte-length prefixed so unknown components can be skipped instead of
  desyncing the rest of the packet (vanilla decodes it with
  `DELIMITED_STREAM_CODEC` for exactly that reason). The damage component is
  modelled and written, so durability is real end to end.
- **`inventory` unit test** covers all of the above, including a client-sent
  stack carrying an unknown component with a trailing marker byte, and a
  truncated patch that must fail rather than guess.
- **Block placement, breaking and `/give` now run on the stack in the selected
  hotbar slot** (`PlayState::inventory` / `held_slot`). Before this the server
  kept one global "held item" string and ignored the selection entirely:
  `set_creative_mode_slot` (SB `0x38`) writes the player *menu* slot through the
  mapping and rejects oversized stacks like vanilla,  `set_carried_item` (SB `0x35`) moves the selection, and `block-interact` now
  fills two hotbar slots with different blocks and asserts the switch changes
  what is placed.
- **Offhand placement, tool wear and an honest `/give`.** Placement resolves the
  hand the client reports (`block_place` carries 0 = main, 1 = offhand) and
  falls back to the other hand when the reported one holds nothing placeable,
  mirroring `ServerPlayerGameMode.useItemOn`; survival breaking wears the
  main-hand tool by one per block and destroys it at `max_damage` (vanilla's
  `hurtAndBreak`), with only tool-component items wearing at all — a bare hand,
  a torch or armour is unaffected. `/give` overflow is dropped at the player's
  feet instead of being silently discarded, and says so.
- Verified: Release **20/20**, ASan **20/20**, format gate exit 0.

### Still to do for A

- Slot *sync* back to the client is milestone B (the client is currently the
  source of truth for the inventory contents, which is correct for creative but
  not for survival edits).
- Only the damage component is modelled; every other component on a stack is
  skipped on read and dropped on write (enchantments, custom names, potion
  contents follow with their milestones).

## Milestone B — window protocol (done)

### What landed: the player inventory menu

The player inventory is menu **0** (`InventoryMenu`'s reserved id, so no
server-opened container can ever collide with it), and it is now opened and kept
in sync.

- **Ids** (`protocol/ids.h`) were taken from the vanilla 26.2 registration
  order (`GameProtocols.CLIENTBOUND_TEMPLATE` / `SERVERBOUND_TEMPLATE`) and
  self-checked: every pre-existing verified constant reproduces exactly
  (`set_time` 0x71, `game_event` 0x26, `set_entity_data` 0x63,
  `level_chunk_with_light` 0x2d, `keep_alive` 0x2c, `login` 0x31,
  `set_chunk_cache_center` 0x5e, the chunk-batch pair, the player-info pair,
  `add_entity` 0x01, `remove_entities` 0x4d, `system_chat` 0x79). New:
  `container_close` **0x11**, `container_set_content` **0x12**,
  `container_set_data` 0x13, `container_set_slot` **0x14**, `open_screen` 0x3b,
  `set_cursor_item` **0x60**; serverbound `container_button_click` 0x11,
  `container_click` 0x12, `container_close` 0x13.
- **`container_set_content` at join** (`0x12`): container id 0, the state id,
  all **46** menu slots in *menu* order (the inventory's 41 slots through the
  mapping helpers; the crafting result and 2x2 grid are not backed yet and go
  out empty), then the carried stack. Vanilla does this from `placeNewPlayer`
  (`initInventoryMenu` + `sendAllPlayerInventory`).
- **`container_set_slot` on every server-side mutation** (`0x14`: varint
  container, varint state, **i16** slot, stack). The slot is the *menu* slot backing the
  inventory slot, so the two numberings never leak into each other. Wired into:
  block placement consuming a block, survival tool wear (and the break), the
  creative slot write (echoed back so the client's write is confirmed or
  corrected), and `/give` (which resends the whole content, since stacking can
  touch several slots).
- **`state_id`** is vanilla's revision counter and increments on every mutation;
  the client echoes it on `container_click` so a click against a superseded view
  can be rejected.
- **Note:** the client is the source of truth for creative inventory
  contents — `MultiPlayerGameMode.handleInventoryMouseClick` sends
  `set_creative_mode_slot` (not `container_click`) for container 0 in creative,
  which we already handle — so the creative workflow is complete with the echo.
- **Regression locks:** `commands` decodes `container_set_content` strictly
  (exact consumption) and requires 46 empty slots at join, requires the
  `/give`'d stone at menu slot 36, and requires a `set_creative_slot` write to
  be echoed as `container_set_slot` for that exact slot. Disabling the join
  sync fails with `no container_set_content at join, got ['0x71', '0x2c']`.

### What landed: serverbound `container_click`

`handle_window_click` decodes `ServerboundContainerClickPacket` in full and
applies the click to the server's own inventory and cursor:

- **The body**, from the 26.2 codecs: `[varint container id][varint state id]
  [i16 slot][i8 button][varint ContainerInput][varint changed-slot count]` then
  `count x ([i16 slot][HashedStack])` and finally the cursor `HashedStack`.
- **`HashedStack` decoded** (`read_hashed_stack`): `optional(ActualItem)` — a u8
  present byte, the ITEM registry varint, a varint count, and a `HashedPatchMap`.
  That map is a varint-counted `component type -> i32` hash map followed by a
  varint-counted set of *removed* component types. The item and count are
  modelled; the hashes are parsed to keep the reader positioned correctly and
  then deliberately not validated, since stack components are not modelled on the
  wire yet. The changed slots and the cursor are both parsed structurally and
  ignored: this server recomputes the result from its own state rather than
  trusting the client's view.
- **Semantics** (`apply_window_click`), per `ContainerInput`:
  - `PICKUP` (0) — left: take all / place all / merge to the stack limit / swap;
    right: take the upper half / place one.
  - `QUICK_MOVE` (1) — shift-click pushes a stack between the hotbar and the main
    range with vanilla's fill-then-spill ordering.
  - `SWAP` (2) — `button` 0..8 swaps with that hotbar slot, 40 with the offhand.
  - `CLONE` (3) — creative middle-click copies the slot onto the cursor at the
    item's max stack size.
  - `THROW` (4) — one (button 0) or the whole stack (button 1) is dropped at the
    player's feet; a `slot` of -999 throws off the cursor.
  - `QUICK_CRAFT` (5, drag) and `PICKUP_ALL` (6, double-click gather) need drag
    state and a whole-menu gather that are not tracked yet: they are answered
    with a full `container_set_content`, which replaces the client's optimistic
    view with the server's rather than guessing.
- **Staleness is handled, not ignored.** The client echoes the revision it acted
  against; a click whose `state_id` differs from ours, or whose cursor disagrees
  with ours in item *or* count, triggers a full resync instead of being applied
  to state the client never saw.
- **The revision only advances when slot contents move.** `set_cursor_item`
  carries no state id, so a cursor-only click (a creative clone) must not bump
  it — otherwise the client could never learn the new revision and every later
  click would be rejected as stale.
- **Regression locks:** `commands` picks the `/give`'d stone off menu slot 36
  with a raw `container_click`, requiring the slot to be emptied, the cursor to
  hold `stone x2`, and the revision to advance; then replays the same click
  against the old revision and requires a `container_set_content` resync that
  still carries `stone x2` on the cursor. Disabling the handler fails with
  `picking up slot 36 must empty it, got 'missing'`.

### Still to do (moves to milestone C)

- **`open_screen`** — done in milestone C (see below).
- ~~The crafting result/grid (menu 1..4) and its result slot have no backing
  storage yet~~ — done in milestone D: the player menu's 2x2 grid and result
  slot are backed, and a crafting table is a real `CraftingMenu`.
- `container_set_data` (0x13) and `container_button_click` (0x11) arrive with
  furnaces and the enchant/anvil screens.
- Drag state for `QUICK_CRAFT` so dragging distributes instead of resyncing.

## Milestone C — block containers + block entities (done)

Chests, barrels, shulker boxes, hoppers and the dispenser/furnace families open,
share their contents between viewers, and persist through the Anvil
block-entity list.

### What landed

- **`world/container.h/.cpp`** — the block → container spec table (slot count +
  `MenuType` wire id) and the block-entity NBT codec. The menu ids are the
  static registration order in `MenuType` (that registry is *not* synchronised
  with the client, so its ids are what `ByteBufCodecs.registry(Registries.MENU)`
  sends — `generic_9x3` = 2, `hopper` = 16, `shulker_box` = 20, `furnace` = 14),
  cross-checked against the decompiled declaration order.
- **Chunk block entities are kept verbatim.** `Chunk::block_entities` holds the
  raw `nbt::Value` compounds the region record carried, so a sign's text or a
  spawner's data survives a load/save round-trip; only the `Items` list of the
  container records is read or written. The layout is `ContainerHelper`'s:
  `[{Slot: byte, id: string, count: int, components: {"minecraft:damage": int}}]`
  (`ItemStackWithSlot.CODEC` over `ItemStack.MAP_CODEC`).
- **The live container map is authoritative.** `AnvilWorld` keeps
  `position -> shared_ptr<BlockContainer>` (and a per-chunk index), created on
  first access and seeded from the persisted record. Two players who open the
  same chest see the same inventory because they share that object; the chunk is
  only the persistence medium.
- **Saving is a write-back, not a per-click chunk copy.** A click marks the
  owning chunk in `container_dirty_chunks` (an O(log n) set insert on the click
  path); `rebuild_region_locked` injects every live container into the chunk
  copy it is about to serialize, and `save_all`/`save_chunk` also queue chunks
  whose *only* change was container contents.
- **The session's menu code is now layout-generic.** `resolve_menu_slot` maps a
  wire menu slot to the inventory that backs it: the player menu keeps its
  46-slot layout (result/craft/armour/main/hotbar/offhand), while an open
  container menu is "container grid + 36 player slots", exactly vanilla's
  `AbstractContainerMenu`. Every click mode (pickup, quick-move, swap, clone,
  throw) works through that resolver, so chest slots participate in all of them
  — shift-clicking from the chest fills the hotbar after the main inventory, the
  vanilla order. `container_set_content`/`container_set_slot`/`set_cursor_item`
  all carry the open window's id, and `sync_slot` routes placement/breaking/
  `/give` updates through whatever window is open.
- **Opening and closing.** Right-clicking a container block sends `open_screen`
  (`0x3b`: varint container id, MENU varint, network-NBT title) plus the whole
  menu content. Window ids come from vanilla's `nextContainerCounter` cycle of
  1..100; `container_close` (`0x13` in / `0x11` out) hands the id back. Right-clicking *while sneaking*
  places instead — sneak is tracked from `player_input` (`0x2b`, bit `0x20`),
  which vanilla does via the player pose.
- **Breaking a container spills its contents in every gamemode** (vanilla's
  `BlockEntity.preRemoveSideEffects` -> `Containers.dropContents`), closes any
  window looking at it, and drops the block entity with the block.

### Placed blocks start from their *default* state (chest follow-up)

A placed block is not "any state of that block". Placement used to take the
first `(name, props)` row of that block in the id table, which for a chest is
`facing=north,type=single,waterlogged=true` (3987) — so every placed chest
rendered *full of water*, never paired, and so did leaves, stairs and gates
(any block whose first row is not its default). `tools/gen_default_states.py`
now reads the `"default": true` marker the vanilla data generator writes for
exactly one state per block (1196 blocks; validated so every entry is a known
state at a known id) into `src/world/default_block_states.h`, and placement
starts from that (`world::default_block_state`). On top of it, the properties
placement itself computes are applied, per `Block.getStateForPlacement`:

- `facing` for horizontal blocks: the player's look, reversed
  (`Direction.fromYRot(yaw).getOpposite()` — yaw 0 looks south, so the chest
  faces north);
- `waterlogged`: true only when the target cell holds water;
- chest `type`: `left` when the clockwise neighbour is a single chest with the
  same facing, `right` for the counter-clockwise one (`ChestBlock.getChestType`).

### Double chests

A chest that pairs re-types **both** halves (`right` at the new block, `left` at
the existing one, exactly `ChestBlock.updateShape`'s rule for the neighbour), and
the pair becomes one 54-slot container served as `generic_9x6` (menu 5). Menu
order follows vanilla's `DoubleBlockCombiner`: `FIRST` is the `type=right` half,
so its 27 slots are menu slots 0..26 and the `type=left` half's are 27..53 —
which is why an item that was in the older chest shows up at menu slot 27 after
the pairing. Both positions share one `BlockContainer` (`parts`), so either half
opens the same screen, and the persistence layer injects each half's own slice
back into **its own** block-entity record (the two may sit in different chunks —
both chunks are queued).

Breaking one half drops only *that* half's 27 items and turns the survivor back
into a single chest that keeps its own (vanilla drops the removed block entity's
contents and `Containers.updateNeighboursAfterDestroy` re-singles the neighbour).
`set_block_state` also had to learn the same distinction: a block entity is
dropped only when the *block* changes, not when a property of the same block does
— otherwise pairing a chest erased the contents that lived in it.

### Window close / reopen

Three fixes for a client that put items in a chest and then could not use it
again:

- **Closing returns the carried stack to the inventory** (`inventoryMenu`
  `transferState`), instead of leaving it on the server's cursor. The client does
  this on its own when a window closes, so keeping it desynced both sides until
  the next click was rejected as stale.
- **A close for the player inventory's id (0) also closes our window.** Vanilla
  ignores an id it does not have open; being strict here is what leaves the
  server holding a window the client has already dropped, after which every
  right-click on that chest hits the "already open" path and does nothing.
- **Re-opening the same container re-states it** (full content + cursor) instead
  of silently doing nothing, so a client that lost the window recovers on the
  next right-click.

### Creative slot writes answer on the player menu (the "it kicks me" bug)

`set_creative_mode_slot` is only ever sent by the **creative inventory screen**
(`CreativeInventoryListener` is the sole caller of `handleCreativeModeItemAdd`),
so receiving one proves the client is not looking at any container window. It
used to be answered through `menu_slot_of_inventory`, which redirects a player
slot into the open container's numbering — hotbar 0 became "window 2, slot 57".
The client applies a packet addressed to window 0 by indexing its own 46-slot
`inventoryMenu` (`ClientPacketListener.handleContainerSetSlot` → `setRemoteSlot`),
so a 57 there is an `IndexOutOfBoundsException` inside the packet handler and the
connection drops. Vanilla's `handleSetCreativeModeSlot` never does this: it
writes `inventoryMenu.getSlot(slot).setByPlayer(...)` and then
`inventoryMenu.broadcastChanges()`, which tags the packet with container id 0 and
the InventoryMenu slot. We now mirror that (`sync_player_slot`) and drop the
stale window view first — silently, because a clientbound close would be applied
to the creative screen the client is actually showing and close *that*.

### `open_screen` writes the container id *first* (it did not)

This was the single worst bug in the phase, and it hid behind two coincidences.

`ClientboundOpenScreenPacket`'s codec is
`composite(CONTAINER_ID, getContainerId, registry(MENU), getType,
TRUSTED_STREAM_CODEC, getTitle)`, so the bytes are **`[container id]
[menu type] [title]`**. We wrote the menu id first and the window id second.

Why it did not fail in testing:

1. Both fields are varints and both are small, so the packet still *decoded* —
   just as the wrong thing. The client took our menu id as its window id and our
   window id as its menu type. It drew whatever screen the menu registry held at
   that index: window 5 drew `generic_9x6`, so a plain single chest showed a
   **54-slot double-chest screen** (27 slots of which the client then had to
   address to a server that had numbered them 0..26).
2. The integration tests decoded `open_screen` in the *server's* order
   (`[menu id][window id]`), which stayed self-consistent with the bug: every
   assertion passed while a real client saw something else. A test that encodes
   and decodes with the same wrong assumption tests nothing.

Run of the symptoms it produced on a real 26.2 client, and their causes:

| symptom | cause |
|---|---|
| a single chest opens a 54-slot screen | window id 5 read as `generic_9x6` |
| items go in, then the chest "won't open again" | every click/close the client sent was addressed to its container id (our *menu* id), so the server dropped it as a stale window |
| the screen tears down and rebuilds when switching chest halves | same desync — the client's close was ignored, so the next use re-opened rather than re-stated |
| disconnected with `Failed to decode packet 'clientbound/minecraft:open_screen'` | `ByteBufCodecs.registry` resolves the menu type with `byIdOrThrow`. The menu registry has **25 entries** (ids 0..24, `generic_9x1`..`stonecutter`), so the 25th window opened in a session sent menu type 25 and threw *inside the client's packet handler* |

The last row explains why it always took a while to appear: the window counter
starts at 1, so the crash needs 24 successful opens first — which is exactly what
a session of chest fiddling produces.

Fixed on both sides of the wire:

- `send_open_screen` writes the container id, then the menu id.
- The window counter matches vanilla's `ServerPlayer.nextContainerCounter`
  (`id % 100 + 1`, ids 1..100).
- Every container id on the wire is written and read as a **varint**
  (`ByteBufCodecs.CONTAINER_ID`), not a single byte. A one-byte write is only
  equal to a varint for ids 0..127; at 128 the high bit would be read as a
  continuation byte and corrupt the following field. That was reachable with the
  old 255-wrap.
- The tests now decode `open_screen` the way `ClientboundOpenScreenPacket` does
  and then *use* that id for their clicks, so they exercise the same bytes a
  client does.

### A player-initiated close is not echoed

Vanilla answers `ServerboundContainerClosePacket` with
`ServerPlayer.doCloseContainer()`, which sends **nothing**; only the
server-initiated `closeContainer()` sends the clientbound close. Echoing it made
the client run `clientSideCloseContainer()` on whatever screen it held by then —
and since pressing E on a chest closes the chest *and* opens the player
inventory, the echo closed the inventory the client had just opened.

### Both halves of a double chest are one window

`open_container_window` compared the clicked *position*, so the two halves of a
double chest were two windows: every step between them (and every click on an
already-open chest) sent `container_close` + `open_screen` + full content. That
is a visible teardown-and-rebuild of the screen, and the gap it opens — the
client has no screen between the close and the open — is where a creative player
can end up on the inventory screen while the server still holds a window, which
is the state that produced the kick above. It now compares the container itself:
same container, same window, contents refreshed.

### Chunk delivery is paced

The spawn burst used to write all 289 columns in one tick. Vanilla sends
`desiredChunksPerTick` chunks and *waits* for the client's
`ServerboundChunkBatchReceivedPacket` (its `ChunkBatchSizeCalculator` starts at
3.5 and adapts to how long parsing/lighting/meshing a chunk actually takes).
`PLUSMC_CHUNKS_PER_TICK` (default 9) now pauses the send loop one 50 ms tick per
budget, so a client gets a batch it can process before the next lands instead of
a whole view distance of mesh work at once. We pace by a fixed budget rather than
the reported rate — the ack is accepted but not acked-around — which is the one
intentional divergence; it keeps the loading screen responsive without ack-driven
backpressure in the read loop.

### Verified

- **`container`** (C++ unit): the spec table; the item codec in both directions
  including the damage component; malformed entries (out-of-range slot, unknown
  item) are skipped rather than fatal; `count` defaults to 1; unknown fields
  survive a rewrite; the `Chunk` -> NBT -> `Chunk` round-trip keeps both a
  container record and a sign record (with its `Text1`).
- **`container-gui`** (integration, and under ASan): place a chest, right-click
  it, assert `open_screen` with menu 2 + window 1 and a 63-slot
  `container_set_content`; then open and close it **30 more times**, asserting on
  every open that the id stays in vanilla's 1..100 (`nextContainerCounter`), the
  menu id is still `generic_9x3` (2), and the `container_set_content` id is the
  same window the open_screen named — the cycle that used to run the window id
  past the end of the 25-entry menu registry and disconnect a real client; close it and assert the close is *not* echoed and the
  reopen gets a fresh id; write a creative slot and assert the echo lands on
  window 0 at menu slot 36 (and that a click aimed at the dropped window is
  ignored), then reopen and shift-click 64 stone from hotbar 0 (menu slot 54)
  into chest slot 0 and assert the resynced contents; wait for an autosave so the
  column goes clean; shift-click 64 dirt in as well and then shut the server
  down **with the window still open**; restart on the same world directory and
  assert a second bot reopens the chest with both stacks — plus a direct
  region-file check that the chunk's block entity carries the `Items` list.

- **`double-chest`** (integration): a placed chest must be
  `facing=north,type=single,waterlogged=false` (3988 — *not* the waterlogged
  3987 the id-table fallback used to write); with stone in it, a second chest
  placed beside it must re-type both halves (3992 + 3990); either half then
  opens `generic_9x6` (5) with 90 menu slots, the older chest's stone at menu
  slot 27 and an empty first half; a shift-click from the hotbar (menu slot 81)
  fills the *first* half; the spawn burst is paced (289 chunks over ≥ 1.3 s);
  breaking the right half drops exactly that half's 64 dirt (an item entity at
  the broken block, `DATA_ITEM` = dirt ×64) and re-singles the left half, which
  still holds its own stone when reopened. Asserting one window across the two
  halves: right-clicking the *other* half must not send `container_close` or a
  second `open_screen` (only a re-statement of the same window), and reopening
  at the other half after a close is still one 9x6 menu with the stone at menu
  slot 27.

Eight regression locks were proved load-bearing by disabling the code:
removing `inject_containers_locked` fails with `the chest's block entity must
carry its Items list`; removing the use-handler's container branch fails with
`no open_screen: ['0x8', '0x4', '0x2c', '0x2c']`; removing the click
write-back mark fails with `the stone must be in the block entity` — which is
exactly the case where the column is otherwise clean and only the container
changed; and erasing the block entity on *any* `set_block_state` (instead of
only when the block changes) fails with `the first chest's stone must show at
menu slot 27, got (0, 0)`, i.e. pairing a chest silently ate its contents;
routing a creative slot write back through the open container's numbering fails
with `a creative slot write must sync on the player menu (0), got window 2`
(the packet a real client dies on); echoing a player-initiated close fails with
`a player-initiated close must not be echoed: ['0x11', ...]`; and comparing the
clicked *position* rather than the container fails with `the other half of a
double chest must not open a new window: ['0x11', '0x3b', '0x12', '0x60', ...]`
— the close + open pair that made the screen flash on every step between the
halves.

And the `open_screen` field order is covered from both ends. Swapping the two
ids back fails at the very first open with `expected generic_9x3 (2), got menu 1`
— the client's view of a *single* chest menu, which is what a real client was
being handed — and, with the later asserts relaxed to reach it, at
`content window 1 != open window 2` and then `reopening the chest produced no
open_screen` (the client's close no longer names the server's window, so the
server ignores it). The crash boundary itself is pinned directly: the old
writer's bytes for the 25th window (`02 19`) are rejected by the client-side
parser with `menu type 25 is past the end of the 25-entry menu registry`.

### Honest limitations

- Furnace-family containers open and hold items but do not smelt yet (milestone
  E); `container_set_data` (burn/progress bars) is milestone E too.
- Double chests need both halves to be in the same facing; the sneak-place
  variant (placing against the *side* of a chest to join it in the neighbour's
  orientation) is not modelled — a chest placed while sneaking takes its facing
  from the player's look like any other placement.
- `QUICK_CRAFT` (drag) and `PICKUP_ALL` (double-click gather) still answer with
  a full resync rather than modelling the drag state.
- `MemoryWorld` (the void/flat mode) keeps containers in its own live map: they
  work for the process lifetime but are not written anywhere, which is correct
  for a world that has no backing store.
- Custom container titles (`CustomName` on the block entity) are not read; the
  menu type's default title is always used.

## Milestone D — recipe engine + crafting (core done)

The crafting table and the player's own 2x2 are real crafting menus: a recipe is
matched from the grid, the result slot is derived, and taking the result consumes
the ingredients. Every craft reaches the client through the ordinary window
packets (milestone B), so no recipe-specific protocol was needed.

### What landed

- **`tools/gen_recipe_table.py`** parses all 1585 `recipe/*.json` into
  `src/world/recipe_table.h` (generated — do not hand-edit). Item tags such as
  `#minecraft:planks` are expanded from `data/minecraft/tags/item` into literal
  item-id sets at generation time, so the runtime never touches a tag. The family
  counts are pinned by the unit test: 733 shaped, 323 shapeless, 33 transmute,
  73 smelting, 25 blasting, 9 smoking, 9 campfire, 319 stonecutting, 12
  smithing_transform, 18 smithing_trim, 31 special = 1585; the ingredient pools
  come out to 6002 cells over 1770 distinct item ids.
- **`src/world/recipe.{h,cpp}`** — the matcher. *Shaped*: the grid is trimmed to
  the bounding box of its non-empty cells, must have the pattern's dimensions and
  the same number of *filled* cells (the gaps in `"# #"`/`"###"` do not count),
  and must match every cell with pattern gaps really empty; the mirrored pattern
  is tried as well. *Shapeless*: a bipartite assignment of ingredients to cells.
  *Transmute*: exactly one input plus `material_min..material_max` material
  stacks, refusing the single-item no-op. Cooking, stonecutting, smithing and the
  code-driven `crafting_special_*` are recorded with their kind but **never
  matched**, so an unimplemented recipe cannot craft something wrong.
- **The player menu (window 0)** now carries `InventoryMenu`'s real craft area:
  the result at menu slot 0 and the 2x2 grid at 1..4. It lives for the whole
  session, so its grid survives closing the inventory, exactly as vanilla's menu
  does.
- **The crafting table (menu 12, `CraftingMenu`)** opens on right-clicking a
  `minecraft:crafting_table` block. Its 46 slots are result 0, 3x3 grid 1..9,
  main 10..36, hotbar 37..45 — *not* the player menu's layout with a bigger grid,
  so the player slot numbers shift. The grid is a fresh container per open, and
  closing the window hands it back to the inventory (`CraftingMenu.removed`).
- **Taking the result is the craft.** `ResultSlot.mayPlace` is false, so the
  result can never be written to; PICKUP with an empty cursor takes the output and
  `onTake` removes one item from *every* non-empty grid cell, after which the
  result is re-derived. PICKUP with the same item on the cursor tops it up.
  QUICK_MOVE loops server-side while the result keeps coming out the same item,
  which is what makes a shift-click on the output craft everything it can.
- `recompute_craft_result` runs on every click that touches the craft area, the
  way `slotsChanged -> slotChangedCraftingGrid` does, and the result slot rides
  in the same update batch.

### Bugs found while verifying

- **A crafting table's window id was written as 0 on content packets.** The
  crafting table has no `BlockContainer`, and the window-id expression fell back
  to the player menu for anything without one — so `open_screen` named window 1
  while `container_set_content`, `container_set_slot` and the click check all used
  window 0. A real client ignores content whose container id is not the one
  `open_screen` gave it and then drops every click as stale, so the table opened
  to an empty, unusable screen. `current_window_id` now treats an open crafting
  menu like an open container.
- **A craft only told the client about the first grid cell.** `onTake` consumes
  one item from every non-empty cell, but the sync touched only menu slot 1, so a
  recipe whose pattern has a gap (two planks stacked for sticks) left the client
  showing ingredients the server had already eaten.
- **A shift-click on the output never reached the client.** QUICK_MOVE puts the
  output into arbitrary inventory slots, but the handler only listed the result
  and the grid, so the crafted item was added server-side and never sent; the
  menu is now resent whole, as a quick-move into a container already was.

### Verified

- **`recipe`** (C++ unit): the table shape (pinned family counts, every id
  valid, every cell inside its pool, every shaped box within 3x3 with a cell
  count matching its area), the matching rules (shaped placement, mirroring and
  packed-grid rejection, shapeless assignment, transmute bounds including the
  no-op, and that the unimplemented families never match), and a data-derived
  sweep: **1089 supported recipes round-trip from their own ingredients** and
  produce their own result. That sweep is what catches a generator that silently
  mangles a recipe, which is otherwise almost invisible.
- **`craft`** (integration, and under ASan): place a crafting table and
  right-click it, then assert `open_screen` is menu 12 and the
  `container_set_content` names *the same window*; derive 4 oak planks from one
  log in the 3x3; take them out and check exactly one log was consumed and the
  result re-derived empty; shift-click the output with 3 logs in one cell and
  check 3 crafts landed 12 planks in the inventory; close the table and craft 4
  sticks from two stacked planks in the player's own 2x2, then deposit them. The
  bot tracks and echoes its cursor (a click carries a HashedStack the server
  compares against its own), so it exercises the same path a real client does.

Three locks were proved load-bearing by disabling the code: making
`current_window_id` ignore the crafting menu fails with `container_set_content
names window 0 but open_screen opened 1 — the client will ignore the content and
its clicks`; touching only the first grid cell fails with `both planks must be
consumed`; and the old per-slot quick-move list fails with `a shift-click on the
output must craft repeatedly; the first main slot should hold 4 + 12 planks, got
(63, 4)`.

### Honest limitations

- **Every recipe is known from the first join.** Vanilla pushes only the entries
  the player has unlocked through advancements (`ServerRecipeBook
  .sendInitialRecipeBook` over the player's owned recipe set) and highlights the
  newly unlocked ones. With no advancement system yet, the server sends the whole
  table at join, with `flags = 0`, which is the wire equivalent of the
  `/recipe give @s *` a player types by hand. It also means the book is not
  filtered to what the player can craft: `craftingRequirements` is sent (so the
  client greys out what it cannot make), but nothing is hidden.
- **`recipe_book` (settings) and `displayed_recipe` (set seen) are accepted and
  dropped.** Vanilla keeps the four per-book (open, filtering) flags on the
  player's recipe book and persists them; there is no player data file yet, so
  the settings are logged and forgotten, and every entry stays un-highlighted, so
  there is no `seen` bit to clear. A client that re-opens its book after a
  reconnect sees the vanilla defaults.
- **Book entries are ungrouped.** Vanilla's `RecipeManager.unpackRecipeInfo`
  gives every recipe that shares a JSON `group` the same `OptionalInt`, so one
  book button cycles through the variants. The generated table does not carry the
  group string, so each recipe is its own entry (`group = 0`, "no group").
- **A transmute recipe's several displays share one placement.**
  `TransmuteRecipe.display()` emits one display per legal material count; the
  server builds them all, but `placementInfo` is per-recipe in vanilla, so the
  entry's `craftingRequirements` always names the maximum material count.
- **`smithing_trim` and `crafting_special_*` get no display.** A trim's result
  is a base + material + pattern demo the item model cannot express yet, and
  the code-driven specials have no display in vanilla either. `update_recipes`
  and `place_recipe` are unaffected.
- **An ingredient with a crafting remainder is shown as the plain item.**
  Vanilla wraps it in `SlotDisplay.WithRemainder`; remainders are not in the item
  table yet, so the book draws the item without its "+ bucket" hint. Placement is
  unaffected (the requirement is the same item set).
- **A stonecutter entry cannot be placed from the book.** The stonecutter menu
  is reachable (see the D follow-up below), but `StonecutterMenu` is not a
  `RecipeBookMenu` — it has no book of its own — so vanilla's
  `handlePlaceRecipe` would refuse it too. A furnace entry *is* placeable: see
  milestone E.
- **Shift-clicking an ingredient in the inventory does not fill the grid**
  (vanilla's `CraftingMenu.quickMoveStack` searches for a recipe the item can
  start). Shift-clicking a player slot while a crafting menu is open only moves
  main <-> hotbar, as it does for an open container. Ingredients go into the grid
  by hand, or by clicking an entry in the book.
- **Crafting remainders are not returned** (a bucket from a cake, a bottle from
  a potion): `onTake` consumes the ingredient and the remainder is dropped rather
  than put back, so those recipes lose the container item. Ordinary recipes are
  unaffected.
- The recipe search is table order (recipe-file-name order) and the first match
  wins; vanilla's is its own map order, which is not portable. When two recipes
  can match the same grid they almost always produce the same item (the generator
  header records the exceptions).

## Milestone D2 — the recipe book

The book is the other half of milestone D: the client's recipe list and the
click that fills a grid from it. Three clientbound packets go out at join
(`update_recipes`, `recipe_book_settings`, `recipe_book_add`, in that order —
vanilla's `PlayerList.placeNewPlayer` then `ServerRecipeBook
.sendInitialRecipeBook`), and three serverbound packets come back.

### What landed

- **`write_update_recipes`** sends the packet's *actual* contents: the seven
  `RecipePropertySet`s (`smithing_base`/`_template`/`_addition`,
  `furnace_input`, `blast_furnace_input`, `smoker_input`, `campfire_input`) and
  the stonecutter's `SingleInputSet`. This is not the recipe list — it is which
  items each menu slot accepts, and the client will not let an item into the
  smithing template slot without it. Each set is the union of the matching
  families' items in table order (vanilla builds a `Set`, so its order is not
  portable and the client only tests membership).
- **`write_recipe_book_add`** emits one `RecipeDisplayEntry` per display, in id
  order, with `replace = true`. The display id is the entry's index in that same
  list, which is what `RecipeDisplayId` means on this wire: `place_recipe` names
  an id, and the server resolves it against the table that produced the list
  (`recipe_book_display`). Every display kind is encoded from the recipe's own
  data: `crafting_shaped` (width, height, one slot display per pattern cell with
  gaps as `empty`), `crafting_shapeless`, `furnace` (with the recipe's cook time
  and experience), `stonecutter` and `smithing`.
- **A recipe's ingredients are sent as a `Composite` of item displays**, and the
  entry's `craftingRequirements` are the recipe's `PlacementInfo.ingredients()`:
  the distinct *uses* in cell order for a shapeless/smithing recipe, the present
  cells for a shaped one, the input plus the *maximum* material count for a
  transmute, and the single input for the cooking/stonecutting families. The
  client uses them to decide whether the player can craft the entry.
- **The `RecipeBookCategory` comes from the recipe JSON's `category`**, mapped by
  the recipe family the way `Recipe.recipeBookCategory()` does, and recorded in
  the generated table by `tools/gen_recipe_table.py` (a new `book_category`
  field). Guessing this would have hidden entries: the client silently drops any
  entry whose category the open menu does not list.
- **`place_recipe`** (`craft_recipe_request`, 0x27) fills the grid through
  `ServerPlaceRecipe.placeRecipe`: it refuses a window that is not the open menu,
  an id outside the pushed list, a recipe that does not fit the grid, and any
  non-grid menu (a smithing table or stonecutter). Otherwise it picks one
  accepted item per ingredient (the one the player has most of, which agrees with
  vanilla's bipartite assignment whenever an ingredient's items are
  interchangeable), clamps the craft count to the stack size, returns what the
  grid already held (`clearGrid`, refusing in survival if it will not fit),
  reports a grid it cannot fill as a **ghost** (`place_ghost_recipe`, 0x3f)
  instead of guessing, and drops the creative spill at the player's feet.
  `use_max_items` is what right-clicking an entry asks for.
- **`displayed_recipe`** (`Set Seen Recipe`) and **`recipe_book`** (`Change
  Recipe Book Settings`) are accepted, logged, and dropped — see the limitations
  above.

### The stonecutter menu is openable (D follow-up)

The stonecutter's menu layout, slot resolution, result derivation and
`container_button_click` handler all existed, but nothing opened the menu: a
right-click on `minecraft:stonecutter` fell through to the "not a container"
path, and `container_button_click` (0x11) had no handler at all, so the
selection could never be made. Both are wired now, and `open_block_menu_window`
exposes it like the crafting and smithing tables (menu id 24).

That closed two real bugs on the menu's own slot paths:

- **`touch_ref` sent a menu's own inputs through the player-inventory
  translation.** `st.smith_inputs` index 0 and `st.stonecutter_input` index 0 are
  *inventory* slot 0, which is **hotbar 0**: a click that moved an input told the
  client that hotbar 0 had changed (re-stating an unchanged stack) while the
  input slot that really moved was never re-stated. The client kept showing the
  item the player had just taken out of it. A menu's own slots are now mapped by
  identity (the smithing inputs 0..2, the stonecutter's input 0).
- **Taking a stonecutter result did not report the input.** The take-consumed
  inputs list was the *craft grid* numbering, which names the result and the
  first three player slots in this menu — so the result was re-stated (it is
  re-derived while the input still holds the item) and the consumed input was
  not. The stonecutter's input is now touched instead.
- The selection itself is the `StonecutterMenu` DataSlot: picked with
  `container_button_click` (range-checked like `clickMenuButton`), echoed as
  `container_set_data`, and **dropped to -1 when the input item changes**
  (`setupRecipeList`) — including when the last take empties the slot. Without
  that reset the client would keep a selection the server no longer has.

### Verification

- `tests/recipe_book_test.cpp` (unit) drives the encoder and the placement maths
  directly: the display list over the whole table, the property sets, every
  display kind's bytes, the shaped/shapeless/transmute placement rules, the
  clear-grid and ghost paths, and the id lookup.
- `tests/recipe_book_test.py` (`recipe-book-join`) is the wire test. It joins with
  the crafting test's harness and decodes `update_recipes` (7 property sets, a
  non-empty `furnace_input`, a non-empty stonecutter list), `recipe_book_settings`
  (8 bytes of defaults) and `recipe_book_add` (1767 entries, replace = 1) with an
  independent decoder that requires every byte to be consumed, then finds the
  oak-log -> 4-oak-planks display and sends `place_recipe` naming its id. The
  server must fill the 2x2 and derive 4 planks; a stale window and an id past the
  end of the list must change nothing; `use_max_items` must move all four logs;
  and a one-cell recipe the bot cannot craft must clear the grid and come back as
  `place_ghost_recipe` carrying the display itself.

The packet ids, registry orders and every field order above were read off the
decompiled 26.2 codecs (`RecipeDisplays`/`SlotDisplays`/`RecipeBookCategories`
bootstrap order, `RecipeDisplayEntry.STREAM_CODEC`, `ShapelessCrafting
RecipeDisplay`...`SmithingRecipeDisplay`, `ByteBufCodecs.holderSet`,
`RecipePropertySet`, `SelectableRecipe.SingleInputSet`, `OPTIONAL_VAR_INT`,
`ByteBufCodecs.map`), not guessed from a wiki.

## Milestone E — furnaces + XP/levels

The furnace family is the first block that *does* something on its own: it
burns fuel, cooks on a timer and pays experience. Everything here is the vanilla
code path, because every piece of it is observable on the wire.

### What landed

- **The fuel table is generated** (`tools/gen_fuel_table.py` ->
  `src/world/fuel_table.h`, 280 items, 50..20000 ticks). Fuel is *code* in 26.2
  (`FuelValues.vanillaBurnTimes`), not a datapack, so the generator transcribes
  that method rather than reading JSON: the table is a flat sorted item-id table
  (tags expanded) that `fuel_burn_ticks` binary-searches. `fuel_slot_max_stack`
  is `FurnaceFuelSlot`'s rule (a bucket or a lava bucket stacks to one whatever
  its item limit is), and `fuel_remainder_item` is the one remainder the furnace
  family can observe — a lava bucket burns down to a bucket.
- **Cooking recipes are looked up by their single input**
  (`RecipeManager.getRecipeFor` -> the recipe map): `find_cooking_recipe` scans
  the generated table in order for the family's first match, and the *recipe's
  own* `cookingtime` is the total (200 smelting, 100 blasting/smoking), so the
  progress bar's denominator is per recipe, not per block. `is_fuel` /
  `is_bucket_item` / `fuel_slot_max_stack` drive the fuel slot's `mayPlace`.
- **The tick is `AbstractFurnaceBlockEntity.serverTick`**
  (`src/world/cooking.cpp`): the unlit branch decays progress by *two* per tick
  instead of resetting it, the output slot has to accept the whole result
  (`canBurn`), the total cook time is re-derived when the input *item* changes
  (`setItem`), the fuel unit is consumed when it starts burning (not when it runs
  out), and a wet sponge dried over a bucket leaves a water bucket.
- **Furnace state persists with its block entity.** `FurnaceState` carries
  `lit_time_remaining`, `lit_total_time`, `cooking_time_spent`,
  `cooking_total_time` (all Shorts) and `RecipesUsed` (recipe name -> crafts)
  under vanilla's own NBT names, written alongside the `Items` list, so a
  reloaded furnace resumes both its counters and the experience it still owes.
- **The world tick runs it.** `tick_world(delta_ticks)` walks the world's live
  containers once per game tick (called from `main.cpp`'s loop, independent of
  the day/night cycle) and advances every cooking container: it feeds
  `tick_furnace`, flips the block's `lit` property through the world and
  broadcasts the new state id (`setLit`), marks the chunk dirty, and pushes the
  three slots and the four counters to the sessions that have the furnace open
  (`ContainerSynchronizer.sendSlotChange` / `sendDataChange`, each slot tagged
  with a fresh state id so the client's next click is not rejected as stale).
- **The furnace, blast furnace and smoker menus** are `AbstractFurnaceMenu`:
  39 slots (input, fuel, result, then the standard 36), the fuel and result
  slots' `mayPlace` gates, and the four data slots
  (`kFurnaceDataLitRemaining` .. `kFurnaceDataCookingTotal`) sent when the window
  opens so a furnace already mid-burn shows its real flame and progress.
- **Experience.** The player carries `xp_level` / `xp_total` / `xp_progress`
  (`Player.experienceLevel` / `totalExperience` / `experienceProgress`) plus the
  last values sent, and `set_experience` (0x67) goes out only when they move.
  `give_experience_points` rolls the bar into levels (including the negative
  case), `set_experience_points` is the `/xp set ... points` fraction (clamped
  just short of the next level), and taking a cooking result pays what the
  furnace recorded: `take_cooking_awards` is `createExperience` (floor of
  crafts x xp, plus one when the fraction beats a single draw, one draw per
  recipe) and `FurnaceResultSlot.checkTakeAchievements` is the trigger (the
  output slot's count dropping). `award_experience_orbs` splits the payout into
  `ExperienceOrb.getExperienceValue`-sized orbs — see the milestone E follow-up
  below, where they became real entities and the bar started moving on
  collection instead of at the take.
- **`/xp`** (`/experience`): `add|set <target> <amount> [points|levels]` and
  `query <target> <points|levels>`, with vanilla's refusal to set points above
  the current level's bar. Targeting is self-only for now (see the
  limitations).
- **The recipe book's furnace displays are placeable.** With a cooking menu
  open, `place_recipe` routes to `place_furnace_recipe_from_book`, which is
  `AbstractFurnaceMenu.handlePlacement`: a 1x1 grid whose only cell is the input
  slot, with slots 0 and 2 (input and result — a cooking result is an ordinary
  slot, not a derived one) cleared back into the player's inventory first. The
  fuel slot is never touched, or every book click would eat the coal that is
  already burning.

### Bugs found while verifying

- **`place_furnace_recipe_from_book` placed one item too many.** Clearing the
  input wrote the container slot but left the function's own 1x1 mirror holding
  the old stack, so `available_of` counted it a second time and the placement
  topped the input up by it (5 ore left in the furnace became 11 after a click
  that should have installed 6). Caught by `tests/cooking_test.cpp`, which pins
  the "already holds the recipe" case at 6.
- **The stonecutter's `touch_ref` / take-input mapping** (above, under D).
- **`gen_recipe_table.load_tags` read only the top level of the tag directory**,
  so a nested tag (`minecraft:sulfur_cube_archetype/hot`) resolved to the empty
  set — which vanilla reads as "nothing satisfies this ingredient". Now
  recursive; no recipe references one today, so the regenerated table is
  byte-identical and the four spurious `unknown tag` warnings are gone.
- **`gen_fuel_table.py`'s header comment** pointed at a `world/fuel.h` that does
  not exist (the lookup lives in `world/cooking.cpp`).

### Verification

- `tests/cooking_test.cpp` (unit): the fuel table's own numbers (coal 1600, a
  coal block 16000, a lava bucket 20000, planks 300, a stick 100), the fuel
  slot's rules, recipe lookup per family and per cook time, the tick's gates
  (fuel consumption, `canBurn`, the two-per-tick decay, the input-item
  re-derive, the wet-sponge quirk, `RecipesUsed`), the furnace NBT round-trip
  including a record with no timers at all, the experience maths (including the
  case that never draws), and the book placement's one/max/top-up/ghost/refused
  paths.
- `tests/furnace_test.py` (`furnace`) is the wire test: a bot places a furnace,
  opens it (menu 14, 39 slots) and reads the four cold data slots, feeds it 3
  raw iron and a coal block with ordinary container clicks, and then watches it
  cook — `container_set_slot` for the consumed input and the 3 ingots,
  `container_set_data` with the flame (14700/16000) and the progress
  (180/200), and a `block_update` for the furnace position whose state id is no
  longer the cold one (the `lit` property). A deliberately stale click resyncs
  the menu, which is where the output is asserted; taking it is what pays the
  experience, and `/xp query @s points` must then report a non-zero bar.
- `tests/stonecutter_test.py` (`stonecutter`) covers the D follow-up over the
  wire: opening the menu, selecting recipe 0 with `container_button_click` (data
  slot 0 echoed, chiseled stone bricks in the result), an out-of-range button
  changing nothing (including the revision), taking the result (cursor, one
  input item consumed, the result re-derived while the same item remains), and
  emptying the input to watch the selection drop to -1.
- The full suite is 30/30 (container-gui 149 s, craft 46 s, commands 44 s,
  double-chest 52 s). `PLUSMC_TICK_SCALE` multiplies the ticks the loop advances
  per real tick so a cook can be watched without a second implementation of the
  tick; it is a test knob only (default 1).

### Honest limitations

- **Only opened furnaces cook.** The tick walks the world's live containers, not
  the chunks (`Level.tickBlockEntities`), so a furnace nobody has opened has no
  state to advance. Its saved record is read again on the next open, so the
  visible difference is that an unvisited furnace does not smelt in the
  meantime.
- **`/xp` targets yourself only.** The bar lives in the session's own state, not
  the player registry, so `@s` (`@p`, or your own name) works and another player
  gets a "not yet supported" answer — the same boundary `/gamemode` has.
  Selectors, `@a` and multiple targets are not parsed.
- **~~The experience is credited directly.~~** *Fixed in the milestone E
  follow-up below*: `award_cooking_experience` only drops orbs now, and the bar
  moves when one is collected — vanilla's ordering. (`/xp add` still credits
  directly, which is also what vanilla's command does.)
- **The world tick runs on its own thread.** A click on a session thread and a
  tick on the server thread can both advance the same container revision, so a
  click that arrives in that window is answered with a full resync rather than
  applied — self-healing (the client resyncs and the player clicks again), and
  it disappears when the tick moves onto one thread with the rest of the
  simulation. The tick also writes a furnace's three slots while a session may
  be reading them (the interim thread-per-connection model, Phase 1); the same
  single-threaded tick phase is what removes that.
- **No `lit` sound or particle.** `setLit` sends the block only; vanilla also
  plays `SoundEvents.FURNACE_FIRE_CRACKLE` and updates comparators
  (`updateNeighbourForOutputSignal`), which needs a sound packet and redstone
  respectively.
- **A furnace that is dropped/broken drops its contents but no experience**, and
  the block-entity XP path (`RecipesUsed` on break) is not modelled.
- **Fuel remainders are the one special case**, not a component: item-level
  crafting remainders (a bucket from a cake) still arrive with the component
  work, and only a lava bucket's bucket is modelled here.

## Milestone F — survival: health, hunger, armour, damage, death, respawn

### What landed

- **`src/world/damage.{h,cpp}` + generated `src/world/damage_table.h`**
  (`tools/gen_damage_table.py`): all 51 `data/minecraft/damage_type` entries in
  *wire order*, because `minecraft:damage_type` is a synchronized registry —
  the id inside a `damage_event` packet is its index and nothing else. Each row
  carries `.exhaustion` (what a hit charges the food bar), the
  `message_id`/death-message flavour (`.player` / `.mob` / the fall variants),
  the scaling, and a **64-bit** tag mask (34 tags, with nested references
  flattened: `panic_causes` includes `is_player_attack`, `bypasses_armor`
  covers fall and drown, `generic_kill` is the one that bypasses
  invulnerability — which is why `/kill` uses it). `minecraft:attribute` is
  *static* (the client keeps its own copy), so `attribute_table.h` pins the
  registration order the same way.
- **The armour step is vanilla's own maths** (`CombatRules`):
  `2 + toughness/4`, effective armour clamped to `[armor * 0.2, 20]` and
  divided by 25, so a diamond chestplate (8 points, 2 toughness) turns 10
  damage into 8.4 and the clamp floor — not a flat "80% absorbed" — is what a
  20-armour player actually sees against a big hit (84% gets through). Armour
  points/toughness come from the item table's per-item columns, so the item
  generator grew `armor`, `armor_toughness`, `nutrition`, `saturation`,
  `consume_ticks` and the `can_always_eat` flag.
- **`src/world/survival.{h,cpp}`** is the whole player half as pure functions
  over `SurvivalState`: `LivingEntity.hurt` + `Player.hurtServer` +
  `actuallyHurt` (the creative gate, the `invulnerableTime > 10` window that
  only lets the *excess* of the previous hit through, absorption hearts,
  exhaustion per hit), `FoodData.tick` (the 4-exhaustion step, the fast bar's
  `min(saturation, 6)/6` heal every ten ticks, the slow bar's heart every 80,
  starvation's difficulty gate), `LivingEntity.baseTick`'s air supply
  (`shouldTakeDrowningDamage` at -20, `oxygen_bonus` as a hold roll),
  `Entity.checkFallDamage` and `Player.canEat`/`FoodData.eat`.
- **The session half**: the join pushes `change_difficulty` (0x0a), the
  player's full syncable attribute set (0x83) and the first `set_health` (0x68);
  every point of damage funnels through one `damage_player`
  (0x19 + 0x2a + 0x68, then the death sequence); death sends
  `player_combat_kill` (0x44) with the *translated* `death.attack.*` component,
  the death `entity_event` (0x22, 3) and 0 health, and remembers the location
  for the respawn packet; the respawn click (`client_command` 0x0c action 0)
  drops the inventory at the death spot, sends `respawn` (0x52) with the
  optional death location, teleports, re-sends the attributes and resyncs the
  menu. `/kill` and `/damage <target> <amount> [type]` are wired to it.
- **Eating** is `minecraft:consumable`, not `minecraft:food`: `use_item` (0x43)
  starts a use, the packet-driven tick counts `consume_ticks` down (32 for a
  cooked beef, 16 for dried kelp) and completing it consumes one item through
  `FoodData.eat` — which is why the four fish buckets, which carry food values
  and no consumable, are not edible.
- **The survival tick is the packet clock.** Vanilla ticks each player from the
  level's tick loop; here the state is session-owned (so the world thread
  cannot race it) and every *recognized serverbound packet* turns the elapsed
  wall time into game ticks (capped at 20 per packet). A vanilla client sends
  one packet a tick, so this is the 20 Hz tick with no thread of its own.

### Bugs found while verifying

1. **The air supply refilled under water.** `tick_air` treated "eye in water
   but able to breathe" as the out-of-water case and ran the +4 a tick refill,
   so a water-breathing (or creative) player's bubbles crept back up instead of
   *holding*. Vanilla's refill under water is gated on
   `MobEffectUtil.shouldEffectsRefillAirsupply`, so the branch is drain or
   nothing. Caught by the unit test against `LivingEntity.baseTick`.
2. **Equipping armour only reached the wire at join or respawn.** The armour
   attribute modifiers (0x83) — which are what the client draws its armour bar
   from — and `set_equipment` (0x66) were pushed in `run_play` and
   `respawn_player` only, so a chestplate equipped from the menu left the bar
   and every other player's view stale. Both are now diffed against the four
   armour slots (`sent_armor`) and pushed from any click that can move one
   (`LivingEntity.detectEquipmentUpdates`, as the session sees it).
3. **Taking armour *off* never propagated at all**: `broadcast_equipment`
   skipped empty stacks, so an unequipped piece stayed visible to everyone
   else. The diff sends the slot's new value either way — an empty stack is a
   valid `set_equipment` entry.

### Verification

- `tests/survival_test.cpp` (ctest `survival`, unit): the generated table's
  count/order/tags/death-message flavours, the two `CombatRules` formulas
  including the clamp floor, the invulnerability window and its "excess only"
  rule, absorption, the creative gate plus the two bypassing types, all four
  `FoodData.tick` branches (regeneration paid for in exhaustion, its difficulty
  gate, starvation), the air supply's drain/hold/refill and drowning threshold,
  fall distance and `calculateFallDamage`, `canEat`/eat/the item table's food
  columns, the `set_health` resume guard, the death-message keys, and the byte
  layout of all eight new packets.
- `tests/health_test.py` (ctest `health`) is the wire test: it reads the join's
  attribute set and health, hits the player with `/damage HealthBot 6
  player_attack` and reads `damage_event`'s registry id (34), the hurt
  animation and the exact new health; equips a diamond chestplate with two real
  container clicks and asserts the armour modifier
  (`minecraft:armor.chest` 8.0, toughness 2.0) plus the `set_equipment` the
  *other* player receives; checks the armour maths on the wire (10 damage lands
  as 8.4); kills the player and reads `player_combat_kill`'s translated key
  (`death.attack.player`), the death entity event and 0 health; respawns and
  checks the death location, the restored health, the resync and the dropped
  stack; and finally confirms creative refuses `/damage` but not `/kill`.
- The hunger half runs off the same clock: seven sprint packets 50 blocks
  apart add 30 exhaustion, which the ticks spend as exactly five saturation
  points and two food points (food 20 -> 18), and a cooked beef then takes 32
  ticks to eat back to (20, 20, 12.8) — with the same beef left uneaten while
  the bar is full.
- The full suite is 32/32 (container-gui 147 s, craft 46 s, double-chest 52 s,
  commands 44 s, health 30 s).

### Honest limitations

- **The tick needs packets.** A client that stops sending entirely stops
  starving, regenerating and drowning (its banked time still fires, capped at
  one second, on the next packet it does send). A real client sends an input
  packet a tick, so this is only reachable by a silent or hung connection — and
  the socket's 15 s receive timeout drops that client anyway.
- **Drowning is implemented but unreachable in play.** There is no fluid model
  yet, so nothing can tell the session that an eye is in water:
  `SurvivalContext::eye_in_water` is only ever true in unit tests. The same
  applies to `oxygen_bonus` and `can_breathe_underwater` until status effects
  (milestone G) and blocks arrive.
- **Exhaustion only comes from sprinting and from taking damage.** Vanilla also
  charges it for jumping, attacking, mining and swimming;
  `ServerPlayer.checkMovementStatistics` is the only source wired here.
- **Knockback, shields, totems, the resistance effect and armour durability are
  not modelled**, so a fight is "whoever runs out of health first" and armour
  never breaks. Absorption hearts exist in the state and are spent by the
  pipeline, but nothing grants them yet (a golden apple's `on_consume_effects`
  is milestone G).
- **Mobs do not exist**, so the only attacker the damage pipeline can name is a
  player: `DamageSource.causing_entity_id` is always our own id from `/damage`'s
  optional clauses (`at <location>`, `by <entity>`) that are not parsed.
- **`/kill` and `/damage` target yourself only** (the same boundary `/gamemode`
  and `/xp` have): the survival state is the session's, not the registry's.
- **The `keepInventory` gamerule is not modelled**, so death always drops what
  the player carried — and the drop happens on the *respawn* click rather than
  in `die()`, because the inventory is session-owned and death can be raised
  from the middle of any handler.
- **No knocked-off-your-feet animation, no death screen timing**: the client's
  own death screen is driven by `player_combat_kill`, which is sent once.

## Milestone E follow-up — experience orbs as entities (done)

The furnace's payout used to be a *number*: `award_cooking_experience` spawned
the orbs for looks and credited the same points to the bar by hand, because
nothing in the server could pick an entity up. The orbs are real entities now —
they are dropped, they fall, they fly to the nearest player and they are
collected — and the bar moves only where vanilla moves it
(`ExperienceOrb.playerTouch` -> `Player.giveExperiencePoints`).

### What landed

- **`src/world/experience_orb.{h,cpp}` — the simulation, with no client.** An
  `ExperienceOrb` (position, velocity, `value`, `count`, `age`, follower), an
  `OrbPlayer`/`OrbEnvironment` snapshot and `tick_orbs`. Every branch is named
  against the decompiled source: the 1..2477 `getExperienceValue` ladder and
  `award`'s split, the constructor's random launch, gravity 0.03 and air drag
  0.98 (x0.6 when resting on a block), the `-0.4` bounce below a surface, the
  `(1 - d/8)^2 * 0.1` pull toward the middle of the player's eye box, the
  8-block (then sticky) follower choice, the 6000-tick lifetime, the mod-40
  merge groups with the 0.5-block reach, and `playerTouch` (one stack per touch,
  AABB against the player's 0.6 x 1.8 box).
- **`unstuckIfPossible` matters more than it looks.** A block entity hands its
  payout to an orb centred in the *block*, and a furnace is solid: without the
  unstuck step the orb sits inside the furnace for its whole lifetime and never
  moves. Vanilla searches a `VoxelShape` for the closest free position; this
  walks a small shell of candidate offsets, preferring the spot straight above.
  (Found by the wire test: the orbs spawned, and then never moved again.)
- **The orbs live in a registry on the server clock.** `g_orbs` is ticked by
  `tick_world` beside the furnaces — an orb belongs to the world, not to the
  session that earned it — and, deliberately, *before* the `if (!world)` early
  return, because the void world still has orbs to fall, merge and expire.
- **The packets**: `spawn_entity` (type 49) with the launch velocity in its
  LpVec3, `set_entity_data` with the value, `sync_entity_position` (0x23) while
  an orb moves, `take_item_entity` (0x7c) on a pickup and `remove_entities` for
  an orb that expires or is merged away. Ids 0x23/0x4d/0x63 are the ones already
  in use; `take_item_entity` (0x7c) came from the same ordered clientbound
  template walk (`CLIENTBOUND_TAKE_ITEM_ENTITY`, between `tab_list` and
  `teleport_entity`).
- **`Player.take_xp_delay` and `Player.dead`** joined the registry, because the
  tick is not inside a session: the two-tick pickup delay (`Player.takeXpDelay`,
  set to 2 by the collector and ticked down here) is what paces a merged stack
  out one orb at a time, and a corpse must not pull orbs in. `kill_player` sets
  the dead flag and `respawn_player` clears it. The delay was written as
  "read and decremented" first and never *set* — which silently disabled the
  pacing, since a fresh field is 0 — so the collector is given it in the pickup
  loop.
- **A joining player is paired with the orbs already in the world**
  (`send_live_orbs`, vanilla's `ServerEntity.sendPairingData`); nothing
  else would tell a late client they exist.

### What is approximated, and what is not there

- **Collision is "not air and not a fluid".** The block registry carries names
  and states, not shapes, so a flower or a torch stops a falling orb that
  vanilla would let through, and there is no stepped collision resolution: the
  orb is placed on the face it hit, axis by axis.
- **Fluids, lava, buoyancy and the mending repair** are not modelled
  (`setUnderwaterMovement`, the lava kick, `repairPlayerItems`). An orb in water
  falls through it.
- **Movement is authoritative rather than predicted.** Vanilla sends the launch
  velocity and then lets the client integrate, correcting rarely; this sends a
  `sync_entity_position` for every orb that moved, every tick (~80 bytes per orb
  per tick). Orbs are few and short-lived, so it stays cheap — but an orb
  falling forever in a void world is 20 packets a second until it expires.
- **Orbs are not persisted.** They live in the process, so a restart drops them;
  item drops have the same property (and still no body — they are spawned and
  never ticked).
- **The merge group is drawn the way vanilla draws it** (a random id residue
  class), so which of two orbs absorbs the other is not predictable, and
  `merge` can leave the absorbed orb's client-side entity gone while the
  absorbing one silently carries its count — vanilla behaves the same way,
  because `count` is not synched data.
- **`/xp add` credits the bar directly**, exactly as vanilla's command does.
  Only the furnace's payout goes through orbs, because only it has a place in
  the world to drop them.

### Verified

- **`tests/xp_orb_test.cpp`** (new, in the default `ctest` run as `xp-orb`): the
  ladder and the split, the launch, gravity/drag/landing (including the resting
  orb that does not jitter and the void world that lets it fall), the pull's
  exact velocity at 4 blocks, the out-of-range and spectator cases, the follower
  lock, the AABB pickup box, stack draining with `takeXpDelay`, merging
  (residue class, value, reach, the younger age winning), the lifetime — and a
  measured end-to-end pull: an orb at rest 2 blocks away is collected after 11
  ticks, 6 blocks away after 109.
- **`tests/drop_packet_test.cpp`** pins the new packets byte-for-byte, the way
  it already pinned the drop path: the orb's Add Entity (entity type 49, and the
  launch velocity really in the LpVec3 — a zeroed one would leave the orb
  hanging where it spawned), its Set Entity Data value (an INT, four raw
  big-endian bytes, not a varint), `sync_entity_position`'s six doubles plus two
  floats and the on-ground byte, `take_item_entity`'s three varints and a
  two-entity `remove_entities`.
- **`tests/furnace_test.py`** now follows the payout the whole way over the real
  wire: the bar still reads `0 experience points` at the moment the output is
  taken, the payout shows up as orbs (type 49, value in synched data, one
  `take_item_entity` each, naming that orb and the bot's own entity id with
  `amount 1`), and the bar afterwards holds *exactly* the orbs' worth — 2 points
  for two 1-point orbs — which `/xp query @s points` then confirms. The bot also
  builds a 9x9 floor and stands next to the furnace first: this world has no
  terrain at all, and an orb whose pull is not already acting when it spawns is
  carried off the floor by its own launch velocity before anything reaches it.
  (Two bugs came out of this test: the missing `unstuck` step above, and a test
  that threw away the drain window the pickup packet arrived in. The failure was
  in the harness, not the server — the server was writing the packet and the
  collector was being credited, as its debug trace showed.)
