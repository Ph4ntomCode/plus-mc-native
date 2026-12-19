# Launcher and installed resources, December 13, 2026

Tested on Intel macOS 11.7.11 using a Release working tree based on
`4c20bd8ab1738098ed07dd9e3852fa9396730120`. These results apply to the local
build. The [older report](README.md) covers a previous interface and app.

## Results

- [31 selected tests](installed-tests.log) passed in 109.57 seconds. A separate
  [advancement run](advancement-wire.log) passed in 58.06 seconds. The coverage
  ledger read the installed 26.2 jar directly. The advancement test read the
  matching installed advancement criteria. Neither used an extracted datapack.
- [Eight world generation and template tests](template-tests.log) passed in
  56.39 seconds. The installed 26.2 reader found 981 structures with 791,970
  blocks and 2,925 connectors, plus 16 fossils with 1,141 blocks. With an
  unavailable game root, [three ordinary suites](missing-game-tests.log)
  passed in 44.33 seconds. Template structures and fossils are omitted in that case.
- The [packaged client](current-assets.json) opened the title for two frames using Dawn's installed
  26.3 profile. The strict audit counted 16,743 distinct resources and 489,925,258
  bytes, with zero missing or skipped entries. The four-level atlas contained
  1,251 tiles. The RGB SHA-1 was `0c3c76a6c34f10aa726a89787951c852ef4f5d39`.
  The only file in the new client index folder was `26.3/cache.json`.
- With synthetic resources and a loopback server, the [desktop actions test](current-actions.log)
  launched the title without a destination, simulated the Multiplayer return
  and file selection, installed a signed pack, refused a missing installation,
  joined on request, displayed `Pack: hi` and removed the pack. The client
  processed nine chunks, 216 sections and 39,562 triangles.
- The [distributed Frost pack](current-frost.json) passed two joins with nine
  chunks each, one download and successful removal. Only the signed manifest
  and signature were in the 790-byte client pack. The server kept the native code.
- The local ad hoc signature passed strict verification. The bundle contained
  three executables, eight dynamic libraries, the original icon, a property
  list and signature metadata. The packager validates its inventory before
  publishing a new app. All ten [fox icon](fox.png) sizes survived a native
  encode and decode with identical RGBA pixels. Both launcher themes passed
  checks for the fox in the header.
- The project scan found no reserved paths or exact file matches against
  61,517 unique digests from installed 26.3, 26.2 and 1.21.11 profiles. CI
  runs the path check without requiring a game. The optional local comparison
  includes jar members, installed profiles, asset indexes and object digests.

## SHA-256 of the local build

| File in `dist/current/PlusMC.app/Contents` | SHA-256 |
| --- | --- |
| `MacOS/plusmc-launcher` | `3bad89adf17c9076d7dd4f209a8a643435477c0d1bf89f7da667c01efa6e5031` |
| `MacOS/plusmc-client` | `5e2421dca1449f842dd1ef6d1262cf170c0b9f1f856b4218a6838716217ff20e` |
| `MacOS/plusmc-launch` | `cc38d5cb9186ae9a23fe817e430f27d889f2af25406a38360e9959738fc689d3` |
| `Resources/AppIcon.icns` | `727a3a17c0c66744596d6c505297c658b52431313d912a5496ce927be1a4c67e` |

## Reproduction

After [building and packaging](../../LAUNCHER_UI.md#build-and-verify), run from
the repository root with the matching game versions installed and local server
protocol tables available. Use a fresh temporary index.

```sh
export SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy
mac="$PWD/dist/current/PlusMC.app/Contents/MacOS"
index="$(mktemp -d)"
python3 tools/vanilla_assets.py --strict --json --out "$index/audit"
python3 tools/check_game_resources.py --version 26.3 --version 26.2 --version 1.21.11
"$mac/plusmc-client" --window --launcher-menu --frames 2 --cache "$index/client"
"$mac/plusmc-client" --atlas-smoke --json --cache "$index/client"
find "$index/client" -type f
python3 tests/launcher_ui_test.py "$mac/plusmc-launcher"
python3 tests/launcher_actions_test.py build-13b/plusmc-mod build-13b/greeter.so build-13b/src/plusmc "$mac/plusmc-launch" build-13b/plusmc-launcher-actions-test "$mac/plusmc-client"
ctest --test-dir build-13b --output-on-failure -R '^(tier-coverage|mod-package|mod-package-persistence|block-texture-parity.*|item-texture-parity.*|block-geometry|asset-.*|vanilla-assets|vanilla-data-.*|world-mesh|world-stream|position-reconcile|block-shapes|world-interact|entity-stream|inventory-stream|container-stream|texture-source|launcher|launcher-flows|launcher-settings|launcher-servers|launcher-ui|client-window|launcher-actions|mods-advert|mod-package-install)$'
ctest --test-dir build-13b --output-on-failure -R '^advancement-wire$'
ctest --test-dir build-13b -j 3 --output-on-failure -R '^(worldgen-(feature|structure|loot)(-templates)?|installed-templates(-missing)?)$'
PLUSMC_MINECRAFT_DIR=/nonexistent/plusmc-missing ctest --test-dir build-13b -j 3 -R '^worldgen-(feature|structure|loot)$'
python3 docs/evidence/launcher-13b/frost_install.py build-13b/src/plusmc dist/current/PlusMC.app/Contents/MacOS/plusmc-launch dist/current/PlusMC.app/Contents/MacOS/plusmc-client dist/frost
```

## Limits

Local hashes verify consistency with installed metadata. They cannot establish
account ownership. The project check covers Git-listed regular files and direct
ZIP members, plus known layout array declarations in world generation sources.
It cannot establish the origin of arbitrary modified, embedded or nested
content. Five generators that used decompiled sources are disabled under
[the resource rule](../../../NOTICE.md#mojang-data). Their existing tables
remain available. Regeneration needs new read-only probes. No old user caches
were deleted.

The SDL dummy driver exercises rendering and event handlers. A physical display,
native file picker, optional Java client and Windows build remain unverified in
this run. See [plugin acceptance](../../PLUGIN_ACCEPTANCE.md) for independent
publisher, review and release compatibility requirements.
