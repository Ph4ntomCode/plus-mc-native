# Launcher and in-game Multiplayer verification · December 13, 2026

Local Release build on Intel macOS 11.7.11. The working tree had uncommitted
changes. Use the [executable and icon SHA-256 hashes](sha256.txt) to identify
the tested app. The [previous launcher report](../woodland/README.md) describes
the retired desktop server browser.

## Results

- [All 16 selected tests](tests.log) passed in 40.63 seconds. Strict local
  verification of the ad hoc macOS signature passed.
- The packaged client opened a 960 × 540 Cocoa window with the installed Dawn
  26.3 profile, index 34. The five-frame test sent two Multiplayer clicks and
  two Escape events. It returned to the title in the same window and exited
  successfully. The fresh index directory contained only `26.3/cache.json`.
- The resource scan checked 3,426 project files against reserved paths and
  61,517 digests from three installed game versions. It found no matches.
- The packaged launcher passed the UI suite, including theme persistence and
  rejection of the old desktop server controls. The action driver exercised
  Add, Edit, Delete, IPv6 entry, invalid port rejection, refresh and one-time
  connections. A rename retained the key. An address change cleared it.
- Two loopback servers offered a signed test pack. The driver cancelled an
  optional offer, then joined without the pack. A required offer blocked play
  until installation. The HTTP server received one download request. Moving
  the synthetic game installation blocked play and preserved the mod profile.
  After restoration, the packaged client displayed `Pack: hi` and rendered nine
  chunks, 216 sections and 39,562 triangles. Pack removal succeeded.
- The action driver uses its sibling build engine for in-game controller calls.
  Desktop actions and the synthetic identity handoff use the packaged engine.
  The driver supplies the file picker's result. Account service responses are
  simulated. Live Microsoft sign-in still needs a registered PlusMC app ID.

## Captures

The packaged launcher rendered [Home](home.png), [Activity](activity.png),
[Profile](profile.png), [Mods](mods.png) and [Settings](settings.png) at
1120 × 760 with temporary settings. Only original launcher artwork appears here.

## Reproduction

Follow the [build and test steps](../../../LAUNCHER_UI.md#build-and-verify).
Use a Mac desktop session with an installed game and loopback networking.
The final scan uses all three local versions listed below.

```sh
mac="$PWD/dist/canopy/PlusMC.app/Contents/MacOS"
work="$(mktemp -d)"
SDL_VIDEODRIVER=cocoa SDL_AUDIODRIVER=dummy "$mac/plusmc-client" --window --launcher-menu --launcher-settings "$work/launcher.toml" --frames 5 --multiplayer-smoke --cache "$work/index" && find "$work/index" -type f
python3 tests/launcher_ui_test.py "$mac/plusmc-launcher"
python3 tests/launcher_actions_test.py build-13b/plusmc-mod build-13b/greeter.so build-13b/src/plusmc "$mac/plusmc-launch" build-13b/plusmc-launcher-actions-test "$mac/plusmc-client"
python3 tools/check_game_resources.py --version 26.3 --version 26.2 --version 1.21.11
```
