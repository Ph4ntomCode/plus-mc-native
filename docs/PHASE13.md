# Phase 13 — Companion launcher and mod delivery

**Status:** 13A's package format, signature/host checks, server cache path, dependency
graph resolver and server load-path integration are implemented and repository-tested;
the resolver validates missing dependencies, version ranges, duplicate IDs, cycles,
transitive refusals and deterministic dependency-first order before extraction. 13B's
join-time advertisement and launcher flows are implemented and covered by repository
integration tests. Release acceptance for both rows remains **PARTIAL**. A generated
signed-package fixture now proves live gameplay and private-data persistence across a real
restart. The launcher test exercises cache-marker and extracted-inventory repair for a
stale marker, a modified or missing asset, and an unexpected file; broader filesystem
failure cases remain open. The companion preview and local catalog policy are implemented.
The server now advertises a separate client export. Independent publishers,
checked Windows execution and physical display validation remain open.

`docs/PLAN.md` §11 lists Phase 13 as *"signed `.pmcmod` packages with per-host
native server modules and optional WASM client packs; a server gate for
OS/architecture, ABI, engine, signature and dependencies; a launcher that
prompts, verifies, caches, rolls back and activates a pack only for one server;
a sandboxed companion client. Native server code is never downloaded to
clients; Paper/Bukkit jars stay server-side (§9.7)"*.

## 1. 13A — implementation status

`docs/MOD_DISTRIBUTION.md` §0 documents it: the bounded ZIP reader/writer, a
deterministic `pack`, a preflight `verify` (Ed25519 signature, per-module size
and SHA-256, ABI/engine ranges, exact host target, ELF/Mach-O/PE header), an
atomic `extract`, a content-addressed cache, and the server's `--mods` path
that verifies each package and hands the extracted directory to the native
plugin host. The gate parses dependency declarations and the shared resolver
checks the complete verified set before extraction. `prepare_mods` applies the
resolver's returned dependency-first order, skips refused packages, and blocks
dependents when extraction fails; `ctest -R mod-package` covers package and
graph verification. These checks establish implementation behavior for generated
fixtures. `mod-package-persistence` additionally signs a generated package, runs its
plugin in a live server, exercises its command, restarts against the verified cache,
and proves plugin-private data survives cache refresh. The server verifies each source
archive and reconstructs its content-addressed extraction at startup, preserving the
mutable plugin data directory. Replacement stages a new directory and attempts to restore
the prior one if installation fails. `mod-package-install` injects file and directory
rename failures, verifies restoration of prior bytes/private data, and preserves a named
backup if rollback itself fails. Verification and extraction use one immutable, bounded
archive snapshot. The integration test also blocks dependents after extraction failure
while an independent native package still enables.
The signed-package row remains PARTIAL: independent publisher compatibility and
cross-platform runtime execution are also unverified. Evidence is
in `docs/evidence/signed-mod-persistence.json`; reproduce with
`ctest --test-dir build-verify -R '^(mod-package|mod-package-install|mod-package-persistence)$' --output-on-failure --no-tests=error`.

## 2. 13B, server half — what this slice adds

The server advertises verified packages over `plusmc:mods/v1` during login
when the operator supplies a download URL. The session manifest is unsigned.
It describes signed client exports. Players supply trusted public keys separately.

Keep the full `.pmcmod` in the server's private mods directory. Create the
public file in a separate directory with the author's public key. Use `--host`
with the server target when exporting on another platform.

~~~sh
plusmc-mod client-pack mods/claims-1.4.0.pmcmod --key author.pub.pem --out public/claims-1.4.0.pmcpack
plusmc-mod verify public/claims-1.4.0.pmcpack --client --key author.pub.pem
~~~

The deterministic ZIP preserves the exact signed `mod.json` and `mod.sig`,
including inventory metadata for the server files. Only the declared client
WASM component and assets accompany them. A server-only mod like Frost
produces just those two metadata files. The server derives the same bytes from
its verified snapshot and advertises their digest and size. Client verification
checks the signed inventory and canonical encoding without requiring a matching
native target on the player's machine.

**Migration.** Update both ends, withdraw any public server archives, point
`--mods-url` at the exported files and recheck each profile. A launcher rejects
offers without `delivery: client-v1` before fetching content. Old unified
archives fail client verification, including on rollback. Remove old revisions
or clear the cache if you want their files deleted. Unsigned development
packages cannot be exported or advertised.

```
--mods <dir>             the packages (13A)
--mod-key <pem>          the author key(s) trusted for them (13A)
--mods-url <url>         client export URL. For multiple packages include one {sha256}
--mods-required          a client without the pack is disconnected
```

Login Plugin Request payload (the manifest, one JSON object):

```json
{"version":1,"delivery":"client-v1","channel":"plusmc:mods/v1",
 "url":"https://example.test/addons/claims-1.4.0.pmcpack",
 "required":false,
 "packs":[{"id":"com.example.claims","version":"1.4.0",
           "sha256":"<archive sha256>","size":18422,
           "host":"macos-aarch64","engine":"0.9.0","api":">=1 <2",
           "signature":"signed"}]}
```

For a single package, `<url>` may name that archive directly. For multiple
verified packages, it must contain exactly one `{sha256}` token; the launcher
replaces it with each advertised archive digest. For example,
`https://example.test/addons/{sha256}.pmcpack` resolves to a separate,
content-addressed URL for every package. The server validates this requirement
before listening.

After verifying the profile, the companion answers the same login message ID.

```json
{"accept":true,"sha256":["<archive sha256>"]}
```

Rules, each one a test:

| Case | Behaviour |
|---|---|
| accepted, hashes match | the session proceeds; the log says `mods: launcher accepted N pack(s)` |
| `accept:false`, optional pack | the client joins in vanilla fallback |
| answer `success=false` (a stock client) | same as a decline: vanilla fallback for an optional pack |
| answer `success=false`, required pack | `Login Disconnect` — *"This server requires its content pack (PACK_ID). Join with the +MC launcher."* |
| `accept:true` naming another hash | treated as a refusal, not as consent to the pack the server runs |
| answer larger than 4 KiB, or not JSON, or no boolean `accept` | a refusal with the reason logged; never a crash |
| required pack without a URL or a complete nonempty verified set | startup fails before listening |
| optional, no `--mods-url` | no probe is sent at all — nothing to advertise means no handshake cost |
| URL not absolute http(s), with userinfo, or with a space | the server refuses to boot |
| more than 16 KiB of manifest (hundreds of packs) | the server refuses to boot |

Three decisions are worth stating because they bound what the manifest can do:

- **The offer is unsigned.** The launcher checks the advertised client export
  digest and size, then independently verifies the author's signature, declared
  client files and package identity. The host, engine and ABI fields describe
  the server's checks. The operator controls the URL, so publish only exports.
- **The server never serves the bytes.** `--mods-url` is an operator-supplied
  absolute URL (any static host, object store or CDN). That keeps the game
  server's listener out of the file-hosting business and keeps a client-chosen
  path out of the server entirely — the server has no `assets/`-style endpoint
  to attack.
- **Nothing about the exchange is per-client state.** The manifest is built
  once at boot from the verified packages and is byte-identical for every
  session; the answer is parsed and discarded. A session cannot change what the
  next one is offered.

## 2b. 13B, launcher core — implementation status

The graphical launcher uses `plusmc-launch` for all network and profile operations.
The CLI can also run independently. With the executables on PATH, inspect first
and set `REVISION` to the reviewed `revision` value from the JSON response.

~~~sh
plusmc-launch --host example.org --inspect --json
REVISION='paste-the-reviewed-revision-here'
plusmc-launch --host example.org --accept --expect-revision "$REVISION" --key author.pub.pem
~~~

| Step | Behaviour |
|---|---|
| default probe | Declines the offer. An optional pack is listed without installation. A required pack returns a disconnect reason and exit 1. |
| `--inspect --json` | Returns even required offers without accepting, installing or downloading. A single revision is the archive SHA-256. A set revision covers its ordered members. |
| review | `--expect-revision` with `--accept` refuses a changed or withdrawn revision before downloading. Only the actual companion acknowledges the verified profile on its own connection. |
| manifest | Checks the channel, version, required flag, URL template, identities, digests and integral sizes up to 64 MiB per archive. Rejects duplicate IDs or hashes. |
| download | libcurl accepts HTTP and HTTPS, verifies TLS for HTTPS, limits redirects to three and bounds each transfer to its advertised size. Connect and transfer timeouts are 10 and 120 seconds. |
| verify | Checks client size, SHA-256, signature, inventory, ABI and engine ranges, exact export bytes and the advertised ID and version. Native host and binary checks run on the server. |
| install | a single package is extracted into `<cache>/<host>_<port>/<sha256>`; a multi-package offer installs every archive and creates one deterministic set revision containing `packages/<archive-sha256>/` trees plus `manifest.json`. The active marker names the complete set revision, so rollback/remove act on the set as a unit |
| refusal | A mismatched archive or untrusted signature prevents activation of the entire offer. Scratch files are cleaned up on ordinary failures. |

The desktop and CLI share `<cache>/<escaped-host>_<port>/<revision>`.
Non-alphanumeric host bytes except `.`, `-` and `_` are percent-encoded, including
IPv6 colons and literal percent signs. Old ambiguous directory names are left
alone. Reinstall those profiles after checking the server again. Archive IDs
never determine paths. Cache hits recheck the retained archive and extracted files.

Multiple packages are published through one URL template, not by pretending a
single archive contains the whole set. The server requires exactly one
`{sha256}` placeholder when more than one package verified; the launcher fetches
and checks each archive independently, then activates the complete package set
as one profile revision. A malformed or missing template is a startup error.

## 2c. 13B, launcher flows — prompt, launch, rollback and removal

The launcher now owns the whole player-visible decision for one `host:port`:

```
plusmc-launch --host example.org --prompt --key author.pub.pem --launch plusmc-client --launch-arg --window --launch-arg --world
plusmc-launch --host example.org --vanilla --launch plusmc-client --launch-arg --window --launch-arg --world
plusmc-launch --host example.org --rollback --key author.pub.pem
plusmc-launch --host example.org --remove --key author.pub.pem
plusmc-launch --clear-cache
```

| Flow | Behaviour |
|---|---|
| prompt | prints the pack id/version/size/hash/host/engine/signature and offers **install and play**, **play without mods** (only when optional), or **cancel** |
| required pack | the prompt offers only install or cancel; a required pack cannot be silently declined |
| install and play | downloads and verifies as in §2b, then starts the client with `--host`, `--port`, `--profile <revision>` and `PLUSMC_PROFILE`/`PLUSMC_SERVER`/`PLUSMC_PACK_SHA256` in the environment |
| play without mods | makes no download and starts the client with the profile's `vanilla/` directory and no pack hash |
| install only | `--accept` without `--launch` activates the revision after verification. |
| launch success | only after the client exits 0 is the new revision written to `<profile>/active`; older revisions are kept |
| launch failure | a new revision stays installed but inactive, and the previous `active` revision remains selected; a first revision reports that no pack is active |
| rollback | Rechecks the previous eligible older revision with the supplied trust policy before selecting it. |
| remove | Stages removal and selects the newest eligible remaining revision if it verifies. Otherwise it clears the selection. A vanilla directory may remain. |
| clear cache | Deletes the entire selected cache. Use a dedicated directory. Empty paths, root paths and symlink cache roots are refused. |

The core writes `active` through a temporary file and rename. A missing or invalid
marker leaves the profile unselected. Rollback and removal skip pending first
launches, including failed ones. Revisions sort by directory modification time,
then hash. The companion verifies the advertised set before running bounded
presentation WASM (§5). A server can require a newer revision after local rollback.

## 2d. Desktop launcher

[PlusMC Launcher](LAUNCHER_UI.md) opens the native title screen on Play.
The launcher hides while the client runs. The client handles the server list,
address entry and join dialogs in its own window. Escape returns to the title.
Direct Connection leaves the saved list unchanged. An explicit join starts a
separate world client process after the required pack checks pass.
The profile menu supports offline names and session-only Microsoft sign-in.
Live account verification still needs a registered PlusMC application ID.
The desktop Multiplayer shortcut opens the same in-game list. Lobby connects to
Poly+ separately after sign-in and consent. Its protocol has loopback coverage
and still needs a live account test. **Browse** manages signed revisions for
saved servers directly in the desktop launcher. The game reads its
resources in place. See [current verification](evidence/launcher-13b/desktop/README.md)
for the packaged app and the scope of the earlier evidence below.

## 3. Evidence

The [December 13, 2026 run](evidence/launcher-13b/README.md) covers the desktop
controls, required content, live world join, signed HUD, missing assets, profile
isolation and failure recovery. The examples below are from earlier runs.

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
  OK --accept downloads and activates every package from a {sha256} URL template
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

## 5. Local catalog and companion preview

The operator can require a signed static catalog in addition to package author
signatures. Generate a separate Ed25519 root and distribute its public key
out of band. Run the first verification with the trusted author key and use
the reported author fingerprint and the SHA-256 of the exact archive.

~~~sh
plusmc-mod keygen --private root.pem --public root.pub.pem
plusmc-mod verify greeter.pmcmod --key author.pub.pem
plusmc-mod client-pack greeter.pmcmod --key author.pub.pem --out greeter.pmcpack
shasum -a 256 greeter.pmcmod greeter.pmcpack
~~~

Replace the placeholders and select a future expiry in Unix seconds. Use
lowercase 64-digit hex digests and a unique archive digest per entry. A shared
catalog needs entries for both artifacts. To revoke a release across the server
and launcher, revoke both digests or revoke the author.

~~~json
{
  "schema": 1,
  "expires": 1798761600,
  "packages": [
    {"id":"com.example.greeter","version":"1.0.0","sha256":"SERVER_HEX","author":"AUTHOR_HEX"},
    {"id":"com.example.greeter","version":"1.0.0","sha256":"CLIENT_HEX","author":"AUTHOR_HEX"}
  ],
  "revoked_authors": [],
  "revoked_archives": []
}
~~~

Sign the exact catalog bytes. Keep the 64-byte detached signature beside
its catalog, using the additional .sig suffix. These commands assume the
built executables are on PATH and the archive is published at the given URL.

~~~sh
plusmc-mod sign --key root.pem --in catalog.json --out catalog.json.sig
plusmc-mod verify greeter.pmcmod --key author.pub.pem --catalog catalog.json --catalog-key root.pub.pem
plusmc --mods mods --mod-key author.pub.pem --mod-catalog catalog.json --mod-catalog-key root.pub.pem --mods-url https://example.org/greeter.pmcpack --mods-required
plusmc-launch --host example.org --accept --key author.pub.pem --catalog catalog.json --catalog-key root.pub.pem --launch plusmc-client
~~~

To revoke one archive or a publisher, add its digest to revoked_archives or
revoked_authors, sign again and replace the local policy and signature on each
machine. Revocation takes precedence over listing. Expired, malformed, unlisted
and wrongly signed policies fail verification. Both policy flags must be supplied
together. Omitting both leaves author-only verification. The launcher rechecks
trust on cache hits, rollback and activation. Use the same policy flags for
rollback. A required set with a refused package or no usable packages stops the
server before listening. Optional sets can retain independent valid packages.
The operator distributes updates. There is no live eviction, automatic refresh
or protection against replay of an older, still-valid catalog.

### Persistent anti-rollback and trust policy (Phase 1)

`plusmc-launch` is the single enforcement point for the CLI, the C++ desktop
launcher and the Rust desktop launcher. Both desktop interfaces store catalog
and catalog root-key paths per server and pass them to every probe, install,
Play and rollback call. `plusmc-launch` validates the configured catalog before
any network action and fails closed when a mandatory catalog is partial,
missing, expired, wrongly signed or unreadable. Revocations and the package
allowlist are checked for every verified archive, including cache hits,
rollback and Play. The verified package signer is returned in JSON as `signer`
and `signers` (one entry per verified package, with distinct-signer helpers
used for display), persisted by the launchers and displayed as verified
identities. A server manifest `signature` label is never displayed as a
verified identity.

**Multi-key trust and complete signer visibility.** A server profile supports
multiple explicitly trusted author public keys: `author_key` is repeatable in
legacy-compatible TOML (and single-key profiles remain valid); the CLI and
server accept repeatable `--key`/`--mod-key`; the Rust store accepts a
validated `keys` array and still reads legacy `key`. The Rust desktop trims
the path from its key input; its store rejects empty and duplicate entries in
persisted `keys` and caps the list at 64 paths. The C++ TOML loader tolerates
legacy files written
by older launchers by ignoring a blank `author_key = ""` and collapsing
repeated identical `author_key` lines, while `add_author_key` rejects
empty/duplicate additions. The CLI and server reject missing or empty
`--key`/`--mod-key` files; repeated key paths are accepted without adding
trust beyond the keys they name. A malformed key file fails closed with
`invalid trusted public key` rather than being ignored. Every package in a set
is verified against its actual signing key: trusting one package's signer never
trusts a different package's signer, and one trusted key does not cover another
signer. Pressing Add key adds to the profile; Clear or Remove updates the
persisted list, and revocation/rotation works by changing the trusted key list,
re-signing with the new author key and approving the resulting identity change.

Both desktop launchers display **every distinct verified signer**, never only
the first plus `+N more`: the C++ Content card lists every signer by a wrapped
20-hex-character prefix and clicking the signer section opens the full
fingerprint overlay; the Rust desktop details and approval prompt list every
full 64-hex fingerprint. The CLI emits every signer in text output and in JSON;
approval failure reports include the verified package signer list so both
launchers show all candidate identities in their approval prompts. Stored
signer strings are validated as lowercase 64-hex SHA-256 digests; unverified
manifest text is never accepted as a signer identity. Multi-key and signer
display behavior is covered by `launcher-multikey`, `launcher-alias-lock`,
`launcher-servers`, `launcher-actions`, `launcher-ui`, and the Rust real-engine
test.

After a successful activation, `plusmc-launch` writes
`<profile>/.plusmc-policy.json` with schema 1: a highest accepted floor per
package id (version, signer SHA-256, archive SHA-256) and the last accepted
member id set. Normal install, prompt install and Play enforce these rules:

- Versions use strict SemVer 2.0.0 parsing and precedence. Shorthand versions
  such as `1` or `1.2`, leading zeroes and malformed identifiers are rejected.
  Build metadata is ignored for ordering; prerelease identifiers follow SemVer
  rules. An invalid offered or persisted version fails closed.
- A lower version than the stored floor returns `downgrade_blocked`, even with
  explicit trust approval. Every member of a multi-pack set is checked.
- An equal version with a new archive or signer, a higher version with a new
  signer, or a changed package id set returns `identity_change_required` and
  needs explicit approval (`--approve-trust-change` or the launcher Approve
  button). Approval never permits a downgrade.
- One authoritative lock identity is derived from the canonical cache path.
  Lock metadata lives beside the cache, never inside it, so a failed download
  leaves the cache empty and `--clear-cache` does not delete lock files in use:
  `<resolved cache parent>/.plusmc-locks/cache-<sha256(canonical cache)>/profiles/<profile-directory-name>/session.lock`,
  with the profile lock held exclusively across policy load, package
  verification/download, activation, rollback/remove and the launched client
  session. Relative paths, `.`/`..` spellings, trailing separators, symlinks to
the cache, parent symlinks, nested symlinks and case-insensitive aliases
  converge on the same canonical directory before any policy, active marker or
  floor is read or changed. Cache creation races are resolved by
  `create_directories` followed by `canonical`; a redirected/non-directory lock
  path or symlinked profile directory fails closed. Cache-wide operations use
  a second lock at
  `<resolved cache parent>/.plusmc-locks/cache-<sha256(canonical cache)>/session.lock`:
  normal profile operations and vanilla launches hold it shared, while
  `--clear-cache` holds it exclusive (even when the cache does not yet exist),
  so alias paths cannot delete a profile in use or split the lock namespace.
  Install, prompt install, Play, `--launch`, vanilla launch, rollback, remove,
  `--expect-revision` and `--clear-cache` all take the appropriate lock; plain
  `--inspect` and prompt play-without-mods without a launch client do not touch
  profile or policy state and therefore take no profile lock. Different
  profiles remain independently operable under the shared cache lock. A busy
  profile fails closed with `profile_busy` (`another launcher operation is using
  this profile`) without changing policy or active state. Across aliases one
  lock excludes the other; advisory locking still assumes the local user does
  not delete or rewrite lock/profile files.
- Failed downloads, verification, policy refusals, launches and activation
  writes do not advance the floor. Policy, active marker, activation journal
  and rollback backup writes flush file contents and use platform-appropriate
  durability before atomic publication: POSIX `fsync`, macOS `F_FULLFSYNC`
  with a fallback only for `EINVAL`/`ENOTSUP`/`ENOSYS`, and Windows
  `FlushFileBuffers` before `MoveFileExW` with `MOVEFILE_WRITE_THROUGH`.
  Directory sync errors are propagated on POSIX via directory `fsync`; on
  Windows directory sync is a documented platform limitation: it calls
  `FlushFileBuffers` and treats `ERROR_ACCESS_DENIED`, `ERROR_INVALID_FUNCTION`,
  `ERROR_NOT_SUPPORTED` and `ERROR_INVALID_HANDLE` as success rather than
  failing closed. Unlink/cleanup sync errors are also
  propagated, and cleanup only removes regular temporary files with the
  policy/activation/active prefixes. Activation writes a journal and a backup
  of the previous policy before updating the policy and active marker; a normal
  failure restores the previous policy, and an interrupted process recovers the
  old policy on the next operation unless the new active marker was already
  committed, in which case the new policy is kept only when it validates.
  Recovery removes the backup only when the live or recovered policy is valid,
  never deletes the only valid policy copy, leaves corrupt/incomplete/non-regular
  journals failing closed, and retries cleanup idempotently. Removing revisions
  retains the floor.
- `--rollback` remains a separate explicit local action. It verifies the
  target revision and catalog without lowering the floor. Relaunching or
  Playing the exact active revision after a rollback is allowed and preserves
  the higher floor.

Key rotation and package-id binding use the pinned local trust anchors and
explicit approval, never server-supplied metadata. A catalog entry binds
`id`, `version`, archive SHA-256 and author signer; revocation is checked first.
The profile policy binds each package id to its accepted signer and archive, so
a signer or id change requires a local approval decision and records the new
binding. Rotating an author key requires a new catalog entry signed by the
pinned root plus explicit per-profile approval; revoking the old author and
archives makes the change take effect for every verification. Catalog **root
rotation is manual and out of band**: generate a new root key pair, sign a new
catalog with the new root, distribute the new root public key and catalog
through a trusted channel, and replace the configured root key/catalog in each
profile's launcher settings or CLI flags. There is no automatic rotation
protocol: a catalog signed only by the old root never causes the launcher to
trust a new root, old and new roots are not trusted simultaneously, and a
catalog cannot rotate its own root. Operators must overlap rollout manually and
verify the new fingerprint out of band; a malicious replacement of the local
root setting is equivalent to local trust-anchor compromise. The manual steps
are:

~~~sh
plusmc-mod keygen --private new-root.pem --public new-root.pub.pem
plusmc-mod sign --key new-root.pem --in catalog.json --out catalog.json.sig
# Distribute new-root.pub.pem and catalog.json/.sig out of band, verify the
# fingerprint independently, then replace --catalog/--catalog-key or the
# launcher's per-server catalog/root-key settings on each machine.
~~~

During rollout, machines using the old root reject catalogs signed only by the
new root (and vice versa) until their trusted root is replaced; there is no
silent cross-signing or automatic root update.

The policy lives in the profile: `--clear-cache` or local deletion of the
profile resets its floors. This is the documented **local-user trust boundary**:
the policy protects against server-driven rollback for an intact local profile
while launchers serialize access, not against a local user with filesystem
write access who can delete or modify profile data, trust keys, policy or lock
files. Both desktop UIs state this distinction and `docs/PHASE13.md` documents
it; the profile lock is advisory and serializes launchers that use this code.
Revoked authors, revoked archives and allowlist entries are checked against the
signed catalog at probe time using the catalog's id/version/archive-to-author
binding, and again against the verified package signature at install, Play and
rollback. Launcher cards/details and CLI text/JSON show every distinct verified
signer for a multi-pack set (no summary-only `+N more` display); full
fingerprints are inspectable in the UI.

**Durability guarantee and limits.** Three levels are distinct: (1) *process
crash recovery* — a killed or failed launcher is recovered by journal, backup
and idempotent cleanup on the next operation, exercised by the process-crash
and failure-injection test harness; (2) *OS crash recovery* — depends on the
platform flush/sync primitives above and is not physically simulated here;
(3) *physical power-loss durability* — depends on storage and filesystem
honouring flush/barrier semantics (including macOS `F_FULLFSYNC` and Windows
`FlushFileBuffers`/write-through) and has not been physically tested.
Platform implementations differ: macOS uses POSIX `fsync` plus `F_FULLFSYNC`
(falling back only for `EINVAL`/`ENOTSUP`/`ENOSYS`) for files and directory
`fsync`; Linux uses POSIX `fsync` for files and directories; Windows uses
`FlushFileBuffers` and `MoveFileExW` with `MOVEFILE_WRITE_THROUGH`, but its
directory sync is a no-op that masks the four error codes listed above, and
that limitation is preserved, not resolved. Only macOS was available for local
durability tests; Linux and Windows runtime verification of these primitives
and the full durability matrix is absent, and Linux/Windows CI for the Rust
desktop is also absent from the local host. Persistence-failure tests simulate
blocked journal/backup/active paths, read-only profiles, invalid/non-regular
files and corrupt/incomplete journals rather than real `ENOSPC` or power loss.

**Legacy range parser vs strict SemVer.** Package identity, policy floors,
anti-rollback decisions and catalog/package version binding use strict SemVer
2.0.0 parsing and precedence. Dependency and ABI/engine *range* checks still
use the existing legacy parser, which accepts `v` prefixes, leading zeroes and
additional numeric components, while prerelease ranges fail closed. That parser
is intentionally unchanged in Phase 1; do not treat its looser version tokens
as policy floor identity.


The signed manifest's client.module contains path, size and sha256 for a
.wasm component under client/. The companion checks the launched endpoint,
profile revision, retained archives and full advertised set before acknowledging.
It starts at most eight components in dependency order. Each has limits of 64
memory pages, 100,000 steps, 100 ms and 4,096 host bytes. Only log, log_level
and reply are available. The session presents up to four 64-byte messages and
clears them on disconnect. Pass --launch-arg --safe-mode to decline components.
A required server then refuses the join. The headless test checks the messages.
The [offscreen SDL check](evidence/companion-hud/README.md) verifies 420 HUD pixels. Asset handles, per-server content
registries, catalog governance and signed desktop installers remain open.

Reproduce the local policy, endpoint, cache, forbidden import, safe mode and
required-set checks with the integration tests.

~~~sh
ctest --test-dir build-verify -R '^(mod-policy|launcher|launcher-flows|launcher-security|launcher-multikey|launcher-alias-lock|launcher-durability|launcher-servers|launcher-actions|launcher-ui|mods-advert)$' --output-on-failure --no-tests=error
~~~
