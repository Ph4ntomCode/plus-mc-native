# Native plugin ABI coverage map

This inventory maps every public function pointer in src/pluginapi/plugin.h to its host binding and to checked-in executable evidence. It distinguishes implementation coverage from the broader compatibility evidence required by PLUGIN_ACCEPTANCE.md.

## Method and evidence terms

The public pmc_host_api structure declares 50 function pointers. Each has a matching api_<member> implementation assigned in Host construction in src/pluginapi/plugin_host.cpp. That confirms the table is wired, not that every documented result and edge case has been validated.

plugin-loader also checks short plugin descriptors, including a struct_size ending partway through an optional callback pointer. The host copies complete fields only; guard-page fixtures verify that absent callback bytes are neither read nor used as a function pointer. This is descriptor-boundary evidence, independent of the per-function table below.

plugin-load is the end-to-end acceptance test: it loads the repository example module in a PlusMC server process and drives it through real client connections. Its D, C2, E, F, J, K, and L scenarios cover the APIs listed below. Focused tests add host-contract, lifecycle, permission, persistence, multi-plugin, and item-use evidence. plugin-api-contract checks malformed command names, absent and throwing engine providers, numeric and message boundaries, bounded ABI output writes, and all thirteen declared event envelopes. plugin-write-contract calls the inventory and entity-damage engine functions directly, with no server, so it can pin every error code decided before a player or entity is needed. All listed fixtures are maintained in this repository; none is an independent publisher artifact.

“Live” means the test process runs the server and a client or clients exercise the behavior. “Host test” means the plugin host is tested without actual Minecraft gameplay. A named test proves only its assertions, not every input, error result, platform, or gameplay case in the API contract.

## Per-function inventory

| ABI member | Host implementation | Executable evidence | Scope and remaining qualification |
| --- | --- | --- | --- |
| log | api_log | plugin-load; plugin-loader | Live server logs from plugin lifecycle and event handlers. |
| on | api_on | plugin-load; plugin-event-envelope; plugin-api-contract; plugin-native-item-use; plugin-native-consumable-use | Live listeners include chat, player lifecycle, block and item use. Host tests check payload isolation, exception containment and cancellation semantics for all thirteen declared event types; they do not simulate every live gameplay trigger. |
| command | api_command | plugin-load; plugin-registration-lifecycle; plugin-api-contract | Live command execution and registration lifecycle; all non-NUL ASCII whitespace/control bytes are rejected, while slash/case normalization remains dispatchable. |
| reply | api_reply | plugin-load | Client-visible command/event replies are checked over the wire. |
| schedule | api_schedule | plugin-load; plugin-scheduler-cancel; plugin-scheduler-ownership; plugin-scheduler-command | Live repeating heartbeat plus host tests for cancellation, ownership, and command-to-tick scheduling. |
| cancel | api_cancel | plugin-scheduler-cancel; plugin-scheduler-ownership | Host tests check cancellation and owner isolation; task-already-running and race semantics are not exhaustive. |
| tick_count | api_tick_count | plugin-load; plugin-native-item-use | The live repeating callback reports a tick count; item-use acceptance checks tick dispatch. |
| server_version | api_server_version | plugin-load host-prefix scenario; plugin-c-abi | The old-layout host fixture reads the ABI prefix through this field; C fixture records host/runtime evidence. |
| player_get | api_player_get | plugin-load scenarios D, J, D8, D9; plugin-api-contract | Live snapshots, join/leave visibility and movement; host tests cover old/future struct output canaries, undersized/null outputs, and missing/throwing providers. |
| world_block | api_world_block | plugin-load scenarios D and D2; plugin-api-contract | Live read and read-back after a plugin write; host tests cover exact/short/null buffers and missing/throwing providers. |
| world_biome | api_world_biome | plugin-load scenarios D and I; plugin-api-contract | Selected live positions plus exact/null buffer and missing/throwing provider checks. |
| world_set_block | api_world_set_block | plugin-load scenario D2; plugin-api-contract | Real client updates and read-back; host tests check null state and missing/throwing providers. |
| entities | api_entities | plugin-load scenario D3; plugin-entity-visitor-contract | Live listing includes player and summoned mob; host test exercises visitor contract and exception containment. Not every entity kind is independently covered. |
| inventory_get | api_inventory_get | plugin-load scenarios D4 and D4b; plugin-write-contract; plugin-native-item-use; plugin-native-consumable-use; plugin-api-contract | Live stack, empty, invalid player and consumption scenarios; host checks undersized output and provider failure. plugin-write-contract accepts every slot 0..40 and refuses -1/41 and a null output. D4b reads hotbar 8, main 35, chest armour 38 and offhand 40 and maps each to its player-menu slot. It also reads the same player slots through a crafting-table menu and a chest's 27-slot menu. Furnace, anvil, smithing table, stonecutter and enchanting table are still not separate read cases. |
| inventory_set | api_inventory_set | plugin-load scenarios D4 and D4b; plugin-write-contract; plugin-native-item-use; plugin-native-consumable-use; plugin-api-contract | Live queued writes, clearing, other-player session application and consumption; host checks missing/throwing providers. plugin-write-contract pins slot -1/41, negative counts, count 0, count at the item's cap, one above it, an unstackable item at 2, and unknown/air items. D4b writes armour and offhand in the player menu; while a crafting table is open, the offhand write resyncs the whole menu (no slot 45 update) while hotbar 0 maps to slot 37; while a chest is open, hotbar 0 maps to slot 54, main 9 to slot 27, and an armour write resyncs the whole menu. The equipment change reaches a second client. Furnace, anvil, smithing table, stonecutter and enchanting table are still not separate write cases. |
| entity_despawn | api_entity_despawn | plugin-load scenarios D5 and D6; plugin-api-contract | Live mob removal and player refusal; host checks missing/throwing providers. |
| entity_damage | api_entity_damage | plugin-load scenarios D5, D5b, D6, and D7; plugin-write-contract; plugin-api-contract | Live mob/player damage, queued application and death/loot; host rejects nonfinite/nonpositive damage before engine entry and checks provider failure. plugin-write-contract refuses entity ids <= 0 and zero, negative, NaN or infinite amounts, and answers NOT_FOUND for a well-formed hit on an absent id. D5b refuses a second equal hit inside the invulnerability window; D7 refuses damage to a dropped item as UNSUPPORTED. Damage-type, armour, enchantment and knockback combinations and every living entity type remain selective. |
| entity_teleport | api_entity_teleport | plugin-load scenarios D5, D6, and D8; plugin-api-contract | Live mob/player movement and snapshot velocity; host rejects nonfinite coordinates and checks provider failure. |
| entity_get | api_entity_get | plugin-load scenarios D8 and D9; plugin-api-contract | Live id lookup; host checks old/future struct output canaries, undersized/null outputs and provider failure. |
| data_dir | api_data_dir | plugin-c-abi; plugin-native-data-persistence; plugin-config-roundtrip | Live server persistence test restarts the server and reads plugin-owned data; config test uses the host directly. |
| config_string | api_config_string | plugin-load scenario C2; plugin-config-roundtrip | Live typed read plus host-level escaping, replacement, invalid input, and restart checks. |
| config_int | api_config_int | plugin-load scenario C2 | Live typed integer read and type replacement. |
| config_bool | api_config_bool | plugin-load scenario C2 | Live typed boolean read. |
| schedule_async | api_schedule_async | plugin-async-context; plugin-async-unload-isolation | Host tests check callback context and isolation when a plugin unloads. Blocking I/O behavior under real gameplay is not separately tested. |
| command_level | api_command_level | plugin-native-player-op-level-live; plugin-load; plugin-api-contract | Live operator gating; host checks malformed command names and slash/case normalization. |
| player_op_level | api_player_op_level | plugin-native-player-op-level-live; plugin-api-contract | Live operator queries and host provider failures. Identity and operator-file combinations remain selective. |
| world_time | api_world_time | plugin-load scenario D16; plugin-api-contract | Live read after write, plus missing/throwing provider results. |
| world_set_time | api_world_set_time | plugin-load scenario D16; plugin-api-contract | Live mutation/SetTime packet; host covers negative, zero and INT64_MAX input and provider failure. |
| world_weather | api_world_weather | plugin-load scenario D16; plugin-api-contract | Live clear/thunder reads plus missing/throwing provider results. |
| world_set_weather | api_world_set_weather | plugin-load scenario D16; plugin-api-contract | Live weather changes; host covers every weather enum, invalid modes and provider failure. Duration and live transitions remain selective. |
| player_message | api_player_message | plugin-load scenario D17; plugin-api-contract | Live named/two-client routing and absent player; host checks empty/null/oversized messages, exact 4096-byte limit and provider failure. |
| broadcast | api_broadcast | plugin-load scenario D17; plugin-api-contract | Live one/two-client routing and count; host checks message bounds and provider failure. |
| player_count | api_player_count | plugin-load scenario D17; plugin-api-contract | Live one/two-player count, plus missing/throwing provider results. |
| player_set_gamemode | api_player_set_gamemode | plugin-load scenario D18; plugin-api-contract | Live queued creative/survival packets; host covers all four valid modes, invalid values and provider failure. |
| player_set_health | api_player_set_health | plugin-load scenario D18; plugin-api-contract | Live queued health/client state and absent player; host covers positive bounds, nonfinite/nonpositive/out-of-range input and provider failure. |
| player_set_food | api_player_set_food | plugin-load scenario D18; plugin-api-contract | Live queued food/saturation; host covers food bounds, invalid food/saturation and provider failure. |
| entity_find | api_entity_find | plugin-load scenario D19; plugin-api-contract | Live player/mob/missing-name lookup; host covers bounded old ABI output and invalid/provider failure cases. Duplicate-name selection remains selective. |
| config_set_string | api_config_set_string | plugin-load scenario C2; plugin-config-roundtrip | Live config mutation plus host-level escaping, invalid input, replacement, and persistence checks. |
| config_set_int | api_config_set_int | plugin-load scenario C2; plugin-config-roundtrip | Live typed mutation plus host-level persisted integer write. |
| config_set_bool | api_config_set_bool | plugin-load scenario C2; plugin-config-roundtrip | Live typed mutation; host fixture checks rejection of an invalid boolean value. |
| permission_register | api_permission_register | plugin-native-permissions-live; plugin-registration-lifecycle; plugin-permission | Live permission registration and lifecycle-only registration; host tests cover invalid/duplicate nodes and malformed permission-file rejection. |
| player_has_permission | api_player_has_permission | plugin-native-permissions-live; plugin-permission | Live allow/deny, unknown nodes, UUID-over-name per-node precedence, case-insensitive names and UUID keys, registered defaults, cross-session lookup/disconnect cleanup, unchanged-config restart and the ops gate. Offline case variants retain distinct UUIDs. Online/proxy identity paths remain untested. |
| command_permission | api_command_permission | plugin-native-permissions-live; plugin-registration-lifecycle; plugin-api-contract | Live access and registration lifecycle; host checks malformed command names and slash/case normalization. |
| command_suggestions | api_command_suggestions | plugin-load; plugin-registration-lifecycle | Live command-tree parsing checks static alternatives and dynamic suggestions, including fallback, handled-empty, error, throw, and malformed output. |
| command_tree | api_command_tree | plugin-command-tree; plugin-load | Formal literal/argument nodes carry permission requirements and typed parser metadata; focused contracts and live tree/dispatch assertions cover the documented native shape. |
| config_json | api_config_json | config-document; plugin-config-roundtrip; plugin-config-retirement | RFC 6901 reads of root/nested values round-trip through JSON or bounded TOML documents; bounded output and borrowed-string retirement are checked. |
| config_set_json | api_config_set_json | config-document; plugin-config-roundtrip | Nested replacement preserves int64 values and chosen format across restart; invalid pointers/JSON, dual-format refusal, failed writes and malformed reload recovery are checked. TOML supports the documented bounded subset. |
| inventory_stack_get | api_inventory_stack_get | native-stack; native-frost; plugin-stack | Bounded component-bearing snapshots, canonical item/enchantment validation and revisions are exercised against real inventory state. Enchantment levels 1..255 describe codec capacity, not survival applicability or maximum levels. |
| inventory_stack_replace | api_inventory_stack_replace | native-stack; native-frost; plugin-stack | Queued replacement validates components and expected revision before authoritative application; live menu/equipment synchronization and restart persistence are checked. |
| inventory_stack_status | api_inventory_stack_status | native-stack; native-frost; plugin-stack | Bounded owner receipt polling distinguishes pending/applied/rejected replacement; deterministic host checks cover disconnect/unload cancellation. |

## Live event trigger matrix

Host-envelope checks in plugin-api-contract cover every declared event with listener mutation, failure and cancellation isolation. The following independent gameplay/lifecycle assertions establish that each event is also reached by the server. These are concrete paths, not exhaustive coverage of every item or damage source.

| Event | Live test | Meaningful assertion |
| --- | --- | --- |
| SERVER_START | plugin-load | The greeter observes server start before a client joins. |
| SERVER_STOP | plugin-load scenario F | The stop callback precedes disable/unload. |
| TICK | plugin-native-item-use | A native tick observer runs in the real server. |
| PLAYER_CHAT | plugin-load scenario B | Cancelled chat is observed but not broadcast. |
| PLAYER_JOIN | plugin-load | The callback sees a live player snapshot and sends the welcome reply. |
| PLAYER_LEAVE | plugin-load scenario F | The callback sees the departed player absent from the registry. |
| BLOCK_PLACE | plugin-load scenario K | Allowed placement changes cell/stack; veto preserves both. |
| BLOCK_BREAK | plugin-load scenario K | Allowed digging removes the cell; veto retains it. |
| ITEM_USE_ON | plugin-load scenario L; plugin-native-item-use | Bucket pickup/placement and TNT priming apply or roll back according to cancellation, including item wear. |
| ITEM_USE | plugin-native-item-use; plugin-native-consumable-use | Real snowball and golden-apple packets produce item payloads, consumption and modeled effects. |
| ENTITY_DEATH | plugin-load scenario D7 | Lethal native mob damage produces death payload, loot and orbs. |
| PLAYER_DEATH | plugin-load scenario D6 | Queued lethal player damage produces the victim death payload. |
| PLAYER_DAMAGE | plugin-native-player-damage; native-frost | Cancellation, listener failure, plugin/environment-source damage, lethal damage and player-fired arrow attribution are checked through client sessions. |

## Gaps that prevent a 100% claim

1. No independently maintained PlusMC native publisher artifact is available. Signed catalog tests use locally generated packages. Repository examples and fixtures establish behavior of this implementation against its own tests, not compatibility with external plugin authors.
2. The API calls above have executable exercise, but API contracts are not fully enumerated across all error codes, invalid inputs, entity kinds, menu states, timing races, or supported server configurations. The inventory slot/count/item and entity-damage id/amount cases are enumerated by `plugin-write-contract`. `plugin-load` D4b/D5b/D7 covers the player, crafting-table and chest menu mappings, the invulnerability refusal and a non-living item refusal. A dead-but-present mob, a departed player's queue failure and the furnace/anvil/smithing/stonecutter/enchanting menus are not exercised. The remaining calls and branches still rely on the named scenarios rather than an exhaustive matrix. The test inventory is not a proof that every documented branch passes.
3. Native live execution on Windows has no inspected passing run tied to this revision in this checkout. CI configuration, portable compiler runners and retained artifacts enable that verification; source support and configured steps alone do not establish it.
4. The retained historical ABI run uses a current-header C11 module guarded by host-table size against a separately built 2026-11-11 host (commit 50834316029a66fe2908f16c445e193cfe6f5876) and the current host. It checks missing slots on the prior host, calls config_set_json and config_json on the current host and runs a prior-header build against the current host. All three cases exercise a real command and ordered lifecycle. This is local retained-build evidence, not signed-release provenance or every cross-release combination; see docs/evidence/native-historical-abi/historical-abi.json.
5. All thirteen declared event envelopes have host-boundary contract checks, including listener failure and cancellation isolation. The live-trigger matrix above maps each event to a gameplay or lifecycle assertion. Items, worlds and gameplay combinations remain selective.
6. The live multi-plugin test covers dependencies, command/chat dispatch and safe unload/reload refusal for two repository fixtures. ABI 1 has no general plugin-to-plugin service lookup, and this is not evidence for arbitrary third-party plugin interaction.
7. Reload stages a replacement before retiring the installed plugin. plugin-native-reload-preflight covers preflight rejection, invalid images/descriptors, on_load refusal, on_enable exception, dispatch barriers and successful same-path binary replacement. This preserves host registrations on candidate failure; arbitrary lifecycle writes to shared data, world state or external systems cannot be rolled back. The server runs each module in a worker process. plugin-native-worker and plugin-native-worker-smoke exercise entry exit, abort, timeout, queued callback retirement and peer survival; plugin-native-worker-hooks proves a hook's child process dies when the hook times out and when the worker is cancelled at shutdown. In-process embedded hosts lack that boundary. Workers retain the server user’s OS privileges.

## Reproduction

Use tools/native_acceptance.py and the exact build/test commands recorded in PLUGIN_ACCEPTANCE.md. The current retained gate report is docs/evidence/native-acceptance-current/report.json; its required test results, process return codes and source fingerprints establish the checked revision and test scope. Keep the broader compatibility matrix status PARTIAL until the external-artifact, platform, broader cross-release and gameplay gaps above are closed or explicitly removed from the supported profile.

The focused 2026-12-12 permission run passed plugin-permission and plugin-native-permissions-live (2/2); docs/evidence/native-permissions-live.json records six live runs and 220 assertions. This supports the UUID/name coverage row above without extending it to online/proxy authentication.

The focused 2026-12-12 write-contract run passed plugin-write-contract on the direct engine calls. The same day's extended plugin-load, including D4b (armour/offhand, the open crafting menu and the open chest menu), D5b (invulnerability and unchanged health) and the non-living item in D7, passed end to end. These are focused runs, not the full native acceptance selection.
