# Phase 7 — the +MC Converter

**Status: slices 1–9 landed (analyzer, mapper, porter, catalog, coverage gate, port
updates, new-handler insertion, the ranked Verified report, and its signed,
history-tracked static site).** The converter is the
second plugin product in
`docs/PLAN.md` §9.3: analyze a Paper/Bukkit plugin, map what it uses, scaffold a native port,
publish a compatibility catalog, keep an existing port current without overwriting its
handlers, and add the handlers a newer jar introduces. Slices 1–7 answer the first half:
*what does this jar touch, which of those calls has a native path, what does a native project
look like, which jars are worth a port first, did the last change lower the floor, what
changed since the scaffold was generated, and can new work be added without touching the old?*

## 1. Commands

```sh
./build/plusmc-convert analyze plugin.jar          # what the jar references
./build/plusmc-convert analyze plugin.jar --json   # machine-readable report
./build/plusmc-convert map plugin.jar              # each reference -> native symbol or gap
./build/plusmc-convert map plugin.jar --json       # catalog-shaped mapping report
./build/plusmc-convert map plugin.jar --fail-under 80  # exit 1 below 80% coverage
./build/plusmc-convert port plugin.jar --out dir   # native scaffold + work diff
./build/plusmc-convert port plugin.jar --out dir --json
./build/plusmc-convert port plugin.jar --out dir --from-port  # update manifest + work diff
./build/plusmc-convert catalog plugins/            # index every jar in a directory
./build/plusmc-convert catalog plugins/ --out index.json
./build/plusmc-convert catalog plugins/ --fail-under 80
./build/plusmc-convert catalog plugins/ --publish site/ --sign-key catalog.pem
./build/plusmc-convert verify-site site/ --key catalog.pub.pem
```

All four commands share the same bounded archive/class reader. None loads, links or executes
plugin code, and none decompiles: the unit of evidence is the class file's constant pool.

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
entry is a claim that ABI 1 has a path, a partial path, or none. Class references are keyed by
name; members are keyed by owner + name, with exact-descriptor entries checked first. That
matters when an overload means something different: `CommandSender#sendMessage(String)` is one
reply, while `sendMessage(String[])` needs one call per line, so the array form is an explicit
partial entry rather than inheriting the mapped one. The text report prints the descriptor
(`owner#name(desc)V`, `owner#field:I`) so the two cannot look identical; an overload whose
behavior is the same keeps the name-only entry.

`map --fail-under <percent>` turns the printed coverage into a gate: the report is still
written, then the command exits 1 when `(mapped + partial) / references` is below the floor.
The comparison uses the same covered and total counts as the report (integer arithmetic, so
86% means 86%), `0` always passes, and anything outside `0..100` is a usage error.

## 4. The porter (slice 3)

`port` runs the analyzer and the mapper, then writes a native +MC plugin project:

```text
dir/
├─ +mc-plugin.toml   name, version, api = 1, library, entry
├─ <plugin>.cpp      lifecycle + one generated handler per manifest command + one per mapped event
├─ CMakeLists.txt    builds the module against src/pluginapi/plugin.h
├─ README.md         how to build it and what remains (the first 20 work items)
└─ port.json         the machine-readable diff of everything that remains
```

The generated manifest takes its name, version, author and description from the JAR's
`plugin.yml`, and its `library` from a filesystem-safe identifier derived from the name
(`Example Port` → `example_port`). The source registers the declared commands through
`pmc_host_api::command` and the ABI events through `pmc_host_api::on`; every handler has a
working default body with no placeholder comment: a command logs the invocation and answers
its caller with a usage line, and an event handler logs the event at debug level without
touching `cancel`. The original Java body is not recovered (the jar is read statically), so
replacing the default is listed as behavior work in `port.json`. The CMake project builds a `MODULE`
library with the suffix the host looks for on each platform (`.dylib`, `.so`, `.dll`).

Events are carried over only where the ABI has one:

| Bukkit event | ABI event |
|---|---|
| `PlayerJoinEvent` | `PMC_EVENT_PLAYER_JOIN` |
| `PlayerQuitEvent` | `PMC_EVENT_PLAYER_LEAVE` |
| `AsyncPlayerChatEvent` | `PMC_EVENT_PLAYER_CHAT` |
| `BlockPlaceEvent` | `PMC_EVENT_BLOCK_PLACE` |
| `BlockBreakEvent` | `PMC_EVENT_BLOCK_BREAK` |
| `PlayerInteractEvent` | `PMC_EVENT_ITEM_USE_ON` |

Anything else — `PlayerMoveEvent`, `InventoryClickEvent`, NMS and reflection — is a work item,
not a generated listener. A manifest permission has no ABI equivalent (operator levels only),
so it is always a gap in the diff.

### The work diff

`port.json` is the part a catalog and a human both read:

```json
{"tool":"plusmc-convert","schema":1,"mode":"port","package":"…","ok":true,"score":"green",
 "plugin":{"name":"Example Port","version":"1.2.3","identifier":"example_port"},
 "out":"…","from_port":false,"preserved":[],
 "files":["+mc-plugin.toml","example_port.cpp","CMakeLists.txt","README.md","port.json"],
 "summary":{"commands":2,"permissions":1,"events":2,"inserted":0,"mapped":4,"partial":4,
            "gap":1,"work":7,"work_truncated":0},
 "work":[{"kind":"command","reference":"greet","status":"generated",
          "action":"the handler is registered but empty; write the original /greet behavior by hand"}],
 "notes":["…"]}
```

Kinds are `command`, `event`, `permission`, `reference` and `manual`; statuses are `generated`,
`mapped`, `partial`, `gap`, `preserved`, `inserted` and `manual`. Reference items carry the mapper's class and member decisions
(with the descriptor appended, so an overload is visible), capped at 1,000 lines with the
remainder counted in `work_truncated`; `map --json` remains the complete reference report.

`port` never overwrites a scaffold without `--from-port`: an output directory that exists and
is not empty is refused, as is a path that is a file. A JAR without a plugin manifest is
refused before the directory is created — there is no plugin to name. A manifest with no name
is refused too, rather than emitting a project whose descriptor can never match.

### Updating an existing port (slices 6–7)

A port is not finished once the scaffold is generated. `--from-port` updates a scaffold that
already exists:

```sh
./build/plusmc-convert port plugin-2.0.jar --out my-port --from-port
```

It analyzes and maps the new jar exactly like a fresh port, then rewrites the two derived
files: `+mc-plugin.toml` (name, version, module) and `port.json` (the current work diff). The
hand-written `CMakeLists.txt` and `README.md` are never rewritten. The source changes in
exactly one way: a command or ABI event that the updated jar adds but the source does not
register gets a generated handler and its `on_load` registration inserted at a generated marker. Every
existing line is kept, so finished handlers survive a plugin update. The text report names
the preserved files, and the JSON carries `"from_port": true`, the `preserved` list and the
`inserted` count.

The update is deliberately conservative:

- The directory must already exist and contain `+mc-plugin.toml` and the source named by its
  `library`; a missing manifest or source is refused rather than regenerated.
- The new jar must produce the same identifier. A renamed plugin would orphan the old source,
  so that is refused with both identifiers named; start a new port instead.
- Work items are derived from the preserved source *textually*: a command whose registration
  string is still present is `preserved` ("confirm the handler is finished"), an event whose
  ABI constant is still subscribed is `preserved`, a command/event that the updated jar adds
  is `inserted` when a handler could be added, and `manual` when it could not. The body is never
  inspected; the status says what was found or generated, not that the handler is complete.
- Insertion is all-or-nothing. The generated source carries one handler marker and one
  registration marker; if either is missing or occurs more than once, nothing is written,
  the source stays byte-identical, and the new work items are `manual` with a note. A scaffold
  generated before this slice has no markers and takes that fallback.
- A new command gets a `command_<identifier>` name that is unique against the source (a `_2`
  suffix and up on collision); an event handler name is made unique the same way. Inserted
  code goes immediately above the marker, not next to a related handler.
- A source file that is empty is refused: there is nothing for the update to preserve.

Without `--from-port`, a non-empty output directory is still refused.

## 5. The catalog (slice 4)

`catalog` walks a directory (recursively), analyzes every `.jar` it finds through the same
`analyze_jar`/`map_analysis` path as the other commands, and writes a versioned index:

```sh
./build/plusmc-convert catalog plugins/ --out catalog.json
./build/plusmc-convert catalog plugins/ --json
```

The index is schema 1 and names the native ABI it describes:

```json
{"tool":"plusmc-convert","schema":1,"mode":"catalog","ok":true,"abi":1,
 "directory":"/srv/plugins",
 "summary":{"jars":2,"analyzed":2,"portable":1,"partial":1,"refused":0,"unreadable":0,
            "green":1,"yellow":1,"red":0},
 "entries":[{"file":"claims.jar","name":"Claims","version":"1.4.0","api_version":"1.20",
             "status":"portable","score":"green","classes":3,"members":0,"mapped":3,
             "partial_refs":0,"gap":0,"coverage":1.000,"reason":""},
            {"file":"warps.jar","name":"Warps","version":"0.9.0","api_version":"1.20",
             "status":"partial","score":"yellow","classes":5,"members":4,"mapped":6,
             "partial_refs":2,"gap":1,"coverage":0.667,
             "reason":"1 gap and 2 partial reference(s)"}],
 "notes":[]}
```

Every entry carries one status:

| Status | Meaning |
|---|---|
| **portable** | A usable manifest and no partial or gap reference: `port` can scaffold it without an API decision. |
| **partial** | A usable manifest, but at least one partial or gap reference remains; the work diff names them. |
| **refused** | `port` would refuse the jar: no `plugin.yml`/`paper-plugin.yml`, or a manifest with no name. |
| **unreadable** | The archive or a class did not parse. The entry carries the error and `"score": null`. |

`portable` is a statement about the *API surface*, not about the port being finished: every
command and event handler starts from a generated default body rather than the original
behavior, and a declared permission has no ABI equivalent.

Entries are sorted by their `/`-separated path relative to the scanned directory, so the file
is byte-identical between runs and platforms. `--out` writes the JSON and creates its parent
directory; without it the report goes to stdout (text by default, JSON with `--json`). A
directory with no jars is refused (it would be an empty catalog, not a finding), while a jar
that fails to analyze is listed as `unreadable` with a null score — one bad archive does not
discard the rest of the scan.

`--fail-under` applies to the catalog too: every `portable` or `partial` entry must meet the
threshold, or the command exits 1 *after* writing the index, so CI can keep the artifact and
still fail the build. `refused` and `unreadable` entries are outside the gate — they carry no
coverage claim — and the failure names the first entry and its percentage.

### The Verified report (slice 8)

`catalog --report <file.md>` renders that same scan as the document the "Verified" list
publishes. It is deterministic — no timestamp, and no absolute path beyond the scanned
directory — so a re-run over an unchanged tree produces byte-identical files:

```sh
./build/plusmc-convert catalog plugins/ --out index.json --report verified.md --top 100
```

The ranking is the review order, not a popularity list: `portable` first, then `partial`,
then `refused`, then `unreadable`; inside a status, higher reference coverage first, then the
`/`-separated path. Each row carries the jar, the plugin name and version, the status, the
coverage percentage, the score and the reason. `--top <1..10000>` caps the rows (100 by
default) and the document says how many were left out; the cap does not change the summary.
Every cell is escaped for a Markdown table (a `|` in a name cannot split it, and angle
brackets become entities on a published page).

The document states what it is not: `portable` is an API-surface statement, the generated
handlers start from defaults, and coverage measures the mapper's table rather than behavior.
The index remains the machine artifact (`--out`, schema 1, unchanged). Both are written
before `--fail-under` can fail, so a CI run keeps the report of the build that failed.

### Deployment, history and the review signature (slice 9)

`catalog` can now write the site it publishes, keep a run ledger and sign the result:

```sh
./build/plusmc-mod keygen --private catalog.pem --public catalog.pub.pem
./build/plusmc-convert catalog plugins/ --publish site/ --top 100 --sign-key catalog.pem
./build/plusmc-convert verify-site site/ --key catalog.pub.pem
```

`--publish <dir>` writes `index.json` (schema 1, unchanged), `verified.md`, `index.html`
(a dependency-free static page rendered from the same ranking), `history.tsv` and a
`SHA256SUMS` over all four. Publishing without `--history` keeps the ledger at
`<dir>/history.tsv`, so a deployed site always carries its own run history; a failed scan
publishes nothing. `--top` caps the page and the Markdown report together.

`history.tsv` is an append-only ledger with one row per jar per run (`run`, `digest`,
`directory`, `file`, `status`, `score`, `coverage`, `name`, `version`). A scan whose
content digest matches the latest run adds no run and rewrites no byte; its delta is
reproduced from the two preceding runs, so `index.json` does not change just because it was
published twice. Otherwise the new run records what moved — `added`, `removed` and
`changed` (status, score, coverage, name or version) — printed as `+ jar`, `- jar` and
`~ jar  partial -> portable  (0.667 -> 1.000)` and carried in the index JSON under
`history`. The ledger keeps the newest 200 runs; the published index for each run carries
the detail the rows only summarize.

`--sign-key <private.pem>` signs the exact `SHA256SUMS` bytes with Ed25519 (the same key
format `plusmc-mod keygen` makes) and writes `verified.sig` (base64) and
`verified.pub.pem` beside it. `verify-site <dir>` checks every listed hash; with `--key` it
also verifies the signature. It refuses a sums file that does not cover all four artifacts,
a duplicate or non-flat name, and any mismatch, naming the file. Integrity is checked
without a key too, so an unsigned site is still tamper-evident; the signature is what
proves authorship. Signing happens before the first write, so an unreadable key leaves the
previous site untouched.

## 6. Bounds and refusals

- The archive is read through the package gate's limits: 512 MiB archive, 4096 entries,
  64 MiB per entry, 256 MiB total, no ZIP64, no symlinks, no `..` or absolute paths.
- A class over 8 MiB, more than 4096 classes, an unknown constant-pool tag, a truncated
  constant pool or an attribute past the end is refused with the entry named. No command
  half-reports a jar: `ok: false` carries the reason and the exit code is 1.
- Multi-release entries (`META-INF/versions/...`) are skipped and counted. `module-info.class`
  is ignored.
- A missing manifest is a finding (Red, "not a Bukkit plugin") for `analyze` and `map`; `port`
  refuses it because it has no name, version or commands to scaffold.
- A malformed manifest is refused with its line number.

## 7. Verified

`ctest -R '^converter-(analyze|map|port|catalog)$'` builds real class files and JARs in Python
(no Java toolchain, no checked-in binaries).

`converter-analyze` pins the Green/Yellow/Red score, the manifest fields, the class report and
the JSON shape, plus refusals for a malformed manifest, a short class, a truncated class, a
wrong magic number, a traversing entry and an archive with no classes, and the missing-manifest
and multi-release cases.

`converter-map` pins one report holding a mapped, a partial and a gap member; the class/member
counts and the coverage number; a field reference; a bundled/JDK reference ignored; an unknown
Bukkit class and an NMS class as explicit gaps (with the red score carried through); the JSON
summary; and an unreadable archive refused with exit 1. It also splits the two `sendMessage`
overloads by descriptor (mapped vs partial) and pins `--fail-under`: 86% passes at 86, fails at
87 with the report still printed, and invalid, missing or repeated thresholds are usage errors
(including on `analyze`, which does not take the option).

`converter-port` pins the generated manifest, the command/event handlers and their registration,
the README and CMake project, the work diff's kinds and statuses, and deterministic output
(the same JAR produces byte-identical files). It then **compiles the generated source against
the real `src/pluginapi/plugin.h` with the engine's own compiler and `-Wall -Wextra -Werror`,
and builds it through the generated `CMakeLists.txt`** — a scaffold that stops compiling or
whose build file breaks fails the test instead of reaching a user. It also pins the refusals:
a non-empty output directory (the existing file is left untouched), a JAR with no manifest
(no directory is created), a file in the output path, a missing `--out` and a repeated one.
It also pins `--from-port`: it edits a generated handler, updates with a jar that bumps the
version and adds a command and an event, and asserts every human line survives in order while
a handler and registration are inserted at each generated marker, the inserted source compiles,
the CMake project and README stay byte-identical, and the manifest and work diff move.
Existing handlers are `preserved`, the new ones `inserted`; a second update is idempotent.
It pins the fallback too: a source with a missing or duplicated marker stays byte-identical
and the new work is `manual`. A missing directory, a directory without the manifest, a
renamed plugin identifier and a missing source are refused without writing.

`converter-catalog` builds a directory holding the same kinds of fixtures and pins all four
statuses, the sorted nested paths, the summary counts and the text report; the `--out` file is
byte-identical to the `--json` report, and two scans are byte-identical. A jar that cannot be
read is a listed entry with `"score": null`, not a failed scan. The refusals cover a missing
directory, an empty directory, a file path and a missing or repeated `--out`. The gate is
pinned separately: a 100% floor fails on the partial entry while still writing the index, 0%
passes, and an invalid, missing or repeated threshold is a usage error.

`converter-publish` builds the same fixtures and pins the whole deployment loop: the
artifact set and its sums, run 1 of the ledger, the no-op re-publish (byte-identical files,
no new run), run 2's `added`/`removed`, run 3's `changed` entry (partial → portable), the
static page and its `--top` cap, and a signed site that verifies with both the `keygen`
output and its own published `verified.pub.pem`. It tampers with one artifact (checksum
failure) and then with an artifact plus its sums entry (signature failure), republishes to
restore the check, and pins every refusal: missing or repeated options, `--sign-key` without
`--publish`, a malformed ledger (left byte-identical), an unreadable key (nothing
published), a missing site, and a failed scan (no directory created).

## 8. What slices 1–4 do not have (the honest list)

- **Publishing is a directory, not a hosted service.** `--publish` writes a static site and
  `verify-site` checks a copy, but nothing uploads it, retries a failed upload or keeps a
  mirror in sync; that is the host's job. There is no key distribution, revocation or
  trust-on-first-use policy beyond shipping `verified.pub.pem`, and no crowd-sourced or
  human-reviewed verdict — the signature says CI produced these bytes, not that a person
  reviewed the port.
- **`api_version` is declared, not tested.** The field is the jar's own `plugin.yml` value;
  the only native target in the index is ABI 1. A green score does not mean the plugin has
  been run against this engine.
- **Status is not a port.** `portable` says every *reference* has a native symbol. The
  generated handlers carry defaults rather than the original behavior, and commands, permissions and configuration layouts
  remain hand work.
- **Coverage measures the table, not the behavior.** A mapped call can still behave
  differently; the mapper's note is the claim, and only a compiled, tested port settles it.
- **No method-body analysis or decompilation.** References come from the constant pool, so a
  constant that is present but never reached by live code still counts. That is conservative
  for a score and cheap for a first pass.
- **The scaffold is not a port.** Every command and event handler has a generated default body; original command behavior,
  scheduling, storage, configuration layout and tab completion must be written by hand. The
  porter does not attempt to translate Java.
- **Insertion is marker-based.** Only a source with exactly one handler marker and one
  registration marker receives handlers; an older scaffold, or one where the marker was removed
  or duplicated, falls back to `manual` rather than guessing. Inserted code goes immediately
  above the marker, not next to a related handler, and its body is the same working default a
  fresh scaffold gets.
- **Insertion is textual.** A command/event counts as already present when its quoted name or
  ABI constant appears; that does not prove the registration is reachable or complete.
- **The preserved-source check is textual.** A command counts as registered when its quoted
  name appears, and an event when its ABI constant appears; a renamed helper or a deliberately
  removed registration can therefore be misread. The status is a hint, not a compiler.
- **Only the six ABI events in §4 are wired.** A wider Bukkit event is an explicit gap, even
  when a similar ABI event exists. `HandlerList`, priorities and `ignoreCancelled` are not
  reproduced.
- **Permissions are levels, not nodes.** A manifest permission has no generated equivalent;
  `command_level`/`player_op_level` and manual checks are the only ABI 1 path.
- **No shaded-library judgment.** A bundled library appears under "other references" and is
  ignored by the mapper; it does not lower the score.
- **The table is not exhaustive.** An unmapped class or member is a gap with a generic note,
  not a claim that the call is impossible. Coverage measures the table's reach, not the
  engine's.
- **Only behavior differences get a descriptor entry.** An overload that shares the native
  path still inherits the name-only decision; an unlisted overload with a different meaning is
  therefore reported as mapped until someone adds its entry. The table is a review artifact,
  not a proof.
- **The gate is a coverage floor, not a portability verdict.** `--fail-under` refuses a
  regression in the table's reach. A mapped call can still behave differently, and a catalog
  that passes the floor can still need hand work in every handler.
- **The score is not a portability proof.** Green means "only the mapped surface is named",
  not "the plugin works". Only a compiled and tested port establishes that, which is what the
  catalog must publish.
- **The scaffold compiles against the ABI; it is not loaded by a running server in CI.** The
  plugin-loader test covers the host side with the checked-in greeter, not a generated port.

## 9. Next phase

Phase 7 is complete. Slices 1–9 cover analyze, map, port (including updates that preserve
hand-written code), catalog, the ranked Verified report, and its signed, history-tracked
deployment. **Phase 8 (Pumpkin-WASM plugin compatibility)** is the next roadmap phase.
