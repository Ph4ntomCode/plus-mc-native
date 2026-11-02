# Phase 7 — the +MC Converter

**Status: slice 1 landed (the analyzer).** The converter is the second plugin product in
`docs/PLAN.md` §9.3: analyze a Paper/Bukkit plugin, map what it uses, scaffold a native port,
and publish a compatibility catalog. Slice 1 is the analyzer, because every later product
needs the same answer: *what does this jar actually touch?*

## 1. What slice 1 does

`plusmc-convert analyze <plugin.jar> [--json]` reads the JAR with the same bounded ZIP reader
as the mod-package gate (`src/modapi/zip_archive.*`) and reports:

- the plugin manifest (`plugin.yml`, or `paper-plugin.yml` when present): name, version, main
  class, `api-version`, authors, dependencies, declared commands and permissions;
- every class in the archive with its class-file major version, method count and reference
  count;
- the classes and members it references, grouped as **mapped API** (the surface this slice
  considers mechanically portable), **needs mapping** (wider Bukkit/Paper API),
  **server internals** (NMS/CraftBukkit/Mojang), **reflection** and **other references**
  (bundled libraries);
- a Green/Yellow/Red score with a one-line reason, and notes (missing manifest, missing main
  class, multi-release entries skipped, bundled libraries).

It does **not** load, link or execute plugin code, and it does not decompile. The unit of
evidence is the class file's constant pool: a class, method or field name is reported only
because the compiler emitted a constant for it.

## 2. The score

| Score | Meaning |
|---|---|
| **Green** | Only `org/bukkit/{plugin,event,command,scheduler,configuration,permissions}` is used. This is the surface the mapper is expected to translate mechanically. |
| **Yellow** | The plugin uses wider Bukkit/Paper API (inventory, world, entity, block, …). Those calls need a mapping decision, but no server internals. |
| **Red** | The plugin uses NMS/CraftBukkit/Mojang classes, reflection (`java.lang.reflect`, `MethodHandles`, ASM, `Unsafe`), or has no plugin manifest. A port is not mechanical. |

The threshold is deliberately conservative: an `org/bukkit/inventory/Inventory` reference is
Yellow even if the call is a simple getter, because the slice has no method-level mapping yet.
The color is a *review priority*, not a promise that a Green plugin ports untouched.

## 3. Bounds and refusals

- The archive is read through the package gate's limits: 512 MiB archive, 4096 entries,
  64 MiB per entry, 256 MiB total, no ZIP64, no symlinks, no `..` or absolute paths.
- A class over 8 MiB, more than 4096 classes, an unknown constant-pool tag, a truncated
  constant pool or an attribute past the end is refused with the entry named. The analyzer
  never half-reports a jar: `ok: false` carries the reason and the exit code is 1.
- Multi-release entries (`META-INF/versions/...`) are skipped and counted. `module-info.class`
  is ignored.
- A missing `plugin.yml`/`paper-plugin.yml` is a finding (Red, "not a Bukkit plugin"), not a
  crash; the class report is still printed.
- A malformed manifest is refused with its line number.

## 4. Verified

`ctest -R converter-analyze` builds real class files and JARs in Python (no Java toolchain, no
checked-in binaries) and pins:

- a Green plugin over the mapped surface, with its `api-version`, main class and command count;
- a wider API reference reported as Yellow under "needs mapping";
- an NMS reference and a `Class.forName` reference reported as Red with the exact name;
- the JSON report's score, manifest fields, class list and usage lists;
- refusals for a malformed manifest, a short class, a truncated class, a wrong magic number, a
  traversing entry, an archive with no classes;
- a missing manifest as a finding, and multi-release entries skipped.

## 5. What this slice does not have (the honest list)

- **No mapper or porter yet.** Slice 1 names references; it does not translate a Bukkit call
  to the native API or emit a scaffold. Those are slices 2 and 3.
- **No method-body analysis.** References come from the constant pool, so a constant that is
  present but never reached by live code still counts. That is conservative for a score and
  cheap for a first pass; a bytecode walk can refine it later.
- **No catalog.** There is no hosted "Verified" list, no score history and no crowd-sourced
  results yet. The JSON output is the shape such a catalog would consume.
- **No shaded-library judgment.** A bundled library appears under "other references"; it does
  not lower the score. A shaded *Bukkit* class would, because the reference is still local.
- **API versions are reported, not negotiated.** The analyzer prints `api-version` from the
  manifest; it does not decide whether that version is supported.
- **The score is not a portability proof.** Green means "only the mapped packages are named",
  not "the plugin works". Only a compiled and tested port establishes that, which is what the
  catalog must publish.

## 6. Next slices

1. **Mapper:** map the Green surface call-by-call (events, commands, scheduler, config,
   item/block accessors) and report each call's native equivalent or its gap.
2. **Porter:** emit a native project scaffold with the manifest's commands, permissions and
   events stubbed, and a machine-readable diff of what a human must finish.
3. **Catalog shell:** a versioned index of analyzed jars with score, tested API version and
   port status — generated from this JSON, never hand-maintained.
