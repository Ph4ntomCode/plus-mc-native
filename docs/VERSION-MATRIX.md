# +MC — Version & Protocol Matrix

Ground truth tables for the version-support architecture in [`PLAN.md`](PLAN.md).

Sources: PrismarineJS `minecraft-data` (`data/pc/common/protocolVersions.json`), minecraft.wiki
"Protocol version", Mojang version manifest (`piston-meta.mojang.com`), Mojang "new version
numbering" announcement (Dec 2025). Verify against `version.json` inside any specific jar
before building for it — this table lists **releases only** (no snapshots/pre-releases).

## 1. The ladder (release versions)

"Latest patch of an era" — same protocol numbers span multiple minor releases. `dv` =
data version (from `version.json`; shown where verified, `—` = look up per jar).

| MC version | Protocol | dv | Era / why it matters to us |
|---|---|---|---|
| 1.8 – 1.8.9 | 47 | — | Oldest target. PvP client island. Numeric IDs. Protocol 47 is ancient (pre-flattening, pre-combat-update). |
| 1.9 – 1.9.4 | 107–110 | — | Combat Update. |
| 1.10 – 1.10.2 | 210 | — | — |
| 1.11 – 1.11.2 | 315–316 | — | — |
| 1.12 – 1.12.2 | 335–340 | — | Famous plugin island (modded/legacy era). Last "old world" before the Flattening. |
| 1.13 – 1.13.2 | 393–404 | — | **The Flattening**: numeric → namespaced block/item IDs. Biggest content-mapping cliff in the whole ladder. |
| 1.14 – 1.14.4 | 477–498 | 1952–1976 | Village & Pillage. |
| 1.15 – 1.15.2 | 573–578 | 2225–2230 | — |
| 1.16 – 1.16.5 | 735–754 | 2566–2586 | Nether Update; dimension codec; 1.16.5 = plugin island. |
| 1.17 – 1.17.1 | 755–756 | 2724–2730 | Caves & Cliffs part 1. |
| 1.18 – 1.18.2 | 757–758 | 2860–2975 | World height → y −64…320; chunk/section format change. |
| 1.19 – 1.19.2 | 759–760 | 3105–3120 | Wild Update; **chat signing** (1.19.1); deep dark. |
| 1.19.3 – 1.19.4 | 761–762 | 3218–3337 | — |
| 1.20 – 1.20.4 | 763–765 | 3463–3700 | Trails & Tales; 1.20.1 = plugin island. |
| 1.20.5 – 1.20.6 | 766 | 3837–3839 | **Data components** replace raw NBT item data — major semantic break for item translation. |
| 1.21 – 1.21.11 | 767–774 | 3953–4671 | Tricky Trials onward; heavy release cadence (1.21.2…1.21.11 within a year). |
| 26.1 – 26.1.2 | 775 | 4786–4790 | **Year-based numbering begins** (Jan 2026). |
| 26.2 | 776 | 4903 | Previous stable. |
| **26.3** | **777** | **5023** | **Current latest stable (canonical target).** |
| 26.4 | (snapshots: 0x40000…) | snapshot-only | **Not released.** Snapshots use synthetic protocols and are unsupported until a release publishes its protocol. |

Dev-build protocol numbers since `1.16.4-pre1` are synthetic integers `≥ 0x40000000`
(1073741824) so they never collide with releases — +MC ignores dev builds entirely.

## 2. Translation tiers (client support order)

Design: one canonical simulation (latest stable) + per-tier data-driven translation toward
each older client. Rolled out newest → oldest (§11, Phase 9).

| Tier | Clients | Main translation work | Rough size |
|---|---|---|---|
| T0 | 26.1–26.3 (775–777) | 777 canonical; 775/776 login/configuration and translated entry (own config, real terrain, block/item/entity ids, inventory, placement/breaking, drops/pickup, nearby mobs, range-gated bidirectional canonical/translated player visibility with full reverse synched data and equipment, canonical-player synched data/equipment, movement, chat) | S–M |
| T1 | 1.20.5 – 1.21.11 (766–774) | Packet ID deltas; item component NBT evolution; minor registry drift. Status for all; 1.21.11 login/configuration and 774 play entry (translated terrain, movement, chat, inventory, placement/breaking, drops/pickup, nearby entities) landed; component patches and full metadata pending | S–M |
| T2 | 1.19.4 – 1.20.4 (762–765) | Pre-1.20.5 protocol split; item data NBT (pre-components) | M |
| T3 | 1.19 – 1.19.2 (759–760) | Chat signing era; 1.19.1 changeover | M |
| T4 | 1.18 – 1.18.2 (757–758) | Chunk/section encoding differs (height) | M |
| T5 | 1.16.5 – 1.17.1 (754–756) | Registry/dimension codec changes | M |
| T6 | 1.14 – 1.16.4 (477–754) | Combat-era content; many block/item additions to map | L |
| T7 | 1.13 – 1.13.2 (393–404) | **Flattening**: full numeric↔namespaced content maps | L |
| T8 | 1.9 – 1.12.2 (107–340) | Pre-1.13 world + content; 1.12.2 plugin-island era | L |
| T9 | 1.8 – 1.8.9 (47) | Oldest protocol; PvP-era content maps; special movement/combat client behavior | XL |

The exact mapping tables per tier are *generated* by diffing registry/data dumps of that era
against modern data (the `vanilla-data` tool in §7 of PLAN.md extracts any version's data and
can diff two versions). Protocol-identical minors (e.g. 1.21 and 1.21.1 both = 767) share a
tier; only their *data* versions differ, which matters for world import, not for client
translation (clients announce protocol numbers only). For pre-1.13 eras there are no JSON
registries in the jar, so numeric-ID content tables come from community data (PrismarineJS
`minecraft-data`), which tracks per-version block/item numeric IDs.

## 3. Big semantic breaks (translation cheat sheet)

Used to scope §5.2 "semantic mapping" per tier:

- **1.8 → 1.12.2:** no flattening yet; block/item numeric IDs; pre-combat-update movement &
  combat on the wire.
- **1.13 (Flattening):** numeric → `namespace:name` for blocks, items, entities, effects, …
  Old↔new ID tables are the single biggest data artifact in the project.
- **1.16:** Nether dimension codec; `dimension` NBT moves to registry data.
- **1.18:** world height −64…320; section count and chunk NBT change.
- **1.19/1.19.1:** secure chat (message signing) introduced; pre-1.19.1 clients can't sign.
- **1.20.5:** **data components** — item data is no longer a free-form NBT blob; translating
  old item NBT → components (and new components → what an old client can render) is required
  from T2 upward.
- **26.x:** new version numbering; content/mechanics drops continue at the same cadence
  (26.1 Tiny Takeover era, 26.2, 26.3 current) — each is a *data refresh* for us, not a
  rewrite (see §7 of PLAN.md). Server downloads are **bundler jars** (real server nested at
  `META-INF/versions/<ver>/server-<ver>.jar`) — verified on 1.21.11, 26.2 and 26.3.
- **Data layout drift within 1.21.x (observed):** by 1.21.11 the built-in datapack already
  differs from the 1.21.4-era layout (`loot_tables`/`advancements` → `loot_table`/`advancement`,
  new `datapacks/`, `dialog`, `timeline` trees). Consequence: never hardcode data paths — read
  the extracted tree (§7).

## 4. Maintenance process per Mojang release

1. Run `vanilla-data` for the new version → new dataset + `version.json` (protocol/dv).
2. Diff vs previous → machine-readable "content delta" report.
3. Update canonical simulation for mechanic changes (Parity Suite names them).
4. Add/adjust translation maps for any tier where the delta crosses a tier boundary.
5. Bump canonical target; ship data refresh (no code rewrite by design).
