# Phase-1 manual acceptance runbook

Everything machine-verifiable in Phase 1 is covered by the automated suite
(`ctest`: `vanilla-data-smoke`, `status-ping`, `login-plugin`, `join`,
`join-online`, `join-online-tls`) plus live wire captures against a vanilla
server — the committed captures are 26.2-era, while the served version is 26.3.
These manual checks cover what only a **real client** and, for the premium flow,
**Mojang's live session server** can confirm. Run them once per supported
release before declaring Phase 1 complete, and again after any protocol- or
login-affecting change.

What the two online tests do and do not pin, so this runbook is only asked for
what it is for: `join-online` drives the whole premium flow (RSA handshake,
AES/CFB8 stream, Login Success with the profile, configuration, play) against a
**stubbed** session server on a plain-HTTP URL, and checks the auth digest it
was queried with; `join-online-tls` stands up an HTTPS stub with a self-signed
certificate and requires the lookup to be **refused** before its handler is
reached, which is what pins the certificate/host-name verification. Neither can
prove that Mojang answers a *real* digest, that a real client renders the skin,
or what the client shows its player — that is what section B is.

## Automated real-client smoke

The join/configuration path is also checked by an opt-in CTest that drives a
real client, not a synthetic socket:

```bash
# The T0 arm is a *translated* client, so its jar is a 26.1/26.2 (775/776) one;
# a 26.3 jar is the canonical arm below, not this one.
PLUSMC_CLIENT_JAR=/path/to/client-26.2.jar \
  ctest -R real-client-smoke --output-on-failure
```

This jar must be 26.1-26.2 (protocol 775/776); the test reads its own
`version.json` and turns a 26.3 jar away with "only 26.1.x/26.2 (775/776) are
supported". Mojang libraries are looked up under
`data/vanilla/_cache/real-client/<version>/libraries` (override with the
script's `--libraries`/`--natives`). Without `PLUSMC_CLIENT_JAR` (or the
script's `--client-jar`) the test reports **Skipped**; with a supplied jar it
fails on an unreadable/unsupported jar, missing libraries, or a client that
disconnects before the settle period ends. It does not replace the manual
checks below.

Supplying a 26.3 jar as well switches to the two-client arm:

```bash
# The 26.1/26.2 T0 client beside the canonical 26.3 (777) one.
PLUSMC_CLIENT_JAR=/path/to/client-26.2.jar \
PLUSMC_CANONICAL_CLIENT_JAR=/path/to/client-26.3.jar \
  ctest -R real-client-smoke --output-on-failure
```

The 26.3 client joins beside the 26.1/26.2 client. `--test-t0-visibility`
makes the translated session log the tracking pair in both directions, then
move itself out of range and back. The test requires both pair bits set before
the move, both clear while out of range, and both set again after the return,
with both real clients still connected. The 26.3 library tree is read from
`data/vanilla/_cache/real-client/26.3/libraries` by default
(`--canonical-libraries`/`--canonical-natives` override); it is a cache, not
repository content.

Coverage so far is all four T0 releases: 26.1, 26.1.1 and 26.1.2 (protocol
775) and 26.2 (protocol 776) were each launched and stayed in play. The 26.1.x
releases share the 775 wire profile but have separate client jars and captured
configuration assets; each also runs through the synthetic `t0-config` test.
The test is opt-in — without `PLUSMC_CLIENT_JAR` (or `--client-jar`) it skips
rather than exercises a client.

## Prerequisites

- A real Minecraft client matching the served protocol. Phase 1 targets 26.3
  (protocol 777). The server reports `--version-name` / `--protocol`; the
  launcher must allow the version (a modded/vanilla 26.3 install). A 26.1/26.2
  client still joins as a translated T0 session, which is what the smoke above
  uses.
- For the premium flow: a **paid** Minecraft account (cracked/offline
  accounts cannot complete Yggdrasil auth) and network access to
  `sessionserver.mojang.com:443`.
- A built `plusmc` binary: `cmake -S . -B build && cmake --build build -j`.

## A. Offline flow (no account needed)

1. **Start** (premium is the default — add `--offline-mode` for LAN/cracked):
   ```bash
   build/src/plusmc --host 127.0.0.1 --port 25565 --motd "acceptance" --offline-mode
   ```
   Wait for `listening on 127.0.0.1:25565`.

2. **Multiplayer join**: add `127.0.0.1:25565` as a server. Expect:
   - Server list ping shows the MOTD, correct version name (26.3),
     and 0/20 players.
   - Join lands you **in-game** (empty void world) with no errors.
   - You can open chat and send a message (chat relay is exercised by the
     automated suite; confirm the client accepts it without "unknown packet"
     spam in `--debug` logs).

3. **Presence (two clients)**: launch a second client with a different
   username and join.
   - Tab list shows **both** players.
   - Each client sees the other **spawn in-world** at their join position.
   - Walk one player around: the other sees live movement with no
     teleporting/snapping (i16 rel-move path) — except when a large jump
     legitimately teleports (0x23).
   - Disconnect one: the other sees the player despawn and leave tab.

4. **Idle stability**: leave a client idle in-game for **10+ minutes**.
   - No timeout/disconnect (keep-alive path); wiggle the mouse occasionally
     to confirm rotation-only packets are accepted.
   - The server stays responsive to new joins.

5. **Clean shutdown**: Ctrl-C the server. Expect the log's `shutting down` /
   `bye` and exit code 0. (SIGTERM: `kill <pid>`.)

### Check off when
- [ ] Ping/status renders correctly
- [ ] Offline join reaches play with no client errors
- [ ] Chat is accepted and relayed (two clients)
- [ ] Tab list + in-world spawn both ways (two clients)
- [ ] Movement relays live without desync
- [ ] Leave/despawn handled cleanly
- [ ] 10-minute idle stay + fresh joins still work
- [ ] Ctrl-C / SIGTERM exit is clean (0)

## B. Premium flow (paid account, online mode)

Online mode is the default, so no flag is needed; the server rejects any client
with a different protocol version, which is why this section needs a 26.3
(protocol 777) client specifically — a 1.21.x, 26.1 or 26.2 client is turned away
at the handshake with `unsupported protocol version <n>` in the log.

1. **Start** (premium is now the default — just omit `--offline-mode`):
   ```bash
   build/src/plusmc --host 127.0.0.1 --port 25565 --motd "acceptance online"
   ```
   Expect `online mode: enabled` in the log. The lookup against
   `sessionserver.mojang.com` is HTTPS with the certificate chain and host name
   both verified (the system CA store), bounded at 10 s for the connect and for
the request: a session server that is unreachable and one that accepts the
   connection and then goes quiet both fail the login the same way, with
   `cannot reach the session server (...)` in the log and
   "Authentication servers are unreachable. Try again later." in the client.

2. **Join with the premium account**. Expect:
   - The encryption handshake completes (log: `login: <name>
     (authenticated via Yggdrasil)` — this confirms Mojang accepted the
     `hasJoined` digest, the one path the stub test cannot fully prove).
   - You reach play in-game.

3. **Skin**: press F5 / open the inventory or tab. Your character should
   render with your **real skin** (textures property from the profile is
   replayed in the tab-list entry).

4. **Wrong-account sanity** (optional but valuable): join the same server
   from a **second, different** premium account — both accounts must appear
   separately with their own skins.

5. **Negative checks** (any offline/cracked client, or a client that fails
   auth):
   - A client that cannot complete the handshake is disconnected; an
     authenticated-but-rejected join (e.g. blocked via a future whitelist)
     shows the disconnect reason in-game.
   - `--debug` logs show the failure reason server-side.

### Check off when
- [ ] `authenticated via Yggdrasil` appears against the **live** session server
- [ ] Premium join reaches play (encrypted channel end-to-end)
- [ ] Real skin renders (textures property intact through Login Success + tab)
- [ ] Second premium account joins independently with its own skin
- [ ] Auth failure paths disconnect cleanly with the vanilla reason
- [ ] Day starts at dawn and **dusk/sunrise are visible**: the sky darkens as
      the clock passes 11867–13670 and brightens again over 22330–24000 (below,
      section C step 5, is the same check with commands and a frozen clock)

## C. Hosting panel + survival (Phase 2 milestone F)

1. **Layout a server root** the way a host does (a directory with the four
   files; the world is created for you), then start with just `--config-dir`:
   ```bash
   mkdir -p /tmp/host
   printf 'server-port=25565\nmotd=hosted by plusmc\nmax-players=4\ngamemode=creative\nwhite-list=false\nlevel-name=world\n' > /tmp/host/server.properties
   printf 'eula=true\n' > /tmp/host/eula.txt
   build/src/plusmc --config-dir /tmp/host
   ```
   Expect the log to advertise the file's motd/port and `serving world`,
   `/tmp/host/world/level.dat` to appear, and the world to survive a restart.
2. **EULA gate**: with `eula=false` (or no `eula.txt`) the server must refuse to
   start with the vanilla message; deleting `eula.txt` next to a
   `server.properties` should bootstrap one containing `eula=false`.
3. **Whitelist**: set `white-list=true` and add only your name to
   `whitelist.json`; a second account must be kicked at login with
   "You are not whitelisted on this server!" while the listed one joins.
4. **Ops**: add an `ops.json` entry for one name. A non-op's `/time query
   daytime` is denied with a permission message; the op's runs normally.
5. **Day/night**: the server advances the overworld clock at 20 TPS and
   re-syncs it about once a second, and the client's own sky is driven from that
   clock, so this is the dawn/dusk check as much as the clock check:
   - **Dawn**: `/time set 22000`, then wait a few seconds. Expect the sky to
     brighten through sunrise around 23000 (`daytime` 22000 → 24000 → 0 is the
     wrap); `/time query daytime` must rise past 0.
   - **Dusk**: `/time set 12000`, then watch the light go. Expect the sky to
     start darkening after 11867 and be full night by 13670.
   - **Noon / midnight**: `/time set noon` (`daytime` 6000) is the brightest
     sky, `/time set midnight` (18000) the darkest; underground, the light
     level should follow (a crop under open sky stops growing at night, which
     is the same `sky_darken` term).
   - **The freeze knob**: `PLUSMC_DAY_CYCLE=0` must hold the clock still —
     `/time query daytime` stays where it was set, and the sky stops moving. A
     server started without it must move on its own (compare
     `/time query daytime` a minute apart).
6. **Drops**: in survival with a wooden pickaxe, break stone → cobblestone
   drops as an item entity; break it bare-handed → nothing. Break dirt
   bare-handed → dirt. Give yourself a diamond pickaxe and break obsidian →
   obsidian drops. Walk over a drop → it flies into your inventory
   (`take_item_entity`, then the hotbar resync); a just-broken block refuses
   for its ten-tick pickup delay first. Drop two of the same stack near each
   other → they merge into one entity.

### Check off when
- [ ] `server.properties` values are honoured (and a CLI flag overrides one)
- [ ] `eula=false` refuses to start; deleting the file bootstraps it
- [ ] Non-whitelisted name is kicked, listed name joins
- [ ] Non-op is denied commands, op is allowed
- [ ] Sky advances; `PLUSMC_DAY_CYCLE=0` freezes it
- [ ] Stone drops cobblestone to a pickaxe only; leaves drop a sapling
- [ ] A drop is collected by walking over it, and two alike drops merge

## D. Advancements (Phase 4 milestone N)

Advancements are one place where only a real client shows the result: the server
sends the tree and the client draws the toast.

1. **A fresh join shows nothing.** Open the advancement screen (Esc →
   Advancements, or L on most keybinds). Expect an **empty** screen: the tree is
   not pushed at login the way the recipe book is, so a new player has nothing
   visible until something in it is done. (The first packet that has anything to
   say carries the `reset` bit that drops a stale copy.)
2. **Craft a crafting table.** This completes the one advancement the **tick**
   trigger owns, `minecraft:recipes/decorations/crafting_table` — a
   *display-less* node, so expect **no toast**; it is the recipe tree's plumbing
   (its reward unlocks the recipe), and its own two criteria are the OR of
   `has_the_recipe` and `unlock_right_away`. The screen stays empty.
3. **Mine a stone block with a pickaxe.** Expect the **Stone Age** toast
   (`advancements.story.mine_stone.title`) and, on the screen, the story branch:
   `story/root` and the nodes within two generations of the one you earned.
4. **Breed a pair.** Summon two cows, feed each a wheat, and wait. Expect the
   breeding advancement (`advancements.husbandry.breed_an_animal.title`) for the
   player who did the feeding — the cause is the feeder, not the mob — and the
   `animals_bred` counter rising on the statistics screen. A second cow of the
   same kind in the area is what it takes; the advancement is awarded on the
   birth tick.
5. **Give yourself a netherite hoe** (`/give <you> minecraft:netherite_hoe`).
   Expect the **Serious Dedication** *challenge*
   (`advancements.husbandry.netherite_hoe.title`) — a challenge's frame differs
   from a task's — and **100 experience points**, the advancement's reward
   (never as orbs).
6. **Kill a mob.** Expect the kill advancement plus
   `advancements.adventure.root`.
7. **The tab round-trip.** Click a branch's tab, close the screen, and reopen
   it. The server answers `select_advancements_tab` only when the selection
   actually changed (visible in `--debug`), and reopening keeps the tab.
8. **Restart on the same world.** Earn something (step 3 or 4 is the cheapest),
   stop the server, start it again with the same `--world`, and rejoin under the
   same name. Expect the tree you left: the same nodes, the same counts (a
   partially-done advancement still reads `1/26`, not `0/26`), and the same
   obtained times — the first packet after the join is a `reset` carrying
   everything the restored progress shows. The file is
   `<world>/advancements.dat`; deleting it starts a fresh tree, and a *different*
   name on the same world starts fresh too (the store is per player). Progress
   earned while the server runs is written by the autosave and again on
   shutdown, so a crash costs at most the time since the last autosave.

### Check off when
- [ ] A fresh join shows an empty advancement screen (nothing is pushed at login)
- [ ] Crafting a table completes its display-less node and shows no toast
- [ ] Mining stone earns Stone Age and reveals its branch
- [ ] Breeding a pair earns the breeding advancement for the player who fed them,
      and `animals_bred` rises
- [ ] The netherite hoe gives the challenge and its 100 experience points
- [ ] A kill earns the kill advancements
- [ ] The advancement tab selection round-trips
- [ ] A restart on the same world hands the same tree, counts and times back,
      and `<world>/advancements.dat` is on disk

## E. Smithing table: armor trims (Phase 3 D + Phase 4 N)

A trim is another thing only a real client draws: the server carries the
`minecraft:trim` component on the armor stack, and the client turns it into the
trim texture on the worn piece and the trim's own tooltip lines. The automated
`trim` (unit) and `craft` (over the wire) tests pin those bytes; this is what a
player sees.

1. **Set up.** Give yourself the piece, a pattern, a material and a table:
   ```
   /give <you> minecraft:iron_chestplate
   /give <you> minecraft:bolt_armor_trim_smithing_template
   /give <you> minecraft:gold_ingot
   /give <you> minecraft:smithing_table
   ```
   Place the table and right-click it. The screen titles itself **Upgrade Gear**
   (vanilla's `container.upgrade`, sent as a translatable component, so a
   non-English client shows its own wording) and shows the three inputs —
   template, base, addition — above the result.
2. **Assemble the trim.** Template in the first slot, chestplate in the second,
   gold ingot in the third. Expect the **result slot** to show the *chestplate*
   (not the ingot) wearing the bolt pattern, and hovering it to add the trim's
   own tooltip lines under the item's: grey `Upgrade:`, then
   ` Bolt Armor Trim` and ` Gold Material` in the material's colour
   (`trim_pattern.minecraft.bolt` / `trim_material.minecraft.gold`, so a
   non-English client shows its own translation). The result is re-derived on
   every click that touches an input, so it is right before anything is taken.
3. **Wear it.** Take the result out: one template, the chestplate and one ingot
   are consumed, the cursor gets the trimmed chestplate, and its tooltip in the
   inventory reads the same. Equip it (or press F5): the armor renders with the
   **gold bolt trim**, on the worn layer and on the item icon.
4. **The same trim again derives nothing.** Put a template, the *same* trimmed
   chestplate and a gold ingot back in. The result slot stays **empty** (vanilla
   compares the new `ArmorTrim` with the one the base already wears) and nothing
   can be taken. That is the no-op, not a bug.
5. **A different material re-trims.** Swap the ingot for a copper ingot: the
   result comes back as the chestplate with the **copper** bolt pattern, and
   taking it replaces the trim (damage and enchantments ride along).
6. **A stored trim survives a restart.** Park the trimmed chestplate in a chest
   (or a barrel, or a shulker box), wait out an autosave (60 s by default, or
   `PLUSMC_AUTOSAVE_SECS`), stop the server, start it again and take the piece out:
   the tooltip and the worn render are still the gold bolt trim. The trim travels
   as vanilla's own NBT — `components: {"minecraft:trim": {material, pattern}}`,
   two resource locations — so a container written by a real server reads back
   too.
7. **The advancement.** The take runs vanilla's
   `ResultSlot.checkTakeAchievements` -> `awardUsedRecipes` ->
   `triggerRecipeCrafted` with the trim recipe's own id, so expect the
   **Crafting a New Look** toast
   (`advancements.adventure.trim_with_any_armor_pattern.title`) — flushed on the
   survival clock, so it can trail the click by a tick — and its node on the
   adventure branch. One trim is enough for this one: its eighteen criteria are
   a single OR group. The challenge above it,
   `trim_with_all_exclusive_armor_patterns`, needs all eight of its own patterns
   applied — a longer optional check:

   *Optional challenge:* trim one piece with each of rib, silence, snout,
   spire, tide, vex, ward and wayfinder (any material): expect **Smithing with
   Style** and its **150 experience**, never as orbs.

### Check off when
- [ ] The smithing table opens with its three inputs and an empty result
- [ ] Template + chestplate + gold ingot derives the trimmed chestplate
- [ ] Its tooltip carries `Upgrade:` and the material-coloured pattern name
- [ ] The worn piece renders the gold bolt trim
- [ ] An identical re-trim derives no result
- [ ] A copper re-trim replaces the gold one
- [ ] A trimmed piece parked in a chest is still trimmed after a restart
- [ ] The first trim earns Crafting a New Look
- [ ] (optional) All eight exclusive patterns earn Smithing with Style + 150 XP

## F. Regression triggers to re-run after any change

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure          # 222 tests
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-asan --output-on-failure
```

Plus a fuzz pass (CI `fuzz` job, or locally):
`cmake -S . -B build-fuzz -DPLUSMC_FUZZ=ON && cmake --build build-fuzz -j`

## Reporting

Record date, plusmc commit, client version, and pass/fail per checklist item
in the Phase-1 completion notes when filing the milestone. Keep a result log
here, one entry per section per run, so a later run can tell what a real client
has and has not looked at:

- **E. Armor trims** — 2026-10-11, `01de821` + the uncommitted armor-trim work:
  **not run (pending)**. The machine this step was added on has no 26.2 client
  profile (its launchers stop at 26.1.2 / 1.21.11), and the check is manual by
  design: `trim` and `craft` pin the component's bytes, `container` pins the NBT
  round trip behind step 6, and `container-gui` now pins the whole of it end to
  end without a client (an enchanted, damaged and trimmed piece and a
  custom-effect potion go over the wire into a chest, are read back by name out
  of the region file, and come back out of a restarted server) — but only a real
  client draws the trim tooltip, the trimmed armor and the screen's own title.
  Replace this entry with the outcome once the section is run.

- **B. Premium flow** — 2026-10-12, the uncommitted tree on top of `e3cca46`:
  **machine-verifiable half re-run; the real-client half is still pending**
  (no 26.2 client profile on this machine yet, and no paid account in the loop).
  What was checked, and how:
  * `ctest -R 'join-online|join-online-tls'`: 2/2 green. `join-online` drives
    the whole premium flow against a stubbed session server; `join-online-tls`
    (new) proves the https lookup refuses a self-signed session server before
    its handler is reached, and was red-checked (with verification off the
    impostor's 200 is accepted and the join reaches Set Compression instead of
    the disconnect) — that is the half a live account cannot show you.
  * **The live endpoint, queried for real**: `--online-mode` started with no
    `PLUSMC_AUTH_URL` and joined with an unjoinable name
    (`NobodyReal42`) sent a genuine `hasJoined` to `sessionserver.mojang.com`
    over verified TLS and got 204 — the client was disconnected with vanilla's
    `Failed to verify username!`. So on this machine the CA store loads, the
    chain and host name verify, and Mojang answers; a real premium join should
    not fail in the transport. (It also confirms reachability, which
    `--online-mode` needs.)
  * Day/dusk half of the same check: `ctest -R world_light` green
    (`sky_darken_for` at noon/night, both dusk keyframes, the wrap and the
    rain/thunder blends), and its keyframes were re-read from the pack's own
    `data/vanilla/26.2/data/minecraft/timeline/day.json`
    (`sky_light_level` 133/11867 → 1.0, 13670/22330 → 0.26666668, multiply,
    period 24000) — the client's own sky is driven by the SetTime clock those
    tests watch.
  * Still to do by hand, in section B above: the join itself, the skin, the
    second account, and the client-visible wording of the failure paths.
