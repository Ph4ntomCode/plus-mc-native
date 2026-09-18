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
| G | **Status effects + enchantment basics** | `update_mob_effect` / `remove_mob_effect`, effect registry from data, `/effect`; enchantments from  `data/minecraft/enchantment` with `/enchant` (the table itself lands in Phase 4); the follow-ups wire `minecraft:consumable` end to end — `on_consume_effects` (a golden apple's Absorption and Regeneration), the `use_remainder` / `use_cooldown` pair (a stew hands its bowl back, a chorus fruit cannot be spammed) and `minecraft:potion_contents` (a drunk potion applies its effects — instant ones at once, lasting ones installed — and leaves the glass bottle behind) — add a brewing stand with the real mixes (a potion can be *made*, not only `/give`n), and give the two thrown potions a real entity: a splash breaks and applies its effects in a 4 x 2 x 4 box with distance falloff, a lingering one leaves a cloud that keeps ticking; and make *fire* real — flint and steel places `minecraft:fire` (and lights campfires and candles), a living entity standing in it catches for eight seconds and burns, and a thrown water bottle douses the block and puts the entity out | **done** |
| I | **Mobs (off-track)** | The first entities the server *simulates*: six types (`zombie`, `spider`, `pig`, `cow`, `sheep`, `chicken`), A* pathing over walkable cells, gravity/collision/jump, a hostile `MeleeAttackGoal` and a passive stroll, mob→player attacks through the damage pipeline and player→mob attacks back, death with loot and experience orbs, `/summon` and `/mobs` | **done** |
| J | **Serverbound packet audit** (off-track) | Every handler that names a *place* measured against where the player says it is: block interaction range on placement and digging (`isWithinBlockInteractionRange(pos, 1.0)`, 5.5 blocks), the `use_item_on` cursor check, `set_creative_mode_slot`'s `hasInfiniteMaterials` gate, and `AbstractContainerMenu.stillValid` closing a menu the player has walked away from | **done** |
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
  skipped on read and dropped on write (enchantments, custom names and potion
  contents arrived with their milestones — the last of the three with the fourth
  milestone G follow-up below; custom names are still dropped).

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
  pipeline: nothing granted them when this milestone landed (the Resistance
  effect and the `MAX_ABSORPTION` clamp arrived with milestone G, and the item
  that hands them out — a golden apple's `on_consume_effects` — with the
  follow-up below).
- **Nothing but a player can attack you in this milestone.** A mob is the first
  attacker the pipeline can name, and it lands here as milestone I below — until
  then `DamageSource.causing_entity_id` was always our own id, from `/damage`'s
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

## Milestone I — mobs: hostile and passive, with pathing (done)

Until this milestone nothing in the world could *act*. The damage pipeline
milestone F built had one attacker in it — the player pointed at itself with
`/damage` — and the world tick only ever advanced containers. Mobs are the first
entities this server simulates: they are spawned, they walk, they hit, they are
hit, and they die leaving loot and experience behind.

### What landed

- **`src/world/pathfinding.{h,cpp}`** — A* over the cells a mob can stand in,
  with `LivingEntity`'s step-up/step-down rules (a 1-block rise is a step, a
  1-block drop is a step down, 2 blocks of either is a wall), the corner-cut
  rules (`PathFinder`'s "no squeezing through a diagonal gap"), a cost that
  prefers walking straight, and a bounded search so a target across a ravine
  fails fast instead of scanning the chunk. It takes a `std::function<bool(int,
  int, int)>` for solidity, so the algorithm is testable against a picture of a
  world without any world being there.
- **`src/world/mob_table.h`** — six types with their dimensions, health,
  movement speed, attack damage, follow range, armour and XP reward, each row
  citing the decompiled `createAttributes()` / `EntityType.Builder.sized` call
  it was transcribed from: `zombie`, `spider`, `pig`, `cow`, `sheep`, `chicken`.
  This table is **hand-written**, unlike the item/block/recipe tables, because
  those numbers are compiled into the game rather than shipped in a data report.
- **`src/world/mob.{h,cpp}`** — the simulation. Gravity 0.08, the 0.91 air drag
  and the 0.6 block friction under it, jump strength 0.42 against step height
  0.6, terminal velocity 3.0, the axis-separated collision response with a
  sub-stepped fall so a fast drop cannot tunnel a one-block floor, and
  `checkFallDamage` measured from the y the fall started at (so a four-block drop
  always costs exactly one point). The AI is a *target selector* over
  `HurtByTargetGoal` and `NearestAttackableTargetGoal` plus `MeleeAttackGoal`
  (walk to the target, hit when inside `getAttackReachSqr` **and** in line of
  sight, a 20-tick cooldown between hits) for the hostile types, and
  `WaterAvoidingRandomStrollGoal` (walk to a random nearby spot, rest, repeat)
  for the passive ones — the selector's memory and its sight rules are the
  milestone I follow-up below. `hurt_mob` runs `LivingEntity.hurtServer`'s
  invulnerability window and `Mob.actuallyHurt`'s armour step.
- **`tools/gen_mob_loot.py` → `src/world/mob_loot_table.h`** — the entity loot
  tables read out of `data/vanilla/26.2/vanilla/loot_table/entities/*.json`
  (count ranges, chances, the "killed by player" gate), resolved by
  `resolve_mob_drops()` in `src/world/loot.cpp`.
- **The items grew weapons.** `tools/gen_item_table.py` now carries the
  `minecraft:attribute_modifiers` component's `attack_damage` / `attack_speed`, so
  `ItemStack::attack_damage()` is the *held* weapon's (a diamond sword is 7.0 =
  the 1.0 player base plus its 6.0 modifier) and `attack_speed()` feeds
  `Player.getCurrentItemAttackStrengthDelay` — which is what makes the swing take
  12.5 ticks and a full-charge hit really land 6.888 against a zombie's ARMOUR 2.
- **The session wiring** — a mob registry ticked from `tick_world` beside the
  furnaces and the orbs, `spawn_entity` + `set_entity_data` (health) on `/summon`
  and to a joining player, `sync_entity_position` while they move, the
  serverbound attack handler for a player hitting a mob, and the *queued*
  mob→player damage (a mob hit is raised by the tick thread but applied on the
  victim's own packet clock, because a `PlayState` belongs to one thread).
  `/summon <mob> [count]` and `/mobs` / `/mobs kill` drive it from chat, and a
  kill resolves on the tick: the death `entity_event`, `remove_entities`, the
  loot item entities and the experience orbs, which are the same orbs the
  furnace pays out with — so the bar only moves when they are collected.

### Bugs found while verifying

- **`/mobs kill` emptied the registry and told nobody.** The command collected
  the ids, cleared `g_mobs`, printed "Removed N entities" — and threw the ids
  away (`(void)removed;`). The mobs vanished from the server's simulation but
  stayed standing in every client's world until it reconnected. It now
  broadcasts one `remove_entities` for the whole population, which is what the
  wire test asserts.
- **The mob hit does not land until the victim's own clock runs.** Milestone F
  puts every survival tick on the packet clock, and the queued mob damage rides
  it — so a client that only *listens* never takes the hit. This is the same
  boundary milestone F documented, and the test now drives it the way a real
  client does (a flying packet per 5 ticks).
- **A mob kill sent a death message key that does not exist.** The first version
  of `death_message_for` read `DamageSource.getLocalizedDeathMessage` as "a
  causing entity means `.player`, no causing entity means `.mob`" and keyed off
  `causing_entity_id >= 0`. Vanilla is the other way round: when there *is* a
  cause the key is the **bare** `death.attack.<msgId>` with the attacker as the
  second argument, and the `.player` suffix belongs to the *no cause* branch,
  where the victim's kill credit is named instead. The old rule therefore
  asked the client for `death.attack.mob.player`, which no lang file contains,
  so a player killed by a zombie was shown the raw key rather than "Steve was
  slain by Zombie". The rule is now written out with the decompiled branch
  beside it, `LivingEntity.getKillCredit`'s 100-tick window is modelled on the
  session's survival clock (`last_attacker` / `ticks_since_last_attacker`), and
  the unit test pins both branches — including that
  `death.attack.player.player` is not something vanilla ever asks for.

### Verification

- **`tests/pathfinding_test.cpp`** (new, `ctest` name `pathfinding`): the straight
  line, the step-up and the step-down, the wall it must route around, the
  diagonal it must not cut, the unreachable goal, the already-there case and the
  search bound.
- **`tests/mob_test.cpp`** (new, `ctest` name `mob`): `mob_speed_per_tick` from
  the vanilla attribute, the gravity/drag/landing arithmetic (a four-block drop
  costs exactly 1.0), the step-up against a real one-block ledge, the collision
  response, `hurt_mob`'s invulnerability window and armour step, knockback, the
  fall-damage spend, the hostile target scan (creative and dead players are not
  targetable), the melee reach and cooldown, the passive stroll, and the merge of
  `resolve_mob_drops` against pinned rolls.
- **`tests/mobs_test.py`** (new, `ctest` name `mobs`) drives the whole thing over
  the real wire protocol against a void world, with the 9x9 stone floor built by
  the test itself out of 81 real `use_item_on` packets: `/summon zombie` answers
  with Add Entity (type 151) and the mob's health data; the player crosses to the
  far corner and the zombie *walks 5.65 blocks* to follow it; it hits the player
  for exactly **3.0** through `minecraft:mob_attack` (damage type 28, the mob as
  the causing entity, with the hurt animation and a real set_health); a
  full-charge diamond sword takes exactly **6.888** off the mob's health and the
  third hit kills it; the kill sends the death entity event, `remove_entities`,
  the loot and the experience orbs, which are collected (0x7c) for a bar total of
  exactly **5**; `/mobs` reports the population and `/mobs kill` broadcasts the
  despawn; a pig never raises `mob_attack` and always drops porkchop; and a
  second zombie is left to finish the player off, which it does — the death
  sequence reports 0 health, plays the death entity event, and the
  `player_combat_kill` component reads `death.attack.mob` with
  `[MobBot, Zombie]`, the assertion that caught the message-key bug above.
- The full `ctest` suite is green (see the run recorded with the commit), and the
  build is warning-clean. The follow-up below adds six more `mob` cases for the
  target goals and a new walled-off phase to `mobs`.

### Honest limitations

- **No fluids, so no swimming, floating, drowning or burning.** A mob that walks
  into water keeps falling; lava is not impassable, it is simply not modelled.
- **No collision *shapes*.** A block is solid or it is not ("not air and not a
  fluid"), so slabs, stairs, fences, doors and trapdoors are all full cubes: a
  mob cannot walk through a doorway, and cannot be trapped by a trapdoor either.
- **No spawn cycles, despawns, breeding, babies, status effects, sunlight
  burning, equipment or mob-specific goals** (door breaking, climbing, ranged
  attacks, explosions, riding). Mobs exist because `/summon` made them; nothing
  spawns them on its own and nothing removes them but a kill, `/mobs kill` or the
  server stopping.
- **No client-side prediction for mobs.** The server owns and sends the position
  and velocity every tick (`sync_entity_position`) instead of vanilla's small
  `entity_move` deltas with client interpolation.
- **A mob's speed is the vanilla `MOVEMENT_SPEED` *attribute* converted into
  blocks per tick** by the measured `m/s = attribute^2 * 43.1718` (the linear
  `* 43.1` only holds for the player and horses — Minecraft Wiki, Talk:Attribute),
  divided by 20. A zombie's 0.23 therefore walks 0.114 blocks a tick, 2.28 a
  second. It is a conversion of the attribute, not a per-mob fudge, but a mob
  whose real movement comes from something else (`WaterAvoidingRandomStrollGoal`'s
  speed modifier, a rider, a potion) is not modelled.
- **The aggro memory is small.** *Updated by the milestone I follow-up below*:
  the memory is now the vanilla one (`TargetGoal.unseenMemoryTicks`, and
  `HurtByTargetGoal`'s 300), and what remains unmodelled — vanilla's goal
  selector priorities beyond the two goals, `.alertOthers()`, `mustReach` — is
  listed with the rest of the follow-up's limits.
- **The mobs are not persisted.** A restart is an empty world; only the blocks a
  mob stood on survive.

## Milestone I follow-up — target persistence and line of sight (done)

Milestone I's AI asked one question — *where is the nearest player?* — re-asked
it every ten ticks, and wrote the answer straight into the mob's target. So a
player who stepped outside `FOLLOW_RANGE` was forgotten on the spot, a nearer
player stole a chase already under way, and a mob needed no line of sight at all
to hunt through walls and hills. Vanilla runs a target *selector* over two goals
and gives whichever one wins a memory, and `MeleeAttackGoal` gates its re-planning
and its swing on what the mob can see. That is what this milestone installs.

### What landed

- **`HurtByTargetGoal` (target selector priority 1).** `LivingEntity.hurtServer`
  already recorded who last hurt the mob — for the death message — and `hurt_mob`
  now records it as `provoked_entity_id` / `provoked_name` / `provoked_fresh` as
  well, which is `Mob.setLastHurtByMob` and is what the goal's `canUse` watches.
  Its conditions are `HURT_BY_TARGETING` (forCombat, `.ignoreLineOfSight()`,
  `.ignoreInvisibilityTesting()`), so a hit is enough: the target is taken even
  from behind a wall, and `HurtByTargetGoal.start`'s `unseenMemoryTicks = 300`
  keeps it for fifteen seconds of not seeing them.
- **`NearestAttackableTargetGoal` (priority 2), now with `mustSee`.**
  Acquisition runs `TargetingConditions.forCombat()`, which for a must-see goal is
  the line of sight test — a zombie behind a wall is not a target
  (`Zombie.java:130`), and the spider's `SpiderTargetGoal` is the same
  (`Spider.java:207`). Their melee goals differ, though: the zombie's
  `ZombieAttackGoal` is `MeleeAttackGoal(this, 1.0, false)` and the spider's
  `SpiderAttackGoal` is `(this, 1.0, true)` (`Spider.java:187`), which is exactly
  the `kMobFollowsUnseen` flag the table now carries.
- **`TargetGoal.canContinueToUse`.** A target already held is kept while it is
  inside `FOLLOW_RANGE` and for `unseenMemoryTicks` (60) of not being seen — and
  the scan is only reached when *no* goal is running, because vanilla's
  `GoalSelector` consults `canUse` only when the TARGET flag is free, so a nearer
  player cannot steal a chase under way. `Mob.asValidTarget` is honoured too: a
  target that turns creative or spectator, or dies, stops being a target.
- **`MeleeAttackGoal`'s two sight gates.** `tick` re-plans the path only while
  `followingTargetEvenIfNotSeen || hasLineOfSight` — so a blind mob walks the path
  it already had, toward where it last saw the player, and a fresh path only
  happens once that one runs out (through the goal's twenty-tick `lastCanUseCheck`
  restart). And `canPerformAttack` wants `hasLineOfSight` as well as
  `isWithinMeleeAttackRange`, so a mob on the wrong side of a wall swings at
  nothing.
- **`mob_eye_y` / `player_eye_y` / `mob_has_line_of_sight`.** `Entity.getEyeY`
  (the dimensions' eye height is `height * 0.85` for every `sized()` mob) and
  `LivingEntity.hasLineOfSight(target)`: the segment from this entity's eye to the
  other's eye, refused past 128 blocks, blocked by anything the mob cannot walk
  through, and ignored — as vanilla ignores it — by fluids.

### Bugs found while verifying

- **A visible target fell through the retention test into the scan.** The first
  version of `update_target` returned early only for the *unseen* branch, so a
  target the mob could see fell out of `TargetGoal.canContinueToUse` and into
  `NearestAttackableTargetGoal.findTarget` on the next ten-tick scan — which meant
  the one thing the memory was there to prevent, a nearer player stealing the
  chase, still happened. `test_target_is_not_swapped` caught it on its first run:
  the mob was chasing a player six blocks away and switched to one that spawned
  two blocks away. The seen branch now `return`s with the target it has.
- **`kMobFollowsUnseen` was missing from the table, and the table's flags were not
  set on any row.** The interrupted state on disk declared the accessor, the row
  comments and the scan, but the constant was not defined anywhere — so the tree
  did not compile. Every row now carries the flags its decompiled goals imply.

### Verification

- **`tests/mob_test.cpp`** gained six cases, none of which the old scan (or its
  API) satisfies: `test_line_of_sight` (the eye arithmetic, a block at eye level, the
  128-block refusal), `test_target_needs_sight` (a player behind a wall is never
  acquired), `test_target_memory_after_line_of_sight_breaks` (a wall goes up
  mid-chase: the target is held for exactly `kMobUnseenMemoryTicks`, the mob keeps
  closing on where it last saw the player the whole time, and the tick after the
  memory runs out it forgets and goes back to wandering),
  `test_hurt_provokes_the_chase` (a hit through a wall takes the target with no
  line of sight, 300 unseen ticks of memory, still held twenty ticks past the
  scan's 60), `test_target_is_not_swapped` (the nearer player does not win, and
  does once the held one is gone), and `test_blind_mob_cannot_hit` (a spider in
  reach of a player with a block at eye level between them never lands a blow, and
  lands one the instant the block is gone).
- **`tests/mobs_test.py`** grew a walled-off phase over the real wire. The player
  crosses the floor and the test then places a two-high stone wall across it out of
  18 real `use_item_on` packets, mid-chase: the zombie *keeps walking* — the
  assertion is the distance its own `entity_position_sync` packets record after
  the wall went up, 2.29 blocks in the run recorded here — and stops against the
  wall. The player then stands directly in front of it on the far side, and the
  test computes `getAttackReachSqr` in the server's own terms (1.07 against the
  zombie's 2.04) to prove the zombie is *in reach* before asserting that not one
  `damage_event` lands. That is the difference between the two gates: the chase
  survives losing sight, the swing does not.
- Build warning-clean; the full `ctest` suite is green.

### Honest limitations

- **One target slot, not a goal selector.** `HurtByTargetGoal` beating the
  nearest-target scan is modelled (the provoked branch runs first), and so is
  "the running goal keeps its target", but the rest of vanilla's target selector
  is not: `.alertOthers()` (a zombified piglin's pack alert), the villager / iron
  golem / turtle / baby-turtle entries a zombie's selector also carries, and
  `TargetGoal.mustReach`'s `canReach` path cache.
- **The unseen counter is one per tick, not one per checked tick.** Vanilla halves
  it (`reducedTickDelay`) because the selector only runs every other tick, so
  `kMobUnseenMemoryTicks = 60` and `kMobProvokedMemoryTicks = 300` are stated as
  real ticks: sixty unseen ticks are remembered and the sixty-first forgets.
- **No light levels, so no spider sunlight rules.** `SpiderTargetGoal.canUse`'s
  `getLightLevelDependentMagicValue() >= 0.5f` gate and `SpiderAttackGoal`'s
  one-in-a-hundred random forget in the light (both `Spider.java`) are not
  modelled. Neither is invisibility, `PlayerTeam` friendly-fire, or
  `Player.isSpectator` beyond the one `can_be_targeted` flag.
- **Line of sight is a sampled segment** (half-block steps) rather than vanilla's
  exact voxel clip, so a block the segment only clips at a corner can be missed.
  With no collision *shapes* (milestone I's limit) a slab or a fence is an
  ordinary solid block to it.
- **`MeleeAttackGoal`'s restart is modelled as a path trigger, not a timer.** A
  blind mob re-plans when the path it is walking runs out and the twenty-tick
  gate has expired, which is what `canContinueToUse == !navigation.isDone()` plus
  `canUse`'s `lastCanUseCheck` come to in practice; the `ticksUntilNextPathRecalculation`
  bonus for a far target (`+10` past 1024 blocks squared, `+5` past 256) and the
  5% random re-path are not modelled.
- **`isWithinMeleeAttackRange` is still milestone I's older formula**
  (`(2 * bbWidth)^2 + target width`) rather than 26.2's `ATTACK_RANGE` component
  and `getAttackBoundingBox` intersection, so a reach here is not that reach; the
  `hasLineOfSight` gate added on top of it is the new part.

## Milestone I follow-up — the player's sword respects line of sight (done)

Mobs learned to look before they swing (the previous section); players did not.
`handle_attack` checked the reach and the entity kind and then applied the damage,
so a player standing on one side of a wall could farm a zombie on the other side
of it. The same segment test now runs for the sword.

### What landed

- **`eye_line_of_sight(is_solid, from_x, from_y, from_z, to_x, to_y, to_z)`** in
  `world/mob.{h,cpp}` — the geometry of `Entity.hasLineOfSight` on its own,
  factored out of `mob_has_line_of_sight`, which is now a two-line call to it with
  the mob's own eye at the near end. It is deliberately direction-free, because
  both sides of a fight want it: a mob decides what it may hit by its own eyes,
  and so does a player (the session passes the player's eye and `mob_eye_y`).
- **The gate in `handle_attack`** runs after the reach check and before any damage
  arithmetic, with the same `entity_block_is_solid` predicate the mob tick and the
  orb tick use. A rejected swing writes nothing: no `damage_event`, no hurt
  animation, no health update, and it does not reset the attack ticker — exactly
  what the reach gate already did. With no world (a test harness's void server)
  there is nothing to hide behind, so the gate is skipped rather than guessed at.

### Vanilla does not do this — and that is the honest framing

`ServerGamePacketListenerImpl.handleAttack` checks `isWithinAttackRange(mainHandItem,
targetBounds, 3.0)`, the entity kind, the world border and the item's cooldown, and
then calls `Player.attack`; `Player.attack`'s `cannotAttack` is only
`!entity.isAttackable() || entity.skipAttackInteraction(this)`. **There is no line
of sight test anywhere in vanilla's server-side melee path.** What stops a player
swinging through a wall in vanilla is the *client*: it only sends the attack packet
when its crosshair raycast reaches the entity, and that raycast stops at the first
block it meets.

So this milestone is a deliberate deviation, and the right one here: this server's
clients are bots and tests, so "the client promised it could see it" is not a
premise it can rest on. The rule is applied where the damage is, which is:

- **stricter than vanilla's server** — a hacked client can hit through a wall in
  vanilla and cannot here;
- **equal to what vanilla's client enforces** for an honest player, with one
  difference in *where* it looks: the client tests the crosshair ray against the
  target's bounding box from the eye, this tests the eye-to-eye segment. A swing
  aimed at the far edge of a mob's box round a corner can therefore be accepted by
  a vanilla server and refused by this one.

### Verification

- **`tests/mob_test.cpp`**: `test_line_of_sight` now also asserts the raw segment
  from the *player's* end — clear across open air, blocked by the same eye-level
  block that blocks a mob's — that it agrees with `mob_has_line_of_sight`, and that
  a missing predicate (no world) reads as clear.
- **`tests/mobs_test.py`**: the walled-off phase now swings back. With the wall
  between them the player charges a full swing (14 ticking packets against the
  diamond sword's 12.5-tick delay) at a zombie 1.5 blocks away — well inside the
  6.0-block attack reach — and the test asserts **no `damage_event`** and that the
  mob's synched health is still 20.0. The very next step of the same test kills
  that same mob with that same sword and asserts the first hit takes exactly
  6.888, which is what makes the refusal a statement about the wall rather than
  about the attack.
- The pig phase had to grow: its pig wanders, and a pig that strolls behind the
  wall the previous phase built cannot be hit from the middle of the floor any
  more. The player now walks to the pig's last synced position in the same packet
  batch as the swing — which is what a real player does, and it makes the phase
  independent of where the pig wandered.
- Build warning-clean; the full `ctest` suite is green.

### Honest limitations

- **The sight test is a segment, not the client's box ray.** An eye-to-eye sample
  can disagree with the crosshair ray at a box edge or a corner (see above), and it
  samples in half-block steps rather than clipping exactly.
- **Blocks are the only occluders**, and they are "not air and not a fluid" — so a
  fence, a slab or a trapdoor blocks a sword as if it were a stone wall (milestone
  I's collision-shape limit), and water does not.
- **Nothing else about a swing changed**: no sweep attack, no
  `PIERCING_WEAPON` refusal, no `skipAttackInteraction` (a dead mob, an armour
  stand, a spectator), no projectile deflection and no enchantment scaling. The
  gate is only on the attack *packet*: `/damage` is an operator command and still
  applies its damage wherever it is aimed.

## Serverbound packet audit — interaction ranges (done)

The sword's missing wall check raised the general question, so the audit asked it
of every serverbound handler in the play table: **what does this packet name, and
is that place anywhere near where the player says it is?** The method was to read
vanilla's own handler for each one — `build/_decomp/net/minecraft/server/network/ServerGamePacketListenerImpl.java`,
`ServerPlayerGameMode.java`, `AbstractContainerMenu.java` — and compare the two
position-by-position instead of guessing from the packet's shape.

### What was missing

| packet | vanilla checks | before | now |
|---|---|---|---|
| `block_place` (0x42) | `isWithinBlockInteractionRange(pos, 1.0)` (line 1316) **and** the cursor | neither | both, in vanilla's order |
| `block_dig` (0x29) | `isWithinBlockInteractionRange(pos, 1.0)` (`handleBlockBreakAction` line 155) | nothing | both, for the three dig actions |
| `container_click` (0x0e) / any open menu | `containerMenu.stillValid(player)` on every player tick (line 119), i.e. `isWithinBlockInteractionRange(pos, 4.0)` — 8.5 blocks | window id + state id only, which say nothing about *where* the player is | re-checked every survival tick and closed with the cursor returned |
| `set_creative_slot` (0x38) | the whole body sits inside `player.hasInfiniteMaterials()` (`abilities.instabuild`, `Player.java:1197`) | no game-mode gate at all | refused unless the player is creative |

**The block paths were the real hole.** A placement 40 blocks away — or from the
void, with no world under the client at all — was accepted and written, and the
dig path had no range test either, so a bot could mine a chunk it had never walked
to. `handleUseItemOn`'s *second* check was missing as well: the hit location the
packet carries has to sit on the block it claims (`|location - atCenterOf(pos)| <
1.0000001` per axis, line 1321), which is what stops a client naming the block it
*wishes* it had clicked while sending the coordinates of the one it actually
clicked. Both refusals still ack the sequence, because vanilla calls
`ackBlockChangesUpTo` *before* either check — a client's pending prediction is
answered rather than left to hang.

**The creative slot write was the sharpest one.** `handle_set_creative_slot`
checked the slot range and the stack's own max size, but never *whose* client was
speaking, so a survival client could conjure any item into any slot of its own
inventory with one packet. Vanilla puts the entire handler body inside
`hasInfiniteMaterials()`, and that is now the gate here.

**And a menu was a place without a place.** `handle_window_click` validated the
window id and the state id and nothing else, so a client that opened a chest and
then walked a hundred blocks away could keep clicking it — with the block gone, in
the end, because nothing re-checked that either. `AbstractContainerMenu.stillValid`
is now modelled on the survival clock: the block must still be the one the menu
opened, and the player within `isWithinBlockInteractionRange(pos, 4.0)` (8.5
blocks, the menus' much looser buffer) of it, or the screen closes and the cursor
comes home.

### The shared geometry

`world/interaction.h` holds it: `block_within_interaction_range` is
`Player.isWithinBlockInteractionRange` — the distance from the **eye** to the
*nearest point of the block's unit cube* (`AABB(pos).distanceToSqr(eye) <
(range + buffer)^2`, `Player.java:1895`), never to its centre, so a block underfoot
is 1.6 blocks away while its centre is 2.1. `cursor_within_block` is the
`use_item_on` cursor rule. The constants carry their citations:
`BLOCK_INTERACTION_RANGE` 4.5 and `ENTITY_INTERACTION_RANGE` 3.0
(`Attributes.java:23,28`), the 1.0 lag buffer both block paths pass, the 3.0 the
entity paths pass, and the menus' 4.0.

### What the audit found already correct

- **`attack` (0x01)** had its entity reach (`ENTITY_INTERACTION_RANGE` +
  `handleAttack`'s 3.0 buffer = 6.0) and, since the previous section, line of
  sight. Nothing to add.
- **Everything else** in the play table either carries no place (`chat_message`,
  `keep_alive`, `position*`, `arm_animation`, `player_input`, `client_command`,
  `player_command`, the recipe-book packets) or is a command, which is an
  operator's authority rather than a client's claim.
- **There is no serverbound `interact` packet at all** — right-clicking an entity
  is simply not implemented yet, so the `handleInteract` range rule has nothing to
  apply to. When it lands, `world/interaction.h` already carries the constants for
  it.

### Verification

- **`tests/interaction_test.cpp`** (new, `ctest -R interaction`): the geometry
  alone, in vanilla's terms — a block beside the player at 0 blocks, a block on
  the far side of the 5.5 limit refused, the eye-to-*box* distance rather than the
  eye-to-centre one (the whole point), the 8.5-block menu buffer, and the cursor
  rule's slack: every point of the block's own box passes, a hit location a block
  and a half away does not.
- **`tests/block_interact_test.py`**: a placement 40 blocks away is refused with
  no block update and an ack carrying the refused sequence; a placement whose
  cursor is 40 blocks off the block is refused the same way; a dig 40 blocks away
  is refused. All three stand right next to the placement that *does* land, so the
  refusals are statements about the distance and not about a broken packet.
- **`tests/container_gui_test.py`**: the bot walks 40 blocks from its chest, the
  menu closes by itself, and a click on the window it has dropped is answered with
  nothing at all.
- **`tests/mobs_test.py`**: a survival client's `set_creative_slot` is refused,
  with a creative client's identical write as the positive control.
- **Nine wire tests had to place their bots where they interact.** The gates are
  measured from where the client says it is, so a harness that stood at spawn and
  placed blocks or opened containers tens of blocks away — which is what every
  fixture did, and what made the missing check invisible — now sends
  `move_player_pos` (0x1e) first, the way a real client always has: the container
  fixtures stand on the block they are about to click, `block_interact` stands
  beside the blocks it places, and the furnace fixture lays its floor row by row,
  walking to each row because one spot cannot reach a 9x9 platform inside 5.5
  blocks. That churn is the clearest evidence the audit found something real.

### Honest limitations

- **There is no movement validation**, so the range is measured against a position
  the client is still free to lie about. A hacked client can teleport next to a
  chest and then legitimately reach it; what the gates close is the *remote*
  packet, not teleportation. Server-side movement checks (speed, `moved wrongly`)
  are their own milestone.
- **The menu re-check rides the survival clock**, which is advanced by recognized
  serverbound packets (`tick_survival_on_packet`) rather than by a free-running
  tick: a player who walks away and then sends nothing keeps the screen open until
  their next packet. The world tick that advances furnaces does not run it, because
  it has no session to close a screen on.
- **The cursor check keeps vanilla's own slack**: the tolerance is a full
  half-block wider than the block's box on each side (float packing), so a client
  may lie by up to a block about *where* on the block it hit. Vanilla's range is
  measured from the block, not from the cursor, so no range test can do better —
  and this one is deliberately not tightened past vanilla.
- **`isWithinAttackRange`'s item component is not modelled**: a weapon with an
  `ATTACK_RANGE` modifier would change the swing range in vanilla
  (`AttackRange.defaultFor`), and here it is always `ENTITY_INTERACTION_RANGE` +
  3.0. No current item carries one (the item generator emits damage and speed only,
  and spears are not in the table).

## Milestone G — status effects + enchantment basics (done)

The phase outcome names "status effects; enchantment basics", and milestone F
left two hooks waiting for them: `apply_damage` passed a hardcoded `0.0f` to the
enchantment-protection step, and `SurvivalState` had nowhere to keep an effect.
This milestone fills both, with the two registries generated from vanilla data
rather than typed out.

### What landed

**The two registries, generated from vanilla's own data.**

- `tools/gen_effect_table.py` writes `src/world/effect_table.h` — the 40
  `minecraft:mob_effect` entries. `minecraft:mob_effect` is a *built-in*
  registry, so the wire id in an `update_mob_effect` packet is the
  `protocol_id` from the data generator's `reports/registries.json` (the script
  asserts the ids are dense `0..N-1` so the table index *is* the id). Its
  colour, category, `is_instantaneous` and attribute modifiers are constructor
  arguments in vanilla, not data, so they are extracted from the decompiled
  `MobEffects.java` — the one table in this project whose numbers come from Java
  rather than JSON, and the header says so.
- `tools/gen_enchantment_table.py` writes `src/world/enchantment_table.h` — the
  43 `minecraft:enchantment` entries. This one is a *datapack* registry: the id
  is the index in the order the client was told during configuration, so the
  script uses the captured `clientconfig/registries/enchantment.txt` order
  rather than any built-in registration order. Each entry carries its
  `max_level`, its slot mask, its resolved `supported_items` (the tag flattened
  to ascending item ids) and its `exclusive_set`.

**`world/effect.{h,cpp}`** — the registry lookups, `MobEffectInstance`,
`ActiveEffects`, the tick, and the attribute side:

- `MobEffectInstance::update` is `MobEffectInstance.update` line for line,
  **including the hidden-effect chain**: a shorter strong instance is remembered
  underneath a longer weak one, so `/effect give @s speed 5 3` on top of an
  infinite Speed I leaves 100 ticks of Speed IV *hiding* an infinite Speed I, and
  what is left when the strong one runs out is the old effect. Vanilla's field is
  a self-referential `@Nullable MobEffectInstance`; here it is a `vector` that
  never holds more than one element, which keeps the type copyable and the chain
  exactly as deep as vanilla's.
- `ActiveEffects` is `LivingEntity.activeEffects`: `add` (with the immediate
  `onEffectStarted` side effect), `remove`, `remove_all`, and `tick`. It is kept
  **ordered by effect id** — vanilla's is a map keyed by holder and has no order
  of its own — so a join sync, a packet sequence and a test all read the same
  list every time.
- The per-tick behaviour covers seven classes — eight tick *kinds*, counting the
  plain base: Regeneration (`50 >> amplifier`), Poison (`25 >> amplifier`, and
  never below 1 health), Wither (`40 >> amplifier`, no health gate), Hunger,
  Saturation, Instant Health/Damage (`4 << amp` / `6 << amp`, two effects), and
  Absorption (whose tick is a *liveness* check that removes the effect once its
  hearts are gone). The other 32 of the 40 effects are `kEffectPlain` —
  `MobEffect.applyEffectTick` returning `true` and doing nothing, which is what
  an effect with no server-visible behaviour ticks on — and the six
  spawn-flavoured subclasses (Oozing, Weaving, Infested, Bad Omen, ...) are
  deliberately in that set, because they need spawning this server cannot do.
- Damage an effect deals does **not** subtract from health directly: it leaves
  as an `EffectEvent` and the session routes it through `damage_player`, so a
  Wither effect is armour-absorbed, protection-reduced, absorption-eaten and a
  real killer, exactly like any other source. Healing is a direct number because
  `LivingEntity.heal` is not part of that pipeline.
- Attribute modifiers are folded in through `AttributeInstance.calculateValue`
  (sum `ADD_VALUE`, add the base scaled by `ADD_MULTIPLIED_BASE`, multiply by
  `1 + each ADD_MULTIPLIED_TOTAL`), which is what makes Speed's `+20%` a level,
  Strength's melee damage, Health Boost's cap and Absorption's `MAX_ABSORPTION`
  real numbers rather than decoration. The modifier ids are vanilla's
  `minecraft:effect.<name>` form so the client *replaces* rather than stacks them.

**`world/enchantment.{h,cpp}`** — the registry lookups, applicability
(`canEnchant`, `matchingSlot`, `isEnchantmentCompatible`) and the one effect
component the damage pipeline needs:

- `getDamageProtection` is `EnchantmentHelper.getDamageProtection` ->
  `runIterationOnEquipment` -> per-slot `runIterationOnItem`: an enchantment only
  contributes in a slot its `matchingSlot` accepts, and a
  `minecraft:damage_protection` entry is a `minecraft:linear` value
  (`base + per_level_above_first * (level - 1)`) gated by a damage-source
  predicate. That single pair is what separates Protection (covers everything,
  excluding `bypasses_invulnerability`) from Blast Protection (must *also* be
  `minecraft:is_explosion`), so Blast Protection IV is `2 + 2*3 = 8` and not
  `2*4`.

**The item's enchantments are on the stack, and on the wire.**
`ItemStack.enchantments` holds the `minecraft:enchantments` component, read and
written, and included in `same_item`. This is not bookkeeping: the client draws
the glint and lists the enchantment from that component, so an `/enchant` that
only changed server state would be invisible to the player — which is why
`/enchant` re-sends the slot.

**The damage pipeline is complete.** `damage.h` now splits the old
`damage_after_magic_absorb` into `combat_rules_magic_absorb` (the
`damage * (1 - clamp(protection, 0, 20) / 25)` step) and a whole-pipeline
`damage_after_magic_absorb(type, damage, protection, resistance_multiplier)`
that is `LivingEntity.getDamageAfterMagicAbsorb` gate by gate, in vanilla's
order: nothing at all for a `BYPASSES_EFFECTS` type, then Resistance (skipped by
`BYPASSES_RESISTANCE`), then nothing more for `BYPASSES_ENCHANTMENTS`, then the
enchantment total. `survival_context` fills the per-hit inputs — the six
equipment slots that can carry an enchantment, the Resistance multiplier from
the active effects — because the total depends on the damage *type*.

**The packets.** `update_mob_effect` (`0x84`) and `remove_mob_effect` (`0x4e`),
both derived from their position in the ordered clientbound template. The flags
are `ClientboundUpdateMobEffectPacket`'s own bits, and `blend` is the one that is
*not* read off the instance: vanilla passes true from `onEffectAdded` and false
from `onEffectUpdated` and from the join sync, which is what makes a fresh effect
blend in but a refreshed one not.

**The commands.** `/effect clear [targets] [effect]` and
`/effect give <targets> <effect> [seconds|infinite] [amplifier] [hideParticles]`,
and `/enchant <targets> <enchantment> [level]`, both self-only (the effect set
and the inventory are the session's state, the same boundary `/kill` and `/xp`
have). The three refusals are vanilla's, in vanilla's order — a level above
`max_level`, an item the enchantment does not list, and an item already carrying
an *incompatible* enchantment — and the compatibility rule keeps vanilla's sharp
edge: an item that already has the enchantment counts as incompatible with
itself, so re-running `/enchant` at a higher level is refused.

**The session wiring.** `step_survival` ticks the effects right where
`LivingEntity.tick` does (after `baseTick`'s air block, before `FoodData.tick`),
`apply_effect_outcome` turns what a tick or an `add` produced into packets and
through the same sinks as every other source, and any change to the effect set
re-sends the player attributes, because a change to the set is a change to the
numbers (`onEffectUpdated`'s `doRefreshAttributes`). Death clears them: the
remove packets are sent *before* the state reset, at the point
`Player.restoreFrom(old, false)` drops them.

### Bugs found while verifying

- **The absorption ceiling was missing, and it was not cosmetic.**
  `actuallyHurt` spends absorption and then writes the remainder back through
  `setAbsorptionAmount`, which clamps to the `MAX_ABSORPTION` attribute — whose
  base is **0**, so without the Absorption effect's own modifier no absorption
  hearts can exist at all. The F milestone wrote back an unclamped remainder, so
  a stale absorption number could survive as health-that-isn't. It now clamps,
  and `tests/survival_test.cpp` pins both halves: a normal spend, and a spend
  whose result the ceiling pulls back to 0.
- **`MobEffectInstance.tickDownDuration` only modelled half of `mapDuration`.**
  Vanilla's every duration write goes through `mapDuration`, which refuses to
  decrement an infinite duration **and** refuses to move a duration already at
  0. Only the first was implemented. It is unreachable today — `tickServer`
  guards on `hasRemainingDuration()` before ticking down, and a hidden layer is
  only ever created with a *longer* duration than the layer above it — but the
  trap is a bad one: `-1` is the infinite sentinel, so a single decrement of a 0
  would have turned an expired instance into a permanent effect.
- **A test fixture was lying about the wire format.** The first
  `tests/enchant_test.cpp` wrote a `minecraft:enchantments` value with the
  enchantment id but *not* the level varint, so it passed for the wrong reason
  until the fixture was corrected against `ItemEnchantments.STREAM_CODEC`
  (`[varint count][varint enchantment][varint level]`).

### Verification

- **`tests/effect_test.cpp`** (new, `ctest -R effect`) — the module alone:
  the registry and its ids, `shouldApplyEffectTickThisTick` per class, `add`'s
  merge and the *changed* return, the hidden-effect chain (a strong-short over a
  weak-long, and the downgrade back), every modelled tick behaviour, the
  attribute modifiers through `calculateValue`, the water-breathing and
  Resistance gates, and the ordering guarantee.
- **`tests/enchant_test.cpp`** (new, `ctest -R enchant`) — the registry, the
  slot mask, `canEnchant`, the compatibility rule including the
  incompatible-with-itself case, a single piece's protection against several
  damage types (Protection vs Blast vs Feather Falling), the `BYPASSES_EFFECTS`
  / `BYPASSES_RESISTANCE` / `BYPASSES_ENCHANTMENTS` gates on the whole step, and
  the component's wire form.
- **`tests/effects_test.py`** (new, over a socket, `ctest -R effects`) — the
  whole feature from a client's seat: `/effect give` produces the
  `update_mob_effect` with the right id, amplifier, duration and blend flag; a
  *weaker* repeat is refused and a longer one refreshes without blend; the
  hideParticles flag; `/effect clear` of one and of all; Resistance II turning 10
  damage into 6; an enchanted chestplate arriving through `set_creative_slot`
  with the component on it; a worn diamond chestplate (8 armour, 2 toughness)
  plus Protection IV cutting 10 damage to 7.056 — `10 * (1 - 4/25)` through the
  armour, then `* (1 - 4/25)` again through the enchantment; the three
  `/enchant` refusals; an effect
  expiring to a `remove_mob_effect`; and `/kill` + respawn clearing the effect
  set before the new life starts.
- **40/40 tests pass** (21 unit, 19 wire), warning-clean build.
- **One caveat on how they were run.** The first `ctest -j4` over the wire
  tests reported four failures — `join-churn`, `block-interact`,
  `container-gui`, `double-chest` — and every one of them passed when re-run,
  alone and then as a group at the same `-j4`. They are four servers starting at
  once against fixed in-test waits, so the failures are contention, not
  assertions; `container-gui` alone takes 154 s, which is what the waits are
  sized for. This is worth catching before milestone H wires a CI gate to the
  suite, because a gate that flakes is worse than no gate.

### Honest limitations

- **Exactly one of the 31 enchantment effect components is applied.**
  `minecraft:damage_protection` is modelled; `minecraft:attributes`
  (Depth Strider's water movement), `minecraft:damage` (Sharpness), the
  `minecraft:post_attack` family (Fire Aspect, Knockback) and the rest are
  recorded in the table's `effects` bitmask but not executed, so they are
  *visible* as unimplemented rather than silently inert. Most are gated on
  predicates this server has no registry for — entity-type properties for Smite,
  the attacker's projectile for Power — which is why the boundary sits here.
  The generated header lists which enchantment carries which bits.
- **Mob effects are modelled on the player only.** Vanilla puts them on any
  `LivingEntity`; this server's mobs have their own damage model and no effect
  ticking, so a `/effect` on a mob is not a thing that exists.
- **`on_consume_effects` was not wired when this milestone landed**, so a golden
  apple granted nothing even though `add_player_effect` and `apply_damage`'s
  Absorption path were both ready to hand the effects out. It arrived as the
  milestone G follow-up below (all eleven items, all five kinds), which is where
  the remaining gaps in it — the one kind this server cannot perform at all, and
  the two collision tests it approximates — are written down.
- **`/effect` and `/enchant` target yourself only**, and there is no
  enchanting table: the table, its menu, the three-slot layout and the
  `enchantment_slot` costs are Phase 4. `/enchant` writes the enchantment
  directly, which is what vanilla's command does too.
- **At this milestone the command was the only source of an effect.** The
  consumables arrived with the follow-up below; what is still missing is the
  other half of vanilla's supply — an attacker that inflicts one (a cave
  spider's poison, a wither's decay). (The brewing stand arrived as the
  milestone G follow-up at the end of this file, so an in-world supply of
  potions exists as of then.)
- **The effect tick rides the survival clock**, so its fidelity is exactly F's:
  it is advanced by recognized serverbound packets, and a client that stops
  sending entirely stops ticking. The world tick does not run it, because it has
  no session's effects to advance.
- **A `%600` re-send also re-sends the attributes**, where vanilla's
  `onEffectUpdated(effect, false, ...)` does not. It is one redundant attribute
  packet per effect per 30 seconds, and strictly a superset of what the client
  needs.
- **`MobEffectInstance`'s `ambient` asymmetry is modelled but never exercised.**
  The `(!takeOver.ambient && this.ambient) || changed` branch — the one place
  vanilla's merge is *not* symmetric — cannot be reached from play, because
  `/effect` is the only thing that creates an instance and it passes
  `ambient = false`; and `tests/effect_test.cpp` does not construct one either,
  so the branch is currently dead in both directions.
- **`EquipmentSlot.BODY` and `SADDLE` are not in the protection lookup.** The
  six slots are the two hands and the four armour pieces; wolf armour and a
  horse's saddle are the two vanilla slots nothing here can equip.
- **The generated tables come from the decompiled Java for the values that are
  not data** (effect colour, category, instantaneous flag, and the attribute
  templates). That is the one place in this project where a number's source is
  `MobEffects.java` rather than a JSON report, so a version bump needs that
  source re-read — the script says so in its own header.

## Milestone G follow-up — `minecraft:consumable`'s `on_consume_effects` (done)

Milestone G closed with one reachable gap written down rather than fixed: eleven
items carry an `on_consume_effects` list and nothing read it, so a golden apple
granted nothing, a milk bucket cured nothing and a chorus fruit did not move
you. This closes it.

The hook is `Consumable.onConsume`, and its *order* is the part worth stating:
the item's own `ConsumableListener` components first (for food that is
`FoodProperties` -> `FoodData.add(nutrition, saturation)`), then
`on_consume_effects`, then `ItemStack.consume(1)`. A poisonous potato therefore
gains its nutrition before its poison, which is an order a player can feel.

### What landed

- **The table.** `tools/gen_consume_effect_table.py` writes
  `src/world/consume_effect_table.h` plus the flattened extraction
  `data/vanilla/26.2/consume_effects.tsv`, from the same vanilla reports
  `gen_item_table.py` reads the item and food columns from: **11 items, all 5
  kinds, 13 status entries, 1 removal.** The kind column is the
  `minecraft:consume_effect_type` *protocol id* (the registry's own registration
  order), checked against `registries.json` in `--reports` mode. The generator
  refuses to run on the two shapes 26.2 does not contain — a `hidden_effect` on a
  status entry and a `#tag` HolderSet — because dropping either silently would be
  wrong rather than merely incomplete. A `play_sound` row carries its sound id so
  the table shows *what* an ominous bottle asks for, and nothing reads it.
- **The runtime**: `src/world/consume.{h,cpp}` — the row lookup (the table is
  sorted by item id with an item's rows adjacent, which the unit test pins rather
  than trusts), `ApplyStatusEffectsConsumeEffect`'s probability gate, applying /
  removing / clearing through `ActiveEffects`, and `LivingEntity.randomTeleport`'s
  landing search as a query the caller owns.
- **The session**: `complete_item_use` runs the three steps in that order. The
  effects go to the same sinks every other effect does — `apply_effect_outcome`
  for the packets and the attribute refresh, so a golden apple's Absorption shows
  up as an icon *and* in the `MAX_ABSORPTION` attribute — and a chorus fruit's hop
  goes through `do_teleport`, so every viewer sees it, followed by `entity_event`
  46 (the particle burst `randomTeleport` broadcasts).
- `synchronize_player_position` is the same packet a `/tp` sends, teleport id and
  all: a chorus-fruit hop is an ordinary teleport, not a special case.

### Bugs found while verifying

1. **A consumable with no `minecraft:food` could not be consumed on a full
   stomach.** `Consumable.canConsume` consults `Player.canEat` only when the stack
   *has* a food component (`if (foodProperties != null && user instanceof
   Player)`); `handle_use_item` applied the gate to every consumable, so a milk
   bucket (nutrition 0) and an ominous bottle were refused at food 20 — which is
   exactly when a milk bucket is drunk. Fixed: the gate is the food one now, and
   the wire test drinks milk on a full bar to hold it. (Milestone F tested that a
   *beef* is refused while full, which is right; nothing tested the other half.)
2. **The probability comparison was float-against-double.**
   `ApplyStatusEffectsConsumeEffect.apply` refuses the whole list when
   `nextFloat() >= probability`, and both sides are floats: 0.3 is
   0.30000001192, so a *double* roll of 0.3 compares below it and fires where
   vanilla refuses. The roll is narrowed to a float now, and the unit test pins
   the boundary — 0.3 refuses, 0.2999 fires, and a refused roll changes nothing
   at all (not a short instance, not one entry of the list).

### Verification

- **Unit — `tests/consume_test.cpp` (`ctest -R consume`):** the table's shape
  (11 items, all five kinds present, ids that resolve in the item *and*
  mob_effect registries, an item's rows adjacent, spans inside their arrays), the
  golden apple's two entries exactly as the data has them (Regeneration II for
  100 ticks, Absorption I for 2400) in the order they apply, the probability
  boundary, the `onEffectStarted` Absorption event (`max(current, 4 * (1 +
  amplifier))`), merging a second apple (nothing changes: `update` only ever
  strengthens), the honey bottle's single removal, the milk bucket's clear-all,
  and the landing search's arithmetic — the descent that keeps the candidate's
  fraction, the refusal at `getMinY`, and all three gates including a block in
  the box's footprint that is *not* in the descent's own column.
- **Wire — `tests/consume_test.py` (`ctest -R consume-wire`):** eating driven the
  way a client drives it (`use_item` 0x43, the use ticked out over
  `consume_ticks` on the packet clock) with the results read off the packets. The
  food bar is drained first with a Hunger effect, because with a full bar and
  full health the eat moves nothing that `ServerPlayer.doTick`'s guard watches:
  food 9 -> 13 and saturation 0 -> 9.6 are then asserted *in the same drain* as
  the two `update_mob_effect` packets (0x84) with the data's own amplifiers,
  durations and visible+show_icon+blend flags. Then: 10 damage lands as 6, so the
  4 absorption points are real; Absorption removes itself on the tick after its
  hearts are spent while the 100-tick Regeneration reports itself at 100; a milk
  bucket takes two effects away, one `remove_mob_effect` each, with Speed's
  attribute modifier gone from the same drain; a honey bottle removes poison and
  leaves Hunger; a chorus fruit hops the player into a *copy* of the fixture
  chunk's terrain (the rest of the world is air, where the search rightly
  refuses) and broadcasts event 46; and an ominous bottle is consumed with
  nothing observable at all, which is the honest shape of the one kind that
  cannot be performed.
- The fixture region is copied, never symlinked: a world that could write into
  `tests/fixtures/ow3region` would edit a file `tests/encode_ow3_test.cpp`
  compares byte-for-byte.
- **42/42 ctest green**, build warning-clean (`-Wall -Wextra`).

### Honest limitations

- **`play_sound` is a no-op**, and not because of this list: the server has no
  sound registry and sends no sound packets at all — eating is silent too, which
  milestone F already recorded — so an ominous bottle is silent by construction.
  Its row carries the sound id so the gap is visible in the data.
- **`Level.hasChunkAt(pos)` has no counterpart.** This server's world answers
  every coordinate and generates nothing (a chunk with no region data is air), so
  there is no "unloaded" answer to refuse. The rest of `randomTeleport` is there:
  the descent to the first block that stops motion, `getMinY` as the floor of the
  search, the `noCollision` box test and the `containsAnyLiquid` test.
- **`blocksMotion` and `noCollision` are the same crude predicate** — "not air
  and not a fluid", the stand-in this project uses everywhere (`milestone F`,
  orbs, mobs). A flower or a torch is solid here, so a landing beside one is
  refused where vanilla would allow it, and the fluid half is a block-name test
  (water/lava) rather than `FluidState`.
- **The probability rolls come from a `thread_local std::mt19937`**, like the orb
  and mob rolls, not from the world's `RandomSource`: a seed cannot reproduce
  which chicken gave you Hunger.
- **`use_remainder` and `use_cooldown` are still not modelled** (unchanged from
  milestone F): a stew does not give its bowl back, and an ominous bottle does not
  start its cooldown. *Both arrived with the second milestone G follow-up below*
  — where it turns out the ominous bottle has no `use_cooldown` component at all
  in 26.2, so the item this sentence named was never the one with a cooldown.
- **The chorus fruit's hop is the only `on_consume_effects` behaviour with a
  movement side effect**, and it lands the player at the candidate's own height
  less the blocks it descended, not snapped to the surface — that is vanilla's
  own arithmetic (`y -= 1.0` per empty block), and the entity then falls the
  difference under its own gravity, which this server does not simulate for a
  client-driven player.

## Milestone G follow-up — `use_remainder` and `use_cooldown` (done)

The follow-up above closed with the rest of `minecraft:consumable` named but not
written: a stew did not give its bowl back, and an ominous bottle could not be
spammed. Both are the two components that run *around* a use rather than during
it — `ItemStack.finishUsingItem` applies `ItemStack
.applyAfterUseComponentSideEffects` once `Consumable.onConsume` has returned:

```java
ItemStack stackBeforeUse = this.copy();
ItemStack result = this.getItem().finishUsingItem(this, level, user);
return result.applyAfterUseComponentSideEffects(user, stackBeforeUse);
```

Two details of that shape decide the whole feature, and both are the kind that
look like they do not matter until they do: the components are read from the
stack as it was *before* the use (so a stack that shrank to nothing still knows
it had a remainder), and the remainder is decided by comparing the result's count
against the pre-use count — which is also what makes a creative player's stew
leave no bowl behind, without a separate creative check for the remainder.

### The data

- `tools/gen_item_table.py` grew two columns each way: `remainder_item` /
  `remainder_count` (minecraft:use_remainder, an ItemStackTemplate) and
  `cooldown_ticks` / `cooldown_group` (minecraft:use_cooldown, with a null group
  meaning "this item's own registry key", which is what
  `ItemCooldowns.getCooldownGroup` falls back to). The generator refuses the two
  shapes 26.2 does not contain — a template that carries `components`, and a
  cooldown group that is not an identifier — rather than dropping either.
- **What the columns say, in the whole 26.2 table:** exactly **7** items have a
  remainder (mushroom/rabbit/suspicious stew and beetroot soup -> a bowl; milk
  bucket -> a bucket; potion and honey bottle -> a glass bottle) and exactly
  **3** have a cooldown (**ender pearl 20 ticks, wind charge 10, chorus fruit
  20**). *No item carries an explicit cooldown group*, so every one of them
  falls back to its own name, which is also the string the packet carries.
- **The ominous bottle has no `use_cooldown` component in 26.2 at all.** Its one
  consumable component is a `play_sound` row, so nothing paces it but its 1.6 s
  drink. The request that produced this work named the ominous bottle as the
  cooldown case; the data says otherwise, and the test pins that rather than the
  expectation. Its `use_remainder` is absent too — it is one of the four
  consumables that leave nothing behind.
- The extraction round-trips: `--reports` then `--tsv` produces a byte-identical
  header, which is how the one generator bug below was caught.

### What landed

- **`src/world/use_components.{h,cpp}`** — the pure half: `convert_into_remainder`
  (all four branches of `UseRemainder.convertIntoRemainder`, including the
  creative early return) and `ItemCooldowns` (the group-keyed map, the player's
  own tick counter, `isOnCooldown`/`getCooldownPercent`, `addCooldown` replacing a
  running range, and a `tick()` that *returns* the groups it dropped so the
  caller can send each one its zero duration).
- **The packet.** `cooldown` (0x16): `[string group][varint duration]`, sent from
  `ServerItemCooldowns` — the full duration when a range starts and 0 when it
  ends. It is the 23rd entry of the ordered clientbound template, between
  `cookie_request` (0x15) and `custom_chat_completions` (0x17); the derivation is
  the same one `ids.h` already documents, and it was checked against **all 47
  clientbound ids already in that file** — every one of them lands exactly where
  `GameProtocols.CLIENTBOUND_TEMPLATE` registers it, which is what makes this
  method of deriving a new id trustworthy rather than a guess.
- **The session.** `handle_use_item` gates on the cooldown *before* the item does
  anything (vanilla's `ServerPlayerGameMode.useItem` order), `complete_item_use`
  applies the remainder and then the cooldown after Consumable's three steps, and
  the survival tick runs `Player.tick`'s `cooldowns.tick()` and sends the expiry
  packets. A respawn clears the map, because `ServerPlayer.restoreFrom` does not
  carry it over and the client built a fresh `LocalPlayer` for the same reason.

### Bugs found while implementing

1. **The generator wrote Python's `None` into the TSV's group column.** The new
   column was the first one in this table that is not a number, so
   `"\t".join(str(v) ...)` turned the absent group into the *string* `None` —
   which `--tsv` mode would then have read back as an explicit group named
   `"None"`, giving a regenerated header a bogus identifier nobody could see in
   the reports. `-` is the absent marker now, and the two modes produce
   byte-identical headers.
2. **The wire test's assumption that `/give` lands in the selected slot was
   false as soon as a remainder existed.** The bowl, bucket or bottle the *last*
   use left behind is still sitting in the selected slot, so the next `/give`
   cannot merge into it and goes to the first empty slot instead — meaning a use
   driven the way this test drives one acted on the wrong item. The test now
   selects the hotbar slot the stack actually landed in, with a real
   `set_carried_item` (0x35), which is what a client does when a player scrolls
   to an item.
3. **A `max_stack_size` of 1 makes the "stack survived" branch unreachable for
   most of the items that have a remainder.** A stew, a milk bucket and a potion
   all stack to one, so they can only ever hit the emptied-stack branch; the
   honey bottle (16) is the only item in 26.2 that can reach
   `handleExtraItemsCreatedOnUse`. The test uses it for that branch now, which is
   also why that branch's assertion counts the *total* bottles in the menu rather
   than looking for a `(glass_bottle, 1)` stack: the extra bottle merges into the
   one the previous drink left.

### Verification

- **Unit — `tests/use_components_test.cpp` (`ctest -R use-components`):** the
  generated columns (7 remainders with the right target item, 3 cooldowns with
  the right tick counts, no explicit group anywhere, and the counts themselves so
  a regenerated column cannot quietly gain rows); the fallback that makes a group
  an item's own name, and the fact that it *is* a fallback; all four
  `convertIntoRemainder` branches, including a template count of 2 and the
  degenerate 0; `ItemCooldowns` across a range's exactly-20-ticks life with the
  percentages at 10/10.5 ticks, a re-add mid-range putting it back to 100%, two
  groups expiring independently, `remove`, and `clear` leaving the player's clock
  alone; and the packet's bytes against an explicit expectation plus the
  duration-0 form.
- **Wire — `tests/consume_test.py` (`ctest -R consume-wire`):** the empty stack
  handing the bowl to the hand (a stew stacks to one, so the bowl really does end
  up where the stew was — and with no menu resync, because the remainder never
  left the slot); a surviving stack handing the bottle to the inventory with the
  menu resynced and the stack keeping its slot; a milk bucket leaving a bucket
  and a honey bottle a bottle; a chorus fruit's cooldown (`minecraft:chorus_fruit`,
  20) landing in the same drain as the eat that started it, a second `use_item`
  inside the window refused *silently* (no teleport, no second cooldown, not even
  a slot resync), the range cleared 20 ticks later with a duration of 0, and the
  fruit usable again afterwards; and an ominous bottle starting no cooldown at
  all.
- **43/43 ctest**, build warning-clean under `-Wall -Wextra -Werror`.
- One honest note about the suite itself: `mobs` failed twice inside a parallel
  (`-j2`) run and passed alone, and the failure is its own wall-clock budget
  ("the zombie never finished the player off" — a 90-iteration loop that ran out
  because the machine was busy). That is the same contention the milestone G
  record already listed for four other socket tests, and it is worth stating
  plainly: **these tests are load-sensitive by construction**, because the
  survival clock they tick is driven by packets and wall time, not by a fixed
  tick thread. On a loaded CI box that is a flaky gate, not a broken assertion.

### Honest limitations

- **Only the chorus fruit's cooldown is reachable.** An ender pearl and a wind
  charge carry one too, but this server has no projectile entities: their `use`
  throws, throwing is not modelled, so nothing ever calls `finishUsingItem` for
  them and no cooldown is ever applied. The table records their durations anyway,
  because they are part of the component's data.
- **The cooldown clock is the packet clock**, like every other clock in Phase 3:
  a client that stops sending stops ticking, and the 20 ticks are 20 ticks of the
  server's own packet-driven clock rather than of wall time. (The wire test leans
  on this: it had to replace a fixed drain window with a quiet one, because a
  1.2 s drain of wall time is 24 game ticks — longer than the whole cooldown it
  was testing.)
- **`use_item_on`'s cooldown gate is not modelled.** Vanilla's `useItemOn`
  refuses `itemStack.useOn(...)` while the item is on cooldown; this server's
  block-interaction path places blocks directly and never calls the item's
  `useOn`, so there is nothing there to gate — and no item that reaches it
  carries a `use_cooldown` component anyway.
- **The inventory branch resyncs the whole menu** rather than the one slot the
  remainder landed in, because `Inventory.add` reports only how much it could not
  fit, not which slots it touched. It needs a stack of two or more consumables in
  hand, which in 26.2 means a honey bottle or nothing, so one extra
  `container_set_content` is cheaper than tracking slot movement.
- **A full inventory drops the remainder at the player's block position**, the
  same approximation `/give`'s overflow and the death drops already use — vanilla
  spawns it at the player's eye height with a small velocity.
- **The creative branch is not exercised by a test.** `convert_into_remainder`'s
  creative early return is unit-tested, but no wire test eats in creative mode,
  so the end-to-end "a creative stew leaves no bowl" path is only reasoned
  through.
- **A cooldown group is modelled as the string the packet carries**, not as a
  registry-resolved identifier, and `ItemCooldowns` is a small vector rather than
  vanilla's hash map. Nothing in 26.2 names an explicit group, so the only
  observable difference would be iteration order on a tick that ends two ranges at
  once — which the vector makes deterministic instead of unspecified.

## Milestone G follow-up — `minecraft:potion_contents`: drinking a potion (done)

Drinking a potion did nothing at all before this: a potion is not a consumable
whose effects live in `on_consume_effects`. They live on the *stack*, in the
`minecraft:potion_contents` component, and the component applies them itself,
because `PotionContents implements ConsumableListener` and
`Consumable.onConsume` runs the stack's listeners *before* its own effect list:

    stack.getAllOfType(ConsumableListener.class).forEach(c -> c.onConsume(...))
    this.onConsumeEffects.forEach(action -> action.apply(...))
    stack.consume(1, user)

`FoodProperties` is the other `ConsumableListener`, which is why the food step
and a potion's effects occupy the same slot in that order — and why a stack has
at most one of the two. `complete_item_use` now runs that listener for a stack
carrying the component, ahead of `apply_consume_effects`.

### The data

- `tools/gen_potion_table.py` (new) generates `src/world/potion_table.h` and the
  extraction `data/vanilla/26.2/potions.tsv`: **46 potions, 45 effects**. The ids
  come from the data generator's `registries.json`; the effects come from the
  decompiled `Potions.java`, because `new Potion("healing", new
  MobEffectInstance(MobEffects.INSTANT_HEALTH, 1))` is a constructor argument
  rather than data. The registry *key* is read from `PotionIds.java` instead of the
  `Potion` constructor's display name — which is why `long_night_vision` and
  `strong_healing` keep their own keys while `Potion.name()` reports
  `night_vision` — and the two files are cross-checked both ways: a potion one
  knows and the other does not fails the generator, and so does a registry whose
  ids are not dense `0..N-1` (the header indexes the table by the wire id).
- **What the data says:** the four potions with no effects at all (water,
  mundane, thick, awkward) are written as `new MobEffectInstance[0]` — a shape the
  parser had to learn, and the reason a `potion_contents` can name potion 0 and
  still apply nothing. `turtle_master` is the only potion with two effects
  (Slowness III then Resistance II, in that order, and the order is the order they
  land in). The instantaneous ones are exactly `healing`, `strong_healing`,
  `harming` and `strong_harming`, all at duration 1 and amplifier 0 or 1.

### What landed

- **`src/world/potion.{h,cpp}`** — `potion_by_name` / `potion_by_id` /
  `potion_id_of`, `potion_all_effects` (`getAllEffects`: the named potion's own list
  and then the stack's custom effects, each instance built with
  `MobEffectInstance`'s constructor defaults) and `apply_potion_contents`
  (`applyToLivingEntity` minus the level): an instantaneous effect through
  `MobEffect.applyInstantaneousEffect`, everything else through
  `LivingEntity.addEffect`, so a lasting effect already running is *merged and
  refreshed* rather than duplicated.
- **`apply_instant_effect` in `world/effect.{h,cpp}`** — the *applied* path, as
  opposed to the ticked one an `/effect give` of a duration-1 instance takes. The
  numbers are the same (`4 << amplifier` health, `6 << amplifier` damage) and the
  damage type is not, which is why the function takes it: a ticked instant effect
  hurts with `damageSources().magic()`, a drunk potion with
  `damageSources().indirectMagic(source, owner)` — `indirect_magic`, the drinker
  being both source and owner. The tick path now calls the same function, so the
  two paths cannot drift.
- **`minecraft:potion_contents` on `ItemStack`** (`world/item.{h,cpp}`) — the
  potion holder (an id, -1 for absent, since `PotionContents.potion` is an
  `Optional<Holder<Potion>>`) and the custom effects, kept as `MobEffectInstance`s
  so a custom effect's amplifier, duration and flags are the component's own. The
  component is parsed on read *and* written on write, so a bottle a creative client
  sends keeps its contents and the client is told which potion it holds. The two
  display-only fields, `custom_color` and `custom_name`, are parsed and dropped.
  `same_item` compares the component (a potion of healing is not a water bottle)
  and `clear()` drops it, which is what makes the bottle the remainder leaves
  behind a plain one.
- **The component id is generated, not hand-written.** `tools/gen_item_table.py`'s
  `_WIRE_COMPONENTS` grew `potion_contents`, so `kComponentPotionContentsId = 51`
  is emitted from the same registry dump as the other component ids.
- **The bottle back is the `use_remainder` column that already existed** — a
  potion's remainder is a glass bottle (the previous follow-up's table), and since
  a potion stacks to one, the bottle takes the emptied slot. No new code: the drink
  calls the same `apply_after_use_components` a stew does, and the wire test now
  pins the potion case, which the earlier work could not reach.
- **`/give` learned the item-argument form** for the one component this server
  can build: `potion[potion_contents={potion:"minecraft:healing"}]`. Without it the
  feature would be reachable only from a real client's creative inventory — nothing
  this project's tests or a console user can do. `parse_item_with_potion` refuses
  any other component, a second field inside the braces, a malformed value and an
  unknown potion, each *with a message*, rather than silently dropping the part it
  did not understand.

### Two things the tests corrected, and one the codec did

1. **A hidden-effect layer carries no effect id.** The first draft of
   `write_effect_instance` repeated the effect before the nested
   `MobEffectInstance.Details`, which is not the codec: `Details` is amplifier,
   duration, ambient, showParticles, showIcon and then an *optional nested
   `Details`*, and a hidden effect is by construction the same effect as the
   instance hiding it. The nested writer/reader is now split out, and the unit
   test pins the bytes of a two-layer chain.
2. **Re-drinking a potion is often *invisible*, and that is vanilla.** The unit
   test's first expectation — that a second identical drink sends an
   `onEffectUpdated` — was wrong twice over: an identical instance returns false
   from `MobEffectInstance.update` (both branches unchanged), and a *weaker*
   instance pushed under a stronger one returns false too, because all it does is
   fill the hidden chain, which `update_mob_effect` has no field for. So the test
   now pins three cases: a drink that extends a running effect (an update), a
   stronger drink taking over (an update, with the weaker instance kept
   underneath), and a weaker or identical one sending nothing at all.
3. **The trusted patch has no component lengths.** The wire test's first decoder
   read `[varint id][varint length][value]` for every component — which is the
   *delimited* form a **client** sends (`read_item_stack`), not the trusted form
   the server writes (`write_item_stack`), where each value is parsed by knowing
   it. The test now decodes `potion_contents` inline and *asserts* on any other
   component, so a future component cannot be silently skipped into
   misalignment. (The same investigation surfaced a sharp edge in the harness
   itself: `mc::net::Reader` holds a *reference* to its bytes, so a test that
   binds one to a temporary decodes garbage rather than failing to compile.)

### Verification

- **Unit — `tests/potion_test.cpp` (`ctest -R potion`):** the table's 46 potions
  with dense ids, the four with no effects, the long/strong durations and
  amplifiers, `turtle_master`'s two effects in order, and every effect id
  resolving in the effect table (the property the shared registry earns);
  `getAllEffects`' potion-then-custom order and the constructor defaults;
  the instant path (Healing 4, Strong Healing 8, Harming 6 as `indirect_magic`,
  Strong Harming 12, a custom instant effect taking the same branch, and *no*
  entry in the effect set); the lasting path (Swiftness landing with the table's
  3600/0, Turtle Master's two, the three merge cases above, and the
  potion-then-custom event order); the nothing-at-all cases (a water bottle, no
  potion, an out-of-range potion, and a water bottle *with* a custom effect,
  which does apply); the component's codec both ways (a byte-exact trusted patch
  for a plain and a two-layer custom stack, a delimited value carrying the custom
  colour and name that have to be parsed to stay aligned, an empty stack, every
  truncation of the value, a hostile effect count and a 40-layer hidden chain
  refused by the recursion cap); `same_item`; and the `/give` argument form with
  its eight refusals and their messages.
- **Wire — `tests/potion_test.py` (`ctest -R potion-wire`):** the component the
  server hands out, decoded off the menu resync; Healing I healing exactly
  `10.0 -> 14.0` with **no** `update_mob_effect` for it and the emptied slot
  holding `minecraft:glass_bottle`; Strong Healing `4.0 -> 12.0` (the amplifier
  reaching the instant path); Swiftness installing Speed for 3600 ticks with the
  visible+show_icon+blend flags *and* `minecraft:effect.speed` on
  `movement_speed`; Harming reporting `damage_event` type 23 with a `/damage ...
  magic` control proving type 27 apart, and exactly 6 off the health bar; a water
  bottle applying nothing and changing nothing while still leaving its bottle; a
  bottle whose `custom_effects` came from a *client* (`set_creative_slot` in
  creative, then fought in survival) healing 4 and landing Speed II for 200 ticks
  with the amplifier the client asked for; and the three refused argument forms
  giving nothing.
- **45/45 ctest** — 23 native unit tests plus the ones that drive a real server
  — and the build is warning-clean under a fresh `-Werror -Wall -Wextra`
  configure.
- One load note, unchanged from the last two records: `mobs` failed inside a
  parallel run (139 s) and passed alone (63 s). It is the same wall-clock
  sensitivity, not a regression from this work.

### Honest limitations

- **A potion can only be *built* with a named potion.** `custom_effects` are
  parsed and honoured (the wire test proves it with a client-written stack), but
  `/give` spells only `potion:"<name>"` — there is no `/potion` command, and no
  witch loot table for this server's mobs. The brewing stand below is the
  in-world source, and it can only ever produce *named* potions, so the
  custom-effect half of the component is still reachable only from a client.
- **`minecraft:potion_duration_scale` is not modelled.** `applyToLivingEntity`
  scales every duration by it (`withScaledDuration`); at its default 1.0 that is
  the identity for a finite duration, which is why the declared durations are the
  applied ones here. A stack carrying the component would be drunk at full
  length.
- **`custom_color` and `custom_name` are parsed and dropped**, so a bottle with
  either goes back to the client with the colour its effects imply and no name.
  This is the same class of gap as every other unmodelled component, with the
  difference that these two *are* understood well enough to stay aligned.
- **Splash and lingering potions are untouched.** They carry no
  `minecraft:consumable` at all — their `potion_contents` are thrown, and this
  server has no projectile entities — so `use` does nothing for them, exactly as
  before.
- **Effects are still modelled on the player only**, unchanged from milestone G:
  a potion cannot be drunk by a mob (mobs have no effect ticking at all).
- **The creative *drink* path is still not wire-tested.** `hasInfiniteMaterials`
  is what skips `stack.consume(1, user)` and therefore the remainder, and it is
  unit-tested through `convert_into_remainder`'s creative branch; the wire test
  writes its client-supplied potion in creative and then fights in survival to
  drink it, so the interesting half of that branch remains reasoned-through
  rather than driven.
- **`Consumable.animation`'s game event is not modelled.** Vanilla raises
  `GameEvent.DRINK` (rather than `EAT`) on the user, which is what a sculk sensor
  would listen for; this server has no game-event model and no sculk sensors, so
  drinking is silent in that sense too — the client animates from its own copy of
  the synced component, so the bottle is drunk rather than eaten on screen.
- **The custom-effect comparison in `same_item` is field-by-field** where
  vanilla's record comparison falls back to the identity of the un-`equals`ed
  `MobEffectInstance`. Two stacks with equal custom effects therefore count as the
  same item here. Potions stack to one, so nothing observable follows from it
  today; it is a deliberate divergence rather than an oversight.

## Milestone G follow-up — the brewing stand: making potions (done)

A brewing stand could be placed and opened before this and did nothing: its five
slots were an ordinary grid, so the three bottle slots, the ingredient and the
fuel were four slots of storage with a flame drawn next to them. Brewing is the
half of a potion's life cycle that was missing — until now the only way to hold
one was `/give`.

Like fuel, **brewing is code rather than a datapack** in 26.2:
`PotionBrewing.addVanillaMixes` builds three lists out of items and `Potions`
fields —

    builder.addMix(Potions.AWKWARD, Items.GOLDEN_CARROT, Potions.NIGHT_VISION);
    builder.addStartMix(Items.SUGAR, Potions.SWIFTNESS);
    builder.addContainerRecipe(Items.POTION, Items.GUNPOWDER, Items.SPLASH_POTION);

— and `BrewingStandBlockEntity.serverTick` runs a 400-tick timer against them,
taking its fuel from the `minecraft:brewing_fuel` item tag. All of that is now
modelled, and the menu's own slot rules came with it.

### The data

- `tools/gen_brewing_table.py` (new) generates `src/world/brewing_table.h` and
the extraction `data/vanilla/26.2/brewing.tsv`: **3 containers, 2 container
mixes, 63 potion mixes and 1 fuel**, in registration order, which is also lookup
order (`hasMix` and `mix` take the first entry whose `from` *and* `ingredient`
both match).
- `Builder.addStartMix(ingredient, potion)` registers **two** entries: `water +
  ingredient -> mundane` and `awkward + ingredient -> potion`. Eleven start
  mixes contribute 22 of the 63 rows, which is why the table has **twelve
  `water -> mundane` rows** (the eleven from the start mixes plus the explicit
  `addMix(WATER, REDSTONE, MUNDANE)`) rather than one — and why they are not
  redundant: the lookup matches the ingredient too, so water plus any of those
twelve becomes mundane and water plus anything else does not.
- The fuel comes from the item tag rather than the Java, because that is what
  `FuelSlot.mayPlaceItem` tests. The generator refuses a tag whose values are
  not plain items (a nested reference would mean the table is stale, not that the
  entry should be dropped) and cross-checks every item and potion name against
  the item table and `registries.json`. `--reports` and `--tsv` modes produce a
  byte-identical header.

### What landed

- **`src/world/brewing.{h,cpp}`** — `brewing_is_container` (the three potion
  items), `brewing_is_ingredient` (either half of the mix list),
  `brewing_is_fuel`, `brewing_is_bottle_slot_item` (`PotionSlot.mayPlaceItem`:
  the three potions *and* a plain glass bottle), `brewing_has_mix`,
  `brewing_mix`, and `tick_brewing` — `BrewingStandBlockEntity.serverTick`,
  including the fuel branch that loads 20 *uses* out of one unit and the
  ingredient-mismatch cancel (`ingredient.is(entity.ingredient)`), which drops a
  running brew rather than pausing it.
- **A mix replaces the whole stack.** `PotionContents.createItemStack` builds a
  fresh single-item stack, so a brewed bottle loses both its count past one and
  its `custom_effects` — vanilla's behaviour, and the reason a brewed potion can
  only ever carry the named potion's effects.
- **`BrewingState` on the container** (`BrewTime` as a Short, `Fuel` as a Byte,
  the ingredient item re-derived on load, and the last `has_bottle_*` bits) plus
  `ContainerSpec.brewing` and `is_timed()`, so the persistence path reads,
  writes and re-seeds both timed block entities through one predicate.
- **The session** — the stand's slot rules (`menu_slot_accepts`), a
  `BrewingStandMenu.quickMoveStack` that sends a stack to the fuel slot, then
  the ingredient slot, then a bottle slot, and only shuffles main <-> hotbar
  when none of them takes it; the two data slots (brew ticks, fuel uses) on open
  and on every tick that moves them; and the world tick, which brews, writes the
  `has_bottle_0..2` properties, raises `level_event` 1035 for the sound, and
  spawns a **real item entity** for an ingredient's crafting remainder that had
  nowhere to go.
- **`world/item.h` gained `crafting_remainder_item`** — `Item.getCraftingRemainder`
  is an `Item.Properties` *constructor* value rather than a data component in
  26.2 (`Items.java` sets it on exactly five items: a water, lava or milk bucket
  leaves a bucket, and dragon's breath or a honey bottle leaves a glass bottle),
  so it is code and not a column in the generated item table. `cooking.h`'s
  `fuel_remainder_item` is now that lookup rather than a private copy of it,
  since it is the same property and a lava bucket is still the one fuel that has
  any.

### Two bugs the menu rules exposed, and one thing my expectations got wrong

1. **The bottle slots cap at one, and the click path did not know it.**
   `BrewingStandMenu.PotionSlot.getMaxStackSize` returns 1 — a glass bottle
   stacks to 64, so a bottle slot is the one slot in the menus this server
   models whose cap is below its item's own. Every place a click decided how
   much to insert used the *item's* limit, so a cursor of 64 glass bottles went
   into one slot on the server while the client, capping at 1, predicted one:
   the revision check would have caught the disagreement as a perpetual resync,
   not as a silent difference. It is now `menu_slot_capacity` (vanilla keeps
   `mayPlace` and `getMaxStackSize` on the same `Slot` object; a `SlotRef` is
   only a place in a menu, so both are functions of the menu) at the four sites
   that insert — place-all splits at the cap, merge and right-click-merge stop at
   it, creative CLONE hands out one — and the quick-move's bottle fill places one
   per empty slot, so six glass bottles fill three slots and leave three in the
   source instead of burying a stack in the first.
2. **The furnace's block-state writer had to become general.** The furnace
   rewrote exactly one property (`lit`); the brewing stand writes three that
   move together (`has_bottle_0..2`, which is where the client gets the three
   bottle models). Both now go through one `set_block_property`, and the
   original guard is intact: a block that has been replaced by one without those
   properties is left alone rather than turned into an invalid state.
3. **Two of my own expectations were wrong, in an interesting direction.**
   `water + sugar` *is* a mix (that is what a start mix means: water plus the
   ingredient is mundane), and `water bottle + gunpowder` *is* a mix (a container
   mix ignores which potion the bottle holds, so any potion can be made splash).
   The first wire run also had the fuel slot asserted to still hold the powder
   after the click that put it there: the slot is empty by then, because the tick
   immediately burns the unit into 20 uses. That is the behaviour, not a
   regression — but it is worth stating, because "the fuel slot holds fuel" is
   the intuitive reading of a slot labelled fuel.

### Verification

- **Unit — `tests/brewing_test.cpp` (`ctest -R brewing`):** the table's shape and
  counts, the start-mix expansion (sugar giving both mundane and swiftness, the
  12 water-to-mundane rows), the long/strong variants, and the fuel being exactly
  blaze powder; the lookups, including the two mixtures above; `mix`'s container
  and potion branches, the loss of `custom_effects` and of a count past one, and
  the unchanged returns; the tick's fuel branch (one unit burned for 20 uses, not
  two), the 400-tick timer, the **401-tick** brew (the starting tick sets the
  timer and does not count it down), the cancel on an ingredient swap plus the
  non-restart when the replacement has no mix and the *restart* when it does, the
  `has_bottle_*` bits being written on the first tick and only then, the
  dragon's-breath remainder going into the emptied slot versus being dropped when
  the slot is not emptied, and an idle batch costing one tick; the crafting
  remainder for all five items; and the block entity's NBT round-trip.
- **Wire — `tests/brewing_test.py` (`ctest -R brewing-wire`):** a bot places two
  stands on a floor it lays itself, opens the first and finds menu **11** with
  **41 slots** and two cold data slots; feeds three water bottles, a nether wart
  and a blaze powder with ordinary clicks and watches **three real brews** —
  water to **awkward**, gunpowder to **splash**, dragon's breath to **lingering**,
  with the potion inside carried through each container mix; the timer running a
  long way down to **0** and the fuel counter 20 -> 19 -> 18 and stopping there;
  `block_update` for the stand's `has_bottle_*` state ending at **9452** (three
  bottles, from **9459** with none); `level_event` type **1035** at the stand's
  position; the leftover dragon's breath dropping its glass bottle as a real item
  entity;
  and the slot cap on the second stand — six glass bottles shift-clicked fill
  **one per slot** with three left in the source, and the same shift again
  changes nothing.
- **47/47 ctest**, and the build is warning-clean under a fresh
  `-Werror -Wall -Wextra` configure.

### Honest limitations

- **A stand brews only while somebody has it open.** Like the furnace family,
  the world tick walks the *live* containers, and a container becomes live when
  a player opens it — this server has no chunk tick loop. A brew left in a stand
  nobody is looking at therefore does not advance, and the block entity is not
  ticked for the sake of a player who never walks past it.
- **There is no brewing recipe book on the wire.** `PotionBrewing.isBrewablePotion`
  is what such a book would grey an entry with, and it has no caller anywhere in
  the decompiled tree either, so it is deliberately not modelled rather than
  half-modelled: the stand accepts what a mix names and nothing else.
- **Splash and lingering potions could be brewed and not used** *as of this
  milestone* — they had no projectile entity to break on and no cloud. The
  follow-up after this one (`## Milestone G follow-up — thrown potions`, below)
  adds both, so what remains missing is only what its own limitations list.
- **The fuel cannot be supplied automatically**, because there are no hoppers —
  the tag's rules (`canPlaceItem(4)`, `canTakeItemThroughFace`) are modelled only
  through the player's own clicks.
- **There is still no `/potion` and no witch loot**, so a potion that is not one
  of the 46 named ones — anything with `custom_effects` — can only come from a
  client. Brewing can only ever produce the named potions, which is exactly the
  gap the previous record's first limitation describes.
- **A brewed bottle loses its display components.** `custom_color` and
  `custom_name` are dropped on the way in (they are not modelled at all), and
  a brew replaces the stack anyway, so a dyed or renamed bottle cannot survive a
  trip through a stand.

## Milestone G follow-up — thrown potions: splash and lingering (done)

A splash potion could be brewed and it did nothing. `SplashPotionItem` is not a
consumable: `use` never starts a use at all, it spawns an `AbstractThrownPotion`
and consumes the bottle. The three outcomes that entity can have — a water
bottle dousing what it lands on, a splash potion applying its effects in a
4 x 2 x 4 box, a lingering potion leaving an `AreaEffectCloud` behind — were the
other half of the potion life cycle, and they are what this milestone adds.

### The data

- `minecraft:potion_duration_scale` is now a column of the generated item table
  (`data/vanilla/26.2/item_components.tsv` → `GeneratedItem
  .potion_duration_scale`): an item's *prototype* value, 1.0 for everything that
  does not set it and **0.25 for `minecraft:lingering_potion`**, which is why a
  cloud's effects are a quarter as long as the potion's.
- `minecraft:inverted_healing_and_harm` became `kMobInvertedHealAndHarm` in
  `world/mob_table.h`, set on the one mob of our six the tag covers. The tag is
  `#minecraft:undead` (skeletons and zombies, plus the wither and the phantom),
  which is why the **zombie** is the interesting case: instant health *damages*
  it and instant damage heals it — and the amounts flip with it, `4 << amplifier`
  when the target heals against `6 << amplifier` when it is hurt, so a potion of
  healing hurts a zombie for 6 rather than healing it for 4.
- Entity type ids 3 / 105 / 106 (`area_effect_cloud`, `splash_potion`,
  `lingering_potion`) joined `protocol/ids.h`.

### What landed

- **`src/world/potion_projectile.{h,cpp}`** — the whole flight and both impacts,
  pure and session-free:
  - `throw_potion` is `ThrowablePotionItem.use`'s `spawnProjectileFromRotation(...,
    -20.0f, 0.5f, 1.0f)`: the spawn 0.1 below the thrower's eye height, the
    -20° pitch offset that makes a throw arc (which is why a potion does not land
    where a bare yaw/pitch would put it), the 0.5 power, the `0.0172275 *
    triangle()` uncertainty draw per axis, and the thrower's own momentum with its
    vertical part gated on being airborne.
  - `tick_potions` is `ThrowableProjectile.tick`: gravity 0.05 and air drag 0.99
    applied to the velocity *before* the move, then
    `ProjectileUtil.getHitResultOnMoveVector` — the block clip shortens the
    segment and the nearest entity hit along it **wins over the block**, so a
    bottle breaks on the mob it flies into and not on the floor behind it — plus
    `Projectile.leftOwner` and `computeMargin`, so a potion cannot hit the player
    who threw it until it has left their box.
  - The block clip is an Amanatides & Woo grid walk that reports the parameter at
    which the segment *enters* the solid cell — the face of the block — and the
    impact point is that parameter's point on the segment. The impact point is
    also what the splash box is centred on and what the break's level event floors
    into a block position.
  - `onHitAsPotion`'s three branches, and `AreaEffectCloud.serverTick` line for
    line: radius 3 shrinking by `-3 / 600` a tick, the 10-tick start delay, an
    application every 5 ticks but at most one per victim per 20, the *horizontal*
    radius gate on a box that is `radius * 2` wide and 0.5 tall, the 0.5 scale on
    an instantaneous effect, `radius_on_use = -0.5` per victim shrinking (and
    below 0.5 discarding) the cloud, and the age-out.
- **`src/world/effect.{h,cpp}`** — `instant_effect_amount(harm, amplifier,
  scale)` was factored out of the drink path so that a splash, a cloud and a
  drunk potion all compute the same number, and the harm/heal direction is
  resolved against the target's `isInvertedHealAndHarm` where the target is known.
- **The wire** (`server/entity_packets.h`) — `make_potion_spawn` (Add Entity with
  the initial velocity and the `Projectile.shoot` rotation), `make_throwable_item_data`
  (the Set Entity Data carrying the stack, `potion_contents` and all),
  `make_cloud_spawn` and `make_cloud_data` (radius, waiting flag, the
  `ENTITY_EFFECT` particle colour `ARGB.opaque(getColor())`), plus the flight's
  position syncs, the break's level event — **2007** when the potion has an
  instantaneous effect and **2002** otherwise, on `blockPosition()`'s block — and
  the despawn.
- **The session** (`server/session.cpp`) — the throw hangs off `handle_use_item`
  *above* the `minecraft:consumable` gate (a potion with no food and no
  consumable still throws, which is why it is not a consume path), the throw uses
  the angles the *use packet* reported rather than the last movement packet's, a
  spectator's use is a PASS and a creative player keeps the bottle.
  `tick_potions_world` runs on the tick thread after the mobs — the same ordering
  the sword path needs, because a potion's harm can kill a mob and `tick_mobs`
  resolves that death on the next batch — and fans the effects out to two sinks: a
  **player**'s applications are queued and drained by that session's own tick into
  `apply_effect_outcome`, the same sink a drunk potion or `/effect give` uses
  (armour, enchantment protection, absorption, the effect set and the effect
  packets are therefore identical), and a **mob**'s go through `hurt_mob` under
  the mobs lock. `send_live_potions` mirrors the bottles and clouds already in the
  world to a client that joins mid-flight.

### Three bugs the work turned up

1. **The block clip named the wrong cell.** The impact point was taken half a
   voxel *back* along the segment, which names the cell the potion came from
   rather than the one it entered — so a bottle thrown at a wall reported the face
   above the block it actually hit, and the level event's block (and the client's
   splash on it) was one step off. The walk now returns the entry parameter and
   the impact point is that point on the segment.
2. **A lingering potion's cloud was born at a block corner.**
   `ThrowableProjectile.tick` calls `setPos(hitResult.getLocation())` *before*
   `onHit`, so `new AreaEffectCloud(level, this.getX(), this.getY(), this.getZ())`
   is the impact point — not a block corner with a half-block lift, which is what
   the first draft spawned. A cloud placed half a block high covers a different
   set of feet; the unit test pins the cloud at the impact point and the wire test
   pins the spawn packet.
3. **The thrower was not threaded through the effect application.** Vanilla's
   harm is `damageSources().indirectMagic(source, owner)`, so the *owner* is the
   causing entity — which is what draws the hit and what writes the death message.
   The first draft carried only the victim, so a splash kill would have been
   anonymous. `PotionApplication::owner_entity_id` now carries it, and both sinks
   use it.

A fourth finding is a limit of the *wire* rather than of the code, and it shaped
the test: the position a client last heard for a moving mob is rate-limited
(vanilla's `ServerEntity` sends a position update at most every other tick), so a
pig that is still settling when a bottle breaks can be up to a tick of motion
away from the position its last sync named. The wire test therefore asserts the
*shape* of the result — a mob two blocks out costs strictly less than the
full-strength 6 the thrower takes at zero, and still costs something — while the
exact curve is pinned in the unit test, where the geometry is the test's own.

### Verification

- **Unit — `tests/potion_projectile_test.cpp` (`ctest -R potion-projectile`):**
  `throwable_potion_kind` (only the two `ThrowablePotionItem` classes throw), the
  launch's geometry and spread, gravity/drag, the block clip, the entity clip and
  `leftOwner`, the splash box and its falloff (6 at zero distance, 3 at two
  blocks, a corner target the box reaches but the squared-distance gate drops,
  nothing at four), the water bottle, the 20-tick skip, the cloud's radius curve
  and per-victim timing, and both discards.
- **Wire — `tests/thrown_potion_test.py` (`ctest -R thrown-potion-wire`):** a
  splash potion thrown from a tower, with its own flight followed to the break
  (the Add Entity, the stack the entity data carries, the position syncs, the
  level event, the despawn); the thrower then stands on the block it broke on and
  takes the full 6 as `indirect_magic` **caused by** themselves; a pig two blocks
  out takes a weakened share and a hurt animation; a lingering potion leaves a
  cloud spawned at the impact point, shrinking toward nothing, re-applying speed
  at a quarter duration; and a creative throw leaves the bottle in hand.
- **`49/49` ctest**, and a from-scratch build with `-Wall -Wextra` that emits no
  warning.

### Honest limitations

- **Collision shapes are still solid-or-not.** A potion breaks on anything that
  is not air and not a fluid, so it stops on the grass and the torch vanilla
  would let it pass through, and it can never break on a partial box.
- **Fluids.** A potion in water keeps its air drag instead of 0.8 and spawns no
  bubble-column particles. The water branch's `isSensitiveToWater` half is still
  unreachable — none of the six mobs is in
  `#minecraft:sensitive_to_water` — so a water bottle hurts nobody; its two other
  halves are real: the fire/candle/campfire douse and the entity extinguish both
  act, now that fire exists (see the fire section below).
- **A mob holds no lasting effects.** A splash potion's *instantaneous* effects
  land on any living entity, but a mob has no effect set to hold the rest — the
  boundary `world/effect.h` already documents — so poison or slowness thrown at a
  zombie is dropped. The application says which sink it is meant for
  (`is_player`).
- **Only the item's `potion_duration_scale` is read**, not the component on the
  stack — which is what every real potion uses anyway (0.25 for the lingering
  potion, 1.0 for the rest).
- **The rotation is sent once.** Vanilla re-derives a projectile's rotation every
  tick and pushes the change through the rotation-only move packets; this server
  sends the spawn rotation and then position only, so a bottle keeps the angle it
  was thrown at while its position follows the arc.
- **Nothing is deflected.** `Projectile.leftOwner` keeps a potion from hitting
  its thrower, but there is no shield or blocking model at all, so a throw that
  vanilla would bounce back passes through.
- **A cloud's contents are fixed at the spawn**, since nothing here can add a
  custom effect to one after it lands.

## Milestone G follow-up — fire, burning and dousing (done)

Fire existed only as a *predicate*. A water bottle knew that a target could be
"on fire" and that a block could be doused, but nothing in the world could be on
fire and nothing could burn, so `AbstractThrownPotion.onHitBlock`'s six-position
douse and `onHitAsWater`'s `extinguishFire` were code nobody could reach. This
milestone gives `minecraft:fire` real placement and survival rules, gives a
living entity a real `remainingFireTicks`, and puts both halves of the water
bottle on the wire.

### The data

- **`tools/gen_fire_table.py`** transcribes `FireBlock.bootStrap()` — 175 blocks
  with their `igniteOdds` and `burnOdds` — into
  `data/vanilla/26.2/fire_flammability.tsv` and `src/world/fire_table.h`. It is
  code, not a datapack in 26.2, so there is no report to read it from.
  `canBurn` — the ignite odds being non-zero — is what decides where fire may
  *exist*; the burn odds are the half that spreading would need and are carried
  unused.

### What landed

- **`src/world/fire.{h,cpp}`** — the rules, pure and session-free:
  - `fire_placement_state` is `BaseFireBlock.getState` / `FireBlock
    .getStateForPlacement`: soul fire over `#minecraft:soul_fire_base_blocks`
    (soul sand, soul soil), else fire at age 0 — the default state when the block
    below is burnable or sturdy, or with its five connection properties answering
    which neighbour burns when it is not;
  - `fire_can_survive` is `FireBlock.canSurvive`: a sturdy block below *or* a
    burning neighbour, with the soul-fire case answered by its base block;
    `fire_can_be_placed_at` adds `Level.isEmptyBlock`;
  - `fire_entity_inside` is `BaseFireBlock.entityInside`: the box walked cell by
    cell with its bounds pulled in by 1e-7 (so a box resting exactly on a cell
    boundary does not reach into it), 1.0 damage for fire and 2.0 for soul fire,
    and vanilla's "the block the box was checked through last wins";
  - `fire_douse_positions` is `onHitBlock`'s four-way douse, as data: the six
    positions — the cell the bottle was in, the block it hit, and that cell's four
    horizontals — in vanilla's own order, with `DouseKind` saying what each one is
    (a fire to destroy, a lit campfire, a lit candle);
  - **`Burning`** is `Entity.remainingFireTicks` and the four things vanilla reads
    it for, shared by the player and the mobs because `baseTick`, the block pass
    and `fireIgnite` are the same code for both. The countdown is *signed* and that
    is the whole trick: it idles at `-getFireImmuneTicks()` (a player's 20, a
    mob's 0), `fireIgnite` walks it up one tick at a time, and it is the reason a
    player gets a full second of standing in a fire before they catch while a mob
    catches on the first tick.
- **The item** — `FlintAndSteelItem.useOn` in `handle_block_place`: light a
  campfire or a candle in place (`state.setValue(LIT, true)`), else place fire in
  the cell past the clicked face when `canBePlacedAt` allows it. Either way the
  flint and steel is *damaged*, not consumed, and a creative player's is not.
- **The entity half** — the player's fire tick in the packet-driven survival
  clock and a mob's in `tick_mobs`, in `LivingEntity.tick`'s own order:
  `baseTick`'s 1.0 `minecraft:on_fire` every 20 ticks (through `hurtServer`, so
  armour does not apply — `on_fire` bypasses it), then the block the entity is
  standing in (`BaseFireBlock.entityInside`: ignite, then `minecraft:in_fire`,
  which armour *does* reduce), then `reset_if_not_burning`. The flames the client
  draws are the shared on-fire flag, sent as a diff on both paths — the session's
  own stream for the player, and `tick_mobs_world`'s fire syncs for a mob — and
  mirrored into the player registry, where the potion tick reads it.
- **The water bottle's two live halves** — `douse_potion_blocks` destroys a fire
  block, unlights a campfire (with vanilla's `levelEvent 1009`) and unlights a
  candle at the six positions the module reported; the extinguish clears the
  countdown and the shared flag, on the player's own session tick and on the tick
  thread for a mob, so `AbstractThrownPotion.onHitAsWater` is now observable end
  to end.

### Three bugs the work turned up

1. **A mob's fire pass was switched off.** The block pass inside the mob tick was
   guarded by `if (false && env.get_block)` — a leftover from a first draft that
   made every mob fire path unreachable: no ignition, no flames, no
   `caught_fire` report and no `in_fire` damage. The wire test could not have
   caught it (nothing lights a mob on fire over the wire), so the guard is now
   the real condition, and `tests/mob_test.cpp`'s fire coverage is what pins it.
2. **The bare candle was not a candle.** `#minecraft:candles` and
   `#minecraft:candle_cakes` are 17 members each: the dyed ones *and* the bare
   `minecraft:candle` / `minecraft:candle_cake`. The first draft's
   `ends_with("_candle")` suffix rule matched the sixteen and missed the two, so
   the plain candle could not be lit, doused or — since `fire_douse_kind` runs in
   the same family — ever recognise itself. Caught by the unit test's own
   membership table.
3. **The flint and steel branch was dead code.** `handle_block_place` resolved
   the placement stack with `placement_source_slot`, which only ever returns a
   slot holding a **block** item — and flint and steel is not one, so the branch
   below it could never run: a survival client clicking flint and steel got an ack
   and nothing else. It now resolves the *hand the client used* (main hand or
   offhand) and sits above the placement path, which is also what the offhand case
   needs.

A fourth finding is in the test rather than the code, and it is worth recording
because it cost two debugging sessions: `tests/mobs_test.py`'s last step lost the
death packets. The mob tick runs on the server's real 50 ms clock, so the mobs the
test summons keep attacking while the *player's* damage only lands on the packet
clock the test drives — and by step 8 a player left low by the earlier zombie
fight can be finished off by the first hit the summon's own `drain` advances. Both
death packets (`player_combat_kill` and the death `entity_event`) are one-shot, so
a batch read and thrown away takes them with it, and the loop that followed waited
forever for something that had already arrived. It now folds that batch into the
same scan as the loop's own.

### Verification

- **Unit — `tests/fire_test.cpp` (`ctest -R fire`):** the 175-row flammability
  table's sortedness and spot odds, the waterlogged refusal, the names and
  `Level.isEmptyBlock`, the placement state's soul-fire and connection-property
  branches, `canSurvive`/`canBePlacedAt`, `Direction`'s six steps and the douse's
  six positions in order, all three douse kinds plus the unlit/none cases, the
  `lit` flipping for campfires and candles, the whole signed countdown (grace
  period, the 1.0 tick, lava, fire immunity, `clearFire`, the idle reset, and
  `fireIgnite` on a player against a mob), and `entityInside`'s box walk with its
  1e-7 pull-in and soul fire's 2.0.
- **Wire — `tests/fire_test.py` (`ctest -R fire-wire`):** a 3x3 stone floor laid
  with real `use_item_on` packets, then flint and steel on the block below the
  player's own feet, which puts `minecraft:fire` (state 3406) in the cell they are
  standing in *and* wears the tool by one rather than consuming it; the player
  then burns — `minecraft:in_fire` on the first tick with its health drop and
  `minecraft:on_fire` once the countdown reaches zero, plus the shared-flags
  packet that draws the flames — and a thrown splash water bottle breaks on the
  fire block, raises level event 2002, douses it back to air, sends the flags
  again with the bit clear and ends the `in_fire` damage.
- **`51/51` ctest**, and a from-scratch build with `-Wall -Wextra` that emits no
  warning.

### Honest limitations

- **Fire does not spread, age out or burn blocks down.** `FireBlock.tick` is a
  random *block* tick, which needs the per-chunk block-tick loop this server does
  not have (the same reason a furnace only ticks while it is open) and the
  burn-odds half of the same table. A fire that is lit therefore stays lit, on
  whatever it was lit on, until something douses or breaks it.
- **Nothing is fire-immune.** `Entity.fireImmune()` is a property of the entity
  *type* and neither a player nor any of the six mobs sets it, so the parameter is
  threaded through for correctness and is always false in play — which also means
  a mob standing in fire simply burns to death.
- **The `burning_time` attribute is not applied.** `LivingEntity.igniteForTicks`
  scales by it, and it is only ever modified by equipment this server does not
  model, so it stays 1.0.
- **Fire's portal branch is missing.** `BaseFireBlock.getState` and `onPlace` look
  for a portal shape in an obsidian frame; nothing here can build one, so an
  obsidian frame lights no portal. `canBePlacedAt`'s answer is unaffected — the
  portal case only ever widens what is allowed.
- **Soul fire's light, and every sound and particle, are absent.** This server
  sends no sound packets at all, so flint and steel's strike, a candle's
  extinguish and a player's own fire break (`levelEvent 1009` from
  `playerWillDestroy`) are silent; the water douse's 1009 for a campfire *is*
  sent, because that one is the potion's own packet. Candle smoke is not spawned.
- **`is_sturdy` is still "not air and not a fluid".** There are no collision
  shapes, so fire's survival rule inherits the same approximation the mobs, orbs
  and potions collide with: a fence, a slab or a torch counts as a full supporting
  face.
