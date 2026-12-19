# Woodland launcher verification · December 13, 2026

This local Release build used Intel macOS 11.7.11 and a working tree based on
`4c20bd8ab1738098ed07dd9e3852fa9396730120`. [Executable and icon hashes](sha256.txt)
identify the tested package. The [previous installation report](../installed-resources.md)
records the earlier app and resource checks.

## Results

- [All 16 selected tests](tests.log) passed in 69.17 seconds. The packaged app
  passed strict local ad hoc signature verification and the inventory check.
- The packaged client opened a 960 × 540 Cocoa window using the installed 26.3
  profile. The automated test clicked Multiplayer and sent Escape twice in the
  same window, then presented the title on frame three. The fresh client index
  contained only `26.3/cache.json`. The resource scan checked 3,401 project files
  against reserved paths and 61,517 digests from installed profiles without a match.
- The packaged launcher passed the UI tests. The desktop action driver ran the
  packaged engine and client against a loopback server and synthetic game data.
  It installed a required signed pack, refused to play after the installation
  was moved, then joined after restoration. The client displayed `Pack: hi` and
  rendered nine chunks, 216 sections and 39,562 triangles. Removal succeeded.
- Account tests used simulated service replies and a real encrypted packet round
  trip. The desktop test passed a synthetic identity to the engine and client
  over a private pipe with an offline server. It also covered cancellation,
  session expiry, sign-out and refusal to use a custom client for online play.

## Captures

The packaged launcher rendered [Home](home.png), [Profile](profile.png) and
[Settings](settings.png) at 1120 × 760. The desktop driver rendered
[Servers](browser.png) and [Mods](mods.png) on the same 900 × 580 SDL window.
These captures contain original launcher artwork and local example server details.

## Reproduction

Follow the [build and test steps](../../../LAUNCHER_UI.md#build-and-verify) first.
Use a macOS desktop session with an installed game profile and loopback networking.

```sh
mac="$PWD/dist/woodland/PlusMC.app/Contents/MacOS"
work="$(mktemp -d)"
SDL_VIDEODRIVER=cocoa SDL_AUDIODRIVER=dummy "$mac/plusmc-client" --window --launcher-menu --launcher-settings "$work/launcher.toml" --frames 3 --multiplayer-smoke --cache "$work/index"
find "$work/index" -type f
python3 tests/launcher_ui_test.py "$mac/plusmc-launcher"
python3 tests/launcher_actions_test.py build-13b/plusmc-mod build-13b/greeter.so build-13b/src/plusmc "$mac/plusmc-launch" build-13b/plusmc-launcher-actions-test "$mac/plusmc-client"
SDL_VIDEODRIVER=dummy build-13b/plusmc-launcher-actions-test --browser-frames "$work" "$work"
python3 tools/check_game_resources.py --version 26.3 --version 26.2 --version 1.21.11
```

## Open checks

Live Microsoft sign-in and online-mode joining require a registered PlusMC
application ID and an authorized test account. This run used injected SDL events
and supplied the native file picker callback result. Manual picker interaction,
Windows and [independent native mod acceptance](../../../PLUGIN_ACCEPTANCE.md)
remain outside this result. The resource scanner has the [same limits](../installed-resources.md#limits)
as in the previous run.
