# Phase 8 — Pumpkin-WASM plugin compatibility

**Status: slices 1–4 landed — the package gate, the pinned runtime, the component layer,
and the live server host. The component table tracks 34 Pumpkin v0.2 interfaces: 23
type-only interfaces and eleven callable ones, with 156 backed members; the context
interface, the command resource and its `command-node` builder are complete. It also
carries the typed `context`/`server`/`world` handle chain, the data folder and the
permission/marketplace registrations, and executes them through a canon-lifted
lifecycle. Its compiled-core path executes a compiler-produced component with the full
v0.2 import surface; members without host semantics trap by name if called.**
The live server dispatches a registered `handle-command` and its
`handle-command-suggestion` through typed sender and consumed-args resources, and
advertises every loaded package's command tree in the client's `commands` packet,
encoded once per plugin generation rather than once per join. Both command export
forms are hosted: the sync callback and the async stackful form that completes
through `task.return`, whose success count reaches the dispatcher. An error result
reaches the sender by its `command-error` case name (`invalid-consumption`,
`invalid-requirement`, `permission-denied` or `command-failed`), never as a
pointer read out as text. Both forms' failure branches are exercised over a live
connection, not only inspected: the async fixture reports `permission-denied`
through `task.return`, and the hand-assembled
`tests/fixtures/wasm/sync_command_error.py` writes a `result<s32, command-error>`
area with case `invalid-requirement` and returns its pointer, which the sender
receives as `Command failed: invalid-requirement` while the log shows no
string-shaped payload read and no dropped reply. Every argument type
the runtime can produce maps to a real parser id and property payload — `difficulty`
is advertised as a single-word string, the one type this protocol revision has no
`minecraft:difficulty` parser id for — so nothing that can reach dispatch is left
unadvertised. A checked-in `cargo component` artifact using the real v0.2 package,
interface and member names exercises the backed read/log path, the compiled async
`player.chat` and `world.set-block` imports, `server.broadcast`, all-player and per-world player
enumeration and exact-name player lookup, the styled `text-component` builders and `player.send-system-message` with
`overlay=true`, the scheduler's `handle-task` callback, UUID/i18n utility calls and the complete item-stack surface (identity/count, durability, enchantments, lore/custom names, item model/glint, attribute modifiers, custom NBT and opaque data components), with typed `context`/`server`/`world`
handles and a registered `server-tick-start` handler (check 34,
`tests/fixtures/wasm/pumpkin_plugin/`; check 37 replays it with `--host-player Buffy`,
so `player.chat` and the system message use the handle returned by
`server.get-player-by-name`; check 38 exercises the async-lower task path for
`player.chat` and `world.set-block`; check 39 links `option<player>` on the strict
path; check 40 strictly links the item-stack constructor, model/glint options,
attribute-modifier records, enchantment records/lists, lore and custom-name text handles,
nested NBT and opaque data components; the live server
test drives the tick). The 156 backed members are `server.get-difficulty`, `server.get-motd`,
`server.get-player-count`, `server.get-all-players`, `server.get-player-count-in-world`,
`server.get-players-in-world`,
`server.get-max-players`, `server.is-online-mode`, `server.has-whitelist`,
`server.get-view-distance`, `server.get-simulation-distance`,
`server.get-default-gamemode`, `server.get-player-by-name`,
`server.get-world-by-name`, `server.has-world`, `server.broadcast`, `world.get-time-of-day`, `world.is-raining`,
`world.is-thundering`, `world.get-block-state-id`, `world.get-block`,
`world.get-block-id`, `world.set-time-of-day`, `world.set-block`, `player.get-id`, `player.get-name`,
`player.get-position`, `player.get-yaw`, `player.get-pitch`, `player.get-gamemode`, `player.get-permission-level`,
`player.get-world`, `player.is-sneaking`, `player.is-sprinting`, `player.is-on-ground`,
`player.get-health`, `player.get-max-health`, `player.get-food-level`,
`player.get-saturation`, `player.get-exhaustion`, `player.get-absorption`,
`player.get-experience-level`, `player.get-experience-progress`,
`player.get-experience-points`, `player.get-camera-entity-id`, `player.get-selected-slot`,
`player.is-flying`, `player.has-open-inventory`, `player.chat`,
`player.send-system-message`, `logging.log`, `logging.log-tracing`, the 19
`text-component` members (`text`, `add-text`, `add-child`, colour, five boolean
styles, insertion, font, five click builders, page change and hover-text), the
`context` members (`get-data-folder`, `get-server`, `register-event`, `register-command`,
`register-permission`, `get-marketplace-metadata`), the `command` resource constructor,
`then` and `execute-with-handler-id`, and the `command-node` builder with `literal`,
`argument` (all 53 `argument-type` cases and their numeric/string payloads),
`then`, `execute-with-handler-id`, `suggest-with-handler-id` and
`require-with-handler-id`; the three `scheduler` members
(`schedule-delayed-task`, `schedule-repeating-task`, `cancel-task`); all three `uuid`
members (`generate`, `parse`, `to-string`); both `i18n` members (`translate`,
`load-translations`); and all 44 `item-stack` members: the constructor and
identity/count group (`get-registry-key`, `get-count`, `set-count`,
`get-max-count`, `clone`, `with-count`, `is-similar`), the eight durability
members (`get-damage`, `set-damage`, `get-max-damage`, `is-damageable`,
`is-unbreakable`, `set-unbreakable`, `get-repair-cost`, `set-repair-cost`), the
eight enchantment members (`get-enchantments`, `add-enchantment`,
`remove-enchantment`, `get-custom-enchantments`, `add-custom-enchantment`,
`remove-custom-enchantment`, `get-custom-enchantment-level`,
`has-custom-enchantment`), the five lore/custom-name members (`get-lore`,
`set-lore`, `add-lore`, `get-custom-name`, `set-custom-name`), the four
item-model/glint members (`get-item-model`, `set-item-model`,
`get-enchantment-glint-override`, `set-enchantment-glint-override`), the four
attribute-modifier members (`get-attribute-modifiers`, `add-attribute-modifier`,
`remove-attribute-modifiers`, `clear-attribute-modifiers`), the four namespaced
custom-data members (`set-custom-data`, `get-custom-data`, `remove-custom-data`,
`has-custom-data`) and the three data-component members (`get-components`,
`set-component`, `remove-component`).
`server.get-world-by-name` is hosted
as the typed `server` -> `world` step, and a registered
`server-tick-start` handler is dispatched through `handle-event`. Every tracked
`context` member now has a host call. Every other imported member
resolves to a trapping host import, not Pumpkin semantics, because resource methods
outside the strict item-stack
shapes, remaining complex record shapes, JSON/serialization text members, and the
unlisted interfaces are not lowered yet (§11).

**Live command requirement gap:** command nodes can register
`require-with-handler-id`, but the server dispatcher does not invoke this callback.
If a command path selects such a node, execution fails closed with
`Command requirement handlers are not supported`. Command callbacks, suggestions,
and command-error results are covered; this requirement-handler behavior is not.

Phase 8 is
the bonus ecosystem adapter in
`docs/PLAN.md` §9.5: run PumpkinMC's `.wasm` plugins on +MC by implementing their WIT
interfaces on a WASM runtime. Slice 1 is the bounded reader and pinned host capability
table every module must pass; slice 2 is +MC's own MVP interpreter, which instantiates a
hostable core module and calls its lifecycle exports under hard instruction, memory,
call-depth, wall-clock and host-byte budgets; slice 3 reads the component layer, maps
Pumpkin v0.2 interfaces onto the host table (§11) and links a component whose imports
are those 156 backed members and the v0.2 async lifecycle (§6); slice 4 loads core-module and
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
| Config | `config_get`, `config_get_string`, `config_keys`, `config_pair`, `config_set` |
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
| **refused** | The module was not hosted: a non-zero lifecycle result, a missing export, or a load-time refusal (an unsupported opcode or value type, a malformed body). |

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
MVP numeric/control/memory subset plus funcref tables, element segments, reference types,
typed `select`, saturating conversions and bulk memory (`memory.copy`, `memory.fill`,
`memory.init`, and the table init/copy/grow/size/fill instructions), with no JIT. A
compiler-produced Rust module using `call_indirect` and bulk memory is part of the
regression corpus. `externref`, SIMD, threads, exceptions, tail calls and multi-value
results are refused at load with the feature named, and every body is walked once before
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

`run` also accepts a component and links the shape the 156 backed Pumpkin v0.2 members
need: one nested core module, instance imports of tracked `pumpkin:plugin/*@0.2.0`
interfaces, function aliases of their members, `canon lower` definitions, one core
instantiation binding the module's imports, core-export aliases, and `canon lift`s of +MC's
`on-load` / `on-enable` / `on-disable` or Pumpkin's `init-plugin` / `on-load` /
`on-unload`. Each lowered member is resolved to the
`plusmc:host` call the tracked table names, flattened against the core module's import
signature, and passed to the runtime as a core import binding. The lifted lifecycle
functions then run against those bindings under the same budgets; the report says
`component:` and `"kind":"component"`, and records every numeric host call as
`name=value` (`host_calls` in JSON) so a zero-argument lifecycle is observable; a
block read also records `world_get_block_at=x,y,z`, which lets the compiled
fixture verify that its `block-pos` fields crossed the canonical ABI intact.

The canonical options are decoded and validated: `string-encoding=utf8` is accepted,
utf16 and latin1+utf16 are refused, and on a lifecycle lift a `memory` index must be
the module's memory 0 while `realloc` and `post-return` must name module functions. A
direct `plusmc:host` import may take a string: the lower's `memory` option names the
module's memory 0, the runtime reads the `(pointer, length)` pair from it, and
`plusmc:host/log` records the text (a fixture reaches the host with "hello").
Pumpkin's `logging.log` uses the same path: its enum level flattens to `i32` and its
message reaches `plusmc:host/log_level` as a `(pointer, length)` pair. A lifted
`string` result is read from its `(pointer, length)` return area and the lift's
`post-return` function is called; a *lowered* string result is written into a return
area the host allocates through the module's `cabi_realloc`, which is what
`plusmc:host/config_get_string` does. A *lowered* `list<string>` result uses the same
path: `plusmc:host/config_keys` returns the host's config keys, and the host allocates
the canonical `(pointer, length)` pair, the 8-byte-per-element array and each UTF-8 key
through `cabi_realloc`. A *lowered* `record { key: string, value: string }` result uses a
16-byte return area, with one 8-byte string pair per field allocated through the same
`cabi_realloc` path; `plusmc:host/config_pair` is the backed form. The strict linker
refuses everything outside
that subset before anything executes, with the piece named: an untracked interface, an
unbacked member, a record/list/option shape outside the supported `block-pos`, item-stack
attribute/NBT/component and config result forms, an unsupported resource method, an
async canon lower with a result or outside the three tracked async members, a second
core module, nested or component instances, outer aliases, a start definition, a
parameterised lifecycle entry, or an export that does not name a lift. A
compiler-shaped component that meets the compiled-core gate instead takes the explicit
compiled-core path in §11: its lifecycle core module is selected and backed imports are
bound; unbacked imports trap by name if called. Pumpkin v0.2's `init-plugin` and async `on-load` /
`on-unload` are hosted: the owned `context` handle is passed to the async lift and the
module returns through `task.return`; `on-load`'s `result<_, string>` error is reported.
The async **import** ABI outside the tracked table, the remaining interfaces, record
arguments other than `block-pos` and the canonical `block` pointer, other record
shapes, general list parameters and the JSON/serialization text members remain blockers
for a plugin's non-logging behavior. `player.chat`, `world.set-block` and
`server.broadcast` are hosted through canonical lowerings, either synchronous or
through the async subtask/waitable-set path; styled `text-component` trees,
`option<player>`, and `player.send-system-message` with its real overlay flag use the
same typed resource path. The compiler's spilled `set-block` parameter tuple is decoded
by the compiled-core host.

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
  initial memory, an `externref` table/SIMD/atomic opcode, a multi-value result, a
  malformed body and a body that runs past its declared size are all refusals before the
  first host call.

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
divide-by-zero and invalid-conversion traps, acceptance of a table section and a
saturating conversion, refusals for a non-zero load, a missing export, a WASI import and a
data segment outside the initial memory, the CLI's range checks, and a compiler-produced
Rust module whose table, element segment, indirect calls and bulk-memory instructions run
end to end.

`ctest -R '^wasm-core$'` pins the machine's numeric and stateful half: locals and a
counted loop, all three `br_table` arms, `select`, an `if` with a result, i64 shifts,
f64 arithmetic, `f32.nearest`'s round-half-to-even, `i32.clz`, `i32.store` / `load` and
`store8`, the config round trip (including a result left under the arguments), a mutable
global, the start section, the per-instruction step budget (100 stops at 101) and the
host-byte budget.

`ctest -R '^wasm-component$'` assembles component bytes in Python and pins the mapped
component (imports, backed/unbacked members, exports, SHA-256, JSON and determinism), the
repeated-section shape, the stub verdicts (WASI and an unpinned Pumpkin interface map to
the disclosed `component_stub`), the still-blocked function import and missing `on-load`,
the three name forms, the package directory, the core-module verdict and every structural
refusal. It also assembles a logging-only component, asserts `coverage: full`, and
accepts it with `--require-full`.

`ctest -R '^wasm-component-run$'` builds spec-shaped components in Python — component
types, instance imports, member aliases, `canon lower`, a core module, a core
instantiation, core-export aliases and `canon lift` — and pins the linked lifecycle,
the 156 backed members (including `logging.log`'s enum-and-string call,
`get-block-state-id`'s named `block-pos` record, `get-block`'s full 15-field
`block` record allocated through `cabi_realloc`, `log-tracing`'s opaque
`list<u8>` payload, the async `player.chat` / `world.set-block` /
`server.broadcast` members, the styled `text-component` builders, and the overlay
`player.send-system-message` path, and `item-stack.get-registry-key`'s
lowered string result through `cabi_realloc`)
reaching `plusmc:host` with their
call trace, the v0.2 async lifecycle (`init-plugin`, async
`on-load` / `on-unload`, `task.return`, resource drop and the error result), a lifted
string result with post-return, a lowered string result, a lowered `list<string>`
result and a lowered two-string record result allocated through the module's
`cabi_realloc`, a Rust-produced component whose
lifted lifecycle uses `wit-component`'s spaced function indices, a checked-in
`cargo component` artifact built from the real v0.2 package/interface/member names
with a synchronous lifecycle (its `context` -> `server` -> `world` chain, six reads,
`logging.log`, and the compiled async `player.chat` / `world.set-block` imports all
reach the host), check 37's host-player replay of the same artifact
(`server.broadcast`, player lookup, text resource and `player.send-system-message`),
the deterministic JSON, accepted memory/realloc/post-return options, and the refusals: a missing
`on-load`, an untracked interface, a wrongly shaped async member, a record member, a signature
mismatch, a bad memory option, an async option on a synchronous lift, two core modules, a parameterised
entry point, an out-of-range lift, a missing `task.return` and a budget stop. Check 40
strictly links the item-stack constructor, model/glint options, attribute-modifier
records, NBT variant/tree, data-component-value, enchantment records/lists, lore handles
and custom-name option<text-component> shapes; it has no component-instance definition,
so it is never routed to the compiled-core path. Check 41 strictly lowers
i18n.translate's string result, check 42 strictly lowers uuid.to-string through the
uuid record, and check 43 drives player.get-name through an async context -> server ->
host-issued player handle chain.

`ctest -R '^wasm-server$'` starts the real server with two `+mc-wasm.toml` packages and
checks the core module's load/enable output and host routing through the server log, its
persisted config file, the disable at shutdown, a v0.2 component's `init-plugin` / async
`on-load` / async `on-unload`, and the bad-path startup error.

## 9. What this build does not have (the honest list)

- **The type-aware linked shape is still narrow.** A component is linked with real
  member semantics when it holds one core module, imports tracked Pumpkin interfaces,
  lowers their backed members, binds them through one core instantiation, and exports
  +MC's lifecycle as zero-argument lifts or Pumpkin v0.2's `init-plugin` and async
  `on-load` / `on-unload`. A second module, nested or component instances, outer aliases,
  record/list/option shapes outside the supported `block-pos`, item-stack and config
  forms, unsupported resource methods and async lowers outside the three tracked async
  members (or with a result) are refused by name on the strict path. The async
  lowers for `player.chat` / `world.set-block` / `server.broadcast` return a
  subtask status and are delivered through `waitable-set.join` / `wait`. The
  compiled-core path can select a lifecycle module from a multi-module artifact; it
  binds backed imports and traps unbacked ones by name.
- **Strings work in both directions now.** A direct `plusmc:host` import can take a
  UTF-8 string parameter, and `logging.log` carries its enum level plus message through
  the same memory-0 path to `plusmc:host/log_level`. A lifted `string` result is read
  from its return area and `post-return` runs; a *lowered* string result is allocated by
  the host through the module's `cabi_realloc` (`plusmc:host/config_get_string`); a
  lowered `list<string>` result does the same through `plusmc:host/config_keys`, a
  two-string record result does it through `plusmc:host/config_pair`, and the full
  `block` result does it through `plusmc:host/world_get_block_info` (the 56-byte
  canonical record, with its name and `state-ids` list allocated the same way).
  `player.send-system-message` and `server.broadcast` now use host calls. A
  `text-component` is a structured tree (colour, the five boolean styles, insertion,
  font, click events, hover text and children), and `overlay=true` sets the existing
  SystemChat action-bar flag rather than opening a second channel.
- **The tracked table backs every callable member it lists, but remains a subset.** The 156 backed members have a `plusmc:host` call whose shape can carry them, including the
  typed player/text handles, `server.get-player-by-name`'s option result, the async
  setters and `server.broadcast`. Every resource method still carries an implicit
  handle, and the real interfaces contain many more members. The interfaces are still
  mostly unbacked.
- **A full-surface plugin loads, but most members are stubs.** The server host exists
  (`--wasm-plugins`, `src/server/wasm_plugins.cpp`): a core-module package loads, sees
  live players and blocks, persists its config and unloads on shutdown. A
  compiler-produced component importing the full v0.2 world now loads and executes
  `init-plugin`, `on-load` and `on-unload`; `logging.log`, `logging.log-tracing`,  the eight tracked world members and the messaging/player/text calls have real host behavior. The checked-in
  `cargo component` artifact exercises the adapter path end to end: player count, the
  `minecraft:overworld` lookup, time, rain, thunder and a block-state id reach the host
  from both callbacks, and `logging.log` records each result. Its resource chain uses a
  typed, drop-invalidated handle table; `context.register-event` records a real
  tick registration, and the live server dispatches `server-tick-start` to the
  compiled  `handle-event`. Every other imported interface is bound to a trapping
  host import (`component_stub`). Async imports outside the tracked table, record
  arguments other than `block-pos`, record shapes other than the two-string result and
  the block result, general list parameters, JSON/serialization text members and most
  remaining resource methods still have no Pumpkin semantics, so a plugin whose load
  path calls one traps instead of receiving a fabricated result.
- **No persistence in the CLI host.** Its block and config maps live for one run; a
  plugin's state across restarts belongs to the server host.
- **Not a validator or a JIT.** Full static type validation is not performed (invalid
  stack use traps at the instruction). `externref`, SIMD, threads, exceptions, tail calls
  and multi-value results are excluded; funcref tables, reference types, typed `select`,
  saturating conversions and bulk memory are hosted.
- **`hostable` is not a behavioral verdict.** It says the imports can be satisfied, not
  that the plugin does what its manifest claims.

## 10. Next slice

1. **Slice 3 — the component adapter (landed, §11).** Interface mapping, `canon lower`,
   the minimal component linker and the 156 backed members now execute, together
   with v0.2's async lifecycle. Loading is no longer the blocker: the explicit
   compiled-core path runs a full-surface artifact. The first callback path now lands: typed
   resource handles, `context.get-server`, `server.get-world-by-name`, `register-event`
   and a synchronous `server-tick-start` `handle-event` run in the live server. What
   remains is real semantics for async imports outside the tracked table, the remaining
   interfaces, record/list shapes outside the supported item-stack and config forms, the
   JSON/serialization text members and resource methods outside the item-stack shapes. Only after those does a
   plugin's non-logging behavior match Pumpkin.
2. **The live server host (landed, §6).** `plusmc --wasm-plugins <dir>` loads gated
   core-module and component packages before the listener, answers `Host` from live
   world, player and entity state, persists per-plugin config, and runs `disable` /
   `on-unload` at shutdown. Component hosting uses the linked v0.2 lifecycle, including
   `init-plugin`, async `on-load` and async `on-unload`.
3. **The live command surface (landed).** A registered command is dispatched through
   typed sender and consumed-args resources, its suggestion handler answers a live
   tab-completion request, and every loaded package's node tree is advertised in the
   client's `commands` packet. The body is encoded once per plugin generation
   (`wasm_plugins().command_generation()`) and shared by every join, so a thousand
   logins do not rebuild the tree. A command whose argument type this build cannot
   express is left out of the packet rather than advertised with a parser id that
   would desync the client, and a name a built-in already owns is skipped. Requests
   no plugin owns fall back to the canonical built-in tree for literals, gamemode,
   time and boolean values, item/block/registry ids, coordinates and
   online-player/entity selectors. A plugin suggestion's tooltip is serialized as
   the packet's component field instead of being dropped.
   A registered command may export either form of `handle-command`: the callback form
   that writes a result area and returns its pointer, or the async stackful form
   `(i32,i32,i32,i32)->()` that finishes through `task.return`; the linker recognises
   both in a compiler-produced module (the `[task-return]handle-command` import and a
   `handle-command` or `[async]handle-command` export) and the dispatcher reads the
   async success count from the task. Every argument type the runtime can produce now
   maps to a parser id with its real property payload; `difficulty` is the only one
   without a parser id in this revision, so it is advertised as a single-word string,
   which is what vanilla's own `/difficulty` offers the client. Nothing reachable is
   left unadvertised, and the fail-closed branch stays as a guard for a type a later
   revision adds. The node budget is checked against a command's whole subtree before
   it is appended, so the cached packet body cannot be overshot by one oversized
   command.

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
| `pumpkin:plugin/logging@0.2.0` | `log(level: level, message: string)` → `log_level` (enum discriminant plus string); `log-tracing(event: list<u8>)` → `log_tracing` (canonical pointer/length byte pair) | — |
| `pumpkin:plugin/text@0.2.0` | `text` → `text_text`; `add-text` → `text_add_text`; `add-child` → `text_add_child`; `color-named` / `color-rgb`; `bold`, `italic`, `underlined`, `strikethrough`, `obfuscated`; `insertion`; `font`; `click-open-url`, `click-open-file`, `click-run-command`, `click-suggest-command`, `click-change-page`, `click-copy-to-clipboard`; `hover-show-text` (typed text tree, including `rgb-color` and `named-color`) | gradients/rainbow, JSON/legacy parsing-encoding, `get-text`, `to-pretty-console`, item/entity hovers, shadow colour and the translate/custom constructors |
| `pumpkin:plugin/server@0.2.0` | `[method]server.get-difficulty() -> difficulty` → `server_difficulty`; `[method]server.get-motd() -> string` → `server_motd` (the live server's startup MOTD); `[method]server.get-player-count() -> u32` → `player_count`; `[method]server.get-all-players() -> list<player>` → `server_all_players` (the live registry's connected-player names as typed handles); `[method]server.get-player-count-in-world(world-ref: %world) -> u32` → `server_player_count_in_world` (the live registry's count for the named world); `[method]server.get-players-in-world(world-ref: %world) -> list<player>` → `server_players_in_world` (the named world's connected players as typed handles); `[method]server.get-max-players() -> u32` → `server_max_players`; `[method]server.is-online-mode() -> bool` → `server_online_mode`; `[method]server.has-whitelist() -> bool` → `server_whitelist_enabled`; `[method]server.get-view-distance() -> u8` → `server_view_distance`; `[method]server.get-simulation-distance() -> u8` → `server_simulation_distance`; `[method]server.get-default-gamemode() -> game-mode` → `server_default_gamemode` (the seven settings read the live `SessionSettings`; player count reads the live player registry); `[method]server.get-player-by-name(name: string) -> option<player>` → `server_player_by_name` (typed player handle); `[method]server.get-world-by-name(name: string) -> option<%world>` → `pumpkin_server_world_by_name` (typed world handle); `[method]server.has-world(name: string) -> bool` → `server_has_world` (a name the host's world registry knows); `[method]server.broadcast(message: string)` → `server_broadcast` (recipient count; async completes synchronously) | every other resource method |
| `pumpkin:plugin/world@0.2.0` | `[method]world.get-time-of-day() -> u64` → `world_time`; `[method]world.is-raining() -> bool` / `is-thundering() -> bool` → `world_weather` (derived from the mode: rain is mode ≠ 0, thunder mode = 2); `[method]world.get-block-state-id(pos: block-pos) -> u16` → `world_get_block` (a named three-`s32` record); `[method]world.get-block(pos: block-pos) -> block` → `world_get_block_info` (the full 15-field record, allocated through `cabi_realloc`); `[method]world.get-block-id(pos: block-pos) -> u16` → `world_get_block_id` (the world handle plus `block-pos`, answered with the registry type id); `[method]world.set-time-of-day(time: u64)` → `world_set_time` (the world handle plus the tick count); `[method]world.set-block(pos: block-pos, block: block, update-flags: block-flags)` → `pumpkin_world_set_block` (block record pointer plus flags; the async member completes synchronously) | every other resource method |
| `pumpkin:plugin/player@0.2.0` | `[method]player.chat(message: string)` → `player_chat` (the async member completes synchronously); `[method]player.get-id() -> uuid` → `player_get_id` (the live snapshotted session UUID; the CLI host-player has a deterministic UUID); `[method]player.get-name() -> string` → `player_get_name` (the name on the host-issued player handle); `[method]player.get-position() -> position` → `player_get_position` (three `f64`s copied under the registry lock); `[method]player.get-yaw() -> f32` / `get-pitch() -> f32` → `player_get_yaw` / `player_get_pitch`; `[method]player.get-gamemode() -> game-mode` → `player_get_gamemode` (the live snapshot's game-mode discriminant); `[method]player.get-world() -> %world` → `player_get_world` (the player's mirrored dimension as a typed world handle); `[method]player.is-sneaking() -> bool` / `is-sprinting() -> bool` / `is-on-ground() -> bool` → `player_is_sneaking` / `player_is_sprinting` / `player_is_on_ground` (the live snapshot's movement flags); `[method]player.get-health() -> f32` → `player_get_health` (the live snapshot's current health); `[method]player.get-max-health() -> f32` → `player_get_max_health`, `[method]player.get-food-level() -> u8` → `player_get_food_level`, `[method]player.get-saturation() -> f32` → `player_get_saturation`, `[method]player.get-exhaustion() -> f32` → `player_get_exhaustion` (the live snapshot's attribute-adjusted health ceiling and food bar); `[method]player.get-absorption() -> f32` → `player_get_absorption` (the live snapshot's current absorption); `[method]player.get-experience-level() -> s32` → `player_get_experience_level`, `[method]player.get-experience-progress() -> f32` → `player_get_experience_progress`, `[method]player.get-experience-points() -> s32` → `player_get_experience_points` (the live snapshot's experience values); `[method]player.get-camera-entity-id() -> u32` → `player_get_camera_entity_id` (the live snapshot's entity id; +MC never overrides the camera); `[method]player.get-permission-level() -> permission-level` → `player_get_permission_level` (the configured ops level, 0 for a non-operator); `[method]player.get-selected-slot() -> u8` → `player_get_selected_slot` (the held hotbar slot); `[method]player.is-flying() -> bool` → `player_is_flying`; `[method]player.has-open-inventory() -> bool` → `player_has_open_inventory` (the live snapshot's flying and block-menu flags); `[method]player.send-system-message(text: text-component, overlay: bool)` → `player_send_system_message` (rich text; `overlay` sets the existing SystemChat action-bar flag) | every other resource method |
| `pumpkin:plugin/scheduler@0.2.0` | `schedule-delayed-task(handler-id: u32, delay-ticks: u64) -> u32` → `scheduler_schedule_delayed`; `schedule-repeating-task(handler-id, delay-ticks, period-ticks) -> u32` → `scheduler_schedule_repeating`; `cancel-task(task-id: u32)` → `scheduler_cancel` (a per-instance queue driven by the live tick; repeating tasks reschedule after each callback) | — |
| `pumpkin:plugin/uuid@0.2.0` | `generate() -> uuid` → `uuid_generate` (RFC 4126 v4 record); `parse(s: string) -> option<uuid>` → `uuid_parse` (standard 36-character form, validated); `to-string(id: uuid) -> string` → `uuid_to_string` | — |
| `pumpkin:plugin/item-stack@0.2.0` | `constructor(registry-key: string, count: u8)` → `item_stack_new`; `get-registry-key() -> string`; `get-count() / set-count(count)`; `get-max-count()`; `clone()`; `with-count(count)`; `is-similar(other)`; `get-damage() / set-damage(damage)`; `get-max-damage()`; `is-damageable()`; `is-unbreakable() / set-unbreakable(unbreakable)`; `get-repair-cost() / set-repair-cost(cost)`; `get-item-model() -> option<string>`; `set-item-model(model)`; `get-enchantment-glint-override() -> option<bool>`; `set-enchantment-glint-override(glint)`; `get-enchantments()`; `add-enchantment(enchantment, level)`; `remove-enchantment(enchantment)`; `get-custom-enchantments()`; `add-custom-enchantment(enchantment-id, level)`; `remove-custom-enchantment(enchantment-id)`; `get-custom-enchantment-level(enchantment-id) -> option<u32>`; `has-custom-enchantment(enchantment-id) -> bool`; `get-attribute-modifiers() -> list<item-attribute-modifier>`; `add-attribute-modifier(modifier)`; `remove-attribute-modifiers(attribute)`; `clear-attribute-modifiers()`; `get-lore() -> list<text-component>`; `set-lore(lore)`; `add-lore(line)`; `get-custom-name() -> option<text-component>`; `set-custom-name(name)`; `set-custom-data(namespace, key, value)`; `get-custom-data(namespace, key) -> option<nbt-tree>`; `remove-custom-data(namespace, key)`; `has-custom-data(namespace, key) -> bool`; `get-components() -> list<data-component-value>`; `set-component(component, value)`; `remove-component(component)` — all backed by a live item resource whose max count, max damage and damageability come from the host item registry; lore and names are copied `text-component` values, NBT values are decoded into the engine's `nbt::Value` tree, and generic component payloads are preserved as opaque bytes because upstream supplies only a serialized-byte contract, not a typed one | — |
| `pumpkin:plugin/i18n@0.2.0` | `translate(key: string, locale: locale) -> string` → `i18n_translate` (exact locale, then en-us, then the key); `load-translations(namespace: string, json: string, locale: locale)` → `i18n_load_translations` (flat JSON string map, stored under both the plain and namespaced key) | — |
| `pumpkin:plugin/command@0.2.0` | `constructor(names: list<string>, description: string)` → `command_new`; `[method]command.then(node: command-node)` → `command_then`; `[method]command.execute-with-handler-id(handler-id: u32)` → `command_execute` (a live resource; its names, description, resolved node tree and handler id feed `context.register-command`); `[static]command-node.literal(name: string) -> command-node` → `command_node_literal`; `[static]command-node.argument(name, %type)` → `command_node_argument` (the full v0.2 `argument-type` variant: 53 cases, UTF-8 resource selectors and exact-width `f32`/`f64`/`s32`/`s64` bounds); `[method]command-node.then(node)` → `command_node_then`; `[method]command-node.execute-with-handler-id(u32)` / `suggest-with-handler-id(u32)` / `require-with-handler-id(u32)` → `command_node_execute` / `command_node_suggest` / `command_node_require` | `command-sender` has 15 mapped members (`get-name`, the three send methods, `set-success-count`, `is-player`, `is-console`, `as-player`, `permission-level`, `has-permission-level`, `position`, `get-locale`, and the three feedback flags); `consumed-args.get-value` is mapped. The upstream `get-command-sender-type`, `has-permission` and `%world` members are not tracked. The live server dispatches a registered `handle-command` — the sync callback and the async stackful form, whose `task.return` result it awaits — and its `handle-command-suggestion` with these handles, and advertises each registered tree in the client's `commands` packet, encoded once per plugin generation and shared by every join. A `command-error` result is projected to the sender by its variant case name (`invalid-consumption`, `invalid-requirement`, `permission-denied`, `command-failed`) rather than read as a string. The tracked `arg` variant covers `simple`, `%bool` and `time`; the rest of upstream's variant is not modeled. |
| `pumpkin:plugin/context@0.2.0` | `[method]context.get-data-folder() -> string` → `pumpkin_context_get_data_folder` (the host-chosen plugin data folder); `[method]context.get-server() -> server` → `pumpkin_context_get_server` (typed server handle); `[method]context.register-event(handler-id, event-type, event-priority, blocking)` → `pumpkin_context_register_event` (records a real tick registration); `[method]context.register-command(command, permission)` → `pumpkin_context_register_command` (requires a command with a handler id and records its aliases/permission); `[method]context.register-permission(permission) -> result<_, string>` → `pumpkin_context_register_permission` (validates the namespaced node and returns the host error text); `[method]context.get-marketplace-metadata() -> option<marketplace-metadata>` → `pumpkin_context_marketplace_metadata` (the CLI answers a deterministic record; the live server returns `none` without a verified signature) | — |

The signatures are the real `pumpkin-plugin-wit` v0.2 declarations (`log.wit`,
`text.wit`, `server.wit`, `world.wit`, `player.wit`, `context.wit`, `scheduler.wit`,
`uuid.wit`, `i18n.wit`, `item-stack.wit`), member for member — not a guessed
Pumpkin API. One hundred and fifty-two backed members have a shape this linker can carry: four
zero-argument primitives, `logging.log`'s enum plus string, `logging.log-tracing`'s
`list<u8>`, `world.get-block-state-id`'s named `block-pos` record (three `s32` fields
flattened in order), `world.get-block`'s full `block` record result (its 15 fields at
the canonical offsets, with the name and `state-ids` list allocated through
`cabi_realloc`), `world.set-block`'s block record pointer plus flags, `world.get-block-id`'s world
handle plus `block-pos` result, `world.set-time-of-day`'s world handle plus `u64`,
`server.has-world`'s string name, the seven scalar server settings (each a server
handle in and one `i32` out), `get-player-count-in-world`'s server and world
handles, the three scheduler calls (handler/task ids plus
`u64` delays and periods), the player's UUID record, the player's world handle and three flag reads, max/food/saturation/exhaustion vitals, experience values and absorption float, plus the UUID utility parse/format, i18n JSON/translate
string paths and the complete item-stack resource (including `get-registry-key`'s lowered string), `player.chat`'s string, `player.get-name`'s name string, the player geometry reads (`get-position`'s 24-byte `f64` return area and `get-yaw` / `get-pitch`'s `f32` results), `server.broadcast`'s string,
`server.get-player-by-name`'s `option<player>`,
`server.get-world-by-name`'s `option<%world>` result, `server.get-player-count-in-world`'s server-and-world handle pair, `command-node.argument`'s five-value canonical variant (discriminant plus
the joined `i32,i64,i32,i64` payload), and the structured `text-component` resource (construction, children, colour,
boolean styles, insertion, font, click and hover-text) plus
`player.send-system-message`. The async members complete synchronously on the host.
The v0.2 lifecycle's async exports and owned `context` handle are hosted separately. The resource chain is typed and instance-scoped: `context.get-server`
and `server.get-world-by-name` allocate verified handles, drops invalidate them, and
`context.register-event` records a handler that the live tick dispatcher calls through
`handle-event`. Resource methods outside the strict item-stack shapes, complex record
shapes, general list parameters and the JSON/serialization text members are unbacked.

The table tracks 34 interfaces: the eleven callable ones above plus 23 interfaces that
export only value types (`advancement`, `attributes`, `bedrock-packets`, `biomes`,
`common`, `damage-types`, `data-components`, `entity-statuses`, `entity-types`,
`entity`, `event`, `forms`, `game-events`, `game-rules`, `java-dialogs`,
`java-packets`, `particles`, `permission`, `potions`, `screens`, `sounds`,
`statistics`, `status-effect`). Those have no host functions to lower, so recognising
them is complete for the adapter. A real Pumpkin plugin still imports callable
interfaces outside this subset (`gui`, `inventory`, `entity`,
...); an unlisted interface is mapped to `plusmc:host/component_stub`, a trapping host
import. The report says so in `backed: all members -> plusmc:host/component_stub` and in
a note, and coverage is partial because the import backs no member semantics; the plugin
loads, but calling one traps instead of returning data.

### Statuses

| Status | Meaning |
|---|---|
| **mapped** | Every import is an interface instance (tracked or stubbed) or a type, and `on-load` is exported. |
| **blocked** | An import is a function/module/component/value, or `on-load` is missing; every reason is listed. |
| **not-component** | A core module; `inspect` and `run` are its commands. |
| **unreadable** | The gate or the component layer did not parse; the offset or section is named. |

`coverage` is `full` only when every member the table lists for every imported interface
is backed and no unlisted interface needed a stub. It is `partial` when a listed member
is unbacked or an interface is stubbed. The table is a subset of each interface, so
`full` is **not** a claim that the interface is complete — it means every tracked member
is backed. `logging`, `player`, `server`, `text`, `world`, `scheduler`, `uuid`, `i18n`,
`item-stack`, `context` and `command` (including its `command-node` resource) can be
full today because every member listed for each is backed, and the 23 type-only
interfaces are full by construction. A full-surface plugin
still imports a stubbed interface, so `--require-full` remains a gate for it. Both
values are statements about the table, not about the component's behavior.

### Executing the hosted shape

`plusmc-wasm run` links and drives a component in the shape the 156 backed members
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

A compiler-produced component usually buries that exact shape under a linker shim and
uses standard32 core names (`cm32p2|...`) plus a callback lifecycle. For a component
with instance definitions or a multi-module WASI import surface, `run_component` selects
the explicit compiled-core path, scans every nested core module for the lifecycle,
accepts the standard32 tails, and binds each declared import to its real host member
when one exists; every other import is `component_stub`, which traps by name if called.
It accepts an async `(i32)->()` body that returns through `task.return`, a callback body
`(i32)->i32`, and the synchronous `(i32)->()` lifecycle of the checked-in `cargo
component` artifact. That artifact also runs the typed `context` -> `server` -> `world`
handle chain and a registered `server-tick-start` callback: `context.get-server` and
`server.get-world-by-name` return verified handles, drops invalidate them, and
`handle-event` receives the tick variant. This is a load path, not a full type-aware
link: backed calls have real semantics and unbacked calls trap rather than returning
zeros.

That is a real link for this subset, not a general component runtime. Only one core
module and one instantiation are hosted; a component-level instance, a nested component,
an outer alias or a start definition is refused. The canonical options are decoded and
validated; a direct `plusmc:host` string parameter and `logging.log`'s enum/string are
read from memory 0, a lifted `string` result is read from its return area and the
lift's `post-return` runs, and a lowered string or `list<string>` result is allocated
through the module's `cabi_realloc`. The exports it drives are +MC's `on-load` / `on-enable` /
`on-disable`
or Pumpkin v0.2's `init-plugin: func()`, `on-load: async func(context: context) ->
result<_, string>` and `on-unload: async func(context: context) -> result<_, string>`.
The async lifecycle path is hosted; `player.chat`, `world.set-block` and
`server.broadcast` complete synchronously, while async imports outside the tracked
table map to the trapping stub, so a full-surface plugin loads but traps if it calls one.

### What this half is not

- **It is not a general component linker.** The strict path handles one core module and
  one instantiation. The compiled-core path can select a lifecycle module from a
  multi-module artifact, but it does not execute the component graph; imports without
  host semantics trap instead of linking their records, list parameters and resources.
- **It does not implement general async imports, complex records or general list
  parameters outside the supported item-stack shapes, or the JSON/serialization text
  members.** One hundred and eighteen tracked members have
  real host behavior: four zero-argument primitives, `logging.log` with its enum and string,
  `logging.log-tracing` with its byte list, `world.get-block-state-id`'s `block-pos`
  record, `world.get-block`'s full `block` record, `world.set-block`'s block record
  pointer, `player.chat`'s string, `player.get-name`'s name string, the live
  `get-position` / `get-yaw` / `get-pitch` reads, `server.broadcast`'s string,
  `server.get-player-by-name`'s typed player, the styled text resource and
  `player.send-system-message`, the full `command-node.argument` variant, plus v0.2's
  async lifecycle exports, typed resource handles, real tick registration and the
  synchronous tick callback. The async members
  are completed synchronously; other resource methods trap, so they are not an
  approximation of Pumpkin semantics.
- **The table is a subset of each interface.** Every listed member of `logging`,
  `player`, `server`, `text`, `world`, `uuid`, `i18n`, `item-stack`, `context` and
  `command-node` is backed, but each interface is still far smaller than the real
  `pumpkin-plugin-wit` v0.2 one. `--require-full` means every tracked member is backed
  and every imported interface is tracked; a component importing only fully backed
tracked interfaces passes it, while a full-surface plugin still stays partial.
