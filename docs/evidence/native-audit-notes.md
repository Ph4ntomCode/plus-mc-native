# Native plugin acceptance audit notes

The native implementation and fixture gate cover unpacked C ABI modules and
signed `.pmcmod` packages. This audit separates verified repository behavior
from the independent evidence still required for ecosystem completion. The
current [report](native-acceptance-current/report.json) records test results
and input fingerprints for the checked build.

## Checked run on December 13, 2026

The Intel macOS 11.7.11 snapshot passed all 55 tests with the cross-compiler
requirement enabled. The before and after source fingerprints, input hashes and
configured test lists match. The [CTest log](native-acceptance-current/ctest.log) and
[JUnit results](native-acceptance-current/junit.xml) cover the working tree
with Frost and 13B client-only delivery. The [launcher evidence](launcher-13b/README.md)
records additional desktop and packaged app checks against the same server.
Some cases overlap between the two runs. This snapshot includes uncommitted
changes on top of `4c20bd8ab1738098ed07dd9e3852fa9396730120`. It establishes
local test results only. The native fingerprint omits the desktop launcher
directory. The launcher report separately hashes its sources and binaries.

| SHA-256 | Value |
|---|---|
| Source fingerprint | 3b2a37437e7629a44aafa1cc4e05264b7ff231e0ea033be59f983dd0701dbe14 |
| Server | ae5e317154152bfea44da2dc33b55f374e58e589130e06e46b9441ad3f973a8d |
| JUnit | 78436341544ec872de8a7e435ddd3f310b4f79bc4c6c774b333480c4d5266fa8 |
| CTest log | 698ce295cbb8b974fedda3504a2bc1fb56fd4933d3a0551f76a1f754bef7d899 |

## Implemented behavior and focused evidence

The public ABI exposes 50 host functions. `docs/NATIVE_API_COVERAGE.md` maps
every member to its implementation and executable evidence.
`plugin-api-contract` adds invalid numeric/message boundaries, absent and
throwing engine providers, bounded old/future ABI output writes, malformed
command names and host-boundary checks for all thirteen event envelopes. This
includes payload isolation, throwing listeners and cancellation semantics;
each event has a documented live trigger assertion, while item/world and damage-source combinations remain selective.
`plugin-loader` also uses guarded short descriptors whose `struct_size` ends
inside an optional callback pointer, proving incomplete fields are not read
or invoked. Registration is restricted to `on_load`, and lifecycle, scheduler
ownership, async isolation and callback-draining tests cover retirement.

Reload stages the candidate module and configuration while the installed
instance remains available. `plugin-native-reload-preflight` checks malformed
manifest/ABI/name/dependency/config/module inputs, invalid images, descriptor
mismatch, `on_load` refusal and `on_enable` exception. Original registrations
and configuration survive candidate failure. Successful same-path binary
replacement, candidate-private commands/suggestions and the dispatch barrier
are checked separately. Temporary images are cleaned after retirement.
Lifecycle filesystem writes to shared data, world changes and external side
effects cannot be rolled back; plugins must manage shared resources across
replacement. The server runs each plugin in a separate process. Worker tests
cover exit, abort, nonreturning callbacks, shutdown timeout and continued
dispatch to healthy peers. An embedded in-process host lacks this boundary.
Workers retain the server account's OS privileges.

Named permissions resolve each node using the actual live session identity:
UUID override, then case-insensitive name override, then the registered
default. UUID keys are validated dashed hexadecimal and canonicalized
without guessing offline identities. Session identity is available during
join command-tree construction and removed at disconnect. The focused
2026-12-12 run passed `plugin-permission` and
`plugin-native-permissions-live` (2/2, 97.68 seconds). The live report
`native-permissions-live.json` records six runs and 220 assertions, including
UUID allow/deny and precedence, uppercase keys, name/default fallback,
cross-session lookup/cleanup, offline case-variant UUID isolation, unchanged
configuration across restart, malformed-file rejection and the existing
operator gate. Online/proxy identity paths remain untested.

`plugin-native-multi` checks dependency enable order, reverse shutdown,
refusal to unload/reload a loaded dependency, distinct commands and shared
live chat dispatch. ABI 1 has no general plugin-to-plugin service lookup, so
this establishes dependency safety and dispatch rather than arbitrary
third-party interaction. Live item-use, persistence, player-state and client
packet checks are retained in their individual evidence reports.

Signed-package tests cover signature/profile refusal, dependency planning,
staged payload checks, verified cache loading and live private-data
persistence across cache refresh and restart. Injected file/cache rename
failures in the private C++ installer verify old bytes/cache data, retry
cleanup and a reported recovery path when rollback itself fails. An opened
ZIP snapshot remains readable after archive replacement. These focused tests
do not inject rename faults into a running server. The
mandatory selection includes `mod-package`, `mod-package-install` and
`mod-package-persistence`. Native package payloads remain trusted process
code.

The selected SDK additions are documented in `docs/NATIVE_SDK.md`. Formal
command trees copy bounded literal/typed grammar and enforce it in server
parsing and client declarations. Nested TOML and JSON configurations use strict
bounded parsing, RFC 6901 addressing and atomic format-preserving writes. The
installed SDK supplies a header-only C++ wrapper, CMake target and standalone
template without engine linkage; focused checks cover feature-prefix guards
and exception containment. Native inventory stack snapshots and revision-based
queued mutations expose damage and enchantments, preserve other same-item
components and report completion through owner-scoped receipts. The UUID-keyed
inventory save preserves engine components across reconnect and restart; the
public editing surface remains bounded. Player pre-damage cancellation covers
real fall/projectile triggers, source attribution, health/wear/death effects
and throwing listener isolation. Focused reports and the final gate establish
this repository SDK scope; they do not establish arbitrary mod compatibility.

## Platform and ABI evidence limits

Runtime compiler runners share the portable native toolchain for POSIX,
MinGW and MSVC/clang-cl. Native gameplay, persistence and multi-plugin
runners no longer unconditionally skip Windows. Data-independent CI gates
require loader, C ABI and worker smoke results. The runner rejects absent or
skipped cases and records source revision and logs. A workflow alone cannot establish an
inspected Windows run tied to this revision. No such passing runtime report
is retained in this checkout. Full gameplay acceptance also requires a
pinned vanilla data profile, which ordinary no-data CI does not provision.

The ABI checker enforces the append-only ABI 1 baseline. Old-layout fixtures
load into the current engine, guarded descriptor tests cover optional
callback prefixes, and the cross-compiler case exercises distinct compilers
on this host. The retained `native-historical-abi/historical-abi.json` run
uses the same guarded C11 module against the current engine and a separately
built prior engine at `50834316029a66fe2908f16c445e193cfe6f5876`. Its exact
headers, runner, module source and logs are retained alongside the report.
The current consumer skips missing slots on the older host and round-trips
JSON using appended slots on the current host. A prior-header consumer
also runs on the current host. Both builds are local and unsigned.

## Remaining release requirements

- All exercised modules and packages are repository fixtures or examples. No
  independently maintained PlusMC ABI publisher artifact is pinned and run.
  An unrelated Minecraft ABI is not a substitute for that evidence.
- An inspected passing Windows native runtime report remains absent. The
  retained local prior-host run does not replace signed release provenance.
- Live gameplay, online/proxy authentication, timing races and arbitrary
  external plugin interactions remain broader than the checked cases.
- The acceptance matrix requires a reviewer independent of implementation to
  rerun the command and inspect artifacts. Agent reports and repository CI
  alone do not satisfy that requirement.

These missing artifacts keep ecosystem compatibility **PARTIAL** even when
the repository fixture gate passes. Do not fabricate publisher modules or
reduce the matrix requirements to turn a local pass into a compatibility
claim.

## Reproduction

The checked run used the following command after building the configured
targets with the pinned vanilla profile present. Use a fresh output directory
for a separate run. The focused tests also refresh their individual evidence files.

```sh
python3 tools/native_acceptance.py --build build-13b --output build-13b/native-final --jobs 3 --require-cross-compiler
```

The runner rejects missing/skipped/duplicate/failed tests and records source,
configured command and executable-input fingerprints. The [acceptance matrix](../PLUGIN_ACCEPTANCE.md) describes the release requirements.
