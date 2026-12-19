# Phase 10 — JVM bridge (unmodified Paper/Bukkit `.jar` plugins)

**Status: started — slices 1 and 2 provide manifest discovery, dependency
planning and server startup reporting. Slice 3 adds an optional embedded JVM,
a dedicated Java runtime class loader and a real JNI ping/shutdown handshake.
Slices 1–4 and the native-to-Java metadata handoff are implemented and tested.
The server sends its resolved order and manifest fields to Java. Slice 4 adds a
deliberately small `org.plusmc.bridge.api.PluginEntrypoint` contract and can
instantiate only classes that implement it. Those bridge-only plugins receive
`onLoad` in plan order, then `onEnable` in plan order; shutdown calls
`onDisable` in reverse order and closes their class loaders. Callback failures
are isolated and reported per plugin. Classes that do not implement this
bridge-owned contract remain `NOT_ENABLED`. A JAR described by
`paper-plugin.yml` is validated and explicitly skipped as `NOT_ENABLED` before
its main class is loaded; a legacy `plugin.yml` main class that needs an
unavailable `org.bukkit.*`, `org.spigotmc.*` or `io.papermc.paper.*` type is
also reported `NOT_ENABLED` with the missing type. This is a lifecycle
prototype, not Bukkit/Paper support: the server-facing APIs and Java→C++ FFI
contract remain unfinished, so ordinary Paper/Bukkit plugin `.jar` files do
not execute on the server yet.**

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
  Paper's `dependencies` lists and sequence objects. For sequence objects the
  planner reads `name`, `required` and `load: BEFORE|AFTER|OMIT`; other Paper
  dependency fields such as `join-classpath` do not affect this metadata-only
  plan.
- **Ordering.** A duplicate plugin name refuses the later jar (Bukkit refuses the
  second). A `depend` on an absent or refused plugin refuses the dependent,
  transitively, naming the missing plugin. A hard-dependency cycle refuses every
  member and names the cycle (`Alpha -> Bravo -> Alpha`). `softdepend` and
  `loadbefore` only order; Paper dependency objects use their `required` flag
  and `load` direction, so an absent optional dependency is ignored while an
  absent required dependency refuses its plugin. A cycle among ordering-only
  edges is broken deterministically by case-insensitive name with a warning.
  Ties are broken by name, so a plan is reproducible.
- **Libraries.** `libraries` coordinates travel with their plugin in the plan for
  the host to resolve; a coordinate that is not `group:artifact:version` is
  warned about by name. Resolution itself is not attempted (see §4).

`tests/bridge_loader_test.py` builds its own jars in Python, so it needs no JDK,
no plugin binaries and no fixtures. It pins discovery and the name tie-break,
hard/soft/loadbefore ordering, a missing dependency refusing its dependents, a
hard cycle named in full, a soft cycle broken with a warning, duplicate names,
library coordinates and their malformed form, Paper's legacy dependency lists
and sequence-object required/load direction, and the empty/corrupt/nameless jar
refusals.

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
  - `bridge: N Maven librar(y/ies) declared; runtime library resolution is not
    implemented`.
- **A refused plugin does not stop the server.** Bukkit's own loader disables the
  plugin and keeps serving; boot logs a summary line (`bridge: N plugin(s)
  planned; Paper loads them at boot; M refused` with `--bridge-paper`, otherwise
  `bridge: N plugin(s) planned; Java plugin enabling is not implemented; M
  refused`) and continues. When the optional JVM is enabled, the server hands
  this plan to Java; without the JVM, discovery remains independent of Java.
- **Discovery stays independent of Java.** Without `--bridge-jvm`, boot reads
  manifests and orders names without starting a JVM. This path never executes
  plugin code or fetches dependencies.

`tests/bridge_startup_test.py` drives the real binary (CTest `bridge-startup`):
a good set in the default folder is ordered and logged with no refusal; a missing
hard dependency and a duplicate name are each refused by name while the server
still reaches `listening on`; a corrupt jar is refused by file name; and a bogus
`--bridge-plugins` refuses to boot.

```sh
ctest -R bridge-loader --output-on-failure    # the loader's rules, through the CLI
ctest -R bridge-startup --output-on-failure   # the same plan, through the server
./build/src/plusmc --bridge-plugins /path/to/plugins
```

## 3. Slice 3 — optional embedded JVM and Java runtime handshake

`src/bridge/jvm_host.*` owns one JVM on a dedicated worker. Creation, every JNI
call, Java shutdown and `DestroyJavaVM` run on that worker; callers never share a
`JNIEnv` across threads. Concurrent ping requests queue in order. Shutdown stops
accepting requests, drains accepted calls and joins the worker. The process
allows one JVM lifetime; restarting the Java bridge requires restarting the
server.

`java/bridge/src/org/plusmc/bridge/Bootstrap.java` is the JNI entry point. It
creates a named `URLClassLoader` with the platform class loader as parent and
loads `BridgeRuntime` through it. The runtime checks its loader, context loader
and owning thread before serving a ping. Shutdown restores the previous context
loader and closes the bridge loader. This executes bridge code, not plugin code.

The native host validates `plusmc-bridge:ready` during startup. The server then
performs another real Java call and logs
`bridge: JVM ready (plusmc-bridge:server-start); bridge-only PluginEntrypoint lifecycle available`
before opening the listener. This does not enable Paper/Bukkit plugins. After server shutdown it tears down Java and logs
`bridge: JVM stopped` only on success. Bootstrap, ping and shutdown exceptions
produce diagnostics; shutdown failure gives the server a nonzero exit status.
HotSpot uses `-Xrs` so the server retains ownership of its signal handlers.

### Build and run

JVM support is optional. CMake detects JDK 21+ development tools and JNI headers,
compiles the Java sources with `javac --release 21`, and builds
`plusmc-bridge.jar` beside the server executable. Native code loads the selected
JDK's JVM library at runtime; ordinary server startup does not require Java.
`-DPLUSMC_BRIDGE_JVM=OFF` builds the discovery-only path explicitly. A build
without JVM support refuses `--bridge-jvm` with an actionable error.

```sh
JAVA_HOME=/path/to/jdk-21-or-newer cmake -S . -B build
cmake --build build --target plusmc bridge-jvm-host-test plusmc-bridge-plan
./build/src/plusmc --bridge-jvm /path/to/jdk-21-or-newer
```

Supply the JDK home containing `lib/server/libjvm.so` on Linux,
`lib/server/libjvm.dylib` on macOS or `bin/server/jvm.dll` on Windows; on macOS
this is the JDK bundle's `Contents/Home` directory. Its architecture must match
the server. These platform paths are implementation support, not a claim that
all three platforms have been tested.

The server looks for `plusmc-bridge.jar` beside its executable first, then at the
build location. `--bridge-classpath /path/to/plusmc-bridge.jar` overrides that
selection and requires `--bridge-jvm`. This JAR is the bridge bootstrap, not a
Paper plugin JAR. Missing JDK directories, missing JARs and bootstrap failures
refuse startup before the listener opens. `--validate-config` checks build
support and the configured paths without creating a JVM.

### Validation

The gates are separate from third-party Paper plugins:

- `bridge-jvm`: process-isolated JNI tests with real compiled Java fixtures;
  payload round trips (including Unicode and NUL), concurrent calls, a stop
  race, invalid JDK/JAR paths, absent bootstrap, Java exceptions, incompatible
  handshake, teardown failure and the one-JVM-lifetime rule.
- `bridge-java`: bridge/plugin class-loader isolation, owner-thread and
  lifecycle checks, context restoration, failed-bootstrap cleanup, lifecycle
  ordering, non-interface refusal, manifest Class-Path/index refusal,
  per-plugin failures and loader close. The native host test also
  exercises UTF-8 plan marshalling and ordered result decoding.
- `bridge-jvm-startup`: the real server starts Java before its listener, stops
  it after the server, accepts the default and explicit bootstrap paths, and
  refuses invalid configuration/bootstrap before listening. Its Paper/Bukkit
  metadata fixture checks dependency order and confirms ordinary Paper main
  classes remain unsupported without the API.
- `bridge-plugin-lifecycle`: the real server accepts successful Java `ENABLED`
  results and exercises dependency order, all-load-before-enable, reverse
  shutdown callbacks, and clean JVM teardown. This gate proves only the private
  bridge lifecycle contract.
- `bridge-jvm-stub`: a separate build with JVM support disabled verifies the
  explicit unsupported result.

```sh
ctest --test-dir build -R '^bridge-(loader|startup|java|jvm|jvm-startup|plugin-lifecycle)$' \
  --output-on-failure --no-tests=error
cmake -S . -B build-nojvm -DPLUSMC_BRIDGE_JVM=OFF
cmake --build build-nojvm --target bridge-jvm-host-test
ctest --test-dir build-nojvm -R '^bridge-jvm-stub$' \
  --output-on-failure --no-tests=error
```

Verified on macOS: `bridge-loader`, `bridge-startup`, `bridge-java`,
`bridge-jvm` and `bridge-jvm-startup` all pass with JDK 25. The 11 native host
cases and Java lifecycle harness also pass with JDK 21. A separate
`PLUSMC_BRIDGE_JVM=OFF` build compiles
the host and planner and passes `bridge-jvm-stub` and `bridge-loader`. Linux and
Windows execution have not been verified. Passing this handshake does not
establish compatibility with Bukkit/Paper plugins.

## 4. Slice 4 — isolated loading and bridge-only lifecycle prototype

For each valid metadata row, `BridgeRuntime.planPlugins` opens the declared
regular JAR, rejects a manifest `Class-Path` or index, and creates a separate
plugin loader. It resolves the declared `main` class without initialization. A
class implementing the bridge-owned
`org.plusmc.bridge.api.PluginEntrypoint` interface is then instantiated. All
such instances receive `onLoad` in the resolved dependency order, followed by
`onEnable` in that same order. A failure is reported for that plugin and does
not prevent later entries from receiving their callbacks. Classes that do not
implement this interface are closed and reported `NOT_ENABLED`; in particular,
the interface does not provide `org.bukkit.*` or `io.papermc.paper.*` types.

Enabled bridge-only plugins receive `onDisable` in reverse order during server
shutdown, before their loaders close. Plugins whose `onEnable` fails are also
retained for best-effort disable cleanup; a plugin whose `onLoad` fails is
closed without enable/disable callbacks. `tests/bridge_java_test.py` compiles a
fixture JAR against the bridge interface and checks load-before-enable ordering,
per-plugin load/enable failures, rejection of a non-interface main class,
reverse shutdown callbacks, class-loader isolation, and loader cleanup. This
prototype provides no Bukkit/Paper API, event dispatch, server access, Maven
dependency resolution or native FFI, and does not make Paper plugin JARs
runnable.

The Java loader performs a fail-closed main-class preflight before initializing
plugin code. It validates class-file versions and modified UTF-8 constants,
rejects truncated or malformed constant-pool data with a diagnostic, and scans class
descriptors/signatures (including array and generic types) for `org.bukkit.*`,
`org.spigotmc.*`, and `io.papermc.paper.*` references. These jars remain
`NOT_ENABLED`; the scan does not provide those APIs or claim Paper compatibility.

## 5. Remaining work and required artifacts

The JDK host is no longer an artifact blocker. The remaining phase requires
actual implementation as well as the following tools or external inputs:

| Item | Remaining requirement |
|---|---|
| Plugin loader and lifecycle prototype | Implemented for the private `PluginEntrypoint` contract only: metadata is handed off in order, lifecycle is invoked in plan order and shutdown order is reversed. This is not Bukkit/Paper plugin compatibility. |
| Java-side `org.bukkit.*` / `io.papermc.paper.*` implementation | Pin the intended Paper API profile and implement its server-facing types over the native bridge. The minimal Java runtime provides none of these APIs. |
| FFM + protobuf contract | Define the messages, add a `protoc` compiler and generate C++/Java bindings; the ping handshake uses JNI only. |
| Event/command marshalling | Implement the API and the engine's region/main-thread handoff, including cancellation. |
| Runtime Maven library resolution | Repository access, a per-server cache and checksum verification. Coordinate validation currently fetches nothing. |
| Anchor-plugin catalog green (§9.4) | Supply third-party anchor JARs to CI and exercise them in a real world: EssentialsX, LuckPerms, WorldEdit, Vault/PlaceholderAPI, CoreProtect and Multiverse-class flows. |

## 6. Order of the next slices

1. **Paper API profile and API surface** — pin a canonical Paper API artifact,
   then implement required Bukkit/Paper types before attempting ordinary plugin
   instantiation.
2. **Events and commands** — Bukkit event dispatch and cancellation round trips,
   with the sim's thread contract and the protobuf/native bridge.
3. **Library resolution** — fetch `libraries` coordinates into a per-server cache
   with checksum verification.
4. **Anchor catalog** — run the actual anchor JARs in CI. Phase 10 is complete
   only when the catalog's required server flows pass.
