# NOTICE

+MC (PlusMC) — Third-party data and attribution

The code in this repository is licensed as described in `LICENSE` (GPL-3.0 for the core) and
`LICENSE.PLUGIN-API` (MIT OR Apache-2.0 for the plugin API). **Third-party data is separate.**

## Mojang data

Minecraft resources belong to their respective owners. PlusMC borrows them
read-only from the user's own installed game or local server installation.
This rule covers the launcher, client, server, tools, tests, mods and releases.
Never download, copy, unpack to disk, commit or redistribute game code, jars,
textures, fonts, models, languages, sounds, datapacks or other game resources.
Read resources in place and decode in memory. Persist only references, integrity
metadata and independently generated compatibility information. An existing
extraction or cache is never a substitute for the installation.

Use original artwork and synthetic test fixtures. Keep mod content in the
mod's own namespace. See [the launcher guide](docs/LAUNCHER_UI.md) and
[server metadata reader](tools/vanilla-data/README.md).

The animal food, collision, entity tracking, mob and random tick generators that required decompiled sources are disabled. Keep the existing compatibility tables until read-only probes can replace those generators. Run `python3 tools/check_game_resources.py` to check the tree. Add `--version 26.3` to check for exact matches against that installed version.

## Other reference material

Protocol/version reference tables (e.g. PrismarineJS `minecraft-data`) are used as external
reference data for validation; they are not vendored. Consult their respective licenses if
any of their data is ever included in a release artifact.
