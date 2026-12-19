# Signed companion HUD check

This historical run used unified archives. The [current SDL result](../launcher-13b/hud.json)
uses client-only exports. The original `run.py` is retained for the earlier
build. The reproduction commands below use the current runner.

On December 13, 2026, an SDL-enabled macOS client joined a real loopback server
through the launcher with a required signed package. The test prepared synthetic
assets, used SDL's dummy display driver, rendered a 640 × 360 world frame and
checked all 420 foreground and background pixels of the P, h and i glyphs in
“Pack: hi”. The report identifies the client, server, script and rendered frame.
The full frame hash may vary with the world. Only the specified glyphs are asserted.

The main acceptance build had window support disabled. The local SDL check
recompiled the three SDL-dependent client sources (menu, pixel_font and window)
with PLUSMC_HAVE_SDL3 and linked the verification objects with the vendored SDL
static library. To reproduce with a normal window-enabled build on macOS, use
these commands from the repository root with the vanilla profile available.

~~~sh
cmake -S . -B build-hud -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUSMC_CLIENT_WINDOW=ON
cmake --build build-hud --target plusmc plusmc-client plusmc-mod plusmc-launch plusmc-plugin-greeter
python3 docs/evidence/launcher-13b/hud.py build-hud/plusmc-mod build-hud/greeter.so build-hud/src/plusmc build-hud/plusmc-launch build-hud/plusmc-client
~~~

This test uses a repository-authored component and a local author key.
The separate launcher-flows test covers the catalog and revocation policy.
