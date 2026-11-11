# Native C++ client (no JVM at runtime)

**Status: planned, not implemented.** This is a separate product from the +MC server
and from the stock Minecraft Java client. The server continues to speak the Java
Edition protocol; this client implements that protocol natively in C++.

The reference point is Horizon: a scratch-built client that does not run a JVM during
gameplay. This plan takes the same product direction, but the implementation is C++20,
uses the existing +MC protocol/data conventions, and is built and tested in this
repository. It is not a wrapper around a Java client and it is not a Bedrock client.

## 1. Goals

- A native executable that starts without a JVM, Java libraries, or a Java launcher.
- One-time preparation may use Java to run vanilla's data generator and to read the
  player's own client jar; after that, gameplay has no Java dependency.
- Connect to +MC canonical 777 first, then the T1 1.21.11 protocol 774.
- Reuse the server's generated protocol tables, packet-name vocabulary, data loaders and
  world/chunk code where the client and server share a concern.
- Reach a playable first-person client: terrain, movement, inventory, block interaction,
  chat, entities and a usable HUD.
- Support local native C++ mods under a frozen ABI. Server-delivered content remains
  WASM/data only, following [`MOD_DISTRIBUTION.md`](MOD_DISTRIBUTION.md).
- Keep the launcher and client startup native. No Java is installed or spawned by the
  launcher.

## 2. Non-goals

- Running Fabric, Forge, NeoForge, Paper plugins or any other Java mod in the client.
- Shipping Mojang textures, sounds, models, language files or other game assets in this
  repository. Preparation reads the user's legal copy; the cache is generated locally.
- Reimplementing Bedrock or its protocol.
- Full vanilla parity in the first milestone. The client grows through vertical slices,
  like the server did.
- Promising millisecond startup for the whole game. The native executable removes the
  JVM and the Java launcher; loading the world and connecting to a server still take
  measurable time. The targets are in §8.

## 3. What "native" means here

There are three different artifacts people call "the client":

| Artifact | Runtime | Status |
|---|---|---|
| Stock Minecraft Java client | JVM + `client-*.jar` | Works with +MC today; used by the real-client tests |
| Native +MC client | C++ executable, no JVM | Planned in this document |
| Bedrock client | Native, different protocol and assets | Out of scope |

The native client may read a vanilla client jar **once** during preparation because that
is where the user's textures, models, sounds and language files live. The preparation
tool converts them into a versioned asset cache. The game executable reads only that
cache; it does not load Java classes, start a JVM, or require a Java installation.

The client implements the Java Edition network protocol directly. A Java server does not
know or care whether the peer is a Java client or this native client; it sees the same
packets. Conversely, Java mods cannot be loaded because there is no JVM, which is the same
trade Horizon makes.

## 4. Target architecture

The eventual layout is deliberately separate from the server so the client can be built
and shipped independently:

```
client/
├─ app/                 native entry point, command line, crash handling
├─ platform/            window, input, gamepad, clipboard, audio device
├─ render/              renderer abstraction, texture atlas, chunk/entity passes
├─ assets/              prepared-cache reader, resource handles, hot reload in dev
├─ net/                 status/login/configuration/play state machine
├─ world/               chunk decode, palette, light, collision, block entities
├─ game/                player state, prediction, inventory, interaction, chat
├─ ui/                  HUD, screens, chat, inventory and menus
├─ audio/               sound events and streaming
└─ mods/                local native C++ ABI; no server-supplied native code
```

Candidate stack, pinned by the 14A decision gate:

- **Language/build:** C++20 and CMake, matching the server.
- **Platform:** SDL3 for window, input, gamepad, clipboard and audio device. It is a
  C library with no JVM or Rust runtime.
- **Rendering:** start with an OpenGL 4.1 baseline (the macOS ceiling) behind a thin
  renderer interface; evaluate bgfx on macOS/Linux/Windows before committing to a
  cross-platform backend. No Rust renderer dependency is required.
- **Assets:** a prepared, memory-mappable cache. The game does not parse the vanilla jar
  at startup.
- **Threading:** one render thread and a bounded worker pool for meshing, asset decode
  and chunk preparation. Network reads stay off the render thread.

The first renderer milestone only has to draw a stable world. The renderer interface is
kept small enough to swap OpenGL for another backend without touching game logic.

## 5. Protocol and server compatibility

The client uses the same generated packet-name tables as the server. It does not copy a
second set of hand-written packet ids.

- **Canonical first:** connect to a +MC 26.3 / 777 server. This is the same protocol the
  server already tests with real vanilla clients, so a native client has a known peer.
- **Offline first:** complete status, login, configuration and play in offline mode.
  Online-mode authentication comes after the protocol path is stable.
- **Then T1:** add 1.21.11 / 774 after the canonical path. T1 is a server translation
  target, not a second native protocol architecture; the client can simply speak 774
  when connecting to a server that advertises it.
- **Shared data:** reuse the server's registry, block-state, item, chunk and NBT readers
  where they are client-safe. Do not fork packet code that can be generated.
- **Fail closed:** unknown packet ids, malformed lengths, out-of-range palette ids and
  bad registry indices disconnect with a readable reason. The client is a network
  parser and gets the same fuzz/ownership discipline as the server.

## 6. One-time preparation and assets

The existing `tools/vanilla_assets.py` and `tools/vanilla-data` are the starting point.
They already document the Horizon-style prepare step: use Java once to run vanilla's
data generator, then convert the user's client jar into assets the native client can
read.

Preparation output is versioned and hash-addressed:

- texture atlas source images and animation strips;
- block/item models, blockstate variants and item display transforms;
- fonts and language strings needed by the client UI;
- sound definitions and audio files;
- registry and protocol metadata generated for the same release.

The cache is not committed. A cache built for one release is not silently used for
another; the client records the source jar hash, release id and asset schema version.
Missing or bad entries fall back to explicit placeholder resources and a logged reason,
never to an unverified file.

## 7. Milestones

Phase 14 is post-1.0 and should not delay the server's 1.0 gates. It can start as a
parallel spike once the server protocol and T1 paths are stable.

### 14A — Headless native protocol client

**Goal:** prove that a native process can join a +MC 777 server with no Java runtime.

- CMake target `plusmc-client` (headless mode), no window required.
- Generated clientbound/serverbound tables; login, configuration and play (a
  status probe can follow).
- Read the server's registries, tags, Join Game, chunk batch, keep-alive and chat.
- Read the chunk batch and print world/entity/inventory summaries; section decoding
  arrives with the renderer in 14B.
- Test with the existing socket test server and a no-Java process check.

**Gate:** join, receive terrain, send movement and chat, disconnect cleanly; no `java`
process is started by the client.

**Status:** `plusmc-client` implements this slice for canonical 777. It reuses the
engine's framing and generated packet tables, reports the registry/tag payload, the
view-distance chunk batch and entity/inventory packet counts, sends movement and chat,
and requires the server's chat echo before exiting. `ctest -R native-client` starts the
real server and puts a fake `java` executable on `PATH`; the marker stays absent. The
client has no window, asset cache or JVM.

### 14B — Native window and terrain

**Goal:** the first visible native client.

- SDL3 window, input, resize and frame loop.
- Prepared asset cache and texture atlas.
- Chunk section meshing, block textures, fog, sky and a first-person camera.
- Render a server-generated world; screenshot comparison against a known view.
- Startup targets measured on the development machine.

**Gate:** stable 60 fps target at the configured view distance, no JVM, and a screenshot
that matches the expected terrain layout.

### 14C — Interaction, entities and inventory

**Goal:** a playable survival/creative loop.

- Player physics and server-authoritative reconciliation.
- Block placement/breaking, hotbar, inventory and container screens.
- Chat, commands and the first HUD.
- Entity spawn/remove, item entities, player skins and basic mob rendering.
- Connect to T1 774 as the second protocol target.

**Gate:** the native client can place and break a block, pick up an item, see another
player and reconnect without a protocol or renderer crash.

### 14D — Presentation and parity

**Goal:** a client that feels like Minecraft rather than a debug viewer.

- Menus, tooltips, fonts, chat formatting, sound and particles.
- Mobs, animations, equipment, damage/health/effects and day/night.
- Resource/data-pack driven assets, not hardcoded ids.
- Performance and memory budgets; startup and join measurements in the benchmark suite.

**Gate:** the Tier A client loop is playable and the screenshot/protocol suite is green.

### 14E — Mods, launcher and packaging

**Goal:** a shippable native product.

- Local native C++ mod ABI (trusted, locally installed) and the WASM/data client-pack
  host from Phase 13.
- Launcher profile integration; the native executable is launched directly.
- Signed installers for macOS, Linux and Windows; crash reports and logs.
- No server-supplied native code; the wire rules in `MOD_DISTRIBUTION.md` stay unchanged.

**Gate:** install → launch → join a server → load a client pack → exit, with no Java
runtime present.

## 8. Performance targets

These are targets, not measurements. The native client has no JVM startup, but a world
still has to be loaded and a server still has to send chunks.

- **Launcher/window:** native UI visible in under 100 ms on the development machine.
- **Warm client start:** under 1 second to the title/connection screen with a prepared
  cache; no jar scan on the critical path.
- **Join:** bounded by network and server chunk production, not by Java class loading.
- **Frame:** 60 fps at the normal view distance on the reference machine; frame-time
  spikes are measured, not inferred.
- **Memory:** prepared assets are mapped, not duplicated; chunk meshes have a bounded
  budget and are evicted with the chunk window.

Do not market "milliseconds" for the game as a whole. The honest claim is: no JVM, a fast
native launcher, and a measured warm-start budget.

## 9. Mods and security

- **Java mods do not run.** Fabric/Forge/NeoForge jars require a JVM and Minecraft
  classes; the native client deliberately has neither.
- **Local native mods** are trusted executables installed by the player, analogous to
  server-side native plugins. They use a frozen C ABI and are never downloaded from a
  server.
- **Server-delivered client content** remains signed WASM plus data assets, as specified
  in `MOD_DISTRIBUTION.md`. The native client is the host, not a native-code loader for
  servers.
- **No executable payloads over the wire.** The existing rule is unchanged: a malicious
  server must not be able to run code on the client.

## 10. Risks and open questions

1. **Renderer scope.** Chunk meshing, entity models, animation and shaders are the long
   pole. Start with terrain and a fixed renderer interface; no custom shader language.
2. **Asset conversion.** Vanilla JSON models and blockstates need a prepared, validated
   intermediate format. The existing asset tooling is the base, but it is not a client
   asset pipeline yet.
3. **Protocol coverage.** The client must implement every packet the server sends, not
   only the ones the socket test reads. Generated tables plus a strict unknown-packet
   policy keep this honest.
4. **Online authentication.** Microsoft/Xbox auth without Java needs a native HTTPS/TLS
   flow and secure token storage. Offline mode is the first gate; online mode is a later
   security milestone.
5. **Platform graphics.** macOS caps OpenGL at 4.1 and is deprecating it. The renderer
   abstraction must leave room for Metal/Vulkan/D3D12 without rewriting the game.
6. **Maintenance.** A client is a second product with its own release cadence. It should
   share generators and data contracts with the server, not fork them.
7. **Legal.** Assets remain the player's own copy; the repository ships code and tools,
   not Mojang assets. The clean-room rules in `PLAN.md` §2.3 apply.

## 11. Acceptance for the first public preview

- No JVM is started or required at runtime; the process check is part of CI.
- Native 777 client joins, renders terrain, moves, chats and disconnects cleanly.
- T1 774 connects and reaches play.
- A prepared cache can be rebuilt from a documented vanilla release and verified.
- The launcher starts the native binary directly, with no Java launcher in the path.
- The security review confirms that no server-supplied native code path exists.
