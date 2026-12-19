# Ecosystem delivery plan (ordered todo)

Scope requested 17 Dec 2026:

1. A heavily optimized, low-RAM server (data-oriented layouts, arena
   allocators, multithreaded world ticking) that speaks the Java Edition
   protocol to both the native client and stock Java clients.
2. A mandatory native modding SDK and client loader for Rust and C++, with
   all OS-specific entry points quarantined behind the opaque C ABI and
   high-level macros (`#[on_tick]`, `ON_EVENT`, ...).
3. An automated mod build CLI that enforces pure Rust **or** pure C++ per
   project, syncs the generated C++ ABI headers from the Rust declarations,
   cross-compiles for Windows/macOS/Linux in one command, and is exercised by
   integration tests with simulated players and sample Rust/C++ mods.

Work is done top to bottom without sub-agents. Each item has a concrete
acceptance check; checkboxes are updated as items land. This round is
explicitly not required to be production ready.

## Phase 0 — Baseline audit

- [x] **0.1 Server audit.** The engine already exists and is broad:
  - Data-oriented world storage: `src/world/section_cells.h` (packed cell
    layout), `src/world/chunk.h`, `src/world/generated_chunk.cpp`.
  - Allocators: `src/core/page_alloc.{h,cpp}`, `src/core/slab_pool.h`,
    measured in `docs/PHASE5.md` §4.
  - Multithreaded ticking: `src/sim/region_scheduler.{h,cpp}`,
    `src/sim/region_entities.h`; same-binary A/B via `PLUSMC_TICK_REGIONS`
    / `PLUSMC_TICK_THREADS`; tests `region-scheduler`, `region-entities`,
    `region-tick` fixtures.
  - Protocol: canonical 26.3 / 777 packet tables
    (`src/translation/*generated.h`), configuration/play session, real
    Java client smoke tests, T1 774 translation partial
    (`docs/PLAN.md`, `docs/PHASE5.md`).
  - Remaining server work is tracked in `docs/PHASE5.md` §6 ("Ordered
    remaining work") — quiet-box re-cut numbers, 1000-mover arm, T1 774
    completion. No new server rewrite is needed; work is measurement +
    targeted gaps.
- [x] **0.2 Native SDK / loader audit.**
  - Server C ABI: `src/pluginapi/plugin.h` (frozen ABI 1) +
    `src/pluginapi/plugin.hpp` (C++20 wrapper).
  - Client C ABI source of truth: `sdk/abi/client_abi.rs`; generated header
    `sdk/include/plusmc/generated/client_abi.h`; C++ wrapper
    `sdk/include/plusmc/client.hpp` (defines `ON_EVENT`, `ON_TICK`).
  - Rust SDK: `sdk/rust/plusmc` + `sdk/rust/plusmc-macros`
    (`#[server_mod]`, `#[client_mod]`, `#[on_tick]`, `#[on_event]`,
    `#[command]`). `cargo test --manifest-path sdk/rust/Cargo.toml` passes.
  - OS quarantine: `client/mod_loader.cpp` is the only client-side place
    that calls `LoadLibraryExW`/`GetProcAddress` or `dlopen`/`dlsym`;
    mod-facing headers include no OS headers.
  - **Gap found:** `sdk/abi/client_abi.rs` and the generated header both
    say they are produced by `plusmc-mod sync-headers` and every
    `plusmc-mod build`, but `tools/plusmc_mod.cpp` implements neither
    command. Tracked as Phase 1.
- [ ] **0.3 Automated OS-header guard test** proving mod-facing SDK
  headers never include `<windows.h>`, `<dlfcn.h>`, `<unistd.h>`, etc. and
  that sample Rust/C++ mods build without platform headers.

## Phase 1 — Automated mod build CLI

- [x] **1.1 `plusmc-mod sync-headers`.**
  `plusmc-mod sync-headers [--abi <client_abi.rs>] [--header <client_abi.h>] [--check]`
  parses the one-line declarations in `sdk/abi/client_abi.rs` and emits
  `sdk/include/plusmc/generated/client_abi.h` byte-for-byte; `--check`
  exits 1 when the committed header is stale (CI gate). No Rust
  compiler needed for the generator.
- [x] **1.2 `plusmc-mod build <mod-dir>`.**
  - Auto-detects `Cargo.toml` (pure Rust) vs `CMakeLists.txt` (pure C++).
  - Refuses hybrid projects: both manifests at the root, or a foreign
    manifest anywhere in the project tree (excluding `target/`,
    `build*/`, `dist/`, hidden dirs).
  - Syncs the generated C++ header from the Rust ABI on every build.
  - `--targets all|host|windows,linux,macos` (also accepts Rust triples).
    Rust uses `cargo build --release --target <triple>`
    (`x86_64-pc-windows-gnu`, `x86_64-unknown-linux-gnu`,
    host `*-apple-darwin`); C++ uses CMake with
    `--toolchain <os>=<file>` / `PLUSMC_TOOLCHAIN_<OS>` for cross targets.
  - Installs artifacts (plus the mod manifest) under
    `<out>/<os>/<mod>/`; default out is `<mod-dir>/dist`.
  - Reports per-target success/failure and exits nonzero if any requested
    target failed (e.g. a missing cross toolchain is named, never silent).
- [x] **1.3 `tests/mod_build_cli_test.py`** (ctest `mod-build-cli`):
  header sync `--check` passes, fresh generation is byte-identical,
  stale header is rejected, root and nested hybrid projects are refused,
  missing manifest is refused, sample `examples/rust-greeter` and
  `examples/client-cpp` build for the host.
- [ ] **1.4 C++ cross toolchain provisioning.** Ship/document CMake
  toolchain files for `windows` (MinGW-w64 from macOS/Linux), `linux`, and
  `macos` so `--targets all` completes for C++ mods on a prepared machine.
- [ ] **1.5 Rust cross linker provisioning.** Windows GNU target needs a
  mingw linker (`CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER`); Linux target
  needs a Linux link/sysroot (currently fails with clang/ld and rust-lld
  missing libc). Document the required env/config and detect missing
  linkers up front instead of failing inside rustc.

## Phase 2 — Native SDK & client loader hardening

- [ ] **2.1** OS-header guard test (Phase 0.3) wired into ctest/CI.
- [ ] **2.2** Client mod end-to-end: build `examples/client-rust` and
  `examples/client-cpp` through `plusmc-mod build`, load both in
  `plusmc-client`, verify tick/frame callbacks and atomic failure paths.
- [ ] **2.3** Loader audit across `.dll`/`.dylib`/`.so` naming, manifest
  `library` resolution (Rust crate underscore vs hyphen naming currently
  differs between cargo output and manifest), duplicate ids, unload drains.
- [ ] **2.4** Docs: authoring guide covers the build CLI, macros and the
  platform-header prohibition for both server and client mods.

## Phase 3 — Server optimization & protocol

- [ ] **3.1** Work `docs/PHASE5.md` §6 remaining items in order
  (quiet-box re-cuts, 1000-mover arm, generated-world tick budget).
- [ ] **3.2** Close T1 774 translation gaps and run the stock Java client
  join/config/play matrix against the vanilla protocol path.
- [ ] **3.3** Re-measure low-RAM budget (`PLUSMC_CHUNK_BUDGET_MB`,
  per-view memory, long soak) on a quiet box and record the numbers.

## Phase 4 — Integration & simulated load

- [x] **4.1** `tests/mod_integration_harness.py` (ctest `mod-integration`):
  builds `examples/rust-greeter` (pure Rust) and `sdk/template` (pure C++)
  through `plusmc-mod build`, stages both under one `--plugins` directory,
  boots the real server, and drives one probe player (`/rustgreet`,
  `/nativehello`, join events, tick/task callbacks) plus a
  `bench/botnet.py --stationary` simulated-player population. It asserts
  every bot joined with no failures, both mods logged the simulated players'
  join events, the Rust repeating tick heartbeat advanced under load, both
  mods answered a post-load player, and shutdown disabled/unloaded both mods.
  The CLI now installs the Rust cdylib under the manifest's `library` name
  (`rust-greeter.dylib`, not Cargo's `librust_greeter.dylib`) so the server
  loader resolves the staged mod. Skips (exit 77) without `data/vanilla` or
  the build tools.
- [ ] **4.2** Wire `mod-integration` into the CI native gate (needs runners
  with a vanilla data profile and cargo/cmake installed). ctest registration
  is landed.

## Session log

- 17 Dec 2026: created this plan; completed Phase 0.1/0.2 audit and
  Phase 1.1–1.3 (`sync-headers`, `build`, `mod-build-cli` test).
- 17 Dec 2026: completed Phase 4.1 (`mod_integration_harness.py`, ctest
  `mod-integration`) and made `plusmc-mod build` install Rust artifacts under
  the manifest's library name so the staged mod loads directly.
