# Phase 8 — Pumpkin-WASM plugin compatibility

**Status: slices 1 and 2 landed (the package gate and the pinned runtime); slice 3's
component adapter is landed as a static mapping probe.** Phase 8 is the bonus ecosystem
adapter in `docs/PLAN.md` §9.5: run PumpkinMC's `.wasm` plugins on +MC by implementing
their WIT interfaces on a WASM runtime. Slice 1 is the bounded reader and pinned host
capability table every module must pass; slice 2 is +MC's own MVP interpreter, which
instantiates a hostable core module and calls its lifecycle exports under hard
instruction, memory, call-depth, wall-clock and host-byte budgets; slice 3 reads the
component layer and maps Pumpkin v0.2 interfaces onto the host table (§11).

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
same `hostable` verdict, then executes the module in the engine's own interpreter —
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
| **component** | A component-layer binary. Inspected but not executed; `plusmc-wasm-adapt` reads its interfaces (§11). |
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

## 7. Bounds and refusals

- 64 MiB per module, 64 KiB per manifest, 4096 sections, 100,000 types/imports/exports,
  4096-byte names. A length claim larger than the bytes remaining is refused before any
  allocation.
- Invalid UTF-8 and NUL bytes in names are refused; duplicate exports and unknown import
  or export kinds are refused.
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

## 9. What this build does not have (the honest list)

- **The gate and the runtime do not read the component layer.** A Pumpkin `.wasm` is a
  component; `plusmc-wasm-adapt` reads its interfaces (§11), but the runtime still
  executes core modules only.
- **No canonical-ABI shim.** The adapter maps interface names and capabilities, not call
  signatures: lifting a WIT call into `plusmc:host` and instantiating a component are the
  remaining half of slice 3.
- **No server wiring yet.** `run` executes against the CLI host above, and `plusmc-wasm-adapt`
  reads interfaces without executing them. The session-side host (live world, players,
  config file) and the plugin lifecycle in a running server are the next slice.
- **No persistence in the CLI host.** Its block and config maps live for one run; a
  plugin's state across restarts belongs to the server host.
- **Not a validator or a JIT.** Full static type validation is not performed (invalid
  stack use traps at the instruction), and the MVP subset excludes tables, reference
  types, SIMD, threads, exceptions, tail calls, bulk memory and multi-value results.
- **`hostable` is not a behavioral verdict.** It says the imports can be satisfied, not
  that the plugin does what its manifest claims.

## 10. Next slice

1. **Slice 3 — the component adapter (static half landed, §11).** Read the component layer
   and the pinned `pumpkin-plugin-api` WIT world and map its interfaces onto the host
   functions. What remains is the canonical-ABI shim and one real Pumpkin plugin end to
   end.
2. **Slice 4 — the server host.** Implement `Host` over a live session (world, players,
   config file) and load/unload WASM plugins with the server's plugin lifecycle, so a
   `completed` run affects game state rather than a CLI report.

## 11. Slice 3 — the component adapter

Pumpkin plugins are components, so their imports are WIT interfaces in the
component-model encoding, not core-module imports. `plusmc-wasm-adapt` reads the import
and export sections with the same bounded reader as the gate and answers the only
question that can be answered without executing anything: which interfaces does the
component ask for, and does the pinned host table have a mapping for each?

```sh
./build/plusmc-wasm-adapt plugin.wasm            # readable mapping report
./build/plusmc-wasm-adapt plugins/claims/        # a package directory
./build/plusmc-wasm-adapt plugin.wasm --json     # machine-readable
./build/plusmc-wasm-adapt plugin.wasm --require-mapped   # exit 1 unless mapped
./build/plusmc-wasm-adapt plugin.wasm --require-full     # exit 1 unless every member is backed
```

It is a separate executable while the slice-2 runtime owns the `plusmc-wasm` driver's
command set, so the two slices do not edit one tool source.

### The pinned table

| Interface | Backed members | Declared but unbacked |
|---|---|---|
| `pumpkin:plugin/logging@0.2.0` | `log` → `plusmc:host/log` | `log-tracing` |
| `pumpkin:plugin/server@0.2.0` | `server.broadcast` → `broadcast`, `server.get-player-count` → `player_count` | — |
| `pumpkin:plugin/world@0.2.0` | `world.get-block` → `world_get_block`, `world.set-block` → `world_set_block`, `world.get-time-of-day` → `world_time`, `world.is-raining` / `world.is-thundering` → `world_weather` | — |
| `pumpkin:plugin/player@0.2.0` | `player.send-system-message` → `player_message` | `player.chat` |

Only these four interfaces are pinned. A real Pumpkin plugin imports many more (`gui`,
`command`, `scheduler`, `inventory`, `entity`, ...), and every one of those is `blocked`
with its name in the report: that is the adapter's useful output, not a failure to hide.

### Statuses

| Status | Meaning |
|---|---|
| **mapped** | Every import is a pinned instance import and `on-load` is exported. |
| **blocked** | An import is not pinned, is not an interface instance, or `on-load` is missing; every reason is listed. |
| **not-component** | A core module; `inspect` and `run` are its commands. |
| **unreadable** | The gate or the component layer did not parse; the offset or section is named. |

`coverage` is `full` when every member of every imported pinned interface is backed,
`partial` when a member is declared but unbacked. Both are statements about the pinned
table, not about the component's behavior.

### What this half is not

- **It executes nothing.** `mapped` means the interfaces have a mapping. The
  canonical-ABI shim that lifts a WIT call into `plusmc:host` and lowers the answer, and
  the runtime that instantiates the component, are the remaining half.
- **It does not resolve instance types.** A component import is an instance whose
  functions live in the type section; the adapter records the interface name and the
  table's capability, not a linked signature. A type-level conformance check belongs
  with the shim.
- **The table is a subset of Pumpkin's WIT.** An empty `host` cell is reported as
  `unbacked`; `--require-full` is the CI gate for a component that imports only fully
  backed interfaces.
