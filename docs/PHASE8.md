# Phase 8 — Pumpkin-WASM plugin compatibility

**Status: slice 1 landed (the WASM package gate).** Phase 8 is the bonus ecosystem
adapter in `docs/PLAN.md` §9.5: run PumpkinMC's `.wasm` plugins on +MC by implementing
their WIT interfaces on a WASM runtime. Slice 1 builds the half that must exist before a
runtime is allowed near an untrusted module — a bounded reader and the pinned host
capability table. Execution is slice 2.

## 1. Commands

```sh
./build/plusmc-wasm inspect plugin.wasm            # one module
./build/plusmc-wasm inspect plugins/claims/        # a +mc-wasm.toml package
./build/plusmc-wasm inspect plugin.wasm --json     # machine-readable report
./build/plusmc-wasm inspect plugins/claims/ --require-hostable  # exit 1 unless hostable
```

Nothing here executes, links or JITs the module. The unit of evidence is the binary
header and the sections, read once with every length checked.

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
in the sections that decide imports and exports; slice 2's runtime is what executes the
bodies, and it is the layer that rejects an invalid instruction.

For a component, the header and top-level section table are checked (ids 0–12, each once
except custom, every length inside the file), and the report says `component`. Component
imports live in the component-model encoding, which this slice does not claim to read.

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

## 5. Statuses

| Status | Meaning |
|---|---|
| **hostable** | A core module whose every import is a pinned host function. |
| **blocked** | A core module that imports something the host does not provide; each import is listed with its kind and signature. |
| **component** | A component-layer binary. Inspected, but not approved: this build does not host components yet. |
| **unreadable** | The manifest or binary did not parse. The report carries the offset, the section, or the manifest line. |

`hostable` is a statement about imports and structure, not behavior: the module has not
been called, and slice 1 cannot say whether its logic is correct.

## 6. Bounds and refusals

- 64 MiB per module, 64 KiB per manifest, 4096 sections, 100,000 types/imports/exports,
  4096-byte names. A length claim larger than the bytes remaining is refused before any
  allocation.
- Invalid UTF-8 and NUL bytes in names are refused; duplicate exports and unknown import
  or export kinds are refused.
- A manifest with no `+mc-wasm.toml`, a missing key, a duplicate key, a non-`1` api and an
  escaping module path are refused; nothing is written or created.
- `--require-hostable` exits 1 for `blocked`, `component` and `unreadable`, so a CI gate
  cannot mistake an inspection for an approval.

## 7. Verified

`ctest -R '^wasm-module$'` assembles real WebAssembly bytes in Python — no toolchain and no
checked-in binaries — and pins the hostable module (imports, exports, counts, SHA-256 and
the JSON), the WASI / unknown-function / memory-import blocks, the component header path,
and the structural refusals: bad magic and version, a section past the end, duplicate and
out-of-order sections, an unknown section id, a function/code count mismatch, a malformed
limits descriptor, a truncated name and a duplicate export. It also pins the package
manifest (quoted values, unknown keys ignored, required keys, api range, duplicate keys
and an escaping module path) and the CLI's usage and `--require-hostable` exits.

## 8. What slice 1 does not have (the honest list)

- **No runtime.** Nothing is executed, so no Pumpkin plugin runs yet. Slice 2 embeds a
  WASM runtime and implements the host functions above.
- **No component-layer imports.** A Pumpkin `.wasm` is a component; the gate can say so
  and check its section table, but its WIT interface is not read until slice 2.
- **No WIT parser or adapter.** The pinned WIT version, the mapping from Pumpkin's
  interfaces to `plusmc:host`, and the compatibility report against that mapping are
  slice 2.
- **No fuel, memory or time budgets.** Those are runtime properties; the gate only bounds
  the file it reads.
- **`hostable` is not a behavioral verdict.** It says the imports can be satisfied, not
  that the plugin does what its manifest claims.

## 9. Next slice

1. **Slice 2 — the runtime.** Embed a pinned wasmtime-class C API, instantiate a `hostable`
   core module with the `plusmc:host` imports, and execute a lifecycle entry point with
   memory/fuel/time limits. A module that fails instantiation or exceeds a budget is
   refused with the trap named; it never reaches game state.
2. **Slice 3 — the component adapter.** Read the component layer and the pinned
   `pumpkin-plugin-api` WIT world, map its interfaces onto the host functions, and run one
   real Pumpkin plugin end to end.
