# Plugin ecosystem acceptance matrix

This is the release acceptance record for runtime plugin ecosystems and mod
delivery formats in this repository. A status of **complete** requires every
mandatory acceptance criterion in its row to pass against the named runtime
target. Compilation, unit tests, synthetic fixtures, descriptor scans, and
agent reports are useful evidence, but none alone proves ecosystem
compatibility. Missing evidence means **not verified**; a documented refusal
means **unsupported**, not a pass.

The matrix is intentionally conservative. Test names below are CTest names;
run them from the build directory with the project checkout at the same source
revision. Tests that create a local server or HTTP endpoint are executable
integration tests, but they are not evidence of third-party ecosystem
compatibility unless the row names an unmodified upstream plugin artifact.

## Current completion matrix

| Ecosystem / delivery format | Required executable acceptance | Evidence available in this checkout | Status and remaining blockers |
|---|---|---|---|
| **Native plugin — unpacked C ABI module** (`--plugins`) | Load an independently compiled ABI consumer in a real server; verify descriptor/ABI rejection, lifecycle/dependency ordering, event and command contracts, permissions, scheduler, config/data persistence, transactional reload, gameplay, multiple plugins and failure isolation. | The mandatory native acceptance gate combines live server/client checks with focused host contracts. It covers all 50 host API functions; `plugin-api-contract` checks numeric/message boundaries, absent/throwing providers, ABI output canaries and all thirteen declared event envelopes. `plugin-loader` checks short descriptors ending inside optional callback pointers using guard pages. Reload checks preserve the original instance after malformed inputs, image/descriptor failure, `on_load` refusal and `on_enable` exception; staged registrations remain private until commit. Live permission evidence records UUID-over-name per-node precedence, defaults, session cleanup and restart (six runs, 220 assertions). Runtime module compilers share a portable toolchain; Windows runners have no unconditional platform skips. [Gate instructions](#current-native-fixture-gate) and the API inventory and audit notes record scope and qualifications. | **PARTIAL for ecosystem compatibility.** Checked modules are repository fixtures and examples. An independently maintained publisher artifact, an inspected passing Windows runtime report and an independent acceptance reviewer remain absent. The retained host pair exercises both header generations and appended configuration calls on the current host. Published-release provenance remains open. All thirteen envelopes have host coverage and a documented live trigger path; gameplay combinations, online/proxy identity and arbitrary inter-plugin interactions remain selective. The server isolates native hooks in per-plugin workers. Timeouts and crashes stop dispatch for the failed worker. Plugins retain OS privileges and external side effects. |
| **Native plugin — signed `.pmcmod` server package** (`--mods`) | Verify signed archives, tamper/wrong-host refusal, dependency planning, isolated cache installation, native loading, persistence and deterministic rollback while unrelated packages remain usable. | `mod-package`, `mod-package-install` and `mod-package-persistence` verify signed inputs, pre-extraction refusal, live command/gameplay and private data across verified-cache refresh and restart. The signed Frost example exercises five named items, equipment updates, damage abilities and restart. Launcher tests cover signed catalog selection and revocation. Installed resource checks cover title-first launch and rejection of reserved game paths during packing and verification. The focused private C++ installer test injects file/cache rename failures, verifies byte/data restoration and a retained recovery path if rollback itself fails, and checks that an opened ZIP snapshot survives archive replacement. Tests also check staged native payloads for symlink, file-type and module-magic refusal. Included in the [current native gate](#current-native-fixture-gate); live persistence evidence is recorded in signed-mod-persistence.json (not part of this commit). | **PARTIAL for ecosystem compatibility.** Repository-authored package acceptance includes deterministic rollback and live persistence. Independent publishers, inspected Windows execution and independent review remain unverified. The retained ABI check uses unpacked modules. Package-level cross-release evidence remains open. Native payloads are trusted server code. |
| **Pumpkin WASM — core module and component packages** (`--wasm-plugins`) | Execute upstream-compatible artifacts in a live server; check the pinned WIT import contract, lifecycle, backed reads/writes, events and cancellation, commands/suggestions/requirements, async callbacks, budgets, traps, state isolation, and multiple plugins together. Unsupported imports and shapes must fail closed with named diagnostics. | `wasm-module`, `wasm-runtime`, `wasm-component`, `wasm-core`, `wasm-component-run`, and `wasm-server` cover the reader, interpreter, component linker and live server. `wasm-server` exercises command execution and suggestions against the live server, and now checks that a later case-insensitive duplicate plugin is refused before guest startup. Reproduce with `ctest --test-dir build-verify -R '^(wasm-module|wasm-runtime|wasm-component|wasm-core|wasm-component-run|wasm-server)$' --output-on-failure --no-tests=error`. | **PARTIAL.** The compiled component fixtures exercise real WASM binaries, but are repository fixtures rather than a broad upstream Pumpkin plugin catalog. The implementation backs only a documented subset of WIT. Requirement callbacks are registered by the WIT surface but have no hosted callback contract and fail closed; other imports and shapes trap. See [`PHASE8.md`](PHASE8.md). |
| **Paper / Bukkit / Spigot — unmodified `.jar` plugins** (`--bridge-plugins`, optional `--bridge-jvm`) | In a real server process, load unmodified upstream JARs; resolve their required and optional dependencies and runtime libraries; execute load/enable/disable; verify API calls, event registration/dispatch/cancellation, commands and suggestions, permissions, configuration/data persistence, scheduler/thread rules, gameplay interaction, inter-plugin calls, reload, failure isolation, and multiple anchors together. Record every unsupported API and failure against a pinned Paper profile. | `bridge-loader`, `bridge-startup`, `bridge-java`, `bridge-jvm`, `bridge-jvm-startup`, and `bridge-plugin-lifecycle` cover metadata planning, JNI startup, and the private bridge-owned `PluginEntrypoint` prototype. The external acceptance runner stages an unchanged upstream MiniMOTD Paper JAR in the PlusMC server, records its source and hashes, and checks the expected refusal. Reproduce with the external acceptance runner (not part of this commit): `python3 <paper-acceptance-runner> --profile <minimotd-profile> --server build-verify/src/plusmc --data data/vanilla/26.3 --java-home <JDK-25-home> --bridge-jar build-verify/src/plusmc-bridge.jar --jar /tmp/minimotd-paper-2.2.5.jar --output docs/evidence/paper/minimotd-2.2.5-plusmc-26.3.json`. The profile pins Modrinth version `Ch5nDFAs`, SHA-256 `a1f5bff3abf4c9c90bd4417ce26612e621c83a1564f3fc7aa39848996cbea6c6`; the clean 2026-12-11 run reached `listening on`, reported `MiniMOTD NOT_ENABLED: requires unavailable Bukkit/Paper API` with seven missing Bukkit classes, then shut down cleanly (exit 0). Evidence: [`docs/evidence/paper/minimotd-2.2.5-plusmc-26.3.json`](evidence/paper/minimotd-2.2.5-plusmc-26.3.json). The in-process bridge join/command evidence is in [`docs/evidence/paper/minimotd-2.2.5-bridge-command.json`](evidence/paper/minimotd-2.2.5-bridge-command.json); gate `paper-bridge-command`. | **PARTIAL for the bridge join/command path.** The unchanged MiniMOTD 2.2.5 and EssentialsX 2.22.0 JARs load on the in-process Paper 26.3 boot; a real +MC client's login places the session in Paper as a real `ServerPlayer`/`CraftPlayer`, and Paper's own `PlayerJoinEvent` fires. `/minimotd` and `/essentials` execute through Paper's command map with their chat replies returned to the client. The same real player runs the unchanged EssentialsX `/sethome` and `/home` (a home is set, the player moves, and `/home` returns it); a repository fixture records `sender=org.bukkit.craftbukkit.entity.CraftPlayer`, a next-tick reply reaches the client, and a throwing command is reported and contained. The player's connection is an embedded loopback channel, not a TCP socket, and the player is op because +MC has already accepted the command; the op is persisted in Paper's ops.json, and per-session op levels, economy, config persistence, scheduler, gameplay, inter-plugin calls, reload, failure isolation and multiple anchors remain unverified. The 2026-12-11 negative artifact run above still records the `--bridge-plugins` rejection path; Phase 10 stays open until unanchored artifacts pass the complete matrix. |
| **Converter — third-party plugin `.jar` analysis and port scaffolds** (`plusmc-convert`) | For each cataloged artifact, retain the exact input hash and target profile; report API/NMS/reflection use, build generated scaffolds, and never equate static mapping with runtime compatibility. Runtime claims must link to the corresponding native or Paper executable acceptance row. | `converter-analyze`, `converter-map`, `converter-port`, `converter-catalog`, and `converter-publish` build real class/JAR fixtures and check analysis, mapping, scaffold compilation, report determinism and signed publication. Reproduce with `ctest --test-dir build-verify -R '^converter-(analyze|map|port|catalog|publish)$' --output-on-failure --no-tests=error`. | **PARTIAL.** The converter is a static analysis and porting aid. Its fixtures are not proof that any analyzed third-party plugin executes. Paper runtime compatibility remains blocked as above. |
| **Launcher — signed mod advertisement and per-server installation** (`plusmc-launch` and `plusmc-launcher`) | Review required and optional packs, verify complete signed sets, isolate servers, launch the client, recover from failures and support rollback and removal. | The current launcher verification includes title-first launch, a signed Frost install, two joins and removal. The earlier run covers ten checks including signed client-only exports, live loopback HTTP, cache repair, revocation, blocked activation, shared installer rename failures, desktop controls and an SDL world join with signed HUD. The pixel check verifies 420 HUD pixels. | **PARTIAL.** Generated fixtures and the SDL dummy driver leave independent acceptance, physical display and OS key picker, Windows, single-player isolation, live HTTPS and power-loss recovery unverified. |

## Latest reproducible verification

On 2026-12-10, `cmake --build build-verify -j 4` completed successfully. The
combined repository gate also passed **31/31 tests**:

```sh
rtk ctest --test-dir build-verify -R '(plugin|wasm|mod|bridge|launcher|converter)' --output-on-failure --no-tests=error -j 3 --timeout 900
```

`git diff --check` passed. The combined selection took 142.48 seconds; its
longest test was `plugin-load` at 142.47 seconds. These results validate the
checked-in test cases on this revision. They are not tests of unmodified
third-party Paper/Bukkit JARs or a broad third-party plugin catalog, so the
matrix statuses above remain unchanged.

After the WASM duplicate-name fix, on 2026-12-11 the build and the same
combined gate passed again: **31/31 tests in 139.30 seconds**. The focused
`wasm-server` test also passed three consecutive runs (`--repeat until-fail:3`,
63.56 seconds total), and `git diff --check` passed. This repeated run found no
flakiness in that focused test; it cannot establish that every WASM behavior is
correct or that the upstream ecosystem is fully compatible.

On 2026-12-11, the Paper bridge subset also passed **6/6 tests** (145.11
seconds):

```sh
ctest --test-dir build-verify -R '^(bridge-loader|bridge-startup|bridge-java|bridge-jvm|bridge-jvm-startup|bridge-plugin-lifecycle)$' --output-on-failure --no-tests=error
```

These cover metadata planning, JVM startup and the bridge-owned lifecycle
prototype. They still do not load an unmodified Bukkit/Paper plugin JAR and do
not change the Paper row's **BLOCKED / UNSUPPORTED** status.

**Status update 2026-12-12.** The in-process Paper boot changes the evidence,
not the row's status. `bridge-headless-boot`, `paper-anchor-minimotd` and
`bridge-scheduler` run the unchanged MiniMOTD 2.2.5 JAR inside the real Paper
26.3 classes with no TCP listener: the plugin enables, registers 2 listeners,
answers `/minimotd`, and changes the MOTD when the ping event reaches it;
delayed, repeating and async scheduler tasks run on Paper's tick. This is
M1-only evidence: no client bot connects, the path is a standalone driver
rather than the `plusmc` binary's `--bridge-jvm`, and steps 4–5 of the
five-step anchor rule (gameplay and packets) are not met. The row stays
**BLOCKED / UNSUPPORTED** until those steps pass.

**Later on 2026-12-12.** `bridge-jvm-paper` boots the same Paper classes
through +MC's own `JvmHost` and stops them cleanly. `bridge-commands` runs
modern, legacy and Brigadier commands through Paper's command map; legacy tab
completion is end-to-end, modern suggestions come from the command callback. The unmodified EssentialsX 2.22.0 JAR enables on the boot (54
listeners, 153 commands, `/essentials` answers) but logs an unsupported-server
warning; no economy, teleport or permission action ran. These are M1/M2 probe
results and still do not satisfy the row's client and gameplay steps.

**Status update 2026-12-13.** The bridge join and command halves passed with
the unchanged MiniMOTD 2.2.5 and EssentialsX 2.22.0 JARs. A real +MC client's
login fires Paper's `PlayerJoinEvent`, and its `/minimotd` and `/essentials`
commands run through Paper's command map and return the plugins' chat replies.
The command sender is a real Paper console sender, not a `ServerPlayer`; the
row is now **PARTIAL** for the bridge path, with permissions, economy,
teleport, config persistence, gameplay, inter-plugin calls, reload, failure
isolation and multiple anchors still unverified. The checked-in evidence run
had both JARs; the gate skips the EssentialsX half when its pinned JAR is
absent.

**Status update 2026-12-14.** The bridge now places the +MC session in Paper
as a real `ServerPlayer`/`CraftPlayer` in Paper's player list; Paper's own
`PlayerList.placeNewPlayer` fires `PlayerJoinEvent`. Commands dispatch as that
player. The unchanged EssentialsX `/sethome` answered "Home set to current
location." and `/home` returned the player to the saved home; a repository
fixture recorded `sender=org.bukkit.craftbukkit.entity.CraftPlayer`, a reply
sent from its next tick reached the client, and a throwing command was
reported with its cause and contained while Paper stayed up. The player's
connection is an embedded loopback channel, not a TCP socket; the player is op
because +MC has already accepted the command, the op is persisted in Paper's
ops.json, and per-session op levels are not projected. The row remains
**PARTIAL**; economy, permissions, config
persistence, gameplay, inter-plugin calls, reload, failure isolation and
multiple anchors remain unverified.

**Status update 2026-12-16.** The production `plusmc` status path now calls
Paper's `PaperServerListPingEvent` when `--bridge-paper` boots Paper.
`serve_connection` passes `SessionSettings::status_motd_provider` to the
status exchange, and the provider calls `paper_ping` with the negotiated
version, protocol, online and max players under the 2 s timeout and 8-ping
queue cap; a timeout or full queue keeps the base MOTD. `paper-motd-live` now
also boots the production `plusmc` server with the unchanged MiniMOTD JAR and
proves a real status client receives MiniMOTD's MOTD from the production port
while Paper owns no listener. A second production boot forced its first ping
to sleep 3000 ms: the reply kept the base MOTD in 2.002 s and a later request
returned MiniMOTD's MOTD. The commit that carries this update includes only
the production status path, its Paper host prerequisite, and the
`paper-motd-live` gate; the other Paper gates named in this row are not part
of that commit. The row remains **PARTIAL**; economy, permissions,
config persistence, gameplay, inter-plugin calls, reload, failure isolation
and multiple anchors remain unverified.

Also on 2026-12-11, the pinned MiniMOTD acceptance command above passed its
runner assertion against the unchanged JAR. The report records the artifact
SHA-256, runtime hashes, full command and clean shutdown log. Its result is
negative compatibility evidence: MiniMOTD was `NOT_ENABLED` because the
required Bukkit/Paper API was unavailable; all twelve behavior criteria remain
`not_tested`.

The combined plugin/mod/bridge/launcher/converter gate was independently
rerun on 2026-12-11: **31/31 tests passed in 146.29 seconds** (the
`plugin-load` test took 145.71 seconds). This validates the repository's
fixtures and process checks only and does not alter any ecosystem status.

## Current native fixture gate

The native-only selection is maintained centrally in
the native acceptance runner (not part of this commit). It rejects missing, skipped, duplicate or failed
tests and retains CTest/JUnit output, compiler/runtime details, executable
input hashes and a source fingerprint. Generated evidence paths are excluded
from executable inputs. Reproduce after building the configured server,
modules and tests with a complete pinned vanilla data profile available:

```sh
cmake --build build-verify -j 4
python3 <native-acceptance-runner> --build build-verify --output <report-dir> --jobs 3 --require-cross-compiler
```

The runner writes the selected tests, results and checked inputs to
its report after testing finishes. The
optional second-compiler case becomes mandatory with
`--require-cross-compiler`. A compiler variation on this host does not prove
Windows execution. The separate historical ABI report checks a guarded current-header C11 module against the current host and a retained 2026-11-11 host (commit `50834316029a66fe2908f16c445e193cfe6f5876`), including a real client command and ordered lifecycle. It records local build provenance, not a signed release or every version pair.

On 2026-12-12, the focused permission checks passed **2/2 tests**
(`plugin-permission` and `plugin-native-permissions-live`, 97.68 seconds).
The live report records six runs and 220 assertions for UUID/name precedence,
registered defaults, live command trees/help/suggestions/dispatch, session
cleanup, unchanged-config restart, malformed-file rejection and the global
operator gate. Online/proxy authentication was not exercised.

Transactional reload now stages and enables a candidate before retiring the
installed module. Host registrations and original configuration survive
candidate load/enable failure; arbitrary shared-data, world or external
lifecycle side effects remain the plugin author's responsibility. Signed
package installer tests inject replacement rename failures and verify old
file/cache contents, including the recovery path when rollback itself fails.
A separate archive-reader test verifies immutable opened ZIP snapshots. These
are focused C++ checks rather than live-server rename fault injection. The
repository checks do not close the independent publisher, platform or
independent-review requirements below. The same current-header binary skips appended slots on the 336-byte host and
round-trips JSON via the appended configuration functions on the 416-byte host.
A binary built with the prior header also runs on the current host.

The mandatory `native-frost` case packages the Frost example
with a temporary signing key. It checks player and observer packets, refuses
lookalike items, exercises damage protection and restarts the server. The
distribution check records the archive,
public key, embedded module and server hashes. It compares a landing in
Rimewalk Boots with the same landing in plain diamond boots, checks ward
consumption, expiry and recharge, and verifies that an unequipped observer
cannot claim the kit without operator access. This example is maintained in
this repository. The prior host accepts package schema 1 and the current
host requires schema 2, so the retained ABI run uses unpacked modules.

The worker tests cover exit during module entry, command abort, command and async timeouts,
queued callback retirement, healthy peer dispatch and shutdown timeout.
For Windows, run `python <native-ci-gate> --build build-verify --output native-ci --expected-commit HEAD_SHA`
with the full target SHA in a clean checkout. Inspect the recorded platform,
commit before and after testing, and JUnit results. The local macOS run cannot
satisfy that requirement. See [package policy and companion setup](PHASE13.md#5-local-catalog-and-companion-preview).

## Gate for completion claims

The supported set and the unsupported set must both be explicit. A release may
mark an ecosystem complete only when its row has:

1. pinned runtime/API versions and exact artifact hashes for every upstream
   anchor;
2. executable tests that run those unmodified artifacts in the actual server
   or launcher process, with artifacts and test commands reproducible in CI;
3. passing interaction tests for every mandatory behavior listed in the row,
   including multiple plugins in one process;
4. a failure and unsupported-API report tied to artifact hash, runtime profile,
   and test output; and
5. a reviewer independent of the implementation who reruns the acceptance
   command and checks the evidence.

Any missing item keeps the status **partial**, **blocked**, or **unsupported**.
This matrix does not declare the project, a phase, or any compatibility
ecosystem complete. Update the row and attach new evidence whenever support is
implemented; do not infer support from a successful build or a narrower test.
