# The plugin ABI stability policy (Phase 6)

`src/pluginapi/plugin.h` is a **C ABI**. A plugin is compiled once against that
header, links nothing from the engine, and is loaded by a later server build.
That promise is only useful if the header cannot quietly change shape, so ABI 1
is frozen in a checked-in baseline:

| Piece | File |
| --- | --- |
| The ABI a plugin compiles against | `src/pluginapi/plugin.h` |
| The reviewed ABI 1 layout | `src/pluginapi/abi-v1.json` |
| The gate | `tools/check_plugin_abi.py` |
| The gate's negative tests | `tests/plugin_abi_test.py` |
| Real old-layout fixtures | `tests/fixtures/old_host_plugin.cpp`, `tests/fixtures/old_player_plugin.cpp` |

## What the policy promises

For as long as `PMC_PLUGIN_ABI_VERSION` is 1:

1. **Structs grow only at the end.** Every existing field keeps its name, type
   and position. A new field may be appended; a plugin declares its own
   `struct_size` (or the older fixed-size snapshot), and the host fills at most
   what the caller declares. Fields are never removed, reordered, retyped or
   repurposed.
2. **The host table grows only at the end.** `pmc_host_api` is a prefix-stable
   table. New functions may be appended; a plugin built against an older header
   keeps reading its shorter prefix. This is why the table has a `struct_size`
   and why `tests/fixtures/old_host_plugin.cpp` can still answer a command.
3. **Enum values are immutable.** A numeric value already assigned to
   `PMC_EVENT_*`, `PMC_*_RESULT` or any other ABI enum never changes and is never
   reused. New names may be added at unused values; a plugin must ignore event
   types it does not know.
4. **The entry symbol and descriptor shape stay compatible.** `pmc_plugin_entry`
   and the `pmc_plugin` layout (through the four lifecycle callbacks) keep their
   meaning; the descriptor may grow with `struct_size`.
5. **`PMC_PLUGIN_MANIFEST_API` keeps matching the host ABI.** A manifest's `api`
   key still names the ABI the plugin was built against.

The policy covers the **binary layout** and the host-table surface. It does not
freeze engine behavior: event timing, which blocks an accessor can load, the
exact reply text of a command, or the set of entities a listing reports may
change as the engine does. Those are documented where they live; a plugin must
not depend on a log line or a packet order as if it were ABI.

## What counts as a break

Any of these is a break and must not be made inside ABI 1:

- inserting, removing, renaming or retyping a field in any `pmc_*` struct;
- inserting, removing or renaming a `pmc_host_api` entry;
- changing an existing enum's numeric value;
- changing the declaration or calling convention of an existing callback;
- changing what an existing `struct_size` field means;
- reusing a retired enum value or host-table slot for a different purpose.

A break requires a **new `PMC_PLUGIN_ABI_VERSION`**, a new baseline
(`src/pluginapi/abi-v2.json` and an update to the checker's default), a new
manifest default, and a compatibility story for ABI-1 plugins. That is a
release decision, not a refactor.

## Enforcement

`tools/check_plugin_abi.py` parses the header and compares it with the baseline:

- every baseline struct's fields must be an exact prefix of the current struct
  (names and normalized declarations);
- every baseline host-table entry must be an exact prefix of the current table;
- every baseline enum name must still have its baseline value;
- the ABI and manifest-version defines must still match.

Appending is accepted. Inserting, retyping, renaming, reordering or revaluing is
refused with the struct/field or enum named. The checker's own test mutates a
temporary header to prove each of those cases, including that an appended host
entry is accepted.

Run it locally with:

```sh
python3 tools/check_plugin_abi.py
python3 tests/plugin_abi_test.py
```

After configuring with `BUILD_TESTING=ON`, the same baseline and negative tests
are available through CTest, with no compiled targets or vanilla data required:

```sh
ctest --test-dir build -R '^plugin-abi$' --output-on-failure --no-tests=error
```

The `plugin-abi` test also belongs to the `static` label.

CI runs both in the `plugin-abi` job. The end-to-end loader tests remain the
other half: `plugin-loader` and `plugin-load` actually load modules built from
the original table and the pre-velocity snapshots, so a header change that the
parser misses is still caught by a real `dlopen`/join.

## Updating the baseline

`--update` exists for a reviewed **additive** change:

```sh
python3 tools/check_plugin_abi.py --update
```

It rewrites `abi-v1.json` from the current header. Do not use it to silence a
red check caused by a break: that would freeze the break as the new baseline
while keeping the ABI version that old binaries believe in. For an additive
field, append it, run the checker, update the baseline in the same commit, and
keep the compatibility fixtures green.

## What is not promised yet

- **Cross-version engine testing is still one direction.** The old-host and
  old-player fixtures are compiled from older declarations, but there is no
  second engine binary in CI. The policy is mechanically checked; a second
  engine release loading a first-release plugin remains the real-world proof.
- **No source compatibility.** A plugin does not need to recompile for an ABI-1
  engine, but its source may need the newer header to use newer fields.
- **Hot reload is host-level, not an ABI promise.** `/plugins reload` closes a
  module only after the callbacks already running have returned, so the host's
  own unload path is safe. That does not promise a plugin's static state or its
  own threads survive a reload: a plugin that starts a thread must stop it in
  `on_disable`, exactly as it would at shutdown.
- **No behavior versioning.** ABI 1 says the calls exist and have these types,
  not that a block read will hit disk, a command will keep its wording, or an
  event will fire on the same tick in every release.
