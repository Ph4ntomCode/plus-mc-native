# +MC premium server — seed 1

A real-terrain overworld generated from **seed 1**, served with **online-mode**
(premium) authentication.

## Connect

| | |
|---|---|
| Version | **Minecraft 26.3** (protocol 777) |
| Address (this machine) | `127.0.0.1:25565` |
| Address (LAN) | `192.168.1.242:25565` |
| Spawn | `138, 68, 128` (stony shore; the first dry land the generator finds) |
| Auth | Mojang session server — a paid/premium account is required |

Mojang's session endpoint is reachable from this machine (`hasJoined` answered
HTTP 204), so a real client can authenticate. For players outside the LAN,
forward TCP **25565** to this machine in the router; the server itself binds
`0.0.0.0:25565`.

## Start / stop

```bash
./premium-server/start.sh          # foreground; Ctrl-C (SIGTERM) stops cleanly
```

The launcher passes `--worldgen 1`, `--config-dir premium-server`,
`--accept-eula` and the metrics flags. Everything else (`online-mode`,
`server-port`, `motd`, `max-players`, `gamemode`, `view-distance`) comes from
`server.properties`. Do **not** add `--offline-mode`: that is the cracked/LAN
path and removes the Mojang check.

Logs go where the launcher is redirected (the checked-in `server.log` is from
the currently running instance); per-window metrics land in `metrics.jsonl`.

## Important limit: the world is in memory

`--worldgen` worlds have no disk backing — there is no `level.dat` and no
region files. A restart regenerates seed 1 exactly (terrain, biomes, spawn) but
**player builds are lost**. Only `--world <dir>` persists. If you want a
survivable server, that persistence layer has to be built first; it is not a
config flag in this tree.

## Playing it without a 26.3 client

The launcher pins no version: with no `--version-name` it advertises the newest
extract under `data/vanilla/`, which is 26.3 (protocol 777). There is no 26.3
client installed here (the local `.minecraft` has 1.21.11 and Fabric 26.1.x), so
`tools/player_session.py` joins as a named player on a loopback instance of the
same binary and drives the real serverbound packets:

```bash
python3 tools/player_session.py build-buffy/src/plusmc premium-server/playtest Zaidrivaz
```

It walks, chats, breaks a block and places it back, and ray-casts first-person
frames from the chunks the client was actually sent (saved under
`premium-server/playtest/`). That instance runs `--offline-mode` on an
ephemeral loopback port, so the UUID it gets is the offline one
(`OfflinePlayer:<name>`); the premium server above is untouched and stays
Mojang-authenticated.

## What the terrain is

The served column is a vanilla **post-surface** chunk — the stage the checked-in
26.2 reference dumps record — built from noise, the biome multi-noise source and
the overworld surface rules, and checked block-for-block and biome-for-biome
against those dumps (`docs/WORLDGEN_PARITY.md`).

Those dumps are **26.2 ground truth only**: 26.3 reparameterized the noise
definitions (`base_amplitude` in place of the `amplitudes` array, with different
values), so the terrain here is checked against 26.2 and nothing has verified it
against 26.3. A
26.3 re-dump needs a mapped 26.3 server jar and a ported dump probe; the details
are in `docs/WORLDGEN_PARITY.md`.
Carvers, structures and decoration are not applied, so there are no caves,
ores, trees or villages yet. The spawn search skips open-water chunks and walks
up to 16 chunks (256 blocks) out, which is why seed 1's spawn is on the stony
shore rather than in the deep ocean at the origin.
