# Phase 10 — JVM bridge (unmodified Paper/Bukkit `.jar` plugins)

**Status: started — slices 1 and 2 are implemented and tested: the plugin loader
(`src/bridge/plugin_loader.*`, `plusmc-bridge-plan`) and the plan on the
server's own startup path (`--bridge-plugins`, `<config-dir>/plugins` by
default). The embedded JVM, the Java-side API surface and the FFI contract are
not started: they need a JDK, a protobuf compiler and the anchor-plugin jars, none
of which this tree has. No plugin code is loaded or executed anywhere yet.**

The phase's definition of done is `docs/PLAN.md` §11: a PatchBukkit-style bridge
with the anchor-plugin catalog green (§9.4). The architecture blueprint is
PatchBukkit's, reimplemented rather than copied: a Java side that reimplements
the server-side Bukkit/Spigot/Paper API over a narrow native bridge, a C++ side
that hosts an embedded JVM on one dedicated thread (all JVM access serializes
through it), JNI for C++→Java, FFM + Protocol Buffers for Java→C++, and
plugin loading with dependency resolution and runtime Maven resolution.

## 1. Slice 1 — plugin discovery, manifest contract and load order

Nothing can be enabled in a JVM before the host knows which jars exist, what each
one declares, and in which order they may be enabled. `src/bridge/plugin_loader.*`
answers exactly that and nothing more: it reads jars, never links or executes
plugin code, and produces a plan with a reason for every plugin it will not load.

- **Discovery.** Every `*.jar` directly inside the plugins directory, sorted by
  file name. Non-jars are ignored; a jar that is corrupt or has no manifest is
  refused with its own reason rather than silently skipped.
- **Manifest reading.** `plugin.yml`, falling back to `paper-plugin.yml`, read
  through the existing bounded ZIP reader (`modapi/zip_archive.h`), with the
  entry size checked before it is inflated. The reader accepts the flat subset a
  manifest uses — bare and quoted scalars, inline `[a, b]` lists, block lists,
  comments — and refuses a malformed line with its number instead of guessing.
  Keys consumed: `name`, `version`, `main`, `api-version`, `description`,
  `load`, `author(s)`, `depend`, `softdepend`, `loadbefore`, `libraries`, and
  Paper's `dependencies: server|bootstrap: required|optional` lists.
- **Ordering.** A duplicate plugin name refuses the later jar (Bukkit refuses the
  second). A `depend` on an absent or refused plugin refuses the dependent,
  transitively, naming the missing plugin. A hard-dependency cycle refuses every
  member and names the cycle (`Alpha -> Bravo -> Alpha`). `softdepend` and
  `loadbefore` only order; a cycle among them is broken deterministically by
  case-insensitive name with a warning. Ties are broken by name, so a plan is
  reproducible.
- **Libraries.** `libraries` coordinates travel with their plugin in the plan for
  the host to resolve; a coordinate that is not `group:artifact:version` is
  warned about by name. Resolution itself is not attempted (see §4).

`tests/bridge_loader_test.py` builds its own jars in Python, so it needs no JDK,
no plugin binaries and no fixtures. It pins discovery and the name tie-break,
hard/soft/loadbefore ordering, a missing dependency refusing its dependents, a
hard cycle named in full, a soft cycle broken with a warning, duplicate names,
library coordinates and their malformed form, Paper's nested dependencies block,
and the empty/corrupt/nameless jar refusals.

## 2. Slice 2 — the plan on the server's startup path

Slice 1 was reachable only through its own CLI. Slice 2 makes the running server
consume it, so an operator learns about a broken plugin set from boot rather than
from a side tool:

- **The directory is a real configuration value.** `--bridge-plugins <dir>`
  overrides it; the default is `<config-dir>/plugins`, the folder Bukkit itself
  uses next to `server.properties`. A host that lays its jars out the Bukkit way
  needs no flag. An absent *default* folder is silent (most servers have no JVM
  plugins); an explicit flag pointing at something that is not a directory
  refuses to boot with `bridge: <path> is not a directory`, the same typo rule
  `--plugins` and `--wasm-plugins` follow.
- **What boot reports**, from the same `discover`/`plan` the CLI uses:
  - `bridge: N plugin(s) in load order: a, b` (or `bridge: no plugin jars in
    <dir>` for an empty folder);
  - `bridge: refusing <name> (<file>): <reason>` for each plugin the plan will
    not load, and `bridge: refusing <file>: <reason>` for a jar that could not be
    read at all;
  - `bridge: <warning>` for each ordering or coordinate warning;
  - `bridge: N Maven librar(y/ies) declared; resolving them needs a repository
    and the JVM host, which is not built yet`.
- **A refused plugin does not stop the server.** Bukkit's own loader disables the
  plugin and keeps serving; boot logs a summary line (`bridge: N plugin(s) will
  be enabled when the JVM host lands; M refused`) and continues, and the plan is
  exactly what the JVM host will enable when it exists.
- **Nothing is loaded or executed.** There is still no JVM: boot reads manifests
  and orders names. Nothing in this slice touches a class file, a network or a
  subprocess.

`tests/bridge_startup_test.py` drives the real binary (CTest `bridge-startup`):
a good set in the default folder is ordered and logged with no refusal; a missing
hard dependency and a duplicate name are each refused by name while the server
still reaches `listening on`; a corrupt jar is refused by file name; and a bogus
`--bridge-plugins` refuses to boot.

```sh
ctest -R bridge-loader --output-on-failure    # the loader's rules, through the CLI
ctest -R bridge-startup --output-on-failure   # the same plan, through the server
./build/plusmc --bridge-plugins /path/to/plugins
```

## 3. What the slices deliberately do not do

- They do not start a JVM, load a class loader, or execute a line of plugin code.
- They do not resolve, download or verify a Maven library.
- They do not model the Bukkit API, events, commands, permissions or scheduling.
- They do not decide policy for a refused plugin beyond "log and continue" (the
  operator-facing behaviour); there is no gate that turns a refusal into a boot
  failure, because a server with one broken jar is still a serving server.

## 4. Blocked items and the exact missing artifact

**Phase 10 is at its artifact boundary.** Every remaining item below needs
something this tree does not have, so the mission moved to Phase 11
(`docs/PHASE11.md`), whose first slice — serverbound command/chat bounds on the
canonical play path — is landed and tested there.

| Item | Missing artifact |
|---|---|
| Embedded JVM host thread, JNI entry points | A JDK (JNI headers, `libjvm`) on the build machine; the tree has no Java toolchain and no JDK path configured. |
| Java-side `org.bukkit.*` / `io.papermc.paper.*` reimplementation | The same JDK plus a Java build (Gradle/Maven); no Java sources exist in the tree. |
| FFM + protobuf contract between the two sides | A `protoc` compiler and the generated C++/Java stubs; neither is in the tree. |
| Runtime Maven library resolution | Network egress plus a repository (Maven Central, `repo.papermc.io`) and a local `~/.m2` layout. The coordinate *shape* is validated; nothing is fetched. |
| Anchor-plugin catalog green (§9.4) | The anchor jars themselves (EssentialsX, LuckPerms, WorldEdit/Vault/PlaceholderAPI-style APIs, CoreProtect, Multiverse-class multiverse). They are third-party distributions: they must be supplied to CI, not committed. |
| Event/command marshalling with the sim's threading contract | A working JVM host plus the engine's region/main-thread handoff; blocked on the first item. |

None of these is guessed at in code. When the JDK and the jars are supplied, the
next slice is the host thread and the plugin class-loading handshake against the
plan slices 1–2 produce.

## 5. Order of the next slices

1. **JVM host thread** — `--bridge-jvm <jdk>`: start one JVM on a dedicated
   thread, create the bridge class loader, expose a `ping` entry point, shut
   down cleanly. Needs a JDK.
2. **Loader handshake** — hand this plan to the Java side, enable in order, report
   per-plugin enable failures. Needs a JDK.
3. **API surface + events** — the Bukkit event dispatch and cancel status
   round-trip, with the sim's thread contract. Needs protobuf and a JDK.
4. **Library resolution** — fetch `libraries` coordinates into a per-server cache
   with checksum verification. Needs network access and a repository.
5. **Anchor catalog** — run the anchor jars. Needs the jars.
