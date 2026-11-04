# Phase 8 — Pumpkin-WASM plugin compatibility

**Status: slices 1–4 landed — the package gate, the pinned runtime, the component layer,
and the live server host. The component linker lowers the five tracked Pumpkin v0.2
members the host can carry and executes them through a canon-lifted lifecycle.** The five are
`server.get-player-count`, `world.get-time-of-day`, `world.is-raining`,
`world.is-thundering` and `logging.log`; every other tracked member is still blocked by
async imports, resource methods, records, lists, `text-component` or a lowered string
result (§11). Phase 8 is the bonus ecosystem adapter in
`docs/PLAN.md` §9.5: run PumpkinMC's `.wasm` plugins on +MC by implementing their WIT
interfaces on a WASM runtime. Slice 1 is the bounded reader and pinned host capability
table every module must pass; slice 2 is +MC's own MVP interpreter, which instantiates a
hostable core module and calls its lifecycle exports under hard instruction, memory,
call-depth, wall-clock and host-byte budgets; slice 3 reads the component layer, maps
Pumpkin v0.2 interfaces onto the host table (§11) and links a component whose imports
are those five members and the v0.2 async lifecycle (§6); slice 4 loads core-module and
component packages into a live server with `--wasm-plugins`, driving `pmc_wasm_*` or
`init-plugin` / async `on-load` / async `on-unload` (§6).

## 1. Commands

```sh
./build/plusmc-wasm inspect plugin.wasm            # one module
./build/plusmc-wasm inspect plugins/claims/        # a +mc-wasm.toml package
./build/plusmc-wasm inspect plugin.wasm --json     # machine-readable report
./build/plusmc-wasm inspect plugins/claims/ --require-hostable  # exit 1 unless hostable

./build/plusmc-wasm-adapt plugin.wasm      # component imports -> pinned host table
./build/plusmc-wasm-adapt plugin.wasm --json
./build/plusmc-wasm-adapt plugin.wasm --require-mapped  # exit 1 unless mapped

./build/plusmc-wasm run plugin.wasm        # lifecycle calls under the default budgets
./build/plusmc-wasm run plugin.wasm --json # the same run, as a report
./build/plusmc-wasm run plugin.wasm --max-steps 100000 --max-millis 250 \
    --max-call-depth 32 --max-memory-pages 64 --host-bytes 65536
```

`inspect` never executes, links or JITs the module: the unit of evidence is the binary
header and the sections, read once with every length checked. `run` first requires the
same `hostable` verdict (or a component in the hosted shape, §6), then executes the
module in the engine's own interpreter —
there is no fetched runtime and no host symbol outside the table in §4.

## 2. The package

A WASM plugin is a directory with a flat manifest and the module it names:

```toml
# +mc-wasm.toml
name = "claims"
version = "0.1.0"
api = 1
module = "claims.wasm"
```

`module` must be a relative `.wasm` path inside the package: absolute paths, `..`, `.`
components and other extensions are refused before the file is opened. Unknown keys are
ignored so a newer manifest can add metadata without breaking an older tool; `name`,
`version`, `api` and `module` are required, duplicates are refused with the line number,
and `api` must be `1`. A bare `.wasm` path is also accepted (the package fields are then
empty), which is what `inspect` uses when a module is not packaged yet.

## 3. What the reader accepts

The header must be `\0asm` followed by either the core version `01 00 00 00` or the
component version `0d 00 01 00` (version 13, layer 1 — the `wasm32-wasip2` shape). Any
other version is refused with the four bytes printed.

For a core module every section must fit the bytes that remain, appear once, and appear in
the spec's order (custom sections may appear anywhere; `DataCount` precedes `Code` even
though its id is larger). The reader parses:

| Section | What is checked |
|---|---|
| Type | function types only (`0x60`); every parameter/result is a known value type |
| Import | module/field names, kind (function, table, memory, global, tag), the referenced type index, and each descriptor's own encoding |
| Function | every type index exists |
| Table / Memory / Global / Tag | each descriptor is parsed, not just counted |
| Export | name, kind and index; duplicate names are refused |
| Code | body sizes stay inside the section, and the count equals the function section |

Section ids above 13 are refused. Value types outside the MVP set (+ reference types) and
GC type forms are refused rather than silently skipped.

**Not decoded:** element and data segment payloads, table initializers and code bodies are
bounds-checked but not interpreted. A module that passes this gate is structurally sound
in the sections that decide imports and exports; the runtime is what executes the bodies,
and it is the layer that rejects an invalid instruction.

For a component, the header and top-level section table are checked (ids 0–12, every
length inside the file), and the report says `component`. Component sections are
definitions, not a core module's singleton table: any order and repeated ids are legal
(several core modules, several import sections). Component imports live in the
component-model encoding; `inspect` does not read them, `plusmc-wasm-adapt` does (§11).

## 4. The pinned host surface

A hostable module may import only functions from `plusmc:host`:

| Capability | Imports |
|---|---|
| Messaging | `reply`, `player_message`, `broadcast`, `player_count` |
| World | `world_get_block`, `world_set_block`, `world_time`, `world_weather` |
| Entities | `entity_find` |
| Config | `config_get`, `config_set` |
| Diagnostics | `log` |

Any other module name — `wasi:filesystem`, `wasi:sockets`, `env`, a typo of `plusmc:host`
— is refused, and an unknown function inside `plusmc:host` is refused too. A memory,
table, global or tag import is refused: a plugin defines its own state. This is the
sandbox contract, not a warning list: `blocked` is a refusal with every offending import
named, and `--require-hostable` turns it into a non-zero exit for CI.

The table is one C++ list (`host_surface()` in `src/wasm/module.cpp`) shared by the gate
and the runtime, so a name the gate approves is a name the runtime implements with the
signature the gate checked.

## 5. Statuses

| Status | Meaning |
|---|---|
| **hostable** | A core module whose every import is a pinned host function. |
| **blocked** | A core module that imports something the host does not provide; each import is listed with its kind and signature. |
| **component** | A component-layer binary. `plusmc-wasm-adapt` reads its interfaces (§11); `run` hosts the narrow canon-lift shape (§6). |
| **unreadable** | The manifest or binary did not parse. The report carries the offset, the section, or the manifest line. |

`hostable` is a statement about imports and structure, not behavior: the gate cannot say
whether a plugin's logic is correct. A `run` adds its own verdict:

| Run status | Meaning |
|---|---|
| **completed** | All three lifecycle exports returned 0 inside every budget. |
| **budget** | A budget stopped the run (steps, wall clock, call depth, memory pages or host bytes); the limit is printed. |
| **trapped** | The module faulted (out-of-bounds access, divide by zero, invalid conversion, stack misuse, `unreachable`); the trap is printed. |
| **refused** | The module was not hosted: a non-zero lifecycle result, a missing export, or a load-time refusal (a table, an opcode outside the MVP subset, a malformed body). |

## 6. The runtime

`plusmc-wasm run` instantiates the module and calls three exports, in order:

```text
pmc_wasm_load(arg: i32) -> i32     # 1 on first load, 0 on a reloaded world
pmc_wasm_enable() -> i32
pmc_wasm_disable() -> i32
```

A non-zero result refuses the plugin with that value named; a missing export refuses it
before anything runs. The module gets its own linear memory (its declared minimum,
bounded by `--max-memory-pages`, 16 MiB by default) and its passive data segments are
initialised into it; every access is bounds-checked at the instruction, never clamped.

The interpreter is part of this repository (`src/wasm/runtime.cpp`), pinned at ABI 1: an
MVP numeric/control/memory subset with no JIT. A module that uses tables, reference
types, SIMD, threads, exceptions, tail calls, typed `select`, bulk memory or multi-value
results is refused at load with the feature named, and every body is walked once before
instantiation, so an unsupported opcode cannot half-execute. Full static type validation
is deliberately not performed: an invalid stack use traps with a named reason rather
than reading outside the machine.

Every effect a plugin can have goes through `Host`. The CLI's host answers world reads
and writes from an in-process block map, keeps the config map, returns zero for the
clock/weather/player count and -1 for `entity_find`, and records `log` / `reply` /
`player_message` / `broadcast` text in the report. A server host can implement the same
interface over live game state without changing the module or the runtime.

### Budgets

| Budget | Default | Flag |
|---|---|---|
| Instructions per lifecycle call | 1,000,000 | `--max-steps` |
| Wall-clock milliseconds per call | 1,000 | `--max-millis` |
| Call depth | 64 frames | `--max-call-depth` |
| Linear-memory pages | 256 (16 MiB) | `--max-memory-pages` |
| Bytes handed to the host | 1 MiB | `--host-bytes` |

The instruction and clock budgets are checked together, so a tight loop is stopped by
whichever comes first; the call-depth check is on entry to a defined function; the
host-byte budget covers every string that crosses into the host, including config values
read back into module memory. A budget stop is reported as `budget` with the limit that
fired, never as a plugin error. The CLI's own ceilings (1e9 steps, 1 h, 100,000 frames,
65,536 pages) only stop a typo from asking for an unbounded run: the runtime holds the
module to whatever `Limits` it is given.

### Components

`run` also accepts a component and links the shape the five backed Pumpkin v0.2 members
need: one nested core module, instance imports of tracked `pumpkin:plugin/*@0.2.0`
interfaces, function aliases of their members, `canon lower` definitions, one core
instantiation binding the module's imports, core-export aliases, and `canon lift`s of +MC's
`on-load` / `on-enable` / `on-disable` or Pumpkin's `init-plugin` / `on-load` /
`on-unload`. Each lowered member is resolved to the
`plusmc:host` call the tracked table names, flattened against the core module's import
signature, and passed to the runtime as a core import binding. The lifted lifecycle
functions then run against those bindings under the same budgets; the report says
`component:` and `"kind":"component"`, and records every numeric host call as
`name=value` (`host_calls` in JSON) so a zero-argument lifecycle is observable.

The canonical options are decoded and validated: `string-encoding=utf8` is accepted,
utf16 and latin1+utf16 are refused, and on a lifecycle lift a `memory` index must be
the module's memory 0 while `realloc` and `post-return` must name module functions. A
direct `plusmc:host` import may take a string: the lower's `memory` option names the
module's memory 0, the runtime reads the `(pointer, length)` pair from it, and
`plusmc:host/log` records the text (a fixture reaches the host with "hello").
Pumpkin's `logging.log` uses the same path: its enum level flattens to `i32` and its
message reaches `plusmc:host/log_level` as a `(pointer, length)` pair. A lifted
`string` result is read from its `(pointer, length)` return area and the lift's
`post-return` function is called; a *lowered* string result (text returned by a host
import) still needs the host to call `cabi_realloc`, which is refused. Everything
outside that subset is refused before anything executes, with the piece named: an
untracked interface, an unbacked member, records, lists or resource methods in a
tracked signature, an async canon lower, a second core module, nested or component
instances, outer aliases, a start definition, a parameterised lifecycle entry, or an
export that does not name a lift. Pumpkin v0.2's `init-plugin` and async `on-load` /
`on-unload` are hosted: the owned `context` handle is passed to the async lift and the
module returns through `task.return`; `on-load`'s `result<_, string>` error is reported.
The async **import** ABI (setters), the remaining interfaces, records, `text-component`
and host-returned strings remain the blockers for a real plugin.

### The live server host

`plusmc --wasm-plugins <dir>` loads packages at boot, after the native plugin host has
enabled its plugins and before the listener opens. `<dir>` is either one package
(`+mc-wasm.toml` beside its module) or a directory of package subdirectories. Each
package is gated with the same reader and started through the same runtime the CLI's
`run` uses (a core `Instance` or `Instance::create_component`), so the selected lifecycle
shares one machine and the module's memory, globals and config survive for its life. The server host answers `Host` from live state:
`log` and messages go to the server log and player registry, `player_count` and
`entity_find` read the live registries, `world_get_block` / `world_set_block` go through
the engine's block-state table, and `world_time` / `world_weather` answer the tick.
Config lives at `<config-dir>/wasm/<name>.toml` (`key = "value"` lines), one file per
plugin.

The server's budgets are 10,000,000 instructions per lifecycle call, 256 memory pages,
depth 64, 2,000 ms and 4 MiB of host bytes. A package that fails the gate, returns
non-zero or exhausts a budget is logged and counted, never fatal; only an unreadable
`--wasm-plugins` directory stops startup. A component package is started through
`Instance::create_component`, so `init-plugin` and async `on-load` run before the
listener and async `on-unload` runs at shutdown; the link shape and bindings are the
same ones the CLI validates. `unload_all` runs `disable` / `on-unload` in reverse load
order at shutdown.

## 7. Bounds and refusals

- 64 MiB per module, 64 KiB per manifest, 4096 sections, 100,000 types/imports/exports,
  4096-byte names. A length claim larger than the bytes remaining is refused before any
  allocation.
- Invalid UTF-8 and NUL bytes in names are refused; duplicate exports and unknown import
  or export kinds are refused. The component reader also refuses a function import or
  alias that names a non-function type, a duplicate instance member, and a string
  `task.return` without module memory.
- A manifest with no `+mc-wasm.toml`, a missing key, a duplicate key, a non-`1` api and an
  escaping module path are refused; nothing is written or created.
- `--require-hostable` exits 1 for `blocked`, `component` and `unreadable`, so a CI gate
  cannot mistake an inspection for an approval.
- At run time, a minimum memory larger than the page budget, a data segment outside the
  initial memory, a table/SIMD/atomic/bulk-memory opcode, a malformed body and a body
  that runs past its declared size are all refusals before the first host call.

## 8. Verified

`ctest -R '^wasm-module$'` assembles real WebAssembly bytes in Python — no toolchain and no
checked-in binaries — and pins the hostable module (imports, exports, counts, SHA-256 and
the JSON), the WASI / unknown-function / memory-import blocks, the component header path,
and the structural refusals: bad magic and version, a section past the end, duplicate and
out-of-order sections, an unknown section id, a function/code count mismatch, a malformed
limits descriptor, a truncated name and a duplicate export. It also pins the package
manifest (quoted values, unknown keys ignored, required keys, api range, duplicate keys
and an escaping module path) and the CLI's usage and `--require-hostable` exits.

`ctest -R '^wasm-runtime$'` uses the same in-Python assembler to execute real modules
and pins: a completed lifecycle whose `log` text is read out of module memory, the JSON
report and its determinism, `world_set_block` / `world_get_block` round-tripping through
the host, the instruction, wall-clock, call-depth and memory-page budgets, out-of-bounds,
divide-by-zero and invalid-conversion traps, refusals for a non-zero load, a missing
export, a table section, a 0xfc-prefixed opcode, a WASI import and a data segment outside
the initial memory, and the CLI's range checks.

`ctest -R '^wasm-core$'` pins the machine's numeric and stateful half: locals and a
counted loop, all three `br_table` arms, `select`, an `if` with a result, i64 shifts,
f64 arithmetic, `f32.nearest`'s round-half-to-even, `i32.clz`, `i32.store` / `load` and
`store8`, the config round trip (including a result left under the arguments), a mutable
global, the start section, the per-instruction step budget (100 stops at 101) and the
host-byte budget.

`ctest -R '^wasm-component$'` assembles component bytes in Python and pins the mapped
component (imports, backed/unbacked members, exports, SHA-256, JSON and determinism), the
repeated-section shape, the blocked verdicts (WASI, an unpinned Pumpkin interface, a
function import, a missing `on-load`), the three name forms, the package directory, the
core-module verdict and every structural refusal.

`ctest -R '^wasm-component-run$'` builds spec-shaped components in Python — component
types, instance imports, member aliases, `canon lower`, a core module, a core
instantiation, core-export aliases and `canon lift` — and pins the linked lifecycle,
the five tracked members (including `logging.log`'s enum-and-string call) reaching
`plusmc:host` with their call trace, the v0.2 async lifecycle (`init-plugin`, async
`on-load` / `on-unload`, `task.return`, resource drop and the error result), a lifted
string result with post-return, the deterministic JSON, accepted
memory/realloc/post-return options, and the refusals: a missing
`on-load`, an untracked interface, an async import, a record member, a signature
mismatch, a bad memory option, the async option, two core modules, a parameterised
entry point, an out-of-range lift, a missing `task.return` and a budget stop.

`ctest -R '^wasm-server$'` starts the real server with two `+mc-wasm.toml` packages and
checks the core module's load/enable output and host routing through the server log, its
persisted config file, the disable at shutdown, a v0.2 component's `init-plugin` / async
`on-load` / async `on-unload`, and the bad-path startup error.

## 9. What this build does not have (the honest list)

- **The linked shape is still narrow.** A component runs when it holds one core module,
  imports tracked Pumpkin interfaces, lowers their backed members, binds them through
  one core instantiation, and exports +MC's lifecycle as zero-argument lifts or
  Pumpkin v0.2's `init-plugin` and async `on-load` / `on-unload`. A second module,
  nested or component instances, outer aliases, records, resource methods and async
  canon lowers are refused by name.
- **Strings are two-way on a lift; logging.log now uses the argument side.** A direct
  `plusmc:host` import can take a UTF-8 string parameter, and `logging.log` carries its
  enum level plus message through the same memory-0 path to `plusmc:host/log_level`. A
  lifted `string` result is read from its return area and `post-return` runs; a
  *lowered* string result still needs the host to call `cabi_realloc`, so text returned
  by a host import is not hosted. `player.send-system-message` and `log-tracing`
  remain unbacked.
- **The tracked table is mostly unbacked on purpose.** Only `server.get-player-count`,
  `world.get-time-of-day`, the two weather predicates and `logging.log` have a
  `plusmc:host` call whose shape can carry them. `log-tracing` takes a list,
  `player.send-system-message` takes a `text-component`, every setter is `async`, and
  every resource method carries an implicit handle. Five members execute; the interfaces
  are still mostly unbacked.
- **No real Pumpkin plugin runs.** The server host exists (`--wasm-plugins`,
  `src/server/wasm_plugins.cpp`): a core-module package loads, sees live players and
  blocks, persists its config and unloads on shutdown. A component package that imports
  one of the five backed members can now execute the v0.2 async lifecycle, but a real
  Pumpkin plugin imports about thirty interfaces; the async import ABI, records,
  `text-component` and resource methods are still missing, so it is still refused
  before it executes.
- **No persistence in the CLI host.** Its block and config maps live for one run; a
  plugin's state across restarts belongs to the server host.
- **Not a validator or a JIT.** Full static type validation is not performed (invalid
  stack use traps at the instruction), and the MVP subset excludes tables, reference
  types, SIMD, threads, exceptions, tail calls, bulk memory and multi-value results.
- **`hostable` is not a behavioral verdict.** It says the imports can be satisfied, not
  that the plugin does what its manifest claims.

## 10. Next slice

1. **Slice 3 — the component adapter (landed, §11).** Interface mapping, `canon lower`,
   the minimal component linker and the five backed members now execute, together with
   v0.2's async lifecycle. What remains: the async import ABI (async canon lowers for
   setters), the remaining tracked interfaces, record arguments, `text-component`,
   resource methods and host-returned strings through `cabi_realloc`. Only after those
   does one real Pumpkin plugin run end to end.
2. **The live server host (landed, §6).** `plusmc --wasm-plugins <dir>` loads gated
   core-module and component packages before the listener, answers `Host` from live
   world, player and entity state, persists per-plugin config, and runs `disable` /
   `on-unload` at shutdown. Component hosting uses the linked v0.2 lifecycle, including
   `init-plugin`, async `on-load` and async `on-unload`.

## 11. Slice 3 — the component adapter

Pumpkin plugins are components, so their imports are WIT interfaces in the
component-model encoding, not core-module imports. `plusmc-wasm-adapt` reads the import
and export sections with the same bounded reader as the gate and answers the only
question that can be answered without executing anything: which interfaces does the
component ask for, and which of their members does the tracked host table have a call
for?

```sh
./build/plusmc-wasm-adapt plugin.wasm            # readable mapping report
./build/plusmc-wasm-adapt plugins/claims/        # a package directory
./build/plusmc-wasm-adapt plugin.wasm --json     # machine-readable
./build/plusmc-wasm-adapt plugin.wasm --require-mapped   # exit 1 unless mapped
./build/plusmc-wasm-adapt plugin.wasm --require-full     # exit 1 unless every member is backed
```

It is a separate executable while the slice-2 runtime owns the `plusmc-wasm` driver's
command set, so the two slices do not edit one tool source.

### The tracked table

| Interface | Backed members | Declared but unbacked |
|---|---|---|
| `pumpkin:plugin/logging@0.2.0` | `log(level: level, message: string)` → `log_level` (enum discriminant plus string) | `log-tracing(event: list<u8>)` |
| `pumpkin:plugin/server@0.2.0` | `[method]server.get-player-count() -> u32` → `player_count` | `[method]server.broadcast(message)` (`async`), and every other resource method |
| `pumpkin:plugin/world@0.2.0` | `[method]world.get-time-of-day() -> u64` → `world_time`; `[method]world.is-raining() -> bool` / `is-thundering() -> bool` → `world_weather` (derived from the mode: rain is mode ≠ 0, thunder mode = 2) | `[method]world.get-block(pos: block-pos) -> block` (record), `[method]world.set-block(...)` (`async`, records and flags), and every other resource method |
| `pumpkin:plugin/player@0.2.0` | — | `[method]player.send-system-message(text: text-component, overlay: bool)`, `[method]player.chat(message)` (`async`), and every other resource method |

The signatures are the real `pumpkin-plugin-wit` v0.2 declarations (`log.wit`,
`server.wit`, `world.wit`, `player.wit`), member for member — not a guessed Pumpkin API.
Five tracked members have a shape this linker can carry: four zero-argument primitives
and `logging.log`'s enum plus string; the v0.2 lifecycle's async exports and owned
`context` handle are hosted separately. Everything with an async import, a resource
method's implicit `self` handle, a record, a list or a `text-component` is unbacked.

Only these four interfaces are tracked. A real Pumpkin plugin imports about thirty
(`gui`, `command`, `scheduler`, `inventory`, `entity`, ...), and every one of those is
`blocked` with its name in the report: that is the adapter's useful output, not a
failure to hide.

### Statuses

| Status | Meaning |
|---|---|
| **mapped** | Every import is a tracked instance import and `on-load` is exported. |
| **blocked** | An import is not pinned, is not an interface instance, or `on-load` is missing; every reason is listed. |
| **not-component** | A core module; `inspect` and `run` are its commands. |
| **unreadable** | The gate or the component layer did not parse; the offset or section is named. |

`coverage` is `full` when every member the table lists for every imported interface is
backed, `partial` when one is listed but unbacked. The table is a subset of each
interface, so `full` is **not** a claim that the interface is complete — it means every
tracked member is backed. No tracked interface is full today, so every real component
is `partial`, and `--require-full` is a gate nothing passes yet. Both values are
statements about the table, not about the component's behavior.

### Executing the hosted shape

`plusmc-wasm run` links and drives a component in the shape the five backed members
need: one nested core module, instance imports of tracked `pumpkin:plugin/*@0.2.0`
interfaces, aliases of their members, `canon lower` definitions, one core
instantiation, core-export aliases and `canon lift`s of `on-load` / `on-enable` /
`on-disable`, or Pumpkin v0.2's `init-plugin` and async `on-load` / `on-unload`.
`run_component` (`src/wasm/component_run.cpp`) reads every section with the same
bounded cursor as the gate, resolves the core function and instance index spaces in
definition order, checks each lowered member against the core module's flattened import
signature, and hands the module to the runtime's in-memory entry point with
`CoreImportBinding`s for the module's imports. The v0.2 exports take an owned `context`
handle and return `result<_, string>` through `task.return`; the runtime drives the
async call and reports a returned error. The report records each numeric host call as
`name=value` (`host_calls` in JSON), so a zero-argument lifecycle is observable.

That is a real link for this subset, not a general component runtime. Only one core
module and one instantiation are hosted; a component-level instance, a nested component,
an outer alias or a start definition is refused. The canonical options are decoded and
validated; a direct `plusmc:host` string parameter and `logging.log`'s enum/string are
read from memory 0, a lifted `string` result is read from its return area and the
lift's `post-return` runs, and a lowered string result still needs the host to call
`cabi_realloc`. The exports it drives are +MC's `on-load` / `on-enable` / `on-disable`
or Pumpkin v0.2's `init-plugin: func()`, `on-load: async func(context: context) ->
result<_, string>` and `on-unload: async func(context: context) -> result<_, string>`.
The async lifecycle path is hosted; the async **import** path is not, so a real Pumpkin
plugin is still refused before anything runs.

### What this half is not

- **It is not a general component linker.** One core module, one instantiation, no
  component-level instances, no nested components, no outer aliases. The index-space
  walk is real for that subset; a wider component is refused by name.
- **It does not implement async imports, records, `text-component` or a lowered
  string result (host-returned text).** Five members execute: four zero-argument
  primitives and `logging.log` with its enum and string, plus v0.2's async lifecycle
  exports. `log-tracing`, `player.send-system-message`, every setter, every record
  method and every async import are reported and refused as unbacked.
- **The table is a subset of each interface.** An empty `host` cell is reported as
  `unbacked`, unlisted members are not assessed, and no tracked interface is complete.
  `--require-full` is therefore the CI gate for "every member this table tracks is
  backed"; nothing passes it today.
