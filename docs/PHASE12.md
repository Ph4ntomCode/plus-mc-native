# Phase 12 — Server-driven content

**Status: the server-owned half is delivered and verified (12A). The client half
is not deliverable in this tree — there is no client renderer to consume a
registry, and no Lua runtime to sandbox — and it needs one decision from the
owner (§6).**

`docs/PLAN.md` §11 lists Phase 12 as *"Server-driven content (post-1.0): a session
content manifest, a SHA-256-verified asset cache, data-driven block/entity
registries, typed server-set presentation parameters, and sandboxed server-side
Lua — custom content without a per-pack client mod, and never an executable
payload on the wire (§9.6)"*. §9.6 also fixes the ordering: textures and block
models first, then registries, then sounds/animations and shader uniforms, with
Lua last "because it is only as safe as the data it can describe".

## 1. What 12A delivers

| Requirement (§9.6) | Where | Proven by |
|---|---|---|
| Session content manifest | `src/content/content_pack.*`, `plusmc:content/v1` | `ctest -R content-channel` |
| SHA-256-verified asset cache | same: the hash is the file name and the only key | same |
| Manifest negotiation and vanilla fallback | manifest carries `version`; an unknown version is refused; a stock client is never sent anything | same |
| No executable payload on the wire | the channel serves manifest JSON and asset bytes only | same |
| Filenames never taken from the server | ids map to hashes; hashes map to `<root>/assets/<sha256>` | same |
| Paths sanitised and confined to the cache root | ids reject `..`, `\`, `:`, control characters; no manifest string is ever opened | same |
| Size/count budgets and a kill switch | 64 MiB per asset, 512 MiB per pack, 1024 assets; 4096 requests and 128 MiB served per session; no `--content` means the channel serves nothing | same |
| Every asset verified against the manifest the client received | load-time verification, and a re-hash on every read | same |

The pack format is deliberately tiny:

```
content.json                       {"version":1,"name":"demo","assets":[
                                     {"id":"models/stone.json","sha256":"…","size":17}, …]}
assets/<sha256>                    the bytes, named by their own digest
```

The manifest the client receives is *rebuilt* by the server, not copied from the
file: ids, hashes and sizes sorted by id, with no path and no server-local
detail. Ids and the pack name are restricted to printable characters without
`"`, `'`, `\` or `:`, so the emitted JSON needs no escaping and cannot be broken
by a crafted name.

The wire protocol (both directions start with the channel string):

```
request   [string action][string argument]
            "manifest" -> argument ignored
            "asset"    -> argument is a lowercase hex SHA-256 from the manifest
response  [string kind][varint index][varint total][varint size][bytes chunk]
            "manifest": the manifest JSON, chunked
            "asset":    the asset's bytes, chunked at 30 000 bytes per message
            "error":    one chunk with a human-readable reason
```

Chunking matters: a vanilla plugin message is at most 32 767 bytes, so the
server never assumes a whole asset fits in one. A chunk header is repeated in
every message (`index`/`total`), so a client that drops one message can tell.

## 2. Configuration

```
--content <dir>     serve a verified content pack (content.json + assets/<sha256>)
```

- Absent: the channel is off. A stock client that never asks receives nothing;
  a client that asks gets `error: the content channel is not enabled on this server`.
- Present and valid: `<dir>/content.json` is parsed and **every** asset is
  hashed before the listener opens, then
  `content: demo v1: 2 asset(s), 75 KiB, every sha256 verified`.
- Present and invalid: the server refuses to boot (`content: refusing <dir>:
  <reason>`, exit 1) under the same typo rule as `--plugins`, `--wasm-plugins`
  and `--bridge-plugins`.

## 3. Evidence

Fresh from-scratch Release build, then the whole suite on it:

```
$ cmake -S . -B build-verify -G Ninja -DCMAKE_BUILD_TYPE=Release   # 315 targets, 0 warnings
$ ctest --test-dir build-verify -j 3 --timeout 900
104/195 Test #111: content-channel ..................   Passed   19.44 sec
100% tests passed, 0 tests failed out of 195
Total Test time (real) = 1495.34 sec
```

192 of the 195 ran; the three skipped are the project's own asset- or
client-gated tests (`scene-texture-parity`, `mob-grid-ab`, `real-client-smoke`).

A live boot with a two-asset pack, then a refusal, both from the same tree:

```
$ plusmc … --content /tmp/p12demo/pack
[info ] content: demo v1: 2 asset(s), 75 KiB, every sha256 verified
$ plusmc … --content /tmp/p12demo/nope
[error] content: refusing /tmp/p12demo/nope: '/tmp/p12demo/nope' is not a directory
```

The same suite runs under the sanitizers, because this slice parses untrusted
JSON, hashes untrusted bytes and builds chunk buffers:

```
$ ASAN_OPTIONS=abort_on_error=1:detect_leaks=0 \
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  python3 tests/content_channel_test.py build-asan/src/plusmc data/vanilla
... content channel: all checks passed
ASAN_RC=0
```

(`build-asan` is a `RelWithDebInfo` clang++ build with
`-fsanitize=address,undefined`; both build directories were removed after these
runs.)

`python3 tests/content_channel_test.py` alone, on that binary:

```
-> pack load, manifest, assets, tamper
  OK manifest: ids, sha256 and sizes only, chunked and reassembled
  OK assets: chunked download, sha256 verified, bytes identical
  OK unknown hash is a named error
  OK unknown action is a named error without echoing it
  OK an asset swapped after boot is refused at read time
-> kill switch
  OK without --content: silence for a stock client, a named error for a request
-> refused packs
  OK a lying, traversing, oversized or incomplete pack refuses to boot
-> typo path
  OK --content pointing at a missing directory refuses to boot
content channel: all checks passed
```

The happy-path case is a real join: the canonical client sends the request as a
serverbound `custom_payload` on `plusmc:content/v1`, the server answers in
chunked clientbound plugin messages, and the test reassembles and hashes what
arrived. The 76 800-byte binary asset is three chunks, so the chunking path is
exercised, not just the single-message one. The tamper case rewrites the asset
file *after* boot and requires the read-time re-hash to refuse it.

## 4. The bug this slice found in itself

The first run showed the content channel answering "not enabled" even with
`--content` set. The cause was real and would have hit any future session-wide
setting: `main` captured `SessionSettings` **by value** into the connection
handler before the content pack was loaded, so every session read a copy
without the pointer. The pack is now loaded before that capture (and the
handler's copy is what a session reads), which is the ordering any later
content field must follow. The chunk encoder had a matching bug — `Writer::bytes`
appends raw bytes with no length prefix, and the chunk header assumed one — so
every chunk lost its first byte. Both were fixed before the suite passed.

## 5. What is not delivered, and why

| §9.6 item | Blocker |
|---|---|
| Data-driven block/entity registries | Needs a client that consumes ids for rendering. This repository's client is the 14A headless probe (`client/`); the renderer and registry consumer are Phase 14 (`docs/NATIVE-CLIENT.md`). Shipping ids no client can draw would be protocol data nobody reads. |
| Typed server-set presentation parameters | Same consumer: shader uniforms, fog and sky values are rendered by the client, which does not exist yet. |
| Sandboxed server-side Lua | Needs a Lua runtime. There is none in the tree and no network to fetch one; the choice of embedding is the owner decision in §6. |

## 6. The decision — settled: no Lua

**Owner decision: no sandboxed Lua.** The interpreter cost was the reason — a
script layer between the tick and the content is the slow path, and neither
embedding was worth it. So §9.6's Lua bullet is dropped from this project, and
content logic stays where it already is: native C++ plugins and the WASM host,
both of which run on the same C ABI and the same capability model.

What that closes and what it leaves:

- **Closed:** the language question. There is no Lua runtime, no script sandbox
  to fuzz, and no per-pack interpreter in the tick. Content packs are data
  (manifest + verified assets) plus server-owned logic compiled ahead of time.
- **Still open, and not a Lua question:** the manifest's registry half (content
  ids mapped to the numeric block/entity/item ids a client draws) and the typed
  presentation parameters. Both are consumed by a renderer, so they land with
  the native client's registry view instead of being shipped to nobody.

For the record, the options this decision chose between were: a vendored
LuaJIT/Sol3 binding (fastest interpreter, new native dependency and licence); a
WASM-compiled Lua module on the existing `src/wasm` host (one sandbox model,
slower interpreter, wasm toolchain to build it); and no Lua at all. The first two
are now explicitly out of scope rather than pending.

Everything in §1 is finished and Phase 12's server half is closed.
