# Native mod authoring

The SDK contains the stable C ABI header and an optional header-only C++20
wrapper. Mods link no engine library and export only `pmc_plugin_entry`.
The installable CMake target is `plusmc::sdk`. The C header remains usable
directly from C11 without any C++ runtime requirement.
The installed SDK license is `share/licenses/plusmc/LICENSE.PLUGIN-API`; it
permits independent mod authors to use and redistribute the public SDK under MIT.

## Build and install the SDK

The standalone SDK build needs CMake and a compiler, with no engine dependencies:

```sh
cmake -S sdk -B build-sdk -DCMAKE_INSTALL_PREFIX=/absolute/path/to/native-sdk
cmake --install build-sdk
```

The main repository also exposes the same target and the `native-sdk` install
component. Its optional `native-sdk-docs` target builds the local documentation
site when Python is available.

## Start a mod

Copy `share/plusmc/template` from the installation into your own project. Then:

```sh
cmake -S my-mod -B my-mod/build -DCMAKE_PREFIX_PATH=/absolute/path/to/native-sdk
cmake --build my-mod/build --config Release
cmake --install my-mod/build --config Release --prefix /absolute/path/to/plugins
```

Point the server's `--plugins` option at that final directory. The installed
`native-hello` folder contains the module and its manifest. Edit the CMake target,
manifest name/library, and descriptor together when renaming it. The template
registers `/nativehello`, copies a config greeting before replying, observes join
events, and runs one tick task. On Windows, the module uses the `.dll` suffix;
on Linux `.so`; on macOS CMake's module `.so` suffix is supported by the loader.

## Build a mod with the CLI

`plusmc-mod` (built with the repository as `build/plusmc-mod`) owns the
generated client C ABI header and builds mod projects:

```sh
# Regenerate the C++ client ABI header from sdk/abi/client_abi.rs; --check for CI.
./build/plusmc-mod sync-headers
./build/plusmc-mod sync-headers --check

# Build a pure Rust (Cargo.toml) or pure C++ (CMakeLists.txt) mod.
./build/plusmc-mod build examples/rust-greeter --targets host --out dist
./build/plusmc-mod build examples/client-cpp   --targets host --out dist

# Cross-compile for Windows, Linux and macOS in one command.
./build/plusmc-mod build my-mod --targets all --out dist
```

A mod project must be pure Rust or pure C++: a directory containing both
`Cargo.toml` and `CMakeLists.txt`, or a project tree with the foreign
manifest outside its `target/`, `build*/`, `dist/` and hidden directories,
is refused. Every build first regenerates the client ABI header from the
Rust declarations, so the C++ boundary cannot drift from its single source
of truth. Artifacts and the mod manifest are installed under
`<out>/<target>/<mod>/` (for example `dist/windows-x86_64/rust-greeter/`),
with a host-OS alias under `<out>/<os>/<mod>/`. The command exits nonzero
if any requested target failed; `--json` prints one machine-readable,
UTF-8 JSON summary line.

`--json` output is always valid UTF-8, including diagnostics copied from a
compiler or build tool. Each malformed UTF-8 byte in captured tool output is
replaced with U+FFFD (`\ufffd`); control characters, quotes and backslashes are
JSON-escaped, and large output is bounded with an explicit truncation marker
inside the JSON `error` string. Build cancellation keeps the JSON document
valid and still exits nonzero.

`--command-timeout-ms <n>` bounds each child build command. `SIGINT`/`SIGTERM`
(POSIX) or Ctrl+C (Windows) cancels the active build. A timeout or cancellation
terminates the whole child process tree (the child process group on POSIX and a
Windows Job Object), drains the pipes so an orphaned grandchild cannot keep the
CLI blocked, and reports partial output plus a timeout or cancellation
diagnostic. On Windows the child starts suspended, joins a kill-on-close Job
Object and is resumed only after assignment succeeds; if the job cannot be
created, configured, assigned or resumed, the command fails before running
instead of leaking an unmanaged child tree. On Windows, `CTRL_BREAK` and `Ctrl+C`
both request cancellation; the compiled fake-tool regression exercises orphaned
pipe descendants, timeout, and `CTRL_BREAK` cancellation and checks that every
descendant process is gone.

On Windows, `plusmc-mod keygen` creates the private key with a protected DACL
that grants only the current user, including when replacing an existing file.
Sealed package extraction accepts long destinations (extended-length paths),
serialises case-variant cache paths, and fails rollback-safe when a loaded DLL
locks a cache entry; `ctest -R '^mod-windows-platform$'` runs these checks,
`ctest -R '^mod-process-cancel$'` runs the process-tree checks, and the
`windows-mods` CI job runs both and rejects skips. These checks skip on POSIX
runners and are only evidence when the Windows job passes.

`--targets all` builds the host plus the other two desktop operating
systems from `macos-x86_64`, `macos-aarch64`, `windows-x86_64`,
`windows-aarch64`, `linux-x86_64` and `linux-aarch64`. Cross-linking uses
Zig (`--zig <path>`, `PLUSMC_ZIG`, or `zig` on `PATH`): Rust targets get a
Zig linker wrapper for their Rust triple, and C++ targets are configured
with Zig's `c++` driver. The matching Rust standard library target must be
installed (`rustup target add x86_64-pc-windows-gnu
x86_64-unknown-linux-gnu ...`). A C++ mod's CMake project uses
`find_package(plusmc 0.1 CONFIG REQUIRED)`; the CLI installs the SDK from
this repository into a temporary prefix for each build.

## Incremental watch builds

`plusmc-mod watch <project-dir> --out <dir> [--interval-ms <n>] [--debounce-ms <n>]
[--once] [--max-builds <n>] [--benchmark <n>] [--targets ...] [--json]`
polls a mod project and runs the same build as `plusmc-mod build` when inputs
change. Each scan reads file metadata only (mtime and size); it never hashes or
opens source payloads. The first scan establishes the baseline, `--once` stops
after the first scan or build, `--max-builds <n>` bounds rebuilds and
`--debounce-ms <n>` coalesces bursts of edits.

Generated directories are never treated as inputs, so build output cannot
retrigger the watcher. The watcher excludes `build*`, `dist`, `target`,
`__pycache__`, `.cache`, `.git` and every hidden (dot-prefixed) directory, plus
the explicit `--out` tree even when it has an arbitrary name inside the
project. The project root and all exclusions are resolved through symlinks and
normalised once at startup; symlinked entries inside the scanned tree are not
followed. A symlinked project root and an output path reached through another
spelling therefore still exclude the same generated files.

`--benchmark <n>` performs the baseline scan plus `n` rescans and prints
`files`, `iterations`, `interval_ms`, `changed_scans` and `elapsed_ms` (one JSON
object with `--json`). When `--interval-ms <n>` is given explicitly, each
benchmark iteration waits that polling interval before scanning, matching the
live watch cadence. The regression matrix covers empty, 100, 1,000 and 10,000
assets at 500, 100 and 50 ms intervals:

```sh
for count in 0 100 1000 10000; do
  for interval in 500 100 50; do
    ./build/plusmc-mod watch "$TREE" --out "$OUT" --benchmark 1 \
      --interval-ms "$interval" --json
  done
done
```

`ctest -R '^mod-watch-cli$'` runs this matrix together with generated/output
directory exclusion checks and a live watch-loop test that edits a source file
after the first build and requires a second build. `ctest -R '^mod-watch$'`
runs the in-process metadata-scan unit test for additions, edits and removals.

## Client mods

Native client mods use the same pure-language build and the same CLI. The
client mod manifest is `+mc-client.toml` (`kind = "client"`, `api = 1`,
`library = "<module>"`, optional `entry`). The client loads every mod
directory passed to `plusmc-client --mods <dir>` and exports the C entry
point `pmc_client_mod_entry`. See `examples/client-rust` and
`examples/client-cpp`; `ON_EVENT(host, PMC_CLIENT_EVENT_WORLD_FRAME, { ... })`
and `ON_TICK(host, { ... })` register callbacks in C++, and
`#[plusmc::client_mod]` with `#[on_tick]` / `#[on_event(...)]` does the same
in Rust. Events are tick, world frame, menu frame, server join and server
leave; frame drawing uses the opaque host API (`frame_rect`, `frame_text`).
`plusmc-client --mod-smoke <file.ppm> --mods <dir>` renders one dummy frame
for tests. The sample mods handle `PMC_CLIENT_EVENT_SERVER_JOIN` and
`PMC_CLIENT_EVENT_SERVER_LEAVE`, and draw distinct marker pixels beside the
shared magenta panel. `tests/client_real_world_mods_test.py <plusmc-client>
<plusmc> <plusmc-mod> <repo> --assets <install-root-or-jar>` runs a real-asset
world smoke with both samples, checks join/frame/leave dispatch and the
rendered markers, and copies its evidence when `--evidence <dir>` is given.
The CTest name is `client-real-world-mods`; it exits 77 (skip) when no
Minecraft install or `data/vanilla` is present. The server SDK header defines
the same `ON_EVENT` and `ON_TICK` macros as the client header.

## Wrapper ownership and feature checks

Include `<pluginapi/plugin.hpp>`. Construct a mod with a `plusmc::context&`,
implement `int load()` to register commands/listeners, and optionally implement
`enable()`, `disable()`, and `unload()`. Export a descriptor made by
`plusmc::entry<YourMod>::descriptor(...)`. The context outlives your mod and keeps
callback captures alive until the host drains callbacks and calls `on_unload`.
Do not destroy a context or mod yourself while the host can call it. Destructors
must not throw. Constructors initialize state; registering callbacks or scheduling
work from a constructor is rejected, because a throwing constructor cannot keep
callback captures alive. A refused load retains its state until the host drains
callbacks and closes the module, then destroys it through module-local RAII.
Stop and join plugin-created threads in `disable()`; the host
cannot drain threads that the plugin creates directly.

Each context copies only complete host-table fields whose `struct_size` includes
the entire function pointer. Missing fields stay null. A convenience method
throws `plusmc::unavailable` when the required host feature is absent;
`host.raw().feature != nullptr` allows an explicit optional-feature branch.
The normalized table is an owned copy, with no engine-private types. Methods
without a convenience wrapper remain available through this checked table.
Use `host.raw().feature(host.raw().host, ...)` after checking that field. This
does not change the public C ABI or make a newer feature available on older hosts.
`config_json(pointer)` copies the JSON subtree into an optional string;
`set_config_json(pointer, json)` preserves the C API persistence result.
`command_tree(tree, callback)` supplies the safe callback trampoline while the
host copies the formal grammar during registration. Inventory stack component
access and mutation receipts are available through the normalized raw table;
check their result codes and poll queued replacements before claiming a write.

`player`, `entity`, `inventory`, and `entities` return owned zero-initialized
snapshot copies. Their `get().struct_size` retains the host's actual byte count.
Check appended fields with `PLUSMC_HAS(snapshot.get(), pmc_player, vx)` or
`snapshot.has(offsetof(...), sizeof(...))` before treating their zero defaults
as real values. Snapshot coordinates and names describe the lookup instant;
they are not live entity handles.

Commands copy names, player names and argument strings. Events expose an owned
`event.value` snapshot, which can be copied into asynchronous work. The event
object, command object and their `reply()` methods are valid only during their
original callback: reply handles must never be saved for later. Use
`player_message` with a copied player name for a later reply. `event.cancel()`
sets the live cancel flag only when that event is cancelable.

## Scheduling, exceptions and concurrency

`schedule(delay, repeat, fn)` runs on the tick thread; `async(fn)` runs on the
host worker. Both return the C ABI task identifier; `cancel(id)` is scoped to
this plugin. Cancellation cannot interrupt a callback already running. Callback
slots, including completed/canceled tasks and refused registrations, remain
owned until unload so an in-flight host pointer can never dangle. A mod that
queues large numbers of one-shot tasks should bound its workload or use one
repeating task and its own queue. Capture state by value or with lifetimes
at least as long as the callback; local references in a load hook will dangle.

All SDK C callback trampolines catch C++ exceptions. A failing load returns
failure so the host rolls back its registrations. Command, event and task
failures log an error and contain the exception. An exception in `enable()`
logs an error and deactivates all wrapper callbacks until unload: ABI 1's
`void on_enable` cannot return an activation error through this wrapper. The
host may still list that mod as enabled; use a nonzero load result for
requirements that must refuse activation. Disable/unload exceptions are logged
and cleanup continues. Partial state changes before an exception are your mod's
responsibility; cancellation and world writes are not transactions.

SDK callback bookkeeping is synchronized, but captures and mod state are your
responsibility. Session callbacks for different players and host worker tasks
may run concurrently. Follow the threading contract in `plugin.h`: handlers
must be brief, and file/database work belongs on the worker. Registration is
accepted only in the lifecycle phases allowed by the C ABI. The wrapper
preserves the C API's result codes and queued-write semantics.
