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
| A | **Item registry + inventory model** | `tools/gen_item_table.py` regenerates the full item table with stack size / durability / armour / nutrition / flags from the generator reports; `ItemStack`, `ItemRegistry`, `Inventory`; block placement, breaking and `/give` operate on real stacks; serverbound `set_carried_item` selects the hotbar slot | **in progress** |
| B | **Window protocol** | Container menus: `open_screen`, `container_set_content`, `container_set_slot`, `set_cursor_item`, `container_close` out; `container_click` (pick / shift / swap / throw / drag / clone), `set_creative_mode_slot`, `container_button_click` in; the 46-slot player inventory menu is created and synced at join | planned |
| C | **Block containers + block entities** | Chests/barrels/furnaces and friends: per-position container state carried through the Anvil `block_entities` list so it persists, `open_screen` on use, per-viewer sync | planned |
| D | **Recipe engine + crafting** | Load the 1585 `recipe/*.json` (`crafting_shaped`/`shapeless`/`transmute`, `smelting`/`blasting`/`smoking`/`campfire_cooking`, `stonecutting`, `smithing_transform`/`trim`); crafting-table menu with a derived result slot; auto-craft matching; `update_recipes` + recipe book packets; `place_recipe` | planned |
| E | **Furnaces + XP/levels** | Smelting tick with fuel burn and XP yield, `set_experience`, `/xp`, level display; XP orbs | planned |
| F | **Survival loop B: health, hunger, damage, armour, death/respawn** | `set_health`, `update_attributes`, `damage_event`, `hurt_animation`, `entity_event`, `respawn`; damage types from `data/minecraft/damage_type`, armour points from the item table, fall/drowning/starvation; `/kill`, `/damage` | planned |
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
