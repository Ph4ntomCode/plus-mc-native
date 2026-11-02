# Phase 7 — the +MC Converter

**Status: slices 1 and 2 landed (analyzer and mapper).** The converter is the second plugin
product in `docs/PLAN.md` §9.3: analyze a Paper/Bukkit plugin, map what it uses, scaffold a
native port, and publish a compatibility catalog. Slices 1 and 2 answer the first half: *what
does this jar touch, and which of those calls has a native path?*

## 1. Commands

```sh
./build/plusmc-convert analyze plugin.jar          # what the jar references
./build/plusmc-convert analyze plugin.jar --json   # machine-readable report
./build/plusmc-convert map plugin.jar              # each reference -> native symbol or gap
./build/plusmc-convert map plugin.jar --json       # catalog-shaped mapping report
```

Both commands share the same bounded archive/class reader. Neither loads, links or executes
plugin code, and neither decompiles: the unit of evidence is the class file's constant pool.

## 2. The analyzer (slice 1)

`analyze` reads the plugin manifest (`plugin.yml`, or `paper-plugin.yml` when present) and
reports:

- name, version, main class, `api-version`, authors, dependencies, declared commands and
  permissions;
- every class in the archive with its class-file major version, method count and reference
  count;
- the classes and members it references, grouped as **mapped API**
  (`org/bukkit/{plugin,event,command,scheduler,configuration,permissions}`), **needs mapping**
  (wider Bukkit/Paper API), **server internals** (NMS/CraftBukkit/Mojang), **reflection** and
  **other references** (bundled libraries);
- a Green/Yellow/Red score with a one-line reason, and notes (missing manifest, missing main
  class, multi-release entries skipped, bundled libraries).

| Score | Meaning |
|---|---|
| **Green** | Only the mapped plugin/event/command/scheduler/config surface is named. |
| **Yellow** | Wider Bukkit/Paper API is used; each call needs a mapping decision. |
| **Red** | NMS/CraftBukkit/Mojang, reflection, or no plugin manifest. A port is not mechanical. |

The color is a review priority, not a promise that a Green plugin ports untouched.

## 3. The mapper (slice 2)

`map` runs the analyzer, then gives every Bukkit/Paper class and member reference one of three
statuses:

| Status | Meaning |
|---|---|
| **mapped** | The ABI has the same call: for example `org/bukkit/command/CommandSender#sendMessage` → `pmc_host_api::reply`, or `Player#getHealth` → `pmc_player::health`. |
| **partial** | The ABI has a path, but not the whole behavior. The note names the missing half: `Entity#setHealth` → `entity_damage` (damage only, no heal), config reads are flat and read-only, `getLogger` is a formatted line rather than a `Logger`. |
| **gap** | No native equivalent in ABI 1: `World#spawn`, `TabCompleter`, `hasPermission`, menu events, NMS, reflection. The note says what is missing or what to use instead. |

The report prints each class and member with its status, the native symbol (or `-`), and the
note. It then gives the counts and a coverage number: `(mapped + partial) / API references`.
Partial counts as covered for the headline because the call has a native path; the partial
lines are the work a port still has to finish. The JSON report carries the same decision:

```json
{"tool":"plusmc-convert","schema":1,"mode":"map","package":"…","ok":true,"score":"green",
 "summary":{"classes":8,"members":7,"mapped":7,"partial":6,"gap":2,"coverage":0.867},
 "classes":[{"reference":"…","native":"…","status":"mapped","note":""}],
 "members":[{"owner":"…","name":"…","descriptor":"…","field":false,
             "native":"…","status":"gap","note":"…"}],
 "notes":["…"]}
```

The table lives in `src/converter/api_map.cpp` and is deliberately small and reviewable: each
entry is a claim that ABI 1 has a path, a partial path, or none. It is keyed by class (for
class references) and by owner + member name (for methods and fields); descriptors are reported
but are not part of the key in slice 2. An overload that means something materially different
needs its own entry, not a guess.

## 4. Bounds and refusals

- The archive is read through the package gate's limits: 512 MiB archive, 4096 entries,
  64 MiB per entry, 256 MiB total, no ZIP64, no symlinks, no `..` or absolute paths.
- A class over 8 MiB, more than 4096 classes, an unknown constant-pool tag, a truncated
  constant pool or an attribute past the end is refused with the entry named. Neither command
  half-reports a jar: `ok: false` carries the reason and the exit code is 1.
- Multi-release entries (`META-INF/versions/...`) are skipped and counted. `module-info.class`
  is ignored.
- A missing manifest is a finding (Red, "not a Bukkit plugin"), not a crash; `map` still maps
  the classes it can see.
- A malformed manifest is refused with its line number.

## 5. Verified

`ctest -R converter-analyze` and `ctest -R converter-map` build real class files and JARs in
Python (no Java toolchain, no checked-in binaries).

`converter-analyze` pins the Green/Yellow/Red score, the manifest fields, the class report and
the JSON shape, plus refusals for a malformed manifest, a short class, a truncated class, a
wrong magic number, a traversing entry and an archive with no classes, and the missing-manifest
and multi-release cases.

`converter-map` pins one report holding a mapped, a partial and a gap member; the class/member
counts and the coverage number; a field reference; a bundled/JDK reference ignored; an unknown
Bukkit class and an NMS class as explicit gaps (with the red score carried through); the JSON
summary; and an unreadable archive refused with exit 1.

## 6. What slices 1 and 2 do not have (the honest list)

- **No porter yet.** Slice 3 emits the scaffold. Nothing here writes source files.
- **No method-body analysis.** References come from the constant pool, so a constant that is
  present but never reached by live code still counts. That is conservative for a score and
  cheap for a first pass.
- **No catalog.** There is no hosted "Verified" list, no score history and no crowd-sourced
  results yet. The JSON output is the shape such a catalog would consume.
- **No shaded-library judgment.** A bundled library appears under "other references" and is
  ignored by the mapper; it does not lower the score.
- **The table is not exhaustive.** An unmapped class or member is a gap with a generic note,
  not a claim that the call is impossible. Coverage measures the table's reach, not the
  engine's.
- **Descriptors are not part of the key.** Two overloads with the same name share one entry in
  slice 2; the report still prints the descriptor.
- **The score is not a portability proof.** Green means "only the mapped surface is named",
  not "the plugin works". Only a compiled and tested port establishes that, which is what the
  catalog must publish.

## 7. Next slices

1. **Porter:** emit a native project scaffold with the manifest's commands, permissions and
   events stubbed, and a machine-readable diff of what a human must finish.
2. **Catalog shell:** a versioned index of analyzed jars with score, tested API version and
   port status — generated from this JSON, never hand-maintained.
3. **Descriptor-aware mapping:** split overloads where behavior differs, and add a
   `--fail-under` gate so a catalog can refuse a regression rather than only report it.
