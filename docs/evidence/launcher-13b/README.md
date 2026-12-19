# Launcher and per-server installation on December 13, 2026

This is the earlier prototype snapshot. See [current launcher verification](installed-resources.md) for the redesigned app, title-first flow and read-only resource policy.

All ten selected tests passed in 37.07 seconds on Intel macOS 11.7.11 with a
Release build and SDL’s dummy video driver. The working tree included changes
on top of `4c20bd8ab1738098ed07dd9e3852fa9396730120`. The [report](report.json)
lists the test durations and SHA-256 digests of selected sources, executables,
packages and evidence collected after the run. The retained `ctest.log` and
`junit.xml` normalize local paths, the hostname and trailing whitespace. The [Content screen](content.png) is a
preview captured with SDL's dummy driver and synthetic server metadata using
the real Frost client pack digest.

## What ran

- The desktop test drove the launcher’s click handlers, supplied the file picker
  callback with a test public key, installed a signed required pack and rechecked
  it. Missing assets stopped Play and preserved the installed selection and
  last-played time. Restoring the synthetic asset cache allowed a retry. A
  wrapper forwarded the desktop arguments to the native client and limited the
  session to two 640 × 360 frames. The client joined a running PlusMC server,
  processed 9 chunks and 216 sections, rendered 39,562 triangles and reported
  `Pack: hi` from the signed WASM component. The HTTP server received one
  download across installation, rechecks and retries. Removal cleared the pack.
- CLI tests exercised optional and required offers, a changed revision,
  signature and catalog checks, revocation, cache repair, multi-package
  failures, cross-server isolation, failed first launches, rollback and removal.
  The installer test injected rename failures and checked recovery.
- A [pixel check](hud.json) verified all 420 foreground and background pixels
  of the P, h and i glyphs in a world frame using this same client and server.
- The [Frost install test](frost-install.json) inspected the required offer,
  checked the public key and archive, joined twice with the native client and
  removed the revision. Both sessions received nine chunks. The cache served
  the second join without a second download. The deterministic client export
  was 790 bytes and contained only `mod.json` and `mod.sig`. Frost's native
  module stayed on the server.
- The [delivery checks](delivery.json) used a previous local server build to
  offer the full 70,345-byte Frost package. The launcher refused it before
  making an HTTP request. The current server advertised the client export.
  A response one byte too long and a self-signed HTTPS certificate were both
  rejected. All three failures left the cache empty and no profile active.
- The separate [Frost gameplay test](frost.json) ran the signed sample against
  this server build. Protocol clients checked five items, damage abilities,
  cooldowns, lookalike rejection and saved equipment across a restart.

## Reproduce

Use a populated vanilla profile, Python 3, libcurl, the vendored SDL3 sources
and a build environment that permits local loopback connections. Run from the
repository root on Intel macOS.

~~~sh
cmake -S . -B build-13b -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DPLUSMC_CLIENT_WINDOW=ON
ninja -C build-13b -j 4 plusmc plusmc-launch plusmc-client plusmc-mod greeter.so frost.so plusmc-launcher plusmc-launcher-settings-test plusmc-launcher-servers-test plusmc-mod-package-install-test plusmc-launcher-actions-test
ctest --test-dir build-13b -R '^(launcher|launcher-flows|launcher-settings|launcher-servers|launcher-ui|client-window|world-mesh|launcher-actions|mods-advert|mod-package-install)$' --verbose --no-tests=error --output-junit /tmp/launcher-13b-junit.xml --output-log /tmp/launcher-13b-ctest.log
python3 tests/native_frost_test.py build-13b/plusmc-mod build-13b/src/plusmc data/vanilla build-13b/frost.so /tmp/launcher-13b-frost.json dist/frost
python3 docs/evidence/launcher-13b/hud.py build-13b/plusmc-mod build-13b/greeter.so build-13b/src/plusmc build-13b/plusmc-launch build-13b/plusmc-client
python3 docs/evidence/launcher-13b/frost_install.py build-13b/src/plusmc build-13b/plusmc-launch build-13b/plusmc-client dist/frost
~~~

The Frost gameplay test checks the packaged module against `build-13b/frost.so`.
For a different build, run `python3 examples/frost/package.py build-13b/plusmc-mod build-13b/frost.so build-13b/frost-demo` with a fresh output directory and substitute that directory for `dist/frost`. Use the module extension for your platform. The demo signing key changes with each build.

The distribution already includes `frost.pmcpack`. To reproduce the export
in a fresh distribution directory containing the signed package and public key,
run the first command below. It refuses to overwrite an existing output.
The second command verifies the supplied or regenerated client pack.

~~~sh
build-13b/plusmc-mod client-pack dist/frost/frost.pmcmod --key dist/frost/frost.pub.pem --out dist/frost/frost.pmcpack
build-13b/plusmc-mod verify dist/frost/frost.pmcpack --client --key dist/frost/frost.pub.pem
~~~

The migration and transport cases also need OpenSSL 3 on PATH and an older
local server executable that advertises unified archives. The previous server
hash in `delivery.json` identifies that local build. It has no published release
provenance.

~~~sh
python3 docs/evidence/launcher-13b/delivery.py build-13b/src/plusmc build-verify/src/plusmc build-13b/plusmc-launch dist/frost
~~~

## Local macOS app

The additional local build `dist/+MC Launcher 13B.app` keeps the previous
launcher intact. The app contains the desktop launcher, CLI, client and their
non-system libraries. It passed `codesign --verify --deep --strict` with an
ad hoc signature. This Intel Mac build has no Developer ID or notarization.
The [UI test](app-ui.log) used the bundled desktop executable. The [desktop
action driver](app-actions.log) used the bundled CLI and client with a test
wrapper. The [Frost run](app-frost.json) repeated both joins and removal using
the bundled CLI and client. The action log replaces the temporary directory
with a placeholder. The report records the bundle's files separately because
changing library paths and signing change executable hashes.

Use a new output path when rebuilding. The packaging script expects absolute
paths for non-system dynamic libraries, as in this MacPorts build.

~~~sh
app='build-13b/+MC Launcher 13B.app'
python3 launcher/package_macos.py build-13b "$app"
codesign --verify --deep --strict "$app"
mac="$app/Contents/MacOS"
python3 tests/launcher_ui_test.py "$mac/plusmc-launcher"
python3 docs/evidence/launcher-13b/frost_install.py build-13b/src/plusmc "$mac/plusmc-launch" "$mac/plusmc-client" dist/frost
python3 tests/launcher_actions_test.py build-13b/plusmc-mod build-13b/greeter.so build-13b/src/plusmc "$mac/plusmc-launch" build-13b/plusmc-launcher-actions-test "$mac/plusmc-client"
~~~

## Scope

All successful downloads used loopback HTTP. A successful publicly trusted
HTTPS download, physical display, OS file picker, Windows, power-loss recovery
and single-player isolation remain unchecked. The client only has a title
screen for single-player. The signed catalog is local and has no automatic
refresh or replay protection. The tests use repository fixtures. Independent
publisher and signed cross-release evidence remain open.

See the [launcher guide](../../PHASE13.md), [HUD pixel test](hud.json)
and [native audit](../native-audit-notes.md).
