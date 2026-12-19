# PlusMC desktop verification · December 13, 2026

The local app used a Cargo debug build of the Freya launcher and Release C++ helpers on Intel macOS 11.7.11. The working tree included uncommitted changes. The [SHA-256 record](sha256.txt) identifies the four tested executables and icon. The packaging inventory and strict verification of the local ad hoc signature passed.

## What passed

- [16 CTest checks and six Rust tests](tests.log) covered launcher actions, accounts, resource handling, signed packs, native launch arguments, lobby behavior and update verification.
- The packaged launcher opened both the native title screen and the in-game Multiplayer list in separate five-frame Cocoa runs at 960 × 540. The title run injected two Multiplayer clicks and two Escape events. Both runs returned cleanly. These checks invoked the launch code directly after capturing the pages.
- The client used the installed Dawn 26.3 profile with asset index 34. Its fresh index directory contained only `26.3/cache.json`. The [resource scan](resources.txt) checked 3,451 project files and 20 packaged files against reserved paths and 61,517 installed digests before adding this evidence. It found no matches. A separate temporary app containing a dummy jar and a file under `assets/minecraft` failed the scan as expected. Whole-file hashes cannot detect every transformation of game content.
- The packaged SDL mod manager passed its UI checks. The action test used a local server, a signed test pack, synthetic assets and a simulated file selection. Removing the test installation blocked Play and preserved the profile. After restoration, the packaged client displayed the pack greeting and rendered nine chunks with 39,562 triangles. Pack removal passed. In-game controller calls in this test use the build directory's engine.
- The simulated HTTP and WebSocket service exercised login, an event-driven refresh, friend requests, parties, invitation cancellation and acceptance, chat and outfit retrieval. The updater tests covered signature tampering, wrong product or target, downgrade, cross-origin URL, length and digest checks.

## Captures

[Home](home.png) · [Alternate background](alternate.png) · [Versions](versions.png) · [Browse](browse.png) · [Wardrobe](wardrobe.png) · [Lobby](lobby.png) · [Profile](profile.png) · [Updates](updates.png)

These are offline launcher captures. Live Microsoft sign-in and Poly+ remain unverified. The package lacks a registered Microsoft application ID, a production update channel and a release verification key. No live party, message, outfit change or production update was attempted. This local build has no distribution signing or notarization.

## Reproduction

Follow the [build and test instructions](../../../LAUNCHER_UI.md#build-and-verify). Run these commands from the repository root in a macOS desktop session with loopback access. The screenshot controls require the Cargo debug build. The full digest scan requires all three installed profiles. The project file count changes as evidence is added.

```sh
app="$PWD/dist/desktop/PlusMC.app"
mac="$app/Contents/MacOS"
work="$(mktemp -d)"
PLUSMC_SCREENSHOT_DIR="$work" PLUSMC_SMOKE_CLIENT=1 SDL_VIDEODRIVER=cocoa SDL_AUDIODRIVER=dummy "$mac/plusmc-home"
cat "$work/handoff.txt"
find "$work/index" -type f
python3 tests/launcher_ui_test.py "$mac/plusmc-launcher"
python3 tests/launcher_actions_test.py build-13b/plusmc-mod build-13b/greeter.so build-13b/src/plusmc "$mac/plusmc-launch" build-13b/plusmc-launcher-actions-test "$mac/plusmc-client"
python3 tools/check_game_resources.py --version 26.3 --version 26.2 --version 1.21.11 --bundle "$app"
```

To verify the original local artifacts, run `LC_ALL=C shasum -a 256 -c docs/evidence/launcher-13b/desktop/sha256.txt` from the repository root. A rebuild can have different executable hashes.
