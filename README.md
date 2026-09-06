# +MC (PlusMC)

A Minecraft **Java Edition** server written from scratch in **C++** — engineered for speed,
scale, vanilla fidelity, and plugin compatibility, the way PumpkinMC is in Rust but native.

- **Fast:** multi-threaded, data-oriented C++ core with a data-driven content pipeline.
- **Vanilla-first:** loads Mojang's own data (registries, recipes, loot tables, tags, …) so
  content parity is *measured by construction* against a Parity Suite, not claimed.
- **Versions:** canonical simulation of the **latest release** (currently 26.2, protocol 776)
  with in-engine translation so older clients (down to **1.8**) can join.
- **Plugins (roadmap order):** own **native C++ plugin API** → **+MC Converter** (analyze /
  score / port Paper-Bukkit plugins) → **embedded-JVM bridge** to run unmodified Paper/Spigot/
  Bukkit `.jar` plugins (PatchBukkit-style) → **Pumpkin WASM plugin** compatibility.

> ⚠️ **Status: planning + Phase 0.** This repo currently contains the master plan
> (`docs/PLAN.md`), the version matrix (`docs/VERSION-MATRIX.md`), and the first real tool:
> `tools/vanilla-data`, which downloads a Minecraft version and extracts its vanilla data.
> The engine itself is not written yet — see the roadmap in `docs/PLAN.md`.

## Layout

```
docs/PLAN.md              # the master plan (read this first)
docs/VERSION-MATRIX.md    # version / protocol / data tables
tools/vanilla-data/       # Phase 0 data tool (C++)
```

## Build & test (currently: the data tool)

Requires CMake ≥ 3.24, a C++20 compiler, zlib, and libcurl or the `curl` CLI (for downloads).

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure   # vanilla-data smoke test
```

## Usage: vanilla-data

```bash
# latest release (26.2)
./build/plusmc-vanilla-data --version latest --out data/vanilla

# a specific version, from an already-downloaded jar
./build/plusmc-vanilla-data --version 1.21.11 --jar ~/Downloads/server.jar --out data/vanilla

# list what's available
./build/plusmc-vanilla-data --list-versions
```

Extracts `version.json` and the full `data/minecraft/**` datapack tree into
`data/vanilla/<version>/`, plus an `index.json` summary.

## License

- **Core** (engine + tools): GNU GPL v3 — see [`LICENSE`](LICENSE).
- **Native plugin API** (planned, `src/pluginapi/`): dual **MIT OR Apache-2.0** so plugin
  authors can ship closed-source plugins — see [`LICENSE.PLUGIN-API`](LICENSE.PLUGIN-API).
- **Mojang data** is not covered by these licenses and is never committed to this repo —
  see [`NOTICE.md`](NOTICE.md) and `docs/PLAN.md` §2.3.
