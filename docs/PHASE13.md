# Phase 13 — Companion launcher and mod delivery

**Status: 13A (the package format and server gate) and 13B (the join-time
advertisement plus the launcher's prompt, client launch, rollback and removal
flows) are delivered and verified. 13C and 13D remain future work; the
companion client is Phase 14.**

`docs/PLAN.md` §11 lists Phase 13 as *"signed `.pmcmod` packages with per-host
native server modules and optional WASM client packs; a server gate for
OS/architecture, ABI, engine, signature and dependencies; a launcher that
prompts, verifies, caches, rolls back and activates a pack only for one server;
a sandboxed companion client. Native server code is never downloaded to
clients; Paper/Bukkit jars stay server-side (§9.7)"*.

## 1. 13A — already in the tree

`docs/MOD_DISTRIBUTION.md` §0 documents it: the bounded ZIP reader/writer, a
deterministic `pack`, a preflight `verify` (Ed25519 signature, per-module size
and SHA-256, ABI/engine ranges, exact host target, ELF/Mach-O/PE header), an
atomic `extract`, a content-addressed cache, and the server's `--mods` path
that verifies each package and hands the extracted directory to the native
plugin host. `ctest -R mod-package` covers it. Nothing here re-implements or
changes that work.

## 2. 13B, server half — what this slice adds

The launcher in §9.7 probes the server "over the existing login-plugin channel
(`plusmc:mods/v1`) and receives a small signed session manifest". This slice
implements the server side of exactly that: on every login, a server that has
verified packages *and* an operator-declared download URL answers
`plusmc:mods/v1` with a session manifest.

```
--mods <dir>             the packages (13A)
--mod-key <pem>          the author key(s) trusted for them (13A)
--mods-url <url>         where a launcher downloads the archive: absolute http(s)
--mods-required          a client without the pack is disconnected
```

Login Plugin Request payload (the manifest, one JSON object):

```json
{"version":1,"channel":"plusmc:mods/v1",
 "url":"https://example.test/addons/claims-1.4.0.pmcmod",
 "required":false,
 "packs":[{"id":"com.example.claims","version":"1.4.0",
           "sha256":"<archive sha256>","size":18422,
           "host":"macos-aarch64","engine":"0.9.0","api":">=1 <2",
           "signature":"signed"}]}
```

The launcher answers the same login message id:

```json
{"accept":true,"sha256":["<archive sha256>"]}
```

Rules, each one a test:

| Case | Behaviour |
|---|---|
| accepted, hashes match | the session proceeds; the log says `mods: launcher accepted N pack(s)` |
| `accept:false`, optional pack | the client joins in vanilla fallback |
| answer `success=false` (a stock client) | same as a decline: vanilla fallback for an optional pack |
| answer `success=false`, required pack | `Login Disconnect` — *"This server requires its content pack; join with the +MC launcher"* |
| `accept:true` naming another hash | treated as a refusal, not as consent to the pack the server runs |
| answer larger than 4 KiB, or not JSON, or no boolean `accept` | a refusal with the reason logged; never a crash |
| no `--mods-url` | no probe is sent at all — nothing to advertise means no handshake cost |
| URL not absolute http(s), with userinfo, or with a space | the server refuses to boot |
| more than 16 KiB of manifest (hundreds of packs) | the server refuses to boot |

Three decisions are worth stating because they bound what the manifest can do:

- **The manifest is a pointer, not a trust anchor.** It names the archive's
  SHA-256 (the same digest 13A verified on this machine), its size, and the
  host/engine/API the package was actually verified for. The launcher fetches
  the archive and verifies it and its signature itself; the manifest can only
  cause a download of bytes the package's own signature vouches for, and a
  substitution is caught by the hash.
- **The server never serves the bytes.** `--mods-url` is an operator-supplied
  absolute URL (any static host, object store or CDN). That keeps the game
  server's listener out of the file-hosting business and keeps a client-chosen
  path out of the server entirely — the server has no `assets/`-style endpoint
  to attack.
- **Nothing about the exchange is per-client state.** The manifest is built
  once at boot from the verified packages and is byte-identical for every
  session; the answer is parsed and discarded. A session cannot change what the
  next one is offered.

## 2b. 13B, launcher core — what this slice adds

`plusmc-launch` is the launcher's command-line core: it joins a server as a
client would, answers `plusmc:mods/v1`, and — with `--accept` — installs what the
server advertises. It needs no window, no renderer and no JVM, so it can be
built and tested today. §2c adds the prompt, client launch and profile actions
on top of that core.

```
plusmc-launch --host <host> [--port 25565] [--cache DIR] [--key pub.pem]... [--accept] [--json]
```

| Step | Behaviour |
|---|---|
| probe | login handshake, then answer `plusmc:mods/v1`: an accept naming the advertised hashes with `--accept`, an unsuccessful answer without it |
| manifest | parsed and validated field by field: version 1, a publishable URL, packs with id/version/sha256/size, size bounded at 64 MiB. Nothing is trusted as a path |
| no `--accept` | lists the pack (id, version, size, hash prefix, signature status) and installs nothing, exit 0 |
| download | libcurl with TLS verification on, redirects capped at 3, connect 10 s, total 120 s, and a write callback that aborts past the declared size |
| verify | size and SHA-256 against the manifest, then the 13A preflight (`verify_package`) with `--key`: signature, per-module hashes, ABI/engine, exact host target, binary header. The package's own `id`/`version` must match the manifest |
| install | extract into `<cache>/<host>_<port>/<sha256>.partial`, write `.plusmc-installed`, rename into place, remove the archive. A second run is a cache hit with zero HTTP requests |
| refusal | a download that does not match its hash, an unsigned package without a key, or a package whose id differs from the manifest's is refused, and no profile directory, partial directory or archive is left behind |
| required pack | a probe that declines it gets the server's disconnect reason and exits 1 |


Two design choices bound what a malicious server can do: the launcher writes only
under `<cache>/<sanitised host>_<port>/`, with the directory name taken from the
**hash** and never from the manifest's `id`; and it refuses to install a package
whose verified id/version is not the one the manifest advertised, so a server
cannot swap what it told the player for a different signed package.

One server-side gap this closed: a manifest has one URL, so advertising more than
one package from one `--mods-url` would have pointed a launcher at an archive that
could only ever be one of them. The server now refuses to boot in that case
(`--mods-url publishes one archive, but N packages verified`) instead of
advertising a set the URL cannot fulfil.

## 2c. 13B, launcher flows — prompt, launch, rollback and removal

The launcher now owns the whole player-visible decision for one `host:port`:

```
plusmc-launch --host <host> --prompt --launch <client> [--launch-arg ...]
plusmc-launch --host <host> --rollback
plusmc-launch --host <host> --remove
plusmc-launch --clear-cache
```

| Flow | Behaviour |
|---|---|
| prompt | prints the pack id/version/size/hash/host/engine/signature and offers **install and play**, **play without mods** (only when optional), or **cancel** |
| required pack | the prompt offers only install or cancel; a required pack cannot be silently declined |
| install and play | downloads and verifies as in §2b, then starts the client with `--host`, `--port`, `--profile <revision>` and `PLUSMC_PROFILE`/`PLUSMC_SERVER`/`PLUSMC_PACK_SHA256` in the environment |
| play without mods | makes no download and starts the client with the profile's `vanilla/` directory and no pack hash |
| launch success | only after the client exits 0 is the new revision written to `<profile>/active`; older revisions are kept |
| launch failure | a new revision stays installed but inactive, and the previous `active` revision remains selected; a first revision reports that no pack is active |
| rollback | activates the immediately older verified revision; with only one revision it is a clear error |
| remove | deletes the active revision and falls back to the newest remaining revision; removing the last one clears the active marker and the profile |
| clear cache | removes the whole content-addressed store; an empty or root cache path is refused |

Activation is a single `active` file written through a temporary file and a
rename, so a crash cannot leave a half-written marker. Revision order is the
directory modification time (ties broken by hash), and removal never touches a
revision outside the selected `host:port` profile. The launcher passes the
client a path, never a server-supplied filename, and the client accepts
`--profile` even in the 14A headless slice (it has no pack loader yet, so the
launcher owns activation).

## 3. Evidence

```
$ python3 tests/mods_advert_test.py build-buffy/plusmc-mod build-buffy/greeter.so \
      build-buffy/src/plusmc
  OK accepted: manifest has the verified hash/size/host, session proceeds
  OK optional pack: a declining and a silent client both join in vanilla fallback
  OK an accept naming a different archive is not treated as consent
  OK required pack: silent and declining answers are refused with a reason
  OK without --mods-url the server sends no probe and the client just joins
  OK an ftp, credential-bearing or spaced download URL refuses to boot
mods advert: all checks passed
```

The test builds a real signed package with `plusmc-mod`, boots the real server
with `--mods` + `--mod-key` + `--mods-url`, and speaks the login exchange with a
scripted launcher: it parses the manifest, checks that it carries the archive
hash/size/host the server verified and **no filesystem path**, and drives every
row of the table above.

```
$ python3 tests/launcher_test.py build-buffy/plusmc-mod build-buffy/greeter.so \
      build-buffy/src/plusmc build-buffy/plusmc-launch
  OK probe lists the pack and installs nothing without --accept
  OK --accept downloads, verifies and installs into the per-server profile
  OK a second run is a cache hit and downloads nothing
  OK a server serving different bytes is refused and leaves nothing behind
  OK a required pack the probe declines is a readable disconnect
  OK a server with no pack is reported, not installed
launcher: all checks passed
```

Fresh from-scratch Release build and the whole suite on it:

```
$ cmake -S . -B build-verify -G Ninja -DCMAKE_BUILD_TYPE=Release   # 318 targets, 0 warnings
$ ctest --test-dir build-verify -j 3 --timeout 900
 20/202 Test #114: content-channel ..................   Passed   41.32 sec
 52/202 Test  #96: t0-config ........................   Passed   24.32 sec
 78/202 Test #105: mods-advert ......................   Passed    9.73 sec
 80/202 Test #107: launcher-flows ...................   Passed    8.44 sec
 84/202 Test #106: launcher .........................   Passed    3.36 sec
100% tests passed, 0 tests failed out of 202
Total Test time (real) = 1581.36 sec
```

199 of the 202 ran; the three skipped are the project's own asset- or
client-gated tests (`scene-texture-parity`, `mob-grid-ab`, `real-client-smoke`).
That run is on `ctest -j3`, which is how a harness bug surfaced: `t0-config`
gave the server five seconds to exit after SIGTERM, and under parallel load the
shutdown save outlasted it — the test reported "did not exit" for a server that
was saving correctly (it passed alone at 25.8 s). The window is now 60 s
(`PLUSMC_TEST_SHUTDOWN_TIMEOUT` overrides it) and the exit code is still
asserted, so the slow-but-correct save passes and a hung server still fails.

Both exchanges under the sanitizers, because they parse client- and
server-supplied JSON and frame login packets:

```
$ ASAN_OPTIONS=abort_on_error=1:detect_leaks=0 \
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  python3 tests/mods_advert_test.py build-asan/plusmc-mod build-asan/greeter.so \
      build-asan/src/plusmc
... mods advert: all checks passed
ASAN_ADV=0
$ ASAN_OPTIONS=abort_on_error=1:detect_leaks=0 \
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  python3 tests/launcher_test.py build-asan/plusmc-mod build-asan/greeter.so \
      build-asan/src/plusmc build-asan/plusmc-launch
... launcher: all checks passed
ASAN_LAUNCH=0
```

The launcher flows have their own end-to-end test, with two signed revisions
sharing one `host:port` profile:

```
$ python3 tests/launcher_flows_test.py build-buffy/plusmc-mod build-buffy/greeter.so \
      build-buffy/src/plusmc build-buffy/plusmc-launch build-buffy/plusmc-client
  OK prompt installs, launches the selected revision and activates it
  OK prompt play-without-mods launches vanilla and downloads nothing
  OK prompt cancel leaves no pack and makes no request
  OK the launcher starts plusmc-client with the verified profile
  OK rollback with one revision is a clear error
  OK remove deletes the active revision
  OK a failed launch leaves the previous revision active
  OK a non-launch install activates the new revision
  OK rollback and removal fall back to the previous revision
  OK clear-cache removes the store and remove handles an empty cache
  OK a required pack cannot be declined in the prompt
  OK a server without a pack launches the vanilla profile
launcher flows: all checks passed
```

The successful-launch arm uses the real `plusmc-client`; the failure arm uses a
script that exits 1. The client was also made to answer an unknown login-plugin
request with `success=false` (stock-client behaviour), which is what lets it
join an optional-pack server in vanilla fallback; `ctest -R native-client`
remains green.

## 4. What this slice found while writing itself

- Splitting the check into the dry-run validator only was not enough: the boot
  path does not call `validate_config`, so `--mods-url ftp://…` booted and
  listened. The check now also runs where the advertisement is built, and the
  test asserts the listener never opens.
- `--mods-required` with no `--mods-url` is a config error, not a silent
  "nothing required": a required pack that cannot be downloaded would lock every
  player out with a message about a pack nobody can install.

## 5. What is not delivered, and why

| §9.7 item | Blocker |
|---|---|
| 13B launcher | The command-line alpha (profiles, prompt, HTTPS download, cache, client launch, rollback, remove) is in this tree. A graphical installer/tray UI and signed installers are 14E packaging, not a server-side blocker. |
| 13C companion client preview (WASM component host, per-server registry view, safe mode) | Native client plus the Phase 8 WASM host on the client side; see `docs/NATIVE-CLIENT.md`. |
| 13D catalog trust, countersignatures, revocation, signed installers | Needs 13C and a review process (an owner/process decision, not code). |

Nothing in 13A or 13B changes what a stock client sees: it answers the probe
unsuccessfully and, unless the operator marked the pack required, joins exactly
as before.
