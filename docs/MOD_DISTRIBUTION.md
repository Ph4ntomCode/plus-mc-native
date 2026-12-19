# Mod delivery, launcher and companion client (future design)

**Resource rule.** Ship original mod resources under your own namespace. Packing
and verification reject Java jars, class files and reserved paths under
`assets/minecraft`, `data/minecraft`, `assets/objects` and `assets/indexes`,
including nested paths. A signature identifies a signer. Path checks cannot
establish the provenance of arbitrary renamed files. Review the actual content
before publishing. See [NOTICE](../NOTICE.md#mojang-data).

> **Status: design + 13A implementation + 13B implementation.** The repository contains
> the +MC **server**. The 13A implementation is present: `plusmc-mod` packs, verifies
> and extracts signed `.pmcmod` archives, and the server's `--mods` path verifies a
> package, extracts it into a content-addressed cache and hands it to the native plugin
> host. Its release acceptance remains **PARTIAL**: generated signed-package fixtures now
> prove live gameplay and plugin-private data persistence across verified cache refresh
> and server restart. File/archive and extraction-cache replacement share deterministic
> rename-failure tests that verify restoration and recoverable backups. Independent publisher
> artifacts and cross-platform execution remain open. 13B's server half is also in
> place: with `--mods-url` the server answers the login-plugin channel
> `plusmc:mods/v1` with an unsigned offer of signed archives (id, version, archive SHA-256
> and size, verified host/engine/API), optionally requires a launcher, and disconnects a
> client that declines a required pack with a reason it can read
> ([`PHASE13.md`](PHASE13.md)). `plusmc-launch` implements the launcher alpha: probe,
> list, prompt, HTTP(S) download, hash and signature verification, atomic install into a
> per-`host:port` profile, cache hit, client launch with profile activation, rollback,
> remove and clear-cache, with refusal paths covered by repository integration tests.
> Its release acceptance remains **PARTIAL** because the evidence uses generated
> packages. The companion preview checks the server profile, verifies the full set
> and runs presentation-only WASM. An optional local catalog adds a separately
> pinned Ed25519 signature, expiry and revocation. See [setup and tests](PHASE13.md#5-local-catalog-and-companion-preview).
> Operators use `plusmc-mod client-pack` to publish a deterministic `.pmcpack`
> with the original signed metadata, declared client component and assets.
> Physical display validation and independent publisher acceptance remain open.
> Sections below describe the intended model beyond the preview.

The goal is the one the owner described: a server can ship mods, a player with the +MC
launcher is prompted when joining **that server**, the mod is checked and downloaded, and
the client stays simple. A stock Minecraft client, a single-player world and every other
server must remain unaffected.

## 0. What is implemented now (13A)

`build/plusmc-mod` is the server-owned tool. `pack` writes a deterministic stored ZIP:
entries sorted, fixed timestamps, the declared module/asset `sha256` and `size` filled
from the actual files, a schema-2 canonical `mod.json` with a SHA-256/size inventory
for every payload entry, and an optional Ed25519 `mod.sig` over that complete manifest.
`verify` is still a preflight: it reads the ZIP central directory with bounds, checks the
signature, every declared module and client asset by size and SHA-256, the ABI and engine
ranges, selects the exact host target, and inspects the ELF/Mach-O/PE header without
executing anything. `extract` verifies first, serializes writers with a per-destination
advisory OS lock, recovers an interrupted replacement, writes a unique temporary sibling,
verifies the extracted bytes and v2 marker, and only then publishes the complete directory
transactionally. Cache reuse requires an exact marker and byte-identical non-data tree;
`--replace --preserve-data` retains a regular `data/` directory and refuses to replace a
non-directory data path. `--test-fault extract|marker|publish` exercises rollback.

The server has the matching `--mods <dir>` path. It verifies each immediate `.pmcmod`
child, verifies every inventoried payload, extracts one into
`<config-dir>/mod-cache/<archive-sha256>` (or `--mods-cache`) with a
`.plusmc-verified` marker, and loads that directory through the existing native
plugin host, so the plugin API, ABI check, dependencies and lifecycle are unchanged. A
package that fails verification is logged and skipped; the server still starts with the
packages it could verify. A package's dependency declarations are parsed and validated by the
gate; the shared resolver then checks the complete set for missing packages, version ranges,
duplicate IDs, cycles and transitive refusals before load ordering. The server invokes that
resolver before extraction and loading; a package that fails graph resolution is skipped while
independent packages continue.

```sh
./build/plusmc-mod host          # macos-x86_64, linux-aarch64, ...
./build/plusmc-mod keygen --private author.pem --public author.pub.pem
./build/plusmc-mod pack --dir staging --out addon.pmcmod --key author.pem
./build/plusmc-mod verify addon.pmcmod --key author.pub.pem
./build/plusmc-mod client-pack addon.pmcmod --key author.pub.pem --out addon.pmcpack
./build/plusmc-mod verify addon.pmcpack --client --key author.pub.pem
./build/plusmc-mod extract addon.pmcmod --out /tmp/addon --key author.pub.pem
./build/plusmc-mod watch my-mod --out /tmp/build --interval-ms 500
./build/plusmc --offline-mode --mods mods --mod-key author.pub.pem
ctest --test-dir build -R '^mod-package$'
```

The `mod-package` test exercises all five promised host targets with minimal header
fixtures (so `linux-aarch64` and `macos-x86_64` are checked on every runner, not only on a
machine that can build them), refuses a correct-format binary declared for the wrong
operating system or architecture, and refuses an entry whose declared size is over the
per-entry cap from the central directory without inflating it.

The package dependency resolver is wired into the server's `--mods` preparation path: packages are verified as a complete set, dependency order is deterministic, and missing/version/duplicate/cycle/transitive failures are refused before extraction. With --mods-required, an empty or partially refused set prevents startup.

### Hardening guarantees (critical remediation)

- **Sealed package identity and loader authorization.** Extracted packages carry a
  `.plusmc-verified` v2 JSON marker (`version`, `id`, `package_version`, `archive_sha256`,
  `engine_range`, `signature`). The loader validates the marker against signed schema-2
  `mod.json` identity, engine/API ranges and declared host targets; it opens the signed host
  target module path and checks that the runtime `library` matches a declared target stem.
  Reload revalidates the same identity. Sealed dependencies resolve by package ID and marker
  package version; development plugins resolve by runtime name and descriptor version, with
  no cross-fallback between the two graphs.
- **Strict versions and portable paths.** Package versions and engine/API/dependency ranges
  use strict SemVer (including prerelease precedence, build metadata and normalized ABI
  shorthand). Verification rejects archive paths that collide after case/accent/Unicode
  normalization, path prefixes, reserved Windows device names, trailing dots/spaces,
  control characters, percent-encoded traversal, `.class`/`.jar` files, game-resource paths,
  and native executable magic outside declared server modules.
- **Build runner isolation and machine output.** Child compiler/CMake/Cargo processes run
  in a POSIX process group or Windows Job Object. `--command-timeout-ms` and
  SIGINT/SIGTERM cancel the whole tree, drain orphaned pipes and report bounded partial
  output. `--json` output escapes control characters and replaces malformed UTF-8 bytes
  deterministically with `\ufffd`, so compiler or hook output cannot corrupt the protocol.
- **Incremental watch and benchmarks.** `plusmc-mod watch` scans project metadata only
  (size and mtime, never file payloads), ignores conventional output trees, and supports
  `--interval-ms`, `--debounce-ms`, `--max-builds`, `--once` and `--benchmark <n> --json`.
  The `mod-watch` and `mod-watch-cli` tests cover addition/edit/removal detection and bound
  unchanged-scan cost on a multi-thousand-file tree.
- **Regression gates.** `mod-package-cache`, `mod-process-cancel`, `mod-watch-cli`,
  `mod-policy`, `mod-watch`, `plugin-sealed-authorization`, `mod-package-install`,
  `mod-build-cli`, `native_ci_gate_test` and the Windows-only `mod-windows-platform`
  checks are registered with CTest and CI. `tools/native_ci_gate.py` classifies timeouts,
  cancellation and missing-tool failures separately from product failures.

## 1. What "mod" means here

"Mod" is overloaded, so this design uses four distinct terms:

| Term | What it is | Where it runs | Who trusts it |
|---|---|---|---|
| **Server mod** | A native C++/Rust module (`.so`, `.dylib`, `.dll`) against the frozen C ABI | The server process only | The server owner, like any native extension |
| **Client pack** | Signed WASM components plus data assets, fetched by the launcher | The +MC companion client only | The player, after a prompt; the host sandboxes it |
| **Paper/Bukkit plugin** | An unmodified `.jar` through the future JVM bridge (§9.4) | The server process only | The server owner |
| **Resource pack** | Existing Minecraft data (textures/models/sounds) | The client's normal resource-pack path | The player, with the normal warnings |

The rules that make the design safe and cheap:

1. **A server never sends native code to a client.** Not a `.so`, `.dll`, `.dylib`, `.exe`,
   script, bytecode or shader source. Native server mods are installed by the server owner
   and never leave the server. Downloading a server's native library into the client would
   be remote code execution with extra steps.
2. **The server owns behaviour; the client owns presentation.** A server mod can add game
   logic, commands, economy, protection, custom block behaviour, and so on. Rendering a new
   block, item, mob, sound or HUD needs a client pack, because the stock client cannot draw
   what it has never seen.
3. **A pack is scoped to one server.** The launcher keeps a separate profile per
   `host:port`. Joining a different server, opening a single-player world, or launching
   vanilla never sees the pack. There is no global "mods" folder that leaks between servers.
4. **Paper/Bukkit support is unchanged.** The JVM bridge is a server-side plugin host. A
   Paper plugin does not become a client download, and the launcher does not need Java.

The first two points are the reason a server mod and a client pack are packaged together
but are not the same artifact. A server mod that only changes mechanics needs no client
pack at all. A content pack with no server logic is also valid.

## 2. Package format (13A)

A distributable mod is a deterministic ZIP named `<id>-<version>.pmcmod`. `--mods` reads
only these archives; an unpacked directory remains valid for `--plugins` development.

```
claims-1.4.0.pmcmod
├─ mod.json                     # strict schema, canonical JSON
├─ mod.sig                      # Ed25519 signature over mod.json
├─ +mc-plugin.toml              # existing runtime manifest for the native host
├─ server/
│  ├─ linux-x86_64/claims.so
│  ├─ linux-aarch64/claims.so
│  ├─ macos-aarch64/claims.dylib
│  ├─ macos-x86_64/claims.dylib
│  └─ windows-x86_64/claims.dll
├─ client/
│  └─ claims.wasm               # optional; wasm32-wasip2 component
├─ assets/
│  └─ <content-addressed asset files>
├─ LICENSE
└─ NOTICE
```

The staging directory contains the author-written schema-2 `mod.json`, `+mc-plugin.toml`,
and the declared module and asset files. `plusmc-mod pack` rewrites only the values derived
from those files:

- for each entry under `server.targets`, the `module` path is preserved and `sha256` and
  `size` are recomputed from that file;
- for `client.module` (when present) and each entry of `client.assets`, the `path` is
  preserved and `sha256` and `size` are recomputed;
- the top-level `files` object map is replaced with a SHA-256/size inventory of every payload
  entry except `mod.json` and `mod.sig`.

The packer does not rewrite package identity or compatibility declarations. `schema`, `id`,
`name`, `version`, `license`, `authors`, `server.api`, `server.engine`, `server.targets`
keys and module paths, `server.capabilities`, `server.budget`, `depends`, and the remaining
`client` fields are copied unchanged from the staged `mod.json`; unknown fields are also
preserved. The packer then serializes canonical JSON (sorted keys, compact separators),
signs those exact bytes when `--key` is supplied, and writes a deterministic stored ZIP;
`verify` and the server gate validate the identity, version, API and engine ranges.

Readers accept schema 2 only. Schema 1 packages are refused with
`unsupported mod.json schema (expected 2)` and are never upgraded automatically. To migrate
a schema-1 project, keep the old archive for reference and create schema-2 staging with a
top-level `id`, `name` and `version`, explicit `server.api` and `server.engine` ranges, and
per-host `server.targets.<host>.module` entries (plus `client.mode`, `client.api` and the
declared `client.module`/`client.assets` for client content). Run `plusmc-mod pack` to
recompute the hashes, sizes and `files` inventory, re-sign and republish/reinstall the
`.pmcmod`, and regenerate any `.pmcpack` export with `plusmc-mod client-pack`. Old schema-1
archives and exports stay refused. `+mc-plugin.toml` remains the runtime manifest the
existing loader already understands; the distribution layer only decides whether the
package is safe and applicable before handing its module to that loader.

Illustrative schema (the exact JSON Schema will be versioned with the pack format):

```json
{
  "schema": 2,
  "id": "com.example.claims",
  "name": "Claims",
  "version": "1.4.0",
  "license": "MIT",
  "authors": [{ "name": "Example", "key": "ed25519:<base64 public key>" }],
  "server": {
    "api": ">=1.0 <2",
    "engine": ">=26.3 <27",
    "targets": {
      "linux-x86_64":   { "module": "server/linux-x86_64/claims.so",   "sha256": "<64 hex>", "size": 123456 },
      "macos-aarch64":  { "module": "server/macos-aarch64/claims.dylib", "sha256": "<64 hex>", "size": 123456 },
      "windows-x86_64": { "module": "server/windows-x86_64/claims.dll",  "sha256": "<64 hex>", "size": 123456 }
    },
    "capabilities": ["world.read", "world.write", "player.inventory"],
    "budget": { "tick_ms": 2.0 }
  },
  "client": {
    "mode": "optional",
    "runtime": "wasm32-wasip2",
    "api": ">=1 <2",
    "module": { "path": "client/claims.wasm", "sha256": "<64 hex>", "size": 654321 },
    "assets": [],
    "capabilities": ["ui.overlay", "render.block"],
    "budget": { "memory_mb": 32, "fuel_ms_per_tick": 1.0 }
  },
  "depends": [{ "id": "com.example.core", "range": ">=2.0 <3" }],
  "files": {
    "+mc-plugin.toml": { "sha256": "<64 hex>", "size": 123 },
    "server/linux-x86_64/claims.so": { "sha256": "<64 hex>", "size": 123456 },
    "client/claims.wasm": { "sha256": "<64 hex>", "size": 654321 }
  }
}
```

Rules for the format:

- **One schema version, explicit unknown-field policy.** A reader ignores unknown fields
  inside a known schema version but refuses a newer major schema. It never guesses.
- **No path escapes.** Every path is relative, `/`-separated, contains no `..`, no absolute
  prefix, no drive letter, no NUL and no symlink entry. The extractor enforces this before
  writing anything.
- **Portable path policy.** Every archive path is valid UTF-8, uses `/` separators, and has
  no empty, `.` or `..` segments, no backslash, no drive letter or colon (Windows alternate
  data streams), no control characters, no percent-encoded `.`/`/`/`\` aliases, no trailing
  dot or space, no Windows reserved device name (`CON`, `PRN`, `AUX`, `NUL`, `COM1`-`COM9`,
  `LPT1`-`LPT9`, with or without an extension) and no segment longer than 255 bytes. Paths
  that collide case-insensitively, collide after Unicode NFC/NFD normalisation, or place a
  file at the prefix of another entry are refused. Reserved `.plusmc-verified`,
  `.plusmc-installed` and `.plusmc-archive` metadata names are refused as package entries,
  and native binaries (ELF, Mach-O, PE magic) outside a declared server module are refused
  even when named like assets. Verification, extraction, packing and the sealed loader
  apply the same policy.
- **Bounded archives.** Maximum compressed size, uncompressed size, entry count, per-entry
  size and compression ratio. A pack that exceeds a limit is refused, not partially
  extracted.
- **Deterministic.** Fixed timestamps, sorted entries and stored or deflated consistently
  so the same inputs produce the same archive hash.
- **Signatures are layered.** `mod.sig` signs the exact schema-2 `mod.json` bytes (the
  packer writes canonical JSON, but verification does not re-serialize it); the manifest
  records every payload entry's SHA-256 and size, and the verifier rejects missing, changed
  or undeclared archive entries. The server's signed session manifest carries the archive SHA-256;
  a catalog countersignature may cover the author key and that archive hash. The launcher
  verifies the author signature, the archive hash from the signed session manifest, and
  every entry hash after extraction.
- **No native client entries.** A `client/` path ending in a native executable extension is
  a schema error. The only client code format is a WASM component; assets are data.

## 3. The server compatibility gate

The server checks a package **before** `dlopen`/`LoadLibrary`, and never tries to execute a
foreign binary to see whether it works. The decision is a small, logged record:

```
claims 1.4.0: ready (linux-x86_64, api 1.0, engine 26.3)
othermod 0.9.1: refused (no linux-x86_64 module; declared macos-aarch64, windows-x86_64)
```

Check order:

1. **Schema and package integrity.** Parse `mod.json`, validate required fields, verify
   `mod.sig`, verify the archive hash and every file hash.
2. **Trust.** The package key must be known: either bundled in the server owner's allowlist,
   signed by a trusted catalog, or explicitly approved by the operator on first use. A
   server can run unsigned developer builds only with an explicit `--allow-unsigned`
   switch.
3. **Host target.** Compute the server's build target (OS, architecture, ABI/libc) and look
   up an exact entry. `macos-aarch64` is not `macos-x86_64`; `linux-x86_64` is not
   `linux-aarch64`; Windows ARM64 is separate from x86-64. Rosetta does not make a plugin
   automatically compatible.
4. **Binary header.** Before loading, inspect the file header and confirm it matches the
   declared target: ELF (`\x7fELF`, `e_machine`), Mach-O (`MH_MAGIC_64`, `cputype`) or PE
   (`MZ` + `PE\0\0`, `IMAGE_FILE_MACHINE_*`), plus 32/64-bit. A renamed binary fails here.
   This is a cheap consistency check, not a substitute for the OS loader.
5. **API and engine ranges.** The server's ABI major/minor and engine version must satisfy
   the declared ranges. The frozen ABI baseline (`docs/PLUGIN_ABI_POLICY.md`) is the source
   of truth for the ABI; the engine range covers behaviour-affecting releases that the ABI
   deliberately does not promise. Package verification, dependency resolution, ABI/engine
   checks and the plugin host use the same strict SemVer implementation described below;
   there is no separate legacy range parser.
6. **Dependencies.** Resolve the full graph before enabling anything. The package gate exposes
   parsed dependency IDs and ranges, and the shared resolver refuses missing dependencies,
   version conflicts, duplicate IDs, cycles and dependents of refused packages. Accepted
   packages are returned in deterministic dependency-first topological order; unrelated
   packages remain eligible. The server completes this step before extraction or loading,
   and a refused package does not take the server down. Every declared target module must
   stay under `server/<target>/`; the runtime manifest library must name the host target's
   selected module (a bare stem or its `server/<host>/` path). A foreign target library is
   refused at verification, not remapped at load time.
7. **Budgets and capabilities.** Record the declared tick/memory budget and the requested
   capabilities. Native server mods are trusted, so these are accounting and warnings, not
   a hard sandbox. The server logs an over-budget mod and can be configured to refuse it.
8. **Client mode.** Resolve whether the pack is `none`, `optional` or `required` for
   clients, and whether the current server actually has a matching client runtime. This
   affects what the server tells joining players, not whether the server module loads.

The result is one of:

| Result | Meaning |
|---|---|
| `ready` | Every check passed; the module can be loaded and enabled. |
| `ready-degraded` | The server module is runnable, but the optional client pack cannot be offered (for example no client host or no matching client API); vanilla clients get fallbacks. |
| `refused` | A required check failed. The plugin is not loaded, the server continues, and the reason is logged and exposed to `/plugins`. |

A server boots with **the same set of plugins it can actually run**. It must not enable half
a dependency graph, and it must not "try it anyway" after a platform or signature failure.

### Platform matrix

The initial supported server targets are the platforms the engine itself supports:

| Target | Notes |
|---|---|
| `macos-aarch64` | Primary development platform; Apple silicon. |
| `macos-x86_64` | Intel Macs; still a separate binary. |
| `linux-x86_64` | Primary production target. |
| `linux-aarch64` | Common on ARM hosts; separate binary and ABI/libc assumptions. |
| `windows-x86_64` | Supported Windows build. |
| `windows-aarch64` | Only when the engine's Windows ARM64 build is first-class; not promised yet. |

A package may ship a subset. The server refuses it on a host with no matching entry, and
the launcher shows the same reason before downloading anything. This is exactly the "will
it work on macOS / Windows / Linux?" check, done from the package metadata and the binary
header rather than from a hopeful filename.

### Version and range semantics

Package verification, the dependency resolver, ABI/engine checks, policy floors and the
plugin host all use the shared strict SemVer 2.0.0 implementation in
`src/modapi/mod_manifest.h`. There is no separate legacy runtime parser.

- **Versions.** A package version is `MAJOR.MINOR.PATCH`, optionally followed by a
  prerelease (`-alpha.1`) and/or build metadata (`+build.5`). Leading zeroes in numeric
  components or numeric prerelease identifiers, a leading `v`, and missing components are
  rejected. Package versions, policy floors and the actual version checked in a dependency
  range require all three components.
- **Precedence.** `MAJOR`, `MINOR` and `PATCH` compare numerically; a prerelease has lower
  precedence than the same core release (`1.0.0-rc.1 < 1.0.0`). Prerelease identifiers
  compare left to right: numeric identifiers compare numerically, numeric identifiers sort
  before alphanumeric identifiers, and a shorter identifier list sorts before a longer one
  when all preceding identifiers are equal (`1.0.0-alpha < 1.0.0-alpha.1`). Build metadata
  never affects ordering or equality: `1.0.0+a` and `1.0.0+b` compare equal and both satisfy
  the same ranges.
- **Ranges.** A range is one or more comparators joined by whitespace and/or commas and
  ANDed together, for example `>=1.2.0 <2.0.0` or `>=1.2 <2, !=1.5.0`. Operators are
  `=`, `==`, `!=`, `<`, `<=`, `>` and `>=`; an operand without an operator means `=`. Range
  operands may use shorthand (`1` means `1.0.0`, `1.2` means `1.2.0`) for API/engine/ABI
  compatibility declarations. Empty ranges, empty comma chunks (`1,,2`, leading/trailing
  commas), invalid versions, caret/tilde/wildcard syntax and OR expressions are refused as
  invalid; they never mean "any version".
- **Prereleases in ranges.** Prereleases are compared with their normal SemVer precedence
  and are not implicitly excluded. `>=1.0.0 <2.0.0` therefore accepts `1.5.0-beta.1` when
  it satisfies the bounds; write bounds against the prerelease (`>=1.0.0-rc.1`) to require
  a candidate. A version with a different core (`2.0.0-rc.1` against `>=1 <2`) is outside
  the range by the normal comparator rules.
- **Invalid declarations fail closed.** A malformed package version, dependency range,
  engine/API range or persisted marker range refuses the package or plugin; it is never
  treated as compatible or silently upgraded.

## 4. Joining a server: the launcher flow

The desktop application in `launcher/` uses `plusmc-launch` for review,
installation and profile management. The companion rechecks the downloaded
profile on the live connection. See [the working flow](PHASE13.md#2d-desktop-launcher).
The diagram and steps below describe the longer-term design. The current offer
has no independent server signature or capability negotiation. Trust comes from
the selected author key and, when configured, a signed local catalog. Both
shipped launchers configure the catalog and root key per server; `plusmc-launch`
enforces catalog checks and persistent per-profile anti-rollback floors on every
install, Play and rollback path. See [Phase 1 policy](PHASE13.md#persistent-anti-rollback-and-trust-policy-phase-1).

```
player clicks a server
        │
        ▼
launcher: status ping + login-plugin probe (plusmc:mods/v1)
        │  server returns a small signed session manifest
        ▼
launcher verifies server signature / known key
        │
        ├── no pack ──────────────────────────────► vanilla profile, connect
        │
        ├── pack cached and verified ─────────────► activate profile, connect
        │
        └── pack unknown/outdated ──► prompt ─────► install, verify, connect
                                         │
                                         └── decline ─► vanilla if optional
                                                        clear refusal if required
```

1. **Probe.** The launcher performs the normal server-list status request and a login
   plugin request on the channel `plusmc:mods/v1`. The server answers with a compact
   `SessionModManifest`: pack id/version, required/optional mode, bundle URL(s), archive
   SHA-256, size, author keys, capabilities, minimum client/launcher versions, and a
   human-readable reason when a pack cannot be offered. The manifest is signed by the
   server key and is small (hard cap, for example 64 KiB).
2. **Verify before prompt.** The launcher verifies the manifest signature, checks that the
   bundle scheme is `https` (or a local file the player chose), and checks the client API
   and runtime compatibility. It does not download the bundle to find out whether it is
   compatible.
3. **Prompt.** The player sees the server name, pack name/version/author, download size,
   signature status ("signed by a key you have not seen before" is allowed but visibly
   different from "trusted catalog"), requested capabilities, and whether the pack is
   required. Buttons: **Install and play**, **Play without mods** (only when optional), and
   **Cancel**. There is no silent install and no auto-trust of a new key.
4. **Download and verify.** The bundle is fetched with TLS and written to a temporary file.
   The launcher caps size, checks the archive hash, verifies the manifest signature and
   every entry hash, scans the archive structure, then atomically renames the verified
   directory into the per-server profile. A failed verification deletes the temporary
   bytes and never exposes a partial profile.
5. **Activate and launch.** The launcher starts the companion client with
   `--profile <server-profile>`. Only that profile's verified packs are on the runtime's
   search path. The client acknowledges the accepted pack hash to the server; the server
   logs it and can require an exact match for `required` packs.
6. **Disconnect and clean up.** On leaving, the client tears down the WASM stores and
   content registry for that session. The launcher may keep the verified cache (so the next
   join is instant) but does not activate it for another server or for single-player.
   **Remove mod** and **Clear cache** are explicit actions.

The session manifest transport is intentionally split in two:

- **Control plane:** the existing Minecraft TCP connection and
  `login_plugin_request`/`response` (already implemented server-side) carries only the small,
  signed JSON manifest. This works through the same host/port, including behind a proxy that
  forwards the channel.
- **Data plane:** ordinary HTTPS downloads by hash, from the operator's static host or a
  CDN. The server does not need to grow an HTTP server for the first version. A later
  `plusmc-content-gateway` sidecar can serve the same content-addressed files for operators
  who want one-box hosting; the launcher's verification rules do not change.

A stock client cannot see or answer the probe. It gets normal server-list and join
behaviour. If the pack is `optional`, it joins with vanilla fallbacks. If it is `required`,
the server disconnects it with an explicit message naming the pack and the launcher; it does
not send a malformed packet or leave the client hanging.

## 5. Per-server isolation

Publish only `.pmcpack` exports at `--mods-url`. The login offer must identify
`client-v1` delivery. If you previously served full archives, replace the public
files, update the digest entries in any local catalogs and reinstall the profiles.
See [export and migration instructions](PHASE13.md).

The current profile key is the escaped host and port. A revision contains one
archive or the whole ordered set. Desktop **Check** inspects the offer without
downloading. **Install / Update** supplies the selected server's author key and
reviewed revision to the core. **Play** rechecks that revision and launches a
separate client process with its profile. **Play vanilla** uses an empty pack
selection for optional content. Changed offers need a fresh review.

Install-only activation follows verification. Combined CLI install and launch
waits for a successful client exit and a second verification. Rollback and
removal recheck candidates and skip failed first launches. The [retained tests](evidence/launcher-13b/README.md)
cover a second server, a vanilla launch, a failed client, corrupt caches and
removal. Single-player isolation and per-pack settings remain design goals.

## 6. Client runtime boundary

The target companion client uses a **fixed host interface**, not a general native mod loader. It
is intentionally less capable than Forge/Fabric:

- **WASM only.** Client logic is a `wasm32-wasip2` component compiled from Rust or C++. The
  launcher never installs a native client library, and the server never supplies one.
- **Capabilities, not ambient authority.** A pack declares what it needs: for example
  `render.block`, `render.entity`, `ui.overlay`, `audio.play`, `input.key`. The host grants
  only those imports; there is no filesystem, network, process, environment or native
  library import. Unknown capabilities are refused.
- **Assets are handles.** The host loads verified assets from the content cache and gives
  the component opaque handles. A component never receives a path it can traverse, and a
  server-provided filename is never used as a filesystem path.
- **Data-driven presentation.** The client's renderer is generic; the server-sent content
  manifest (§9.6) describes blocks, models, textures, sounds and typed presentation
  parameters. The pack supplies the component that interprets those descriptions, not
  arbitrary shader source or executable geometry.
- **Hard budgets.** Per-instance memory, per-tick fuel and total wall-clock limits are
  enforced by the host. A pack that exceeds them is stopped and the session falls back to
  vanilla presentation with a logged reason. The client can always start in **safe mode**
  with all packs disabled.
- **Deterministic teardown.** Disconnect destroys the instance, its memory and its registry
  view. A crash in a pack is contained to the client process, never to another profile.

This is the "semi-dumb client" the owner asked for: it knows how to draw a fixed set of
generic things and how to sandbox a small component. It does not know what a claim plugin
is, and it does not download or execute server-native code.

## 7. Paper/Bukkit coexistence

The JVM bridge (Phase 10) is a **server-side plugin host**. It is not a client mod system,
and this design does not replace it:

- An unmodified Paper/Bukkit `.jar` continues to be installed by the server owner and runs
  in the embedded JVM on the server. The launcher never downloads jars, and the client
  never needs a JVM.
- A Paper plugin that needs no custom client content works exactly as it does today (once
  the bridge exists): vanilla clients join normally.
- If a Paper plugin wants a custom HUD or custom block, it must ship a client pack through
  the same manifest. That is an adapter, not automatic translation of Bukkit rendering.
- Native server mods and Paper plugins can coexist in one server process. The distribution
  layer decides which native modules are runnable; the JVM bridge decides which jars are
  runnable. Their failures are independent, and neither is allowed to prevent the server
  from starting when the other fails.
- The launcher does not need to know whether the server's gameplay came from a native mod,
  a Paper plugin or both. It only sees the optional client pack the server advertises.

## 8. Trust and threat model

| Threat | Mitigation |
|---|---|
| Malicious server pushes a native client binary | Schema forbids native client entries; launcher never executes server-supplied native code; only signed WASM enters the client sandbox. |
| Malicious WASM pack escapes the sandbox | WASM component isolation, no filesystem/network/process imports, capability grants, memory/fuel/time limits, fuzzed host interface. |
| Tampered download or CDN compromise | TLS plus SHA-256 of the archive and every entry; signature over the manifest; mismatch deletes the bytes and refuses the session. |
| Impersonated server or manifest | Server key signature; first-use key prompt; optional catalog countersignature; key pinning per profile. |
| Pack affects another server or single-player | Per-server profiles, activation only after handshake, teardown on disconnect, no global hooks. |
| Zip-slip, symlink escape or zip bomb | Path validation, no symlinks, bounded counts/sizes/ratios, atomic extraction under the profile root. |
| Downgrade or revoked pack | Version and signature checks, revocation list, old revision retained only for rollback, permission expansion re-prompts. |
| Server mod is buggy or hostile | Native server mods are trusted by the operator, like any native extension. Run only reviewed packages, keep the content-addressed archive, and use the server's crash/soak gates. Untrusted server logic belongs in the future WASM host (§9.5), not in a native `.so`. |
| Mod wastes resources | Server modules load once per process; client packs download once per machine/version and are deduplicated; WASM has hard budgets; native budgets are measured and logged. |

Signing proves **who produced** a pack, not that it is harmless. The catalog and the prompt
must not imply otherwise. The launcher's strongest guarantee is the sandbox and the
per-server scope; the signature prevents tampering and makes revocation possible.

## 9. Failure behaviour

The server and launcher must fail closed and stay understandable:

- **No module for this host:** server refuses that plugin with the declared targets; launcher
  shows "not available for your server's platform" before downloading.
- **Bad signature or hash:** refuse the package; delete partial bytes; log the expected and
  actual hash; never load the module.
- **Missing dependency or cycle:** refuse the affected group; keep independent plugins
  running; print the dependency path.
- **Client API too old:** `optional` pack is not offered and the player joins with fallbacks;
  `required` pack produces a clear "update the launcher" message.
- **Player declines an optional pack:** join with vanilla presentation; server marks the
  session as fallback and does not send unsupported content ids.
- **Player declines a required pack:** disconnect with the pack name and the reason; no
  half-loaded session.
- **Download interrupted or disk full:** temp files are removed; the previous verified
  revision remains active; retry is explicit.
- **Pack crashes the client:** safe mode on next start; the pack is quarantined for that
  profile and the player can remove it without editing files.
- **Server pack changes while connected:** the current session keeps its acknowledged pack;
  the new version applies on the next join after a prompt. Native server modules can be
  unloaded or reloaded one at a time by an operator (`/plugins reload`), but a content
  pack does not swap itself under a live session.
- **Offline or LAN with no HTTPS:** a locally supplied bundle can be verified by signature
  and hash; no unverified local file is accepted.

## 10. Performance rules

These are design targets, not measurements; the launcher alpha and the 14A headless
client exist, but there is not yet a packaged desktop product or renderer.

- **Download once, not once per join.** Content-addressed cache entries are shared by hash;
  the per-server profile stores only metadata and activation links.
- **Download outside the game loop.** The prompt and transfer happen in the launcher before
  the client starts. The client never blocks a tick on a network fetch.
- **One server module load per process.** Native modules are loaded once and shared by all
  players; the design has no per-player copy of a server mod.
- **One client instance per session.** The client host creates one WASM store per accepted
  pack, not one per player or per chunk.
- **Bounded manifests.** The session manifest is capped (target: under 64 KiB) and the
  bundle listing is paginated or hash-addressed rather than embedded.
- **No re-download on version changes when content is unchanged.** Assets are keyed by
  SHA-256, so an unchanged texture is reused across pack versions.
- **Resource accounting.** Server modules report tick time; the server logs the top
  consumers and can refuse a package whose declared budget is above the operator's limit.
  Native code cannot be hard-sandboxed in-process; that limitation is stated, not hidden.

## 11. Planned tooling and layout

The verifier is in `src/modapi/`; the future products are added only when their phase
starts:

```
src/modapi/                # bounded ZIP reader/writer + packer, verifier, extractor (13A)
tools/plusmc_mod.cpp       # plusmc-mod pack / verify / extract / build / watch / host / keygen / sign
launcher/                  # desktop launcher (separate binary/product)
client/                    # native C++ companion client (Phase 14; see NATIVE-CLIENT.md)
docs/MOD_DISTRIBUTION.md   # this document
```

Implemented commands:

```sh
plusmc-mod host
plusmc-mod keygen --private author.pem --public author.pub.pem
plusmc-mod pack --dir staging --out claims-1.4.0.pmcmod --key author.pem
plusmc-mod sign --key author.pem --in mod.json --out mod.sig
plusmc-mod verify claims-1.4.0.pmcmod --key author.pub.pem
plusmc-mod extract claims-1.4.0.pmcmod --out /tmp/claims --key author.pub.pem
plusmc-mod verify claims-1.4.0.pmcmod --host linux-x86_64 --allow-unsigned
```

A dedicated `inspect` summary remains future work. `verify` is the same code the server uses, so a package that
passes the CLI passes the runtime trust checks.

## 12. Phased delivery

| Milestone | Scope | Depends on | Exit gate |
|---|---|---|---|
| **13A — server distribution core** | **Landed:** bounded `.pmcmod` reader/writer, `pack`/`verify`/`extract`/`host`/`keygen`/`sign`, Ed25519, per-module SHA-256, ABI/engine ranges, exact host target, ELF/Mach-O/PE header check, content-addressed server cache, `--mods` loading and refusal logs. | Phase 6 ABI v1; Phase 7/10 not required | G1, G2 |
| **13B — launcher alpha** | Desktop and CLI review, HTTP(S) download, signed single and multi-package verification, per-server profiles, rollback, removal and native world launch. The CLI also supports multiple keys, catalog checks and clearing the cache. See [13B evidence](evidence/launcher-13b/README.md). | 13A and a native client | G3, G4 |
| **13C — companion client preview** | Implemented profile verification, bounded WASM messages, safe mode and acknowledgement. Asset handles and a registry view remain open. | Phase 8 WASM host; Phase 12 content manifest; 13B | G5 |
| **13D — catalog and hardening** | Implemented signed static catalogs and revocation. Review, distribution, packaging and incident procedures remain open. | 13C | G6 |

Gates:

- **G1:** wrong-architecture and wrong-format modules are refused before load; the server
  boots and independent plugins still run. The five promised host targets are exercised in
  CI with fixture binaries (`windows-aarch64` is not promised).
- **G2:** unsigned, tampered, path-traversing and zip-bomb packages are refused; a valid
  package loads; the refusal reason is actionable.
- **G3:** a pack installed from server A is not active on server B or in single-player;
  disconnect tears it down. Rollback selects a verified older revision. Removal clears selection when no eligible verified fallback remains.
- **G4:** vanilla client joins an optional-pack server with fallbacks; a required-pack
  server disconnects it with the pack name and launcher instruction; declining the prompt
  never leaves a half-installed profile.
- **G5:** a WASM pack cannot import filesystem/network/process APIs; memory/fuel limits
  stop a runaway pack; a crashing pack is quarantined and safe mode starts.
- **G6:** revocation takes effect on the next verification; a permission expansion
  re-prompts; a catalog key compromise has a documented rotation path (explicit local
  root-key replacement and new signed catalog; no automatic rollover).

The server, launcher and companion have separate release gates. The 13B and 13C
previews remain outside the server 1.0 commitment.

## 13. Non-goals

- **Forge/Fabric/Liteloader compatibility.** This is not a general mod loader. Only the
  first-party, signed, WASM-sandboxed client pack is in scope.
- **Server-supplied native client code.** Never, including "just this once" or behind a
  prompt.
- **Server-supplied Lua, bytecode, scripts or shader source on the client.** The client gets
  data and sandboxed WASM, not code with ambient authority.
- **Automatic installation without a prompt.** A new key, a permission expansion or a
  required pack always asks.
- **Global client mods.** A pack active for one server is not active for another server or
  for single-player.
- **Client-side Bukkit.** The JVM bridge is server-side; the launcher does not install Java.
- **Bedrock clients.** Still out of scope (§3.3).
- **Hot-swapping native server modules.** ABI 1 has no unload; updates apply on restart.

## 14. Open decisions

1. **Manifest transport.** Login plugin request plus HTTPS/CDN is the default; decide
   whether a built-in content gateway is worth maintaining for single-box operators.
2. **Trust roots.** Who operates the default catalog, how authors are verified, and whether
   self-hosted server keys are trusted on first use or require an out-of-band fingerprint.
3. **WASM runtime.** wasmtime-class C API versus another embeddable runtime, pinned and
   fuzzed; the choice also affects which component model version client packs target.
4. **Client architecture.** Whether the companion client reuses a rendering stack or is a
   purpose-built renderer, and how the fixed host interface is versioned across releases.
5. **Pack compression.** ZIP/deflate is the simple baseline; zstd may be worth it for large
   asset packs, at the cost of a second archive path.
6. **Required packs.** Whether a server may ever make a client pack mandatory, or whether
   vanilla fallback is always allowed. Default: allowed only with an explicit operator flag
   and a clear disconnect message.
7. **Catalog governance.** Review depth, takedown/revocation policy, and whether the catalog
   is a separate service or a signed static index.
8. **Launcher distribution.** macOS notarization, Windows Authenticode and Linux package
   signing are prerequisites for a beta, not polish.

The intent is fixed; the transport, runtime and catalog choices are not. None of them
changes the safety rule: **native server code stays on the server, client packs are signed
WASM plus data, and a pack is active only for the server that asked for it.**
