# Phase 14 — Native C++ client

**Status: 14A (headless protocol client) was already in the tree. 14B-1 — the
window, the frame loop and the first rendered frame — 14B-2, the title screen,
14B-3, the prepared asset cache, 14B-4, the block texture atlas, 14B-5, chunk
meshing with a first-person camera on a server's spawn batch, 14B-6, mouse look
and WASD/jump movement over that batch, and 14B-5b, the streaming world that
replaces the batch as the player walks, are delivered here. 14B is complete, and
so are 14C-1, block break/place (§2h), 14C-2, other entities (§2i), 14C-3, the
player's inventory and the hotbar (§2j), and 14C-4, the container screens
(§2k); 14C-5 to 14C-11 — position reconciliation, collision shapes, auto-step,
fences and walls, panes and gates, doors and chests (§2l–§2r) — are done too.
The rest of 14C, 14D and 14E are not.**

The plan and the milestone gates are [`NATIVE-CLIENT.md`](NATIVE-CLIENT.md); this
document records what was built, the two owner decisions behind it, and the
evidence.

## 1. Owner decisions

- **Window layer: vendored SDL3.** Chosen over macOS-native Cocoa/Metal because
  one code path then serves macOS, Linux and Windows. `third_party/SDL3` holds
  `release-3.4.20` (zlib licence, see `LICENSE.txt`); only tests, examples, docs
  and IDE projects were removed — no source was patched
  (`third_party/SDL3/PLUSMC-VENDORING.md`).
- **Assets: the player's own client jar**, at
  `~/.dawn/cache/minecraft/versions/26.3/26.3.jar` on this machine. Nothing from
  Mojang is shipped in the repository; the prepared cache is built locally.
- **No Lua anywhere in the stack** (`docs/PHASE12.md` §6), so nothing in the
  client's future is script-driven.

## 2. 14B-1 — what this slice delivers

`plusmc-client` gains a window path; the protocol work stays in 14A's headless
session so the two do not entangle:

```
plusmc-client --window [--size WxH] [--frames N]     # opens a window, presents frames
plusmc-client --render-smoke frame.ppm [--size WxH]  # one frame, offscreen, as a PPM
```

- Rendering always goes through a **software surface** and a software renderer,
  then (when a window exists) the surface is blitted into the window. One code
  path, so the same pixels are produced with or without a display, and the CI
  can check the frame with `SDL_VIDEODRIVER=dummy`.
- The placeholder scene is deliberate: a zenith-to-horizon **sky gradient**, a
  **sun** disc, a **ground** plane of block-sized checker cells that darken with
  depth, and a flat **HUD bar**. It is what 14B draws until the prepared texture
  atlas and chunk meshes replace it.
- `--window` opens on the **title screen** (§2b), which is what the client looks
  like before any world exists; `--scene` draws the placeholder world instead.
- The frame is **deterministic**: it reads no clock, so two runs are
  byte-identical. That is a property the future terrain renderer keeps, because
  it is what makes a screenshot comparison meaningful.
- `--window` is interactive (Esc or the close button quits; `--frames` renders a
  fixed count and exits, which is what the test uses).

What is *not* claimed: this is not a playable client. It draws a placeholder
frame; it does not yet load textures, build chunk meshes from a live server, or
handle input beyond quit.

## 2b. 14B-2 — the title screen

`plusmc-client --window` now opens the client's real first screen, laid out the
way the game's menu is:

- a **dirt backdrop** of deterministic 16-pixel tiles, dimmed, so no image asset
  is needed and two runs are identical;
- the **wordmark** — `MINECRAFT` in a pixel face, near-white with the game's drop
  shadow — and the subtitle **in cpp** under it in lime. Both are text, so
  renaming the client is a one-line change and not a second asset to rebuild;
- a **tilted splash line** on the right of the wordmark, the colour and angle the
  game uses for its own splashes;
- **Singleplayer / Play Multiplayer / Options... / Quit Game**, full width,
  centred, in the game's button column, with its bevel, its hover tint and the
  white inner outline for the keyboard selection;
- a **Play Multiplayer screen** with the heading, one server slot
  (`localhost:25565`, `+MC local server`) and `Join Server / Add Server... /
  Cancel`, so the flow has somewhere to grow when the play loop is wired.
- the footer line, left and right, as the game has one.

Input: mouse hover selects, a click activates, Up/Down move the selection and
Enter activates it, Escape backs out of a sub-screen and quits from the title
screen. What the buttons do today is honest and visible in the status line:
Quit Game exits, both screens cross over, and the world-facing ones say that
singleplayer and joining arrive with the world renderer, because they do —
this is the shell of the client, not its play loop.

The font is `client/pixel_font.{h,cpp}`: 5x7 glyphs as seven 5-bit rows, so the
table reads as the letters. It is this repository's own face on purpose —
vanilla's `ascii.png` is Mojang artwork and never ships here — and it scales by
whole pixels without a shaper, which is all a menu needs.

## 2c. 14B-3 — the prepared asset cache

The client no longer parses the vanilla jar when it draws. Preparation reads the
player's own copy **once** and writes a derived cache under the user's own
directory; the frame loop reads only that cache (`docs/NATIVE-CLIENT.md` §3,
`docs/VANILLA_CLIENT_UI.md` §6).

```
plusmc-client --prepare-assets [--assets <game dir|jar>] [--cache <root>] [--json]
plusmc-client --menu-smoke frame.ppm [--menu-screen title|select-world|multiplayer]
               [--cache <root>]
```

- **Layout.** `<root>/<version>/cache.json` plus `<root>/<version>/assets/**`.
  The root is `$PLUSMC_ASSET_CACHE` when set, `~/Library/Application Support/
  plusMC/assets` on macOS, `%APPDATA%/plusMC/assets` on Windows and
  `$XDG_DATA_HOME/plusmc/assets` (or `~/.local/share/plusmc/assets`) elsewhere.
  A version gets its own directory, so two installs never collide.
- **Hash-indexed.** `cache.json` lists every file with its size and its SHA-1 —
  the same digest the game's own asset index uses. The reader verifies each file
  it loads, so an edited or half-written cache is detected instead of drawn.
- **What is extracted.** Everything under the jar's `assets/`: textures, block
  and item models, blockstates, language files, fonts and shaders (11,604 files
  and 10.3 MB for 26.3). The six panorama faces are the exception: 26.3 ships
  1×1 placeholders in the jar, so they come from the game's own asset store,
  addressed by the version's index.
- **Atomic.** Preparation builds `<root>/<version>.new` and renames it into
  place, so an interrupted run never leaves a half-built cache that looks
  complete; the manifest is written last, inside the build directory.
- **No fallback.** The window reads a valid cache and reports
  `assets: vanilla` with the directory it used. If the cache is missing or a file
  no longer matches its digest, the loader rebuilds it from the install when that
  is still present; when there is nothing to prepare from, the menu run fails and
  names the file that disagreed and how. It never draws generated art: the only
  art it can draw is the player's own. The jar is read by *preparation* only,
  never by the frame loop.
- **Cost, measured when 14B-3 landed, on an idle machine.** Preparation is 4.8 s
  once (jar parse, inflate, 11,604 writes). A warm `--menu-smoke` frame — cache
  read, twelve PNG decodes, the whole title screen — is **0.49 s** against
  **4.7 s** for a run that has to prepare first, i.e. the frame loop no longer
  pays the jar's extraction on every start. These are that pass's numbers, not a
  figure re-measured since.

`tests/asset_cache_test.py` (ctest `asset-cache`) proves it with a synthetic jar
and store: the manifest's digests against `hashlib`, a jar entry that climbs out
of the tree (`assets/../escape.txt`) skipped and never written, the rendered frame
byte-identical after the install is deleted, one edited byte and a missing
manifest each making a menu run exit non-zero while naming the file (no generated
art is drawn), and an explicit `--assets` path that does not exist reported
rather than silently replaced by some other install.

## 2d. 14B-4 — the block texture atlas

`docs/PHASE14.md` §4 step 2, built on §2c's cache: the world placeholder's flat
checker ground is now the game's own block textures, packed into a 16×16 grid.

```
plusmc-client --render-smoke frame.ppm [--cache <root>]   # the scene, ground textured
plusmc-client --atlas-smoke atlas.ppm [--atlas-mip N]      # the atlas itself, 1 texel per pixel
```

- **Source.** `client/atlas.cpp` reads `assets/minecraft/textures/block/*.png`
  from the prepared cache, hash-checking every file against its manifest entry
  first. The client jar is not opened: in the test the jar and the asset store are
  deleted before anything is rendered, and the atlas and the scene still come out.
- **Layout.** One 256×256 RGBA atlas, 16×16 tiles of 16×16 texels, tiles placed in
  sorted path order so two runs — and two machines with the same client version —
  produce the same grid. 26.3 fills all 256 slots; a synthetic jar with five
  usable block textures fills five and leaves the rest transparent.
- **Vanilla pixels.** A tile is the texture's pixels, unscaled and unfiltered, so
  nearest sampling at 1:1 reproduces the file exactly. Animated strips
  (`water_still.png` and friends, 16×N) contribute their **first frame**, as a
  static view of the block would; anything that is not 16-wide and a multiple of
  16 tall is skipped rather than guessed at.
- **Mip chain.** Four levels beyond the base (128, 64, 32, 16 texels square), each
  built **tile by tile** with an alpha-weighted 2×2 average. Filtering inside a
  tile is what keeps an atlas from bleeding one block's colour into its
  neighbour. The ground plane samples level 0–2 by row height; the deeper levels
  are there for the chunk mesher.
- **Where it is drawn.** `--scene` draws a ground of block rows that grow toward
  the viewer, each row sampling the mip that matches its size, with the game's
  depth shading; a cache-less run still draws the old flat checker, and the JSON
  report says which happened (`atlas_tiles`, `atlas_mips`, `atlas`).
- **Cost, and the guard.** Building the atlas decodes 256 PNGs and uploads five
  textures: about **0.15 s** on an idle machine when 14B-4 landed (`--atlas-smoke`
  0.64 s against `--menu-smoke` 0.49 s before the guard existed). The title screen
  draws no block, so the atlas is built only for runs that draw one — `--scene` and
  `--atlas-smoke`. Under load the difference is inside the noise (`0.99 s` vs
  `1.01 s`, minima `0.77` vs `0.87`), which is why the justification is the idle
  measurement and the fact that a title screen cannot use the atlas at all.

`tests/asset_atlas_test.py` (ctest `asset-atlas`) proves it with a synthetic jar:
the atlas compared texel for texel against the cache's PNGs (`hashlib`-checked,
first frame only, the 32×32 image skipped), mip 1 compared against the
alpha-weighted average computed independently in the test, the scene rendered
with the jar **and** store deleted, the ground carrying the textures' colours, two
runs byte-identical, and a cache-less run still drawing the checker.

## 2e. Chunk meshing (14B-5)

`docs/PHASE14.md` §4 step 3: "section palette decode → per-face quads with the
block's texture and light, drawn with a first-person camera whose position comes
from the server's synchronise-position packet." It runs on the real window path:
`--world` joins a server, keeps the spawn chunk batch and draws it until the
window closes; `--world-smoke <ppm>` draws one frame and exits. Neither opens the
client jar — the atlas comes from the prepared cache and the chunks from the
socket.

- **The wire decode** (`client/chunk_data.cpp`). One chunk-data body becomes its
  sections: `u16` block/fluid counts, then two paletted containers per section
  (blocks and biomes). A local container carries its palette — the encoder writes
  **registry state ids**, not names — and its cells at `64/bits` per big-endian
  long, low cell first, no straddling; a *direct* container (more than 256 states
  for blocks, more than 8 biomes) writes no palette and stores the ids themselves,
  which the decoder turns back into a palette so the mesher has one shape to read.
  Section indices are `-4..19` for the 24-section overworld, matching
  `Section::y` in `src/world/chunk.h`; the light masks at the end of the body say
  which sections carry a 2048-byte nibble array, and those arrays are attached to
  their sections. Heightmaps and block entities are walked and dropped — they are
  the server's business, not the mesher's.
- **Palette → block** (`client/chunk_mesh.cpp`). Each registry id is resolved to
  its name and properties through `mc::world::block_state_by_id`, the same 26.3
  table the server encoded with. That is the "registry view" `docs/PHASE12.md`
  said would land with the renderer: a content pack's own ids are still open
  (they need the manifest half), but every vanilla state now resolves in the
  client without a byte of data from the jar.
- **Quads.** A cell emits a face only when the neighbour it looks into is not
  opaque — air, fluids, plants, leaves and the rest of a listed transparent set —
  and the neighbour is read from the section's own cells when it shares the
  section, from the chunk map only on the six boundary planes. Each quad carries
  the atlas tile of that face and a **shade** baked from the light of the cell the
  face looks *into* (`max(sky, block)`, straight out of the packet's arrays) times
  vanilla's face brightness: 1.0 top, 0.5 bottom, 0.8 north/south, 0.6 east/west.
  The light goes through vanilla's lightmap ramp, `0.15 + 0.85 * light / 15`, so a
  side under an overhang really is dimmer than open ground instead of every face
  reading at full brightness; the test's allowed colours are that same formula, so
  a wrong light level or a wrong face brightness fails it.
- **Texture selection** follows the game's model conventions rather than a
  hand-written table: `block/<name>`, with `_top`/`_side`/`_bottom` where the
  cache has them; `grass_block` is the grass top over `dirt`; logs and stems are
  bark sides with ring ends; water and lava are the animated strips' first frame;
  fences, gates and walls draw their wood's planks; `magma_block` draws
  `block/magma`. Anything the cache does not have is reported by name
  (`untextured` in the JSON) and its faces are not drawn, so a missing texture is
  visible as a hole and a list, never as a wrong colour.
- **The camera** is the synchronise-position packet's: feet at `y`, eye at
  `y + 1.62` (vanilla's eye height), yaw and pitch as sent. The test asserts the
  camera equals the spawn the packet carried.
- **The frame** is drawn by a CPU rasteriser (`client/raster.cpp`): sky gradient,
  quads clipped against the near plane, projected with a 70° vertical field of
  view, rasterised as perspective-correct triangles into a z-buffer, sampled from
  the atlas mip whose texels are closest to a pixel, multiplied by the baked
  shade, and fogged into the horizon colour past 64 blocks. Not
  `SDL_RenderGeometry`: that path is affine per triangle (an angled face shears)
  and has no depth buffer. On the 14B-5 build, 208,952 quads drew in ~51 ms at
  640×360 and 110,524 in ~38 ms. The renderer reads no clock, so a batch draws the
  same pixels every frame: `frame_stable` in the report says so, and the test
  asserts it. Two *sessions* are not compared pixel for pixel — the server keeps
  ticking its world between them — so the test compares the batch (quad and
  triangle counts, camera) and the in-process frames instead.

### The atlas grid had to grow (a 14B-4 assumption that did not survive)

14B-4 packed the cache's block textures into a fixed 16×16 grid — 256 tiles. A
real 26.3 cache holds **1251** usable block textures, and they are placed in
sorted path order, so `block/stone` sits at index 1042 and never made it in. Every
face of stone, dirt, deepslate or gravel then took the missing-texture path: the
first generated-world frame was mostly holes. The grid is now 16 columns while the
cache fits 256 textures (so a small cache still produces the same 256×256 atlas
14B-4's test pins) and **32 columns with as many rows as it takes** once it does
not: the real cache builds 512×656, 1251 tiles, 4 mips. `BlockAtlas::columns` and
`rows` replaced the constants (`kColumns`/`kRows` remain the small-cache grid), and
the atlas smoke, the scene's ground and the rasteriser all read the built grid.

A second, quieter bug from the same slice: `AtlasTile::name` was stored as
`stone`, not the documented `block/stone`. Every `index_of("block/…")` in the
scene's ground therefore missed too, and the ground silently fell back to the
grid's first five tiles — the 14B-4 test could not see it because it checked tile
*counts* and *pixels*, not names. The mesher's texture check found it; both the
name and the test are fixed.

### Two more bugs the first real frame exposed

- **Light in the wrong coordinate space.** The light accessors took a *local* cell
  and the mesher handed them `ny & 15`, which the decoder read as a *block* y: the
  index came out 64..79 for every column, so every cross-section face fell out of
  range and was given full sky light. Caves and overhangs lit themselves, and the
  boundary planes of every section were shaded as if open to the sky. The
  accessors now take world coordinates and do the `y >> 4` themselves — one space
  for the mesher, the decoder and `Section::y` — and a section that carried no
  light mask reads as open sky rather than black.

- **Section index versus block y.** The decoder first treated a section's index as
  its block y (`-64` rather than `-4`), so every column was meshed 960 blocks
  above where it belonged and every neighbour lookup missed: nothing was culled
  (3,351,511 quads for 49 chunks), the world floated in the sky and most of it was
  outside the frame. Both the decoder, the column lookup and the light lookups now
  agree that a section index is the block y divided by 16, and the same batch
  meshes 110,524 quads.
- **Inverted mip choice.** The rasteriser picked the *smallest* atlas level for
  the *largest* faces, so a block a metre from the camera was sampled from the
  1-texel level and every surface read as a smear of flat colour. The level is now
  chosen from texels-per-pixel in the right direction (a magnified face is level
  0, a face four pixels wide samples the 4×4 mip), which is what makes the textures
  legible in the frame.

### Cost, measured when 14B-5 landed

Meshing the same spawn batch three times on the 14B-5 build, best of three, on an
idle machine:

```
before (per-face string transparency, chunk-map lookup per neighbour)  734.8 ms
with the block-name and per-id transparency caches, same-section reads 113.4 ms
```

The image is byte-identical before and after (`cmp` on the two PPMs). The rest of
the cost that pass was the section index/block-y confusion (below), which culled
nothing: 3,351,511 quads for 49 chunks against 110,524 after, a 30× drop that
also took the frame from 751,803 written pixels to 348,453.

## 2f. 14B-6 — input

The world view moves. `--world` opens with the mouse released; clicking the
window captures it with relative motion (`SDL_SetWindowRelativeMouseMode`) and
Escape releases it. Yaw and pitch come from the relative motion at 0.15 degrees
per pixel, with pitch clamped to ±90; W/S/up/down use the yaw's forward vector,
A/D/left/right its right vector, diagonals are normalized, Shift selects the
sprint speed, and Space jumps while grounded.

`client/player.cpp` owns the pure part. The player is a 0.6 × 1.8 × 0.6 box at
its feet; axes move separately in substeps of at most 0.2 blocks, and a contact
is resolved by bisecting the safe fraction so the camera stops flush on a wall
or floor. Walk is 4.317 m/s, sprint 5.612, a jump starts at 8.4 m/s under
32 m/s² gravity, and the fall is capped at 78.4 m/s. `block_solid_at` finds the
decoded section for a world cell and asks the shared block-state table for
`blocksMotion()`, so collision uses the same registry ids and block names the
mesher uses.

The window only binds events and SDL's key state to the player, then sets the
camera's eye to `feet + 1.62` (vanilla's eye height) before the frame is
rasterised. The session is still the spawn batch snapshot, and these moves are
local: `docs/PHASE14.md` §4 leaves server-authoritative player physics and
reconciliation to 14C. Every `blocksMotion` block was a full cube here; §2m
replaced slabs and stairs with their own boxes in 14C-6. Fences, walls and the
rest are still cubes, and there is no auto-step, sneak, fly or swim yet.

Evidence (`ctest -R client-player`):

```
$ ./plusmc-client-player-test
player: all checks passed
  standing on a block top is grounded and does not collide with it
  one second forward at yaw 0 moves +Z by 4.317; right is -X; yaw 90 is -X
  a wall stops the 0.6-wide box at the face (centre 1.7) and zeroes that axis
  a jump leaves the floor, peaks, and lands grounded
  a decoded stone cell is solid, air is not, and outside the batch/section is air
```

The window path is smoke-run against a live server with `--world --window
--frames 2` under SDL's dummy driver: 49 chunks, 1,176 sections, 110,524 quads,
two frames, exit 0. Relative mouse and key events cannot be injected into that
headless driver, so the click-capture/look binding is compiled and reviewed but
not driven by a test; the movement math is the part the unit test pins.

## 2g. Streaming world (14B-5b, step 5)

The world is no longer the spawn batch. A server streams a square of columns
around the player's chunk (`stream_chunks`, `src/server/session.cpp`) and keeps
that square centred with Set Chunk Cache Center whenever the player crosses a
boundary; the client now keeps the connection open, sends its position at
vanilla's 20 Hz cadence, and holds exactly the square the server is streaming.
The contract has one edge that is easy to get wrong and is the reason the
client owns the pruning: **the server never sends Forget Level Chunk for the
columns it dropped**. It only moves the centre, and a vanilla client's cache
drops everything outside centre + radius on arrival. `client/chunk_store.cpp`
does the same on the centre packet, and `LiveSession` also drops a chunk data
packet that arrives outside the announced radius, so the held set can never
grow past `(2r+1)^2` — measured at 49 for a view distance of 3, peak 49.

The pieces:

  * `client/chunk_store.{h,cpp}` — columns by (cx, cz): `insert` (replacing one
    the server resends), `erase`, `prune(centre, radius)` returning the dropped
    keys in column order, sorted `keys()` rebuilt lazily, and `id_at`, which is
    the mesher's own cell lookup, so a drawn face and a collision test can
    never disagree about what the client holds.
  * `client/headless_client.{h,cpp}` — `LiveSession`, built on the same TU's
    packet ids and decoders (`run_headless` is untouched, so 14A's tests keep
    their exact behaviour). `open` does login/configuration/spawn and stops
    after the spawn batch; `poll` applies chunk data (marking the column **and
    its four neighbours** dirty, because a border face culled against air
    changes when the neighbour lands), the centre (prune), radius, forget,
    keep-alive ack, teleport (reported to the caller, which owns the player),
    batch ack and disconnect. It never blocks: the frame loop calls it with a
    2 ms budget, and a caller that is *waiting* for the stream uses
    `wait_readable` instead.
  * `client/chunk_mesh.{h,cpp}` — `MeshCache` resolves a block name to a tile
    and to `blocksMotion`-style transparency once per session rather than once
    per column, and `StreamingMesh` keeps one quad list per column, rebuilds
    only the dirty columns (4 per frame with a window, all of them offscreen),
    and invalidates the four neighbours of every dropped column itself, so no
    caller can forget to. `matches_rebuild()` meshes the same columns from
    scratch into a throwaway mesh and compares — the test's seam check.
  * `client/raster.{h,cpp}` — `render_world_batches` walks those per-column
    lists in place in column order; `render_world` is the one-batch wrapper, so
    a streaming frame copies no quads and draws in the same order a from-scratch
    mesh would.

Movement is still local (`client/player.cpp`); the server sees the position
packets and moves its centre, which is all step 5 needs. Server-authoritative
physics and reconciliation stay in 14C, as §4 already says.

`--world-stream <ppm> --walk N` is the streaming smoke path (`ctest -R
world-stream`). It walks on a fixed 1/60 s step, sends the position every third
step, polls and remeshes as the columns arrive, then settles until the final
centre's whole square is held before meshing what is left and comparing it with
a rebuild. Two behaviours there are the difference between a smoke test that
tests something and one that reports zeroes: the walk's polls count their
results (an earlier version dropped them, so a walk that crossed three
boundaries reported no chunks at all), and the settle pass waits on the socket
instead of spinning on a non-blocking poll. The heading is picked by probing
eight directions through the client's own collision query and re-picked when a
wall stops the walk; a fixed quarter turn circled the spawn's hollow four times
and crossed one boundary by luck. A column the client has not received counts
as blocked, so the walk cannot stride into unloaded air.

Measured on the release build against a real 26.3 server (view distance 3,
`--worldgen 42`):

```
  walked 48.0 blocks in 10.6 s: 15 chunks loaded, 15 pruned, 3 centre moves,
    5 batches, 79 columns meshed, 585 ms waiting, 49 held, 249 position packets
  cost:   277.0 ms to mesh 79 columns (3.51 ms per column),
          130.7 ms per frame (261.3 ms for 2 frames)

  640x360: 90.8 ms/frame (272.5 ms for 3 frames), 60126 quads, 336720 pixels,
           mesh 159.7 ms / 78 columns, 901 ms settling
  960x540: 67.1 ms/frame (201.2 ms for 3), 60126 quads, 757802 pixels,
           mesh 161.4 ms / 82 columns, 11 ms settling
  320x180: 15.9 ms/frame (47.8 ms for 3), 60126 quads, 84196 pixels
```

79 columns meshed is the 49 of the spawn square plus 30 rebuilt by arrivals and
unloads — the whole incremental cost of walking three chunks, 3.0–3.5 ms per
column (11 ms per column under ASan), and **zero** on a frame that streams
nothing: `poll`'s dirty list is empty, and the frame loop only calls
`StreamingMesh::update` when it is not, so a quiet frame does no mesh work at
all and draws the batches the last update left in place. That is the number
this step adds.

The frame cost is the rasteriser's, not the stream's: `render_world_batches` is
the loop `render_world` already had with one more level of iteration and no
copy, and the same 60,126 quads are in front of the camera at every size. The
figures above are quoted as measured, not as a scaling law — the walk ends
standing in a hollow with the ground 1–2 blocks from the eye, the server's
generation pool is working alongside, and the three-frame averages at 640×360
(90.8 ms) and 960×540 (67.1 ms) are closer to each other than either is to
320×180 (15.9 ms), so how much of that is fill, overdraw and mip sampling would
need a profile, which belongs to 14D's frame budget rather than here.

## 2h. Block interaction: break and place (14C-1)

A click is no longer inert. The window sends the two packets vanilla sends —
`player_action` with START_DESTROY_BLOCK, and `use_item_on` — and applies the
block updates the server broadcasts back, so the world the camera stands in is
the world the server holds.

The pieces:

  * `client/picking.{h,cpp}` — `pick_block(store, eye, yaw, pitch, reach=5.5)`.
    The geometry is `mc::world::clip_solids`, the Amanatides & Woo walk the
    server's own arrows and thrown potions use, so client and server agree about
    which block a look vector reaches and about the face ordinal the wire
    carries (0 down, 1 up, 2 north, 3 south, 4 west, 5 east). The solidity
    predicate is the store's own `block_solid_at` — the query the player's
    collision uses — so a block the camera cannot walk through is a block it can
    break. What the file adds is the client's half: the look vector from the
    packet's yaw/pitch, the block-local cursor a placement needs
    (`use_item_on` carries the hit point, and the server refuses a cursor that
    is not on the block it names), the face normal, and the placement cell
    (clicked block plus normal, refused outside the dimension's build range).
  * `client/chunk_store.cpp` — `set_state(wx, wy, wz, state_id)` writes a cell
    through the section's palette, appending a state the palette does not carry
    yet, and returns false for a no-op or for a cell the client does not hold. A
    block update for a column a centre move just dropped is not an error, which
    is why the write reports rather than asserts.
  * `client/headless_client.{h,cpp}` — `dig`, `place_block`,
    `set_creative_slot` and `set_held_slot` on `LiveSession`, one sequence
    counter for the actions, `block_update` applied through `set_state` with the
    cell's column and its four neighbours marked dirty (a hole changes the
    border faces of the columns around it), and `block_changed_ack` counted.
    `Spawn` carries `gamemode` from the login packet, which is what decides
    between a creative break and survival's press-and-release dig.
  * `client/window.cpp` — left click digs (creative: one START and the server
    breaks instantly; survival: START on press, STOP on release, because mining
    time is not modelled yet), right click places, keys 1–4 select a hotbar
    slot, and the crosshair is an inverted nine-pixel cross drawn only while a
    window is open, so the smoke PPMs stay pure terrain.
  * `--world-interact <ppm>` is the click path end to end with no SDL event
    loop in the way: look straight down, break the block under the player's
    feet, wait for the server's own update **and** its ack, re-pick through the
    hole, place the held block back into it, wait again, then remesh the touched
    columns and compare with a from-scratch mesh. `ctest -R world-interact`.

The creative inventory screen does not exist yet, so a creative session seeds
four hotbar slots (stone, dirt, oak planks, glass) with the same
`set_creative_mode_slot` write that screen will send: an empty hand cannot place
anything, and without the seed the click path could not be exercised at all. The
server ignores the write outside creative mode, which is vanilla's own gate.
Keys 1–4 choose among the seed; the screen itself is 14C's inventory slice.

The ack bookkeeping is the part worth pinning down. The server acks the sequence
of *every* action, including the ones it refuses (out of reach, a cursor off the
named block, a plugin veto), and a refused action answers with a block update
rather than silence, so a client's prediction is never left hanging. The smoke
test therefore waits for both halves of each click — the update and the ack. Its
first version stopped at the update alone, which lands one packet early, and
reported one ack short of the two actions it had sent.

Measured on the release build:

```
$ ./build-fresh/plusmc-client-picking-test
picks: 0.51 us per cast over 20000 casts (944 hit)
client picking: all checks passed

$ python3 tests/world_interact_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 58434
  2 picks, broke minecraft:grass_block at (-12,63,-16) in 2 ms, placed
     minecraft:stone in 0 ms, 2 updates / 2 acks in 2.7 s
  frame: 115200 terrain pixels, 114 colours at (-12.00,-16.00)
world interact: all checks passed
```

A pick is half a microsecond because it is a 5.5-block walk against a store
lookup, and it runs on the click rather than per frame, so it does not show up in
a frame's cost at all. The two round trips are the 2 ms and 0 ms above (the dig
waits for its ack, the placement's update is already in the socket by the next
poll), and `interact_mesh_matches_rebuild` is the guarantee that the work was
incremental: the columns the two edits touched, meshed from scratch, produce the
same quad list the frame drew, over the same 110,524-quad spawn square.

The face ordinal is the one thing a client can get wrong invisibly. A ray that
enters a block from the north must name the north face, or the placement lands on
the wrong side of the hole; `tests/client_picking_test.cpp` pins all six orbits
of the placement cell, the cursor's face, the reach limit, a pick that crosses a
chunk seam, and a ray into the sky, on a hand-built store with the registry's own
state ids — no window, no socket, no jar.

## 2i. Other entities: the relay, the store, the frame (14C-2)

The server's tracked-entity relay is the only source of another entity's
position. A client on 777 receives three shapes for each mob or item it is paired
with, in the canonical layouts `src/server/entity_packets.h` writes:

  * **Add Entity** — id, uuid, type, three `f64`, an LpVec3 velocity, three
    rotation bytes, the synched-data varint. The pairing burst, sent again after a
    visibility gap.
  * **Entity Position Sync** — id, a `PositionPath` type varint, the end position,
    `yRot`/`xRot`, on-ground. Every tracking update the relay sends, and its only
    position source: 26.3 rewrote this packet from a fixed
    position/delta/rotation struct into a path dispatch, and the velocity is gone.
  * **Remove Entities** — a count and the ids; the relationship ended.

The client keeps them in `client/entity_store.{h,cpp}`: an id-keyed, id-ordered
map of type and position, with the spawn/re-pair distinction (a second Add Entity
for a held id replaces, and is not a second spawn), the sync's merge (it carries
no type, so the spawn's type stands), and `nearest`/`count_of_type` for the smoke
and the summary. `LiveSession::poll` applies them and counts four things: spawns,
removals, syncs applied, and Set Entity Data packets seen.

Two packets are deliberately not decoded. **Set Entity Data** is counted only:
its body is metadata entries whose lengths depend on serializer types, and a
packet is framed, so skipping a body cannot misalign the stream — and this slice
reads no synched value. The **relative-move** packets (`move_entity_pos*`,
`move_entity_rot`, `rotate_head`) are not emitted by this server at all: its
relay sends `entity_position_sync`. A decoder for them would be untested code
against a packet nothing produces, so there is none.

On screen an entity is a camera-facing quad (`Billboard` in `raster.h`) drawn
after the terrain into the terrain's own depth buffer, so a mob behind a hill
writes nothing; it is one flat colour per entity type (a placeholder for a
model, like the hotbar's placeholders) and it turns about the world's up axis
only, so a player looking down does not flatten it. The window rebuilds the list
from the store every frame, in id order, so the same packets always draw the same
frame.

Three bugs, all found by this slice:

  * **The wrong sync layout.** The first version decoded
    `make_legacy_entity_position_sync`, the *translated* builder, which carries
    three `f64` of velocity where 26.3's canonical packet carries a path type and
    none. It looked right and failed on the first real packet: *Entity Position
    Sync is truncated*, 58 bytes expected against 36 on the wire. The decoder now
    reads the `PositionPath` type and refuses any kind but LINEAR, because the
    other kinds' payloads are a different length and guessing would read a
    velocity as a position. `tests/client_entity_store_test.cpp` builds both
    layouts' bodies with the protocol's own `write_lp_vec3`, so a layout change
    fails there rather than against a server.
  * **A spawn 160 blocks above the world.** The test fixture's spawn point is at
    y≈100 while its surface is at y=−60, so the pairing arrived but the billboard
    was beyond the fog and outside `nearest`'s limit, and the frame was all sky. The
    smoke now falls to the ground first with the frame loop's own `step_player`
    and the store's solidity query — the same physics an interactive run has, just
    without waiting for real time.
  * **A test that named the wrong entity.** `nearest` was asserted to pick id 8;
    the store picked 7, which is the closer one (0.5 against 0.71 blocks). The
    store was right and the expectation was wrong; the check now pins both the id
    and the distance it compared with.
  * **A client the server could not place.** The player relay pairs on distance
    (48 blocks), and this smoke's client stood 160 blocks above the surface as far
    as the server knew: it never reported the position its own fall ended at. The
    pig still paired (mob tracking uses the entity's own range), but another
    player never did. The smoke now sends the position once, as a frame loop does
    every 50 ms, and the peer at twelve blocks pairs on the next relay tick.

The end-to-end test drives the relay in both directions. One run follows a pig's
whole life: the summoner spawns it, the client draws the frame that holds it,
and the summoner kills it (`/mobs kill`) as soon as that image is whole on disk
— the client writes the frame before it starts waiting for the removal, and the
test polls the file, so the kill is ordered against the frame itself rather than
against a sleep of guessed length. The client's second frame is drawn only after
the Remove Entities has landed, so the two images differ by exactly the billboard
the pig owned. A second run is the other ordering: a real second client stands twelve
blocks away, this client joins afterwards, and the server's player relay pairs it
with that peer's player entity (Add Entity, type 159) through the same store and
the same billboard path.

Both runs write their frames with one writer (`write_ppm`), which takes pixels
and a row pitch: the ARGB8888 surface and the buffers a smoke run keeps are the
same pixels, so there is no second P6 path to drift from the first. The first
run's server sets `PLUSMC_PLAYER_TRACKING_RANGE=1` with
`PLUSMC_PLAYER_TRACKING_HYSTERESIS=0`, because the summoner must stand beside
the pig: at the default 48 the store holds the summoner's player entity next to
the pig, which a slow client join produced once — two entities held, `/mobs
kill` removing only the pig, the removal wait then timing out.

`0` is *not* how to say "off". `main.cpp` reads that variable with
`parse_clamped_int(tr, 1, 32768)`, so `0` is out of range and the 48-block
default stays in place: the value looked like a disable and did nothing (the
runs that followed were passing by timing, not by the setting). One block is the
parser's floor, the client settles about 6.5 blocks from the summon, and
`within_tracking_range` neither starts nor keeps a pair at that distance. The
test also sends the summoner a real `move_player_pos` — the relay's own trigger,
which a `/tp` is not, because a command writes the position without running the
mover's relay — so the gate is exercised on every run rather than only when a
join happens to be slow.

Measured on the release build:

```
$ ./build-fresh/plusmc-client-entity-test
apply: 0.016 us per position sync over 200000 applies
client entities: all checks passed

$ python3 tests/entity_stream_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server A listening on 54625 (player tracking 1 block(s))
  summoned at (8.5, -57.0, 14.5): 'Summoned 1 minecraft:pig'
  first frame written after 2.40 s; killing now
  killed: 'Removed 1 entities'
  pig: 1 spawned, 24 syncs, nearest type 101 at 6.47 blocks after 918 ms; killed
     after 1140 ms, 0 held, second frame 0 billboard(s) / 0 pixels, 3.6 s
  frame 1: 1818 entity pixels of (169, 127, 196) over 91130 terrain pixels
  frame 2: 0 entity pixels, 90901 terrain pixels
  server B listening on 54629
  player: type 159 at 12.11 blocks, 1 billboard(s), 760 pixels
  frame 3: 760 player pixels of (176, 176, 176) over 109426 terrain pixels
entity stream: all checks passed
```

16 ns per applied sync is a map lookup and five assignments, and a scene holds a
dozen tracked entities rather than a population, so the per-tick cost is that
times the dozen: it does not reach a frame's budget even when every one moves.
The 988 ms is the summoner's own join and command, not the client's read: the
client was already waiting when the Add Entity arrived, which is what makes that
number a measurement of the wait rather than of a sleep. The syncs in that second
are the falling pig's own tick: the relay is the only thing that moves it, and
the store took every one.

## 2j. The player's inventory and the hotbar (14C-3)

The hotbar is no longer a local sample. The client keeps the player menu the
server describes — `container_set_content` (0x12) for the whole 46-slot menu at
join, `container_set_slot` (0x14) for every mutation — and the world frame draws
its nine hotbar slots from that store.

- **The stack reader** (`client/inventory.cpp`). A clientbound ItemStack is
  `count, item, added components, removed components, ...`, and **a component's
  value carries no length prefix**: it is the component's own stream codec, so a
  reader that does not know a codec cannot find the next stack. The file
  therefore walks every id the 26.3 `data_component_type` registry can put on a
  stack — max stack size, max damage, damage, custom name (network NBT, walked by
  the file's own small tag skipper), enchantments, custom model data, glint
  override, food, tool, equippable, potion contents (including each effect's
  details and optional hidden layers) and trim. An id it does not know is
  refused with an error naming it rather than guessed at, because guessing would
  shift every following slot. These are the codecs `tools/player_session.py`
  decodes, plus the glint override; the unit test puts all twelve on one stack
  and decodes a plain stack after it, which is what proves the walk consumed
  exactly its bytes.
- **The menu** (`PlayerInventory`). 46 menu slots in the wire's own numbering
  (`src/world/inventory.h`): 36..44 are the hotbar, 45 the offhand, 0..8 the
  result and the 2x2 grid. A content packet for any other window is decoded and
  dropped, and the window id is kept so a slot update for it is dropped too —
  container screens are 14C's next slice, not this one. A slot outside the player
  menu is refused instead of written.
- **`LiveSession`** applies both packets in `poll`, so the store is whatever the
  socket has delivered; `inventory()`, `inventory_packets()` and `held()` are the
  read side. The held slot itself is the client's own (`set_held_slot` writes it
  after the server call): no packet carries the selection back.
- **The HUD** (`client/hotbar.cpp`). Nine 20-pixel slot frames centred four
  pixels above the bottom of the frame, the selected slot outlined in white, each
  stack's block texture as its icon (the same prepared-cache atlas the terrain
  uses, by the model's own name conventions: `block/<name>`, then `_top`, then
  `_side`), and the count drawn in the pixel face the menus already ship. The
  drawing is a pure function of the buffer, the size, the inventory and the
  atlas — no SDL, no clock — so the unit test compares its pixels directly. An
  item the cache has no block texture for keeps the slot frame and its count and
  draws no invented icon. Keys 1..9 now select any hotbar slot.
- **Where it is drawn.** A window always draws the hotbar next to the crosshair;
  `--world-inventory <ppm>` draws it into an offscreen frame as well, which is
  how a test reads it. The other smoke PPMs stay pure terrain, which is what they
  compare against.

A creative session still seeds four hotbar slots at join (§2h) — an empty hand
cannot place a block — and those seeds are now also the inventory smoke's
subject: the frame is drawn only after the server's content packet and the slot
echo for the seeds have arrived, so what the HUD shows came off the wire.

```
$ ./build-fresh/plusmc-client-inventory-test
client inventory: all checks passed
  stack: empty, plain, all twelve components, a stack after them, truncation
  menu: content (46 slots), a slot update, another window dropped, a bad slot
  hud: nine frames, the selected edge, the icon's texels, the count, too short

$ python3 tests/inventory_stream_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 59178
  46 menu slots, 4 slot updates, 4 hotbar stacks, 2 icons, 4420 HUD pixels,
     held minecraft:stone x64 after 0 ms (run 2.5 s)
  hotbar: 9 cells, 187 selected-edge pixels, 221 stone-icon pixels
inventory stream: all checks passed
```

The 0 ms is the wait: the seed's echo was already in the socket when the smoke
asked. `ctest -R inventory-stream` and `ctest -R client-inventory` are the two
tests; the focused run of the client and world suites around this slice is in
§3.

## 2k. The container screens (14C-4)

A block menu the server opens is now a window the client keeps and draws. 14C-3
decoded a chest's content packet and dropped it; `open_screen` was not read at
all, so the client could not know a chest had been opened.

- **The wire side** (`client/inventory.{h,cpp}`). `ContainerWindow` holds the
  window `open_screen` names — its id, menu registry id, title, state id and
  slots — and `read_open_screen` reads the packet in its own field order:
  `[container id][menu type][title component]`. **The container id comes first**;
  reading the menu id as the window id is the mistake §2j records, so the unit
  test pins the pair rather than the title alone. The title is an NBT text
  component: a literal is a bare `TAG_String`, a translatable one is a compound
  whose `translate` key is rendered through a small table of the keys this
  server's menus use (`container.chest` -> `Chest`, `container.upgrade` ->
  `Upgrade Gear`, ...). A key the table does not know is shown as itself — a
  vanilla client with no language entry does the same — and every other entry is
  skipped by its own tag type, so the packet either consumes exactly its bytes
  or is refused. `read_container_close` clears the window it names and no other.
  The content and slot readers take an optional `ContainerWindow*`: a chest's
  packet is 27 slots then the player's 36 (63 in all), it fills that window and
  leaves the player menu alone, a slot update rewrites its slot and is refused
  outside them (with the error naming the slot), and content for a window that
  is not open is decoded and dropped exactly as the player menu's used to be.
- **The session** (`client/headless_client.cpp`). `LiveSession` applies
  `open_screen` and `container_close` in `poll`, counts both, and hands its
  window store to the content and slot readers, so the store is whatever the
  socket delivered. `close_container()` sends the serverbound `container_close`
  (0x13) for the open window and forgets it locally; the server's own close of
  the same window is idempotent. Escape closes the screen first and releases the
  mouse second, as the game's does.
- **One slot drawing, two canvases** (`client/slot_draw.{h,cpp}`). The hotbar
  and the container screen draw the same slot — a 20-pixel frame with a one-pixel
  edge, the stack's atlas tile inset two pixels, its count in the bottom-right
  corner with the game's drop shadow — and 14C-3 and 14C-4 had written that
  twice. It is now one file: `hotbar.cpp` is the row's placement and the selected
  slot's white edge, `container_screen.cpp` is the panel and the two grids, and
  `item_icon_tile` (the `block/<name>`, `_top`, `_side` convention the mesher
  uses) lives beside them rather than in the hotbar.
- **A window's packets cannot touch the player menu's count, state id or
  cursor.** `read_container_content` and `read_container_slot` used to write the
  packet's fields before they knew the window, so a chest's 63 overwrote the
  player menu's 46 (a client that treats a non-zero count as "the player menu has
  arrived" would have drawn a hotbar from a menu it never received), and a
  chest's state id overwrote the player menu's, which a click would then have
  sent back. Both writers now move the player's count, state id and cursor only
  in the player-menu branch and the window's own in the window branch; the
  window id still records what the socket said, which is what recognises a slot
  update for another window.
- **The screen** (`client/container_screen.{h,cpp}`). A centred titled panel
  (a light fill with its own border), the window's own slots in a 9-wide grid,
  then the player's three main rows and the hotbar below them with the same
  gaps the game uses. Each slot is a frame, a stack's block texture from the
  prepared-cache atlas (the hotbar's own name conventions) and its count. The
  drawing is a pure function of the buffer, the size, the window and the atlas —
  no SDL, no clock — so the unit test compares its pixels. A window that is not
  open draws nothing, and a frame too small for the panel clips it rather than
  drawing outside the buffer.
- **Clicks** (`write_container_click` in `client/inventory.{h,cpp}`,
  `LiveSession::click_container_slot`). A serverbound `container_click` is
  `[varint window][varint state][u16 slot][u8 button][varint click type]
  [varint changed count][u16 slot + hashed stack]... [carried hashed stack]`.
  The client sends the open window's recorded state id and the cursor that
  window's content gave it, because the server refuses a click whose state or
  cursor disagrees with its own and resyncs instead; the changed-slot list is the
  client's prediction (the clicked slot, emptied) and the server parses and then
  recomputes it from its own state. The client sends PICKUP, QUICK_MOVE,
  QUICK_CRAFT and PICKUP_ALL; a drag or a gather predicts nothing, because what
  those leave behind is the server's distribution and its slot updates are what
  state it. A click with no window open is refused before it reaches the wire. A
  hashed stack is `[u8 present]` plus, when present, the item, the count and
  empty added/removed component lists: the client keeps no per-component hashes,
  and the server compares only the item and count. `set_cursor_item` is decoded
  into the window's carried stack (`read_cursor_item`, one clientbound ItemStack
  with no window id), so after a pick-up the client holds the stack the server's
  cursor holds and a second click from that cursor is applied instead of
  resynced.
- **The data slots** (`read_container_data`). `container_set_data` is
  `[varint window][i16 data slot][i16 value]` — two shorts, the odd one out among
  the window packets — and its values are not stacks at all: the furnace family's
  four timers (flame ticks left, flame total, cooking ticks spent, cooking total,
  in the block entity's ContainerData order), the brewing stand's brew and fuel,
  the stonecutter's selected recipe. The client keeps them by data-slot number on
  the open window and drops another window's. The screen draws the furnace
  family's four as a band between its three slots and the player's rows: an
  orange flame meter (lit left over lit total) and a white cooking meter (spent
  over total), each a flat track with its left portion filled — the same drawing
  for a furnace, blast furnace and smoker, which report the same four. A menu with
  no data slots draws no band, and an unlit furnace draws the tracks empty rather
  than hiding them.
- **The drag and the gather** (`begin_drag`/`drag_over`/`end_drag`,
  `gather_from_slot`, and the server's `apply_window_click` cases 5 and 6).
  `QUICK_CRAFT` is one gesture in three clicks whose button packs the header (0
  start, 1 sweep a slot, 2 end) in its low two bits and the drag's kind (0 left, 1
  right, 2 middle) above it; start and end name no slot and the client sends
  -999 for them. The server keeps the gesture on the menu — its kind and the
  slots swept so far — because the three clicks arrive separately. The end hands
  out the stack the way vanilla's `getQuickCraftPlaceCount` does: the share is
  taken once, from the count the drag started with, and a left drag's is a floor
  — seven across three is two each and the odd one stays on the cursor — while a
  right drag puts one in each and a creative middle drag fills each to the item's
  limit. Whatever a slot cannot take stays on the cursor too, and a close or a
  resync drops the drag instead of letting the next click finish it.
  `PICKUP_ALL` tops a held stack up with every stack of that item in the menu, in
  menu order, skipping a menu's derived result slot; the click itself has to be on
  an empty slot, because a double-click's first click has already taken a filled
  one onto the cursor. The client's drag buttons are the wire layer's
  (`client/inventory.h` packs them), and `LiveSession` remembers the kind between
  the gesture's clicks.
- **The smoke and the test.** `--world-container <ppm>` is the end-to-end path:
  the creative seed gains a chest in slot 5 and seven stone in hotbar slot 3, the
  client breaks the block under its feet, places the chest into the hole from the
  block below it (the interaction smoke's own click path), right-clicks the
  placed chest, and waits for `open_screen` **and** the content packet. A right
  click on a container is the server's open path; it never places a block against
  the chest. With the window open it then clicks menu slot 57 (the hotbar's slot
  3 of a 63-slot chest window) twice: the first PICKUP waits for the server's
  `container_set_slot` to empty the slot **and** for the cursor packet to carry
  the seven stone, and the second PICKUP puts that stone back from the cursor.
  The second click is the cursor test: with a stale carried stack the server
  resyncs instead, which leaves the slot empty and the window's update count at
  one, so the slot refilling as the second update is proof the cursor packet was
  decoded. Both are checked before the one frame is drawn. A second client then
  runs the furnace smoke (`--world-furnace`): it places a furnace, opens it,
  clicks coal into the fuel slot and cobblestone into the input slot through the
  same click path, and waits for the server's `container_set_data` to report a
  non-zero flame and at least two cooking ticks before the frame draws the band —
  1600 of 1600 coal ticks and 3 of 200 smelt ticks in the run quoted below, drawn
  as 136 flame pixels and 8 cooking-meter pixels. A third (`--world-drag`) opens
  another chest and uses the click types that need drag or gather state: three
  stone are picked onto the cursor and right-dragged over three chest slots, one
  each, and seven more are left-dragged over three more — the server divides them
  2, 2, 2 and leaves the odd one on the cursor. A double-click on an empty slot
  then gathers every stone in the menu — the chest's and the hotbar's — onto the
  cursor, fifteen in all, with the chest left empty.

```
$ ./build-fresh/plusmc-client-container-test
client container: all checks passed
  open_screen: literal and translate titles, window before menu, truncation
  content: 63 slots, the player menu untouched, another window dropped
  slots: an update applied, one outside the window refused
  close: only the named window; the screen: 27+36 frames, icons, title, pixels
  click: the body in the server's field order, a predicted slot, the cursor
  cursor: a stack sets it, an empty stack clears it, truncation refused
  data: four slots kept, another window dropped, a bad slot refused
  drag: the start names no slot, a sweep names its own, a gather names the
    clicked one; none of them predicts a slot, and the cursor travels whole
  furnaces: the meters fill to their ratio, an unlit furnace keeps the track,
    a chest draws no band; cards and close still draw what they did

$ python3 tests/container_stream_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 55772
  window 1 'Chest' (menu 2), 63 slots, 5 stacks, screen drew 63 slots / 3 icons /
    61706 pixels after 0 ms; clicks on slot 57 answered in 0 ms (taken) and
    0 ms (put back), 2 slot updates (run 3.1 s)
  furnace window 1 'Furnace' (menu 14), 39 slots; 4 feeding clicks; timers
    1598/1600 fuel and 3/200 cooking after 51 ms; screen drew 136 flame px /
    8 cooking px (run 0.6 s)
  drag window 1 (menu 2), 63 slots; 13 clicks: right drag placed 1/1/1, left
    drag spread 2/2/2 with 1 left on the cursor, gather took 15 and left 0 in
    the chest (run 0.5 s)
  frame: 9460 panel pixels, 5238 slot-edge pixels, 66 title pixels
  furnace frame: 136 flame pixels, 8 cooking-meter pixels
container stream: all checks passed
```

The 0 ms is the wait: the window's content was already in the socket when the
smoke asked — a chest's open is answered before the client can round-trip again.
The five stacks are the creative seeds in the player's half of the window; the
chest itself is empty, and two of the five have a block texture in the synthetic
cache, which is what the icon count reports.

A click while the screen is open is a menu click, not a dig or a placement for
the crosshair behind it: the chest the window shows cannot be broken by clicking
through the panel.

What is *not* claimed: CLONE (creative middle-click) is not sent, and a drag's
kind 2 — the creative middle drag — is modelled on the server but the client
never starts one. A menu's *buttons* (`container_button_click`, the enchanting
table's costs) are not sent either. The stonecutter's selected-recipe data slot is
decoded into the window but has no drawing yet, and brewing's two data slots
likewise; only the furnace family's four have a bar. Nor does this slice revisit
the custom-name component's NBT
walker that 14C-3 left in place; the component reader here reads its own NBT
strings at `DataOutput.writeUTF`'s u16 length, which is what the server's
component writer emits.

## 2l. Server-authoritative position (14C-5)

The server's `player_position` is the authority now, not just the spawn point
14B-5 put the camera at: the client keeps the inputs it applied and reconciles
the server's position against its own prediction instead of teleporting to it.

- **The model** (`client/player.{h,cpp}`, pure — no SDL, no socket, so the unit
test steps and reconciles without a server). `ServerPosition` is the packet's
view of one tick: the feet, the look, the ground flag and the tick it applies
at; the caller folds the relative flags in before handing it over.
  `PositionHistory` holds 64 ticks (3.2 s at 20 Hz, longer than a round trip
  worth reconciling with) of the state *before* each tick's input and that
  input. `record_tick` drops the frames before a gap — a long frame or a second
  resync — because a replay cannot step over input the client never ran.
  `apply_server_position` rewinds to the state recorded for the server's tick,
  replays every recorded input after it through the same `step_player` the
  frame loop uses, and then keeps the local state when the replay is within
  `kPositionTolerance` (a sixteenth of a block — a 0.6-wide box never ends up
  inside a wall unseen by less) or adopts the replay when it is not. A tick the
  history does not hold snaps to the server's state, forgets the history and
  **drops the velocity the client carried into the correction**: a correction
  is not motion, so keeping a fall's 78 blocks/s would fling the player out of
  the place the server put them. (A packet that arrives before the client has
  stepped past the tick its report described has nothing to replay, so its
  position is compared directly instead.) Yaw, pitch and the ground flag are
  never predicted: they come from the server on every packet.
- **The wire and the frame loop.** `LiveSession` parses the whole 777 body
  (`PositionSnapshot`: teleport id, absolute x/y/z, the velocity delta, the look
  and the `u32` relative flags), not just its first four fields. That mattered:
  the old parser took the two floats after the position as yaw and pitch, which
  are the packet's velocity deltas — it only agreed with the server because
  this one always sends zero velocity. `fold_relative_position` adds a relative
  field to the client's own value and keeps an absolute one. The interactive
  frame loop records each frame's pre-step state with `record_tick` and, when
  `PollResult::teleported` says a packet arrived, folds it and reconciles
  at `last_sent_tick + 1` — the first tick after the last 20 Hz report. The
  packet describes the position *after* that report's tick, so resuming at the
  tick itself would re-apply one step of input the server had already seen.
  `LiveSession::send_chat` lets a run ask the server's own `/tp` command to move
  the player mid-play, which is what makes the path reachable at all. The packet
  has no ground flag, so `on_ground` stays the client's own prediction.
- **What is not claimed.** plus-mc's teleport writer always sends an empty
  relative set, so the wire exercises the fold's absolute case only — the
  relative arithmetic is the unit test's (the server would have to send a
  relative teleport to exercise it end to end). Reconciliation runs per frame
  (display rate), not on a fixed 20 Hz accumulator; each frame is one history
  entry with its own `dt`. The collision query at the time was still a block's
  `blocksMotion` flag; §2m replaced it with the block's boxes.

The test (`ctest -R client-player`) pins the three outcomes — an agreeing
packet leaves the local position exactly, a disagreeing one replays over it and
takes the correction, an old one snaps its carried velocity away — that the
applied tick is trimmed while the ones after it stay, and that the relative fold
adds the flagged fields while leaving the absolute ones alone. Reverting
`if (error > kPositionTolerance)` to a never-true branch fails all three replay
checks, removing the trim fails the trim check, and dropping the snap's velocity
reset fails the velocity check; each mutant was built and run, then the file was
restored:

```
$ ./build-fresh/plusmc-client-player-test
  reconcile: an agreeing packet kept the local state, a disagreeing one replayed over it, an old one snapped its velocity away, the relatives folded
player: all checks passed
$ python3 tests/world_stream_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  walked 48.0 blocks in 3.7 s: 17 chunks loaded, 17 pruned, 3 centre moves, 4 batches, 87 columns meshed, 311 ms waiting, 49 held, 249 position packets
world stream: all checks passed
```

The streaming smoke is the parser's wire evidence (the client accepted the spawn
teleport through the full-layout parser and then sent 249 position reports while
the server streamed and pruned its square). The reconcile path's is
`tests/position_reconcile_test.py`, which drives the frame loop itself
(`--world-reconcile`) on a fixed 1/60 s step and reports at 20 Hz, then has the
client ask the server's own `/tp` to move it mid-play twice (registered as
`ctest -R position-reconcile`):

```
$ python3 tests/position_reconcile_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 57399
  220 frames, 24 position packets sent, 18 chunks held
  /tp #1: packet (28.5, 184, -15.5), correction 126.7 blocks, replayed 2.36 blocks of own input
  /tp #2: snap dropped velocity 78.5 -> 0.0
position reconcile: all checks passed
```

The first teleport lands with 20 ticks of the client's own recorded input after
the tick its last report described: the client folds the packet (empty relative
set, so the fold is identity and the check compares it against the raw body),
replays those ticks from the server's position — moving 2.36 blocks off the raw
packet, which is the input the server had not seen — and reports
`replayed == 1`. The second arrives 150 ticks after the reports stopped, so the
tick the last report described has left the 64-tick history: the client snaps
and drops the 78.5 blocks/s fall it was carrying (`snapped == 1`, velocity
`78.5 -> 0`). Removing the snap's velocity reset makes both the unit test and
this run fail at the velocity assertion; the mutant was built and run, then the
file was restored.

## 2m. Per-shape collision (14C-6)

A `blocksMotion()` flag answers "does a cell stop the player", not "where".
Treating every such cell as a full cube put a slab's top a block up and made a
stair a wall the height of the cell, and the client's own step and replay both
want the real faces: the same `step_player` is what the server reconciles
against.

`client/player.h`'s `BlockShape` is a cell's boxes in its own space (at most
three), and `block_shape(name, props)` builds them from the state's name and
canonical property string — no assets, no server call, so the unit test and an
asset-less client both get the same answer:

* a block that does not block motion has no boxes; anything else is the unit
  cube unless it is one of the two shapes vanilla gives its own code;
* `_slab` is `SlabBlock`'s half — `type=bottom` the lower, `type=top` the
  upper, `type=double` the cube;
* `_stairs` is `BlockStairs.getCollisionBoxList`: the full half the state hangs
  from, a quarter on the facing side for every shape but an outer corner, and
  the eighth an inner corner adds. The eighth's side is the vanilla switch's:
  `OUTER_LEFT` the facing itself, `OUTER_RIGHT` its clockwise turn,
  `INNER_RIGHT` the opposite and `INNER_LEFT` the counter-clockwise one, and a
  direction names the quadrant a 45° turn from it (north is NW). The quarter and
eighth sit in the other half of the cell, so a top stair's step hangs. The top
variants are checked, not inferred: all 5 shapes × 4 facings × both halves were
compared against the 26.3 client's own `blockstates/oak_stairs.json` and the
`stairs`/`inner_stairs`/`outer_stairs` models, whose `x: 180` and `y` rotations
put every element on the same half-cell grid the client uses. All 40 trace
exactly, inner and outer top stairs included; the composition is right, and it
is the model data — not the 1.12 Java — that the unit test now pins (below).

The query type changed from `SolidQuery` (bool) to `ShapeQuery` (boxes):
`block_shape_at` resolves the cell's palette id through the registry and
`player_box_collides` tests the player's box against every box of every cell it
sweeps, keeping the old rule that a box resting exactly on a face does not
collide with it. `block_solid_at` is now `block_shape_at(...).count != 0`, so
picking and the streaming walk still ask a bool. Working the smoke exposed a
store bug the sky placement needs: a section the server sends as one palette
entry has no cell buffer, and a block update into it (a block placed in open
air) was dropped — the store now materialises the section, and `id_at` reads a
uniform section as its one palette entry.

Not claimed: fences, walls, chests, doors and the rest were still the unit cube
at that slice — 14C-8 (§2o) gives fences and walls their own boxes. At that slice
a slab was also not walk-up-able: the shapes were right and still stopped the
walk. 14C-7 (§2n) adds vanilla's 0.6 step on this same query path, so the slab is
climbed rather than fallen onto.

The shapes are pinned by `ctest -R client-player` (`check_shapes`): every stair
variant — 5 shapes × 4 facings × both halves — is rasterised onto the half-cell
grid and compared with an 8-bit mask per variant taken from the 26.3 model data
above, so a corner or hanging-half error fails with the variant's name; then the
three slab types, and a fall that lands on a slab's own top. The walk checks
moved to 14C-7 (§2n) when the step changed what a walk into a stair does. The wire check is `ctest -R block-shapes`, which drives the frame loop
(`--world-shapes`) while the server's own `/setblock` puts a slab and a default
(north-facing) stair in the air above the spawn, the client `/tp`s above the
slab, falls, and walks backwards into the stair's step:

```
$ python3 tests/block_shapes_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 56141
  115 frames, 37 position packets sent, 49 chunks held
  slab top 0.50 above its base, walk stopped at z +0.80 of the stair cell with feet 0.50 up
block shapes: all checks passed
```

The fall lands at the slab's own top (0.5, not the cube's 1.0), and at that
slice the walk kept that height across the stair's full half and stopped at the
step's face — 0.8 into the cell, where a cube would have stopped it at 1.3, past
the cell's far face. (14C-7 leaves the same contact point but climbs it: the same
run now ends on the step's top, §2n.) The command can only set a block's
*default* state (the parser accepts integer and boolean properties, not enums),
which is why the stair is the default facing; the other facings are the unit
test's. Turning `_stairs` back into the cube (one `ends_with` mutation) fails the
unit test's stair checks and this run at the step assertion; the mutant was
built and run, then the file was restored with `cp` and `cmp`.

## 2n. Auto-step (14C-7)

14C-6 gave every block its own faces, but a grounded walk still stopped at a
slab or a stair: the shapes were right and still acted as walls. This slice is
the 0.6 step vanilla gives the player (`maxUpStep`), taken on the same
`ShapeQuery` path so a replayed input and a live frame step identically.

`move_axis` now reports whether a box stopped it, and keeps its velocity rule
behind a flag (`stop`) so a trial move does not zero the walk. `step_up` is
the step: after a grounded horizontal sweep is blocked, it lifts a copy of the
frame's starting state by `kPlayerStepHeight` (0.6), retries the same two axis
sweeps there, and settles back down with the same bisecting sweep, landing on
the shape's own top face rather than 0.1 above it. Three refusals keep it
honest: an obstacle that blocks the lifted move too (a full cube from the floor,
or any box over 0.6), a settle that finds no surface above the old feet, and a
frame that did not start on the ground. `step_player` remembers whether the
frame started on the ground before it clears `on_ground` for gravity — that
saved flag is what the step is conditional on, so a walk into the same face in
mid-air is not a step.

The unit test (`check_shapes`) now walks rather than only falls: from the floor,
a bottom slab's 0.5 is climbed (feet 64.5, and the walk crosses its face), a
straight stair is climbed in two halves to 65.0, a full cube and a crafted
0.65-high box still stop the walk at 0.7 with the feet at 64.0 — one pre-set
`BoxShape` height pins that the threshold is 0.6 and not "any box" — and the
same slab face taken from a body already overlapping it in mid-air stops at
0.7 with the feet still below the top, pinning the grounded gate.

The real-server check is the same `--world-shapes` scene as 14C-6 (`/setblock`
a bottom slab and a default north-facing stair in the air, `/tp` above the slab,
fall, then walk backwards into the stair), but it ends the first frame the feet
stand on the step's own top — above `shape_slab_top + 0.49`, so a part-way
climb cannot pass for one — instead of after a fixed 90 ticks. A walk that never
gets there now fails at 90 ticks with `the walk did not climb the stair's step`,
not at the 900-tick ceiling:

```
$ python3 tests/block_shapes_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 58107
  35 frames, 10 position packets sent, 49 chunks held
  slab top 0.50 above its base, walk climbed the stair to z +0.78 with feet 1.00 up
block shapes: all checks passed
```

The feet are a whole block above the stair's base — the base's own 0.5 plus the
step's 0.5 — at 0.78 into the cell, where 14C-6 ended at 0.80 with the feet at
0.50: the same contact, now climbed. Removing the `step_up` call stops the walk
at 0.80 with the feet still at 0.50. A mutant doing exactly that (the lift
reduced to zero) fails the four climb checks at 64.0 and never reaches the
step: the smoke stands at the face until the 90-tick bound and
reports `the walk did not climb the stair's step`, the `world_error` the test
fails on. It was built and run, then restored with `cp` and `cmp`. Fences, walls,
chests and the rest were still the unit cube here — 14C-8 (§2o) takes the fences
and walls. There is no step-down: gravity still handles walking off a ledge.

## 2o. Fences and walls (14C-8)

The last everyday non-cube states were still the unit cube: a fence walled off a
whole cell and a wall did too, where vanilla gives each a post and an arm per
connected side. Their *collision* shapes are not their models: the model draws a
2-px rail and stops at the cell's top, while the collision box is a 4-px arm and
stands 1.5 blocks tall — the invisible half above the rail that keeps a fence
from being jumped. `block_shape` now builds both from the state's own properties
and the same `ShapeQuery` path, so the step, a live frame and a replay all see
the same faces:

* `_fence` is a 6..10 px post (0.375..0.625) in both axes plus one 4-px arm per
  side whose `north`/`east`/`south`/`west` is `true`, each from the edge to the
  post; all 1.5 tall. A fence with no connections — which is what a bare
  `/setblock oak_fence` gives — is just its post.
* `_wall` is a 4..12 px post (0.25..0.75) while `up` is true, plus one 6-px arm
  (0.3125..0.6875) per side that is not `none`. With the post an arm stops at
  its face (4 px in from the edge); without it vanilla's arm reaches 11 px in,
  which is what keeps a post-less run of wall continuous. Both are 1.5 tall,
  and `low` and `tall` collide identically — the height is the model's
  difference, not the collision's.

The boxes come from the game's own collision data (the published 1.21.11
collision shapes, whose geometry 26.3's fence and wall models still draw), not
from the models, which is why the arms are 4 px and 6 px where the models show
2 px and 6 px and why nothing stops at 1.0. Because a wall can be a post and
four arms, `kMaxBlockBoxes` grew from 3 to 5.

The unit test does not compare box *counts* — the client splits the shape
differently from vanilla — but what the shape occupies: twelve states (a fence
with none, one, two opposite and four connections; a wall's post, low arm, tall
arm, opposite arms, four tall arms, the `up=false` empty shape and its
post-less arms) are sampled on a 1/16 grid at five heights, and every sample
must be covered exactly when one of vanilla's own boxes covers it. The two
heights at 1.4 and 1.6 pin the 1.5, and the low/tall pair pins that the two
collide alike. The walks are pinned too: into a fence post stops the 0.6-wide
box at 1.075 (the post's face 0.375 in, where a cube stopped at 0.7) and into a
wall post at 0.95 (its face 0.25 in); neither is climbed, because both are 1.5.

`block-shapes` grew a fourth block north of the stair: a stone cube whose top is
level with the stair's own top, and a fence on it. The walk that climbed the
step now continues onto the stone without another step and stops at the fence's
post, one cell further on:

```
$ python3 tests/block_shapes_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 53797
  47 frames, 14 position packets sent, 49 chunks held
  slab top 0.50 above its base, walk climbed the stair to z +0.78 with feet 1.00 up, then stopped at the fence post at z +0.93 with feet 1.00 up
block shapes: all checks passed
```

The fence's post is 6..10 px into its cell, so the walk stops 0.925 into that
cell with the feet still at the step's height — where a cube would have stopped
it at 1.3 and a shape low enough to step would have been climbed. Turning the
fence back into the cube (one `ends_with` mutation) fails four of the unit
test's fence-shape comparisons and its fence walk (the wall ones still pass,
which is what a fence-only mutation should do), and the real-server run stops at
1.3 and fails its assertion; the mutant was built and run, then the file was
restored with `cp` and `cmp`.

Fence gates, panes, chests and doors were still the unit cube at that slice;
14C-9 (§2p) takes the panes and gates.

## 2p. Panes and fence gates (14C-9)

The two thin states 14C-8 left as cubes are their own boxes now: a pane's cross
and a gate's plane. Both come from the collision shapes rather than the models
— for a pane the two agree, for a gate the model's 2-px planks sit inside a
4-px collision plane.

* `_pane` and `_bars` are `CrossCollisionBlock`: a 7..9 px post in both axes and
  a 7..9 px arm per side whose `north`/`east`/`south`/`west` is `true`, all one
  block tall. Unlike a fence there is no invisible half above the model — the
  collision is exactly the cross the model draws — so a pane is a full block
  to the 0.6 step and is not climbed. Iron and copper bars share the shape.
* `_fence_gate` is `FenceGateBlock`. Closed it is a 4-px plane across the whole
  cell, 1.5 tall (the same invisible half a fence has), thin in the axis the
  gate faces: a north or south gate is thin in z, an east or west one thin in
  x. Open it has no collision at all — `getCollisionShape` returns empty —
  so the walk goes straight through. `in_wall` changes only the
  model's height and `powered` nothing.

`kMaxBlockBoxes` is still 5: a pane's post and four arms need it; a gate is one
box.

The unit test samples the new states on the same 1/16 grid against vanilla's
boxes: a pane with no connections, one arm, opposite arms and four arms; iron
bars as the same cross; a gate's north and east planes, its `in_wall` pair
(identical to the plain gate) and its open state (empty for both facings). The
heights include 1.25, 1.4 and 1.6, which pin the pane's one block and the
gate's 1.5. The walks pin the stops: a pane's post stops the box at 1.1375 (7 px
in, minus the 0.3 half-width) with the feet unmoved — a pane is too tall to
step — and a closed gate stops it at 1.075, the same contact a fence post
makes, also unclimbed. An open gate has no boxes, so the same walk crosses its
cell.

`block-shapes` now continues after the fence: phase 4 records the fence stop,
then the loop takes the fence away with `/setblock air`, lays two stones north
and puts a glass pane on the far one. The walk goes on over them and stops at
the pane's post 0.8625 into the pane's cell; the pane is then swapped for a
default (north-facing) closed gate and the walk stops 0.925 into the gate's
cell, the centred 4-px plane where a cube would have stopped it at 1.3:

```
$ python3 tests/block_shapes_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 55665
  96 frames, 29 position packets sent, 49 chunks held
  slab top 0.50 above its base, walk climbed the stair to z +0.78 with feet 1.00 up, stopped at the fence at z +0.93, the pane at z +0.86 and the closed gate at z +0.93, feet 1.00 up
block shapes: all checks passed
```

The offsets count from each cell's far corner, the way the fence's 0.925 always
has. The pane's stop is 0.1375 short of the near face: its post's face is 7 px
in and the 0.3 half-width keeps the centre there. The gate's 0.925 is its
plane's 6-px near face minus the same half-width. Turning the pane branch back
into the cube fails five of the unit test's pane comparisons and its pane walk
(0.7, the cell face), and the real-server run never reaches the pane's stop and
reports `the walk did not stop at the pane's post`; turning the gate branch back
fails all five gate comparisons, both gate walks, and the server run stops at
1.3. Both mutants were built and run, then the file was restored with `cp` and
`cmp`.

## 2q. Doors (14C-10)

Doors were the last everyday thin state still a cube, and they are not a gate.
`DoorBlock` has one shape per horizontal direction — a 3-px plane, full height
in its cell — and never reads `half` or `powered`: the lower and upper blocks
carry the same box, so a door is one box rather than two, and redstone changes
only `open`.

* Shut, the panel stands flush against the edge *opposite* `facing`, thin in
  the facing's axis — the wiki's "a door facing east occupies the west part of
  its block": `facing=north` is z 13..16 px (against the south face),
  `facing=south` z 0..3, `facing=east` x 0..3 and `facing=west` x 13..16.
* Open, the leaf has swung a quarter turn — `facing` turned one direction
  clockwise for a `hinge=left`, counter-clockwise for a `hinge=right` — which
  puts the same plane against a perpendicular edge. Unlike a gate, an open door
  still collides: its shape is not empty, so a walk can be stopped by a door
  standing open beside it.

`kMaxBlockBoxes` stays 5; a door is one box.

The unit test samples eight states on the same 1/16 grid: the four shut
facings, the upper half (identical to the lower), both hinge directions of an
open iron door and `powered` set (which changes nothing). The 1.6 sample pins
the full-cell height and the 0.25 one that the panel starts at the floor. Two
walks pin the plane: a shut north door's panel is against the cell's far face,
so the walk passes where a cube's face would have stopped it and ends 1.5125 in
(a cube: 0.7), while an open north door's swung plane is out of a northward
walk's way, so the same walk crosses the cell.

`block-shapes` continues past the gate. The command's state parser takes only
int and bool properties — `facing` and `half` are enums it rejects — so the
scene can set one door state, `/setblock <pos> oak_door`: the default
north-facing lower half, whose panel stands against the cell's south face. The
walk has to meet that panel from its own side, so the loop removes the gate,
lays a stone under the door and one beyond it, teleports onto the far one and
walks back south:

```
$ python3 tests/block_shapes_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 59970
  115 frames, 36 position packets sent, 49 chunks held
  slab top 0.50 above its base, walk climbed the stair to z +0.78 with feet 1.00 up, stopped at the fence at z +0.93, the pane at z +0.86, the closed gate at z +0.93 and the shut door at z +0.51, feet 1.00 up
block shapes: all checks passed
```

The door's offset is 0.5125 from its cell's north corner: the panel's 0.8125
face less the 0.3 half-width, so the walk crosses the cell's boundary and stops
inside it — a cube's face at that boundary would have left the centre 0.3
outside, 0.8125 short. That is the one stop on the far side of a cell boundary.
The teleport's landing is checked as the stone's own cell rather than its
centre: the reconcile replays the ticks its history holds past the packet's
tick, and two ticks of the earlier walking input leave the player a little off
the point.

Turning the door branch back into the cube (`ends_with("_door")` mutated to a
name no state has) fails ten unit checks — the eight shape comparisons and
both walks, the shut one stopping at 0.7 — and the real-server run never
reaches its stop, reporting `the walk did not stop at the shut door's panel`
with the walk held 0.3 outside the cell. The mutant was built and run, then the
file was restored with `cp` and `cmp`.

## 2r. Chests (14C-11)

A chest is not a cube: `ChestBlock.SHAPE` is 1..15 px on both horizontal axes
and 0..14 px high, so the box is inset 1 px from every side but the floor. The
state's `facing`, `type` (single/left/right) and `waterlogged` change only the
model, and `EnderChestBlock` and `TrappedChestBlock` share the same box. It was
the last block this collision line had left as a cube, not the last non-cube in
the game: barrels, farmland, snow layers and the rest still collide as cubes.

`kMaxBlockBoxes` stays 5; a chest is one box — and so is a double chest, which
is two chest blocks, each carrying this shape.

The unit test samples the three chest kinds on the 1/16 grid against vanilla's
box (`minecraft:chest`, `minecraft:trapped_chest` and `minecraft:ender_chest`)
and walks into a chest: its near face is 1 px in, so the walk gets 1 px further
than into a cube — 0.7625 against 0.7 — and stops there. Fourteen pixels is
above the auto-step's 0.6, so the feet stay on the floor.

`block-shapes` continues past the door. The loop removes the door and stands a
chest in the cell beyond it, on the stone the door was laid on, then walks
north again from the door's stop:

```
$ python3 tests/block_shapes_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server listening on 57601
  122 frames, 37 position packets sent, 49 chunks held
  slab top 0.50 above its base, walk climbed the stair to z +0.78 with feet 1.00 up, stopped at the fence at z +0.93, the pane at z +0.86, the closed gate at z +0.93, the shut door at z +0.51 and the chest at z +1.24, feet 1.00 up
block shapes: all checks passed
```

The chest's stop is 1.2375 from its cell's north corner: its 0.9375 near face
plus the 0.3 half-width. A cube's face at the boundary would have stopped the
centre at 1.3, so the walk crosses 1 px further in — the chest's inset is what
the run measures, and its 0.875 height is why the walk is not stepped.

## 3. Evidence

```
$ python3 tests/client_window_test.py build-buffy/plusmc-client
  OK one deterministic frame: sky gradient, ground and HUD actually drawn
  OK two runs produce byte-identical images
  OK --window opens, presents two frames and exits
  OK an unusable video driver fails with a message, not a crash
  OK a malformed --size is rejected before rendering
client window: all checks passed
```

`ctest -R client-window` runs that against the release build. The full-suite
totals are recorded per slice in §3 below (the 14C-1 record is 217 tests: 214
passed and 3 gated skips; 14C-2 took the tree to 219 and 14C-3 to 223, whose
latest record is a green `-j 4` run on the Release `build-fresh` tree — 220
passed, the same 3 gated skips, 0 failed, 1485.63 s; at `-j 32` the same tree has
not gone green since, four runs losing 8, 16, 9 and 4 tests to the suite's own
start-up load, in "Four `-j 32` runs, none green" below); the ASan numbers are in
`docs/PLAN.md`'s progress note and the `convo/status_Buffy.json` snapshot.

14B-3's own evidence, on the same build:

```
$ ctest -R 'asset-cache|client-window|vanilla-assets'
1/3 Test #79: vanilla-assets ... Passed  1.12 sec
2/3 Test #80: asset-cache ...... Passed  1.12 sec
3/3 Test #111: client-window ... Passed  2.28 sec

$ python3 tests/asset_cache_test.py build-asan/plusmc-client   # ASan+UBSan
  OK prepared 22 files ... / every entry matches its digest ...
asset cache: all checks passed          (0 sanitizer reports)

$ build-asan/plusmc-client --prepare-assets --cache /tmp/asan-cache
{"ok":true,...,"files":11604,"bytes":10305065,"warnings":[]}   (0 sanitizer reports)
```

The real 26.3 install prepares 11,604 files / 10.3 MB with no warning; the
synthetic jar's cache is 22 files. `client-window` is unchanged and still passes
against the cache the first run prepares.

14B-4's evidence, on a fresh Release configure+build:

```
$ ctest --test-dir build-verify -R 'asset-atlas|asset-cache|client-window|vanilla-assets'
1/4 vanilla-assets   Passed  1.66 sec
2/4 asset-cache      Passed  1.12 sec
3/4 asset-atlas      Passed  1.11 sec
4/4 client-window    Passed  7.06 sec

$ ctest --test-dir build-verify -j 3 --timeout 900     # 211 tests
100% tests passed, 0 tests failed out of 211
   (208 passed, 3 expected skips: scene-texture-parity, mob-grid-ab, real-client-smoke)
   Total Test time 1543.63 sec

$ python3 tests/asset_atlas_test.py build-asan/plusmc-client   # ASan+UBSan
  OK 5 tiles, 4 mips: the atlas is the cache's textures, texel for texel
  OK mip 1 is the alpha-weighted 2x2 average, with no cross-tile bleed
  OK the scene's ground is textured from the cache: 1507 colours, 5 tiles
  OK the atlas drives the frame; a cache-less run still draws the checker
asset atlas: all checks passed                     (0 sanitizer reports)
```

14B-5's evidence, on a fresh out-of-tree Release build (`build-fresh`):

```
$ python3 tests/world_mesh_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  prepared 26 files into /tmp/plusmc-worldmesh-…/cache
  server listening on 51964
  49 chunks, 1176 sections, 110524 quads, 138574 triangles, 442140 pixels
      at (-12.00,65.62,-16.00)
  frame: 103680 terrain pixels, every one a cache texture x light x face shade;
      112 colours
world mesh: all checks passed

$ ctest --test-dir build-fresh -j 3 --timeout 900     # 213 tests
100% tests passed, 0 tests failed out of 213
   (210 passed; 3 expected skips: scene-texture-parity, mob-grid-ab, real-client-smoke)
   world-mesh Passed 14.41 s · asset-atlas 1.15 s · asset-cache 1.31 s · client-window 15.51 s
   Total Test time (real) = 1651.78 sec                              ctest rc=0

$ python3 tests/world_mesh_test.py build-asan/plusmc-client build-asan/src/plusmc
                                     # ASan+UBSan, abort_on_error / halt_on_error
  prepared 29 files into /var/folders/…/plusmc-worldmesh-…/cache
  server listening on 59599
  49 chunks, 1176 sections, 110524 quads, 138574 triangles, 442140 pixels
  frame: 103680 terrain pixels, every one a cache texture x light x face shade;
      112 colours
world mesh: all checks passed                    (0 sanitizer reports)

$ python3 tests/asset_atlas_test.py build-asan/plusmc-client
asset atlas: all checks passed                   (0 sanitizer reports)
```

The suite is 213 tests because 14B-6's registers landed in the same tree; 14B-4
recorded 211 (208 passed). The same counts above hold for that baseline: nothing
regressed, the three skips are the same gated ones. TSan was not run: this slice
adds no concurrency (the batch is meshed on the frame thread before the loop and
the renderer is single-threaded), so there is no new interleaving to check.

The test deletes the prepared install before the client runs, so the frame can
only come from the cache and the socket. It joins twice: `frame_stable` (two
frames of one batch, byte for byte) and the batch (quads, triangles, camera) must
match, which is the client's determinism and not the server's.

Against the real 26.3 cache (1251 tiles) the same spawn batch meshes in 113–131 ms
and draws at ~51 ms a frame at 640×360:

```
$ SDL_VIDEODRIVER=dummy plusmc-client --world --frames 3 --size 320x180 --json
  "world_chunks":25,"world_sections":600,"world_quads":118494,
  "world_triangles":140156,"world_pixels":86932,"world_ms":207.382,
  "camera":[-12,65.62,-16,0,0],"untextured":[],"world_error":""
```

A view distance of 3 against the real cache is 208,952 quads / 348,453 pixels.
`--world --frames 3` under SDL's dummy driver builds and draws the batch inside the
real frame loop, which is the same path a window takes.

Against the real 26.3 cache the atlas is 1251 tiles / 512×656 / 4 mips,
`--render-smoke` reports them in its JSON with the jar path pointing nowhere, and
`--window --scene --frames 3` under SDL's dummy driver builds and draws it in the
real window loop.

14B-5b's evidence, on the same out-of-tree Release build (`build-fresh`):

```
$ ctest -R 'client-stream|world-mesh|world-stream'
1/3 client-stream    Passed   0.05 sec
2/3 world-mesh       Passed  47.02 sec
3/3 world-stream     Passed   9.80 sec
100% tests passed, 0 tests failed out of 3

$ python3 tests/world_stream_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  prepared 29 files into …/cache
  server listening on 53933
  walked 48.0 blocks in 10.6 s: 15 chunks loaded, 15 pruned, 3 centre moves,
    5 batches, 79 columns meshed, 585 ms waiting, 49 held, 249 position packets
  cost:   277.0 ms to mesh 79 columns (3.51 ms per column), 130.7 ms per frame
          (261.3 ms for 2 frames, 60126 quads / 336720 pixels)
  frame: 115200 terrain pixels, 93 colours at (-23.70,-9.61)
world stream: all checks passed

$ ./build-asan/plusmc-client-stream-test
client stream: all checks passed
  store: insert/replace, column order, cell lookup, prune
  mesh: per-column rebuild, seam culling on arrival and unload, budget
  light: sky/void faces bake to the vanilla shade, block/stone tile

$ python3 tests/world_stream_test.py build-asan/plusmc-client build-fresh/src/plusmc
  walked 48.0 blocks in 4.8 s: 19 chunks loaded, 19 pruned, 3 centre moves,
    4 batches, 82 columns meshed, 332 ms waiting, 49 held, 249 position packets
  cost:   905.4 ms to mesh 82 columns (11.04 ms per column), 137.8 ms per frame
          (275.5 ms for 2 frames, 60126 quads / 336720 pixels)
world stream: all checks passed        (0 AddressSanitizer / UBSan reports)
```

The ASan run uses the instrumented client against the release server (this
slice's code is the client's), which is why its per-column cost is 3× the
release figure.

The full suite on that tree was **215 tests** (14B-5b added `client-stream` and
`world-stream`): 210 passed, 3 expected skips, 2 failed — and both failures were
outside the slice and both passed on re-run. `translated-entity-sync-774` ("the
villager right-click never opened a screen") had failed against a `plusmc` built
before a concurrent session's server edits landed mid-run; rebuilt, it was green
in **22.05 s**. `plugin-load` (a `/plugins` line) is the known load-flake class
this tree has hit before; alone it was green in **259.11 s**. That run's
`CTEST_RC` was 8, from those two failures and not from the slice. **Both are green
in the current record** (below), on a tree rebuilt from scratch before the run
rather than mid-run.

14C-1's evidence, on the same out-of-tree Release build (`build-fresh`), from a
full build of that tree (`BUILD_RC=0`) followed by the whole suite:

```
$ ctest --test-dir build-fresh -j 4 --timeout 900      # 217 tests
100% tests passed, 0 tests failed out of 217
   (214 passed; 3 expected skips: scene-texture-parity, mob-grid-ab,
    real-client-smoke)
   client-picking 0.06 s · client-stream 0.08 s · client-player 0.06 s
   world-mesh 12.52 s · world-stream 9.19 s · world-interact 4.70 s
   client-window 9.95 s · plugin-load 237.94 s
   translated-entity-sync-774 18.35 s · tier-b-gate 21.79 s
   Total Test time (real) = 1219.44 sec                      ctest rc=0
$ ctest --test-dir build-fresh -R \
    'client-picking|world-interact|client-stream|world-mesh|world-stream'
3/5 world-mesh      Passed  14.44 sec
4/5 world-stream    Passed   5.79 sec
5/5 world-interact  Passed   5.57 sec
100% tests passed, 0 tests failed out of 5
Total Test time (real) = 26.32 sec                     ctest rc=0

$ ./build-fresh/plusmc-client-picking-test
picks: 0.51 us per cast over 20000 casts (944 hit)
client picking: all checks passed
  pick: faces, cursor, reach, a chunk seam, the sky
  store: a cell write, a no-op, an appended palette entry, refused cells
  placement: clicked block plus the face normal

$ python3 tests/world_interact_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  prepared 29 files into …/plusmc-interact-…/cache
  server listening on 58434
  2 picks, broke minecraft:grass_block at (-12,63,-16) in 2 ms, placed
     minecraft:stone in 0 ms, 2 updates / 2 acks in 2.7 s
  frame: 115200 terrain pixels, 114 colours at (-12.00,-16.00)
world interact: all checks passed
```

Under ASan+UBSan (clang++, RelWithDebInfo, `-O1 -fsanitize=address,undefined`,
`ASAN_OPTIONS=abort_on_error=1:detect_leaks=0:detect_use_after_return=1`,
`UBSAN_OPTIONS=halt_on_error=1`) the same two, the instrumented client against
the release server:

```
$ ./build-asan/plusmc-client-picking-test
picks: 2.78 us per cast over 20000 casts (944 hit)
client picking: all checks passed

$ python3 tests/world_interact_test.py build-asan/plusmc-client build-fresh/src/plusmc
  server listening on 61336
  2 picks, broke minecraft:grass_block at (-12,63,-16) in 2 ms, placed
     minecraft:stone in 0 ms, 2 updates / 2 acks in 4.0 s
  frame: 115200 terrain pixels, 114 colours at (-12.00,-16.00)
world interact: all checks passed          (0 AddressSanitizer / UBSan reports)
```

The pick is 5.5× the release cost under instrumentation, which is the per-block
lookup's guards rather than anything the slice does per frame — it is one cast
per click. TSan was not run: this slice adds no concurrency (the pick and the
store writes run on the frame thread, and `LiveSession` was already the only
socket reader).

14C-2's evidence, the same build:

```
$ ctest --test-dir build-fresh -R 'client-entities|entity-stream'
1/2 Test #72: client-entities .......   Passed    0.01 sec
2/2 Test #90: entity-stream .........   Passed   10.08 sec
100% tests passed, 0 tests failed out of 2
Total Test time (real) =  11.50 sec

$ ./build-fresh/plusmc-client-entity-test
apply: 0.016 us per position sync over 200000 applies
client entities: all checks passed
  add: id, type, doubles, angle bytes, the uuid skipped by length
  store: spawn, re-pair, sync, remove, nearest, order
  remove: the multi-id form, and a count that outruns its body
  truncation: a cut Add Entity and sync are refused with an error

$ python3 tests/entity_stream_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server A listening on 54625 (player tracking 1 block(s))
  summoned at (8.5, -57.0, 14.5): 'Summoned 1 minecraft:pig'
  first frame written after 2.40 s; killing now
  killed: 'Removed 1 entities'
  pig: 1 spawned, 24 syncs, nearest type 101 at 6.47 blocks after 918 ms; killed
     after 1140 ms, 0 held, second frame 0 billboard(s) / 0 pixels, 3.6 s
  frame 1: 1818 entity pixels of (169, 127, 196) over 91130 terrain pixels
  frame 2: 0 entity pixels, 90901 terrain pixels
  server B listening on 54629
  player: type 159 at 12.11 blocks, 1 billboard(s), 760 pixels
  frame 3: 760 player pixels of (176, 176, 176) over 109426 terrain pixels
entity stream: all checks passed
```

Under ASan+UBSan (the 14C-1 flags), on the same tree:

```
$ ./build-asan/plusmc-client-entity-test                 # 0.016 us per sync
client entities: all checks passed
$ python3 tests/entity_stream_test.py build-asan/plusmc-client build-fresh/src/plusmc
  first frame written after 2.40 s; killing now
  pig: 1 spawned, 21 syncs, nearest type 101 at 6.47 blocks after 709 ms; killed
     after 962 ms, 0 held, second frame 0 billboard(s) / 0 pixels, 3.4 s
  frame 1: 1818 entity pixels of (169, 127, 196) over 91130 terrain pixels
  frame 2: 0 entity pixels, 90901 terrain pixels
  player: type 159 at 12.11 blocks, 1 billboard(s), 760 pixels
  frame 3: 760 player pixels of (176, 176, 176) over 109426 terrain pixels
entity stream: all checks passed          (0 AddressSanitizer / UBSan reports)
```

The pairing gate has its own A/B, from the same test and binary, changing only
the server's range (the summoner sends one `move_player_pos` in both runs):

```
$ PLUSMC_ENTITY_TEST_RANGE=48 python3 tests/entity_stream_test.py build-fresh/plusmc-client build-fresh/src/plusmc
  server A listening on 54548 (player tracking 48 block(s))
  pig: 2 spawned, 25 syncs, nearest type 101 at 6.47 blocks after 899 ms; killed
     after 30004 ms, 1 held, second frame 1 billboard(s) / 2635 pixels, 31.5 s
AssertionError: (... 'entity_spawns': 2, 'entity_held': 1, 'entity_removed_seen': False ...)

$ PLUSMC_ENTITY_TEST_RANGE=1 ...                       # the default the test runs
  server A listening on 54583 (player tracking 1 block(s))
  pig: 1 spawned, 24 syncs, nearest type 101 at 6.47 blocks after 993 ms; killed
     after 1202 ms, 0 held, second frame 0 billboard(s) / 0 pixels, 3.7 s
entity stream: all checks passed
```

At 48 the summoner's movement pairs it and the store holds two entities, so the
kill leaves one behind and the removal wait runs to its ceiling — the failure the
slow join produced by accident. At 1 the store is the pig alone.

The report names what was held, not only how many: `entity_held_types` is the
held set's network type ids in id order (taken at the same moment as
`entity_held`), so the 48-block run's leftover would have read
`'entity_held_types': [101, 159]` — the pig and the summoner — instead of a bare
count, and the text line shows it as `1 held [101]`. The test asserts the list
exactly in both phases (`[101]` for the pig, `[159]` for the peer's player), so a
second pairing fails with its own type id in the message.
`entity_held_after_removal_types` does the same for the post-kill snapshot: `[]`
when the kill really emptied the store, and the survivor's type (`[101]` in the
48-block run) when it did not. Both pairs come from one `record_held` snapshot
(the count is the list's size), so a count and its ids can never disagree. **The suite on
that tree was 219 tests**: 14C-1 added `client-picking` and
`world-interact` (the 217-test record above), and 14C-2 added `client-entities`
and `entity-stream`. The recorded run on the final tree
(`build-buffy/ctest-14c-entities-final.log`) ended **216 passed, 3 expected skips,
2 failed in 1358.93 s, `CTEST_RC=8`** — and both failures are the concurrent
session's in-flight work on the translated path, not 14C: `t1-config` (that test
file is under a 349-line edit in the same working tree) and
`translated-entity-sync-774` (*the translated join carried no set_health*). Both
reproduce in that session's own `build-verify-buffy` tree
(`neighbour-useslice.log`: `t1-config`, `t0-config` and
`translated-entity-sync-774` fail there, on their build), which is what
separates a shared-tree failure from a regression here. `wither-fight`, which hit
ctest's 900 s ceiling while two suites shared the box, passed in the next run.

Every client test passed, in that run and again in a focused re-run on the same
binaries after this slice's final trim (`ctest -R 'client-|world-mesh|world-stream|world-interact|entity-stream'`
-> 9 passed, 1 gated skip, `client-window` 8.96 s, 32.13 s total). The record
before 14C-1 was 215 (210 passed, 2 failed outside the slice, both green here),
and no check was relaxed in any of these runs.

14C-3's evidence, the same build (`BUILD_RC=0` on a full `ninja`, then the whole
suite on the 222-test tree):

```
$ ctest --test-dir build-fresh -j 3 --timeout 1800 --output-on-failure   # 222 tests
100% tests passed, 0 tests failed out of 222
   (219 passed; 3 expected skips: scene-texture-parity, mob-grid-ab,
    real-client-smoke)
   client-inventory 0.06 s · inventory-stream 8.26 s · entity-stream 9.68 s
   client-window 8.37 s · world-mesh 21.23 s · plugin-load 253.87 s
   wither-fight 28.66 s · translated-entity-sync-774 26.17 s · backup 4.89 s
   item-stack-read 0.10 s · t1-config 155.82 s
   Total Test time (real) = 1440.61 sec                      ctest rc=0

$ ctest --test-dir build-fresh -R '^backup$'   # alone: 4.43, 4.96, 5.78 s
$ ctest --test-dir build-fresh -R '^backup$'   # four at once: 5.02, 5.02, 5.13, 5.01 s
```

The same tree at `-j 4`, after the tick-driven waits were given load-sized
bounds:

```
$ ctest --test-dir build-fresh -j 4 --timeout 1800 --output-on-failure   # 222 tests
100% tests passed, 0 tests failed out of 222
   (219 passed; 3 expected skips: scene-texture-parity, mob-grid-ab,
    real-client-smoke)
   light-pool-leave 287.51 s · plugin-load 243.96 s · t1-config 184.04 s
   wither-fight 30.26 s · weather-wire 25.97 s · translated-item-visibility-774 25.07 s
   client-window 8.81 s · fire-spread-wire 7.02 s · backup 4.72 s
   Total Test time (real) = 1324.46 sec                      ctest rc=0
```

The same tree at `-j 4` once it reached 223 tests and `soak-cycles` stopped
waiting out the join burst's quiet window:

```
$ ctest --test-dir build-fresh -j 4 --timeout 1800 --output-on-failure   # 223 tests
100% tests passed, 0 tests failed out of 223
   (220 passed; 3 expected skips: scene-texture-parity, mob-grid-ab,
    real-client-smoke)
   t1-config 327.66 s · light-pool-leave 288.79 s · plugin-load 252.54 s
   breeding-scene-soak 130.93 s · worldgen-structure 127.82 s · soak-cycles 38.40 s
   weather-wire 27.96 s · translated-item-visibility-774 24.92 s · fire-spread-wire 7.12 s
   Total Test time (real) = 1485.63 sec                      ctest rc=0
```

Those two runs differ by 161.17 s of wall clock, but not by 161 s of work. The
four largest per-test moves between them are `t1-config` 184.04 -> 327.66 s
(+143.62, the reach arm), `soak-cycles` 254.9 -> 38.40 s (-216.50, the join
burst), `plugin-load` 243.96 -> 252.54 s (+8.58) and `light-pool-leave` 287.51
-> 288.79 s (+1.28), with `weather-wire` 25.97 -> 27.96 s (+1.99) the next
largest: **-61.03 s** net. At `-j 4` the total is the makespan of four slots, so
a test's delta moves it only as far as that test sits on the longest slot:
`t1-config` growing 143.6 s can lengthen the run by up to that, and the 216.5 s
`soak-cycles` no longer spends only shortens it if that test was on the path.
The largest single delta is therefore not the explanation for the difference,
and no per-test sum is.

The waits that had each cost a loaded run now end on the server's own
world-tick count rather than on elapsed time: `t1-config`'s batch after the
creative move, the batch a peer's move re-streams, and the canonical take in
`translated-item-visibility-774` all read the count (shared `TickClock` in
`tests/wire_client.py`) from the server's `--metrics-file` export and fail only
when it stops moving, so a slow suite extends the wait instead of failing it.
The `weather-wire` and `fire-spread-wire` watches keep the 300 s bound.

`entity-stream` is green in that run (9.68 s). Its earlier red was a stale
binary: the end-of-run summary overwrote the smoke's `entity_held` with the
post-kill count, and the entity slice's `if (!options.world_entities)` guard in
`window.cpp` now keeps the smoke's value. `backup` was the 221-test run's one
failure, and it was a load flake in the test's own snapshot poll, not the server:
the helper accepted any snapshot holding an `.mca` anywhere, while the drill then
opens the overworld's `r.0.0.mca`. The overworld is sharded (`r.-1.0`, `r.0.-1`,
`r.-1.-1` and `r.0.0` in that world), so a snapshot holding the neighbours but
not `r.0.0.mca` passed the poll and failed the read. The writer's order is
copy → manifest → rename, so a published snapshot is complete; the poll now
requires the same `r.0.0.mca` the drill reads. With that change the test passed
seven runs (three alone, four at once) and then **18 more under load** (three
waves of six concurrent copies alongside `world-mesh`, `entity-stream`,
`inventory-stream`, `client-window` and `player-session-smoke`, all green); it
took 4.89 s in the run above.

`item-stack-read`, registered by a concurrent session while the 221-test run was
in flight, is test #10 in this run and passes in 0.10 s. Two `-j 4` attempts on
the 222-test tree each lost one test to a load-starved wait rather than a check:
`translated-item-visibility-774` on `49b6f68` (218 passed, 3 skipped, 1 failed,
1404.72 s; alone 24.62 s) and, on this tree, `t1-config`'s 60 s wait for the
batch after the creative move (482.28 s; alone 122.63 s). Both pass in the
`-j 3` run above, and no check was relaxed in any of them. A later `-j 4` run
also lost `weather-wire`'s control spread to its own 8 s window while
`plugin-load` ran; that wait now ends on the spread or a 300 s bound, and
step 5 watches for at least what the control actually took. With those bounds,
plus the same load-sized limit on `weather-wire`'s cauldron fill and
`fire-spread-wire`'s spread watch, that `-j 4` run was green (219 passed,
3 skipped, 1324.46 s).

### The 223-test tree at `-j 32`

`item-stack-read` and `vanilla-data-guard` took the tree to 223. Two arms that
had only ever passed by timing were fixed against the server's own behaviour
first, then the whole suite ran at the width the box actually uses:

```
$ ctest --test-dir build-fresh -j 32 --output-on-failure   # 223 tests
100% tests passed, 0 tests failed out of 223
   (220 passed; 3 expected skips: scene-texture-parity, mob-grid-ab,
    real-client-smoke)
   light-pool-leave 287.05 s · plugin-load 251.00 s · t1-config 219.01 s
   breeding-scene-soak 124.93 s · wither-fight 77.63 s · backup 4.51 s
   translated-item-visibility-776 34.85 s · translated-item-visibility-774 26.39 s
   entity-stream 9.97 s · world-mesh 10.78 s · client-window 8.07 s
   item-stack-read 0.15 s
   Total Test time (real) = 1485.43 sec                      ctest rc=0
```

Both fixes were measured against what the server does, not what the test assumed:

* `t1-config`'s pickup-reach arm put its drop in mid-air. The block the break arm
  destroyed had been *placed* at `(40, 199, 7)`, so nothing was under it: the
  throw fell past the column to `y 62` (its own entity read
  `40.5, 62, 7.5`), 137 blocks below the peer that was told to walk onto it. The
  arm now replaces that floor block and stands the peer at `(40.5, 200.0, 7.5)`,
  the block top a resting item's box actually sits on; the spawn position is
  decoded from `Add Entity` and printed, so the arm shows where the drop is
  instead of guessing.
* `translated-item-visibility-776`'s canonical take is resolved on the canonical
  client's own packet clock, and the teleport that brings the player into reach
  is one of those packets. The wait used to read the `/tp` reply through
  `wait_for_chat`, which keeps only chat packets — so when the pickup and the
  reply landed in the same window the take was thrown away and the drop was gone
  before the wait began (it then spent 1213 world ticks and 164 pokes on an
  empty world). The take loop is now the only reader, sends the teleport itself,
  and reports the server's own `/tp` reply if the take never lands.

Earlier `-j 32` attempts on the same tree lost one test each to a wait, not a
check: `translated-item-visibility-776` twice (221/222 and 222/223) and
`breeding-scene-soak` once (trial 5 of 10; it passes alone in 124.98 s), before
the two fixes above.

`breeding-scene-soak`'s birth wait had the same fixed-window shape: a fed pair
got 90 s of wall clock, and trial 5 spent exactly that while the world ticked.
The wait now runs on `TickClock` against the server's `--metrics-file` export —
`BIRTH_STALL = 60 s` with no fresh tick record and no non-keep-alive packet,
and `BIRTH_TICKS = 600` as the ceiling in that same count — and a feed counts
only when the server returns the `ENTITY_EVENT_LOVE` heart burst, with one
re-list/re-feed if a heart is missing (`32c921b`, `d07f9fc`). The stall branch
was proved, not inferred: on a one-trial soak both feeds were confirmed, the
server was `SIGSTOP`ped before the wait built its clock, and the wait returned
after 60.3 s with `child=None`, `clock.stalled()` true and **0 elapsed ticks**,
printing `NO birth after 60.3s (the world clock stopped)`. The pause lasted
62 s; `SIGCONT` then resumed the server, which advanced its tick count, flushed
autosave and shut down cleanly. The trial is reported as a miss (rc 1), not a
hang, and a fed pair still out of love is `feeds refused`, not a birth failure.

### Four `-j 32` runs, none green: the suite's own load

Four full runs were made on `eb57717`, with both green-run fixes in the tree.
Every one lost tests, and the sets barely overlap. Two started with another
session's suite already on the box; the two started quiet were red as well,
because `ctest -j 32` is itself the load — it takes `load1` from 9.9 to 120 in
the first minutes, with 32 servers starting and loading their assets at once.

```
run  start load1  result                               wall        rc
1    45           212 passed,  8 failed, 3 skipped     1227.68 s   8
2    45           204 passed, 16 failed, 3 skipped     1320.28 s   8
3    10.79        211 passed,  9 failed, 3 skipped     1182.69 s   8
4     9.91        216 passed,  4 failed, 3 skipped     1153.95 s   8
```

Failures by run (everything else passed in that run; the three gated skips are
`scene-texture-parity`, `mob-grid-ab` and `real-client-smoke` in all four):

* run 1: `advancement-wire`, `double-chest`, `hostile-command`,
  `light_relight_race`, `plugin-load`, `protocol-robustness`, `raid`,
  `random-tick-wire`
* run 2: `advancement-persistence-wire`, `advancement-wire`, `client-window`,
  `consume-wire`, `content-channel`, `double-chest`, `entity-stream`,
  `explosion-fluid-wire`, `hostile-command`, `item-pickup-wire`, `metrics-file`,
  `mobs`, `protocol-robustness`, `random-tick-wire`, `t1-config`,
  `translated-item-visibility-774`
* run 3: `advancement-wire`, `double-chest`, `hostile-command`,
  `protocol-robustness`, `raid`, `random-tick-wire`, `t1-config`,
  `villager-wire`, `wither-fight`
* run 4: `advancement-wire`, `client-window`, `protocol-robustness`,
  `weather-wire`

The shapes are waits, not wrong values: `TimeoutError` in a socket read
(`t1-config`, at its join loop), `plusmc did not exit after SIGTERM` in a 10 s
close wait (`protocol-robustness`, `hostile-command`,
`advancement-persistence-wire`), `/setblock ... wrote nothing at (1, 100, 1)
(packets: [])` (`random-tick-wire`), `no block update for the chest: {}`
(`double-chest`), `the join must send update_attributes` (`raid`), `expected one
update_advancements, got 0` (`advancement-wire`), plus state assertions that
pass alone (`wither-fight`'s skull, `consume-wire`'s slot resync).

No failure is deterministic at this width. Every test that failed in any run
either passed in another full run at the same `-j 32`, or was re-run alone and
passed: `advancement-wire` and `protocol-robustness` — the only two red in all
four — pass with `double-chest`, `hostile-command` and `random-tick-wire` as a
five-test `-j 5` group in 70.42 s; `raid`, `double-chest` and
`random-tick-wire` pass in 45.42 s at `-j 3`; `t1-config` (a 476.1 s pass in run
1, a 14-21 s join timeout in runs 2-3, a 498.0 s pass in run 4) and
`translated-item-visibility-774` pass in 264.29 s together, 774 alone in
25.32 s. `translated-item-visibility-776` passed in all four (37.97, 46.72,
47.76, 43.77 s). None of these runs replaces the 1485.43 s green run; they are
why load tolerance is still open.

`advancement-wire` and `protocol-robustness`, red in every one of those runs,
have since had the same treatment the take and reach arms got. Every flush wait
now ends at a barrier pong that cannot be written before the tick which
produces the flush — the xp read ends on its own `set_score`, because the world
tick writes it and the packet clock cannot — and the robustness suite's SIGTERM
close ends on the shutdown's log progress, failing only after 60 s without a
new line. A full `-j 32` run with those waits passed both (`advancement-wire`
81.30 s, `protocol-robustness` 81.12 s) in 217 passed, 3 gated skips and 3
failed: `t0-config` (the canonical `/reply` feedback), `client-window`, and
`translated-item-visibility-776`, whose translated take named entity 4 where
phase A had seen the drop as entity 3. (CTest's own summary says "3 tests
failed out of 223", which counts the three gated skips as passed; the table
above and this line count them separately, so 217 + 3 + 3 = 223.)

## 4. What 14B still needs, in order

1. ~~**Prepared asset cache** from the client jar~~ — **done (14B-3, §2c)**:
   textures, block/item models and language files in a versioned, hash-indexed
   cache under the user's own directory, read by the frame loop instead of the
   jar.
2. ~~**Texture atlas** built from that cache, and the first textured quad replaced
   by real block textures (a 16×16 grid with mipmaps)~~ — **done (14B-4, §2d)**:
   `client/atlas.cpp` builds the grid (and, since 14B-5, grows it to hold a real
   cache's 1251 textures) with a per-tile mip chain, and the scene's ground is
   drawn from it.
3. ~~**Chunk meshing** from the 14A session's chunk batch: section palette decode
   → per-face quads with the block's texture and light, drawn with a first-person
   camera whose position comes from the server's synchronise-position packet~~ —
   **done (14B-5, §2e)**: `client/chunk_data.cpp` decodes the batch,
   `client/chunk_mesh.cpp` turns sections into face quads, `client/raster.cpp`
   draws them from the packet's camera, and `--world`/`--world-smoke` put all of
   it on the real window path. Steps 4 and 5 are done as well (§2f, §2g).
4. ~~**Input** (mouse look, WASD, jump) once there is something to look at~~ —
   **done (14B-6, §2f)**. The camera moves locally over the spawn batch.
5. ~~**Streaming world** — the batch is still a snapshot; the session ends when
   the spawn chunks do, so walking past their edge falls into unloaded air~~ —
   **done (14B-5b, §2g)**: the session stays open, the position packets move the
   server's chunk centre, and the client holds exactly the announced square,
   pruning the columns a centre move took away.
6. Then 14C (interaction, entities, inventory), 14D (presentation), 14E (mods,
   launcher packaging). 14C-1, block break/place, is done (§2h), 14C-2, the
   entity relay and its billboards, is done (§2i), 14C-3, the player's inventory
   and the hotbar, is done (§2j), and 14C-4, the container screens, is done
   (§2k), and the clicks inside a container window, the menus' own data slots
   and the drag and the gather that need a cursor are in that slice too. The
   authority for a player's position is now the server's (§2l): the client
   reconciles its own prediction against it rather than teleporting to it, and
   `LiveSession`'s packets drive that model from the frame loop. The mid-play
   teleport now has its smoke (`tests/position_reconcile_test.py`, which drives
   the loop and asks the server's `/tp` to move the player twice), and collision
   now uses a slab's and a stair's own boxes instead of one solid flag (§2m,
   `--world-shapes`), with a real-server walk into a stair's step. Auto-step is
   done too (§2n, 14C-7): a grounded walk climbs a slab or a stair's step, and
   the same server run now ends on the step's top. Fences and walls have their
   own boxes too (§2o, 14C-8): the walk continues off the step into a fence's
   post and stops at the post's face, where a cube would have stopped it at the
   cell's. Panes and fence gates have their own boxes too (§2p, 14C-9): the
   walk goes on past the fence into a pane's post and then a closed gate's
   centred plane, both inside their cells instead of at the cell faces a cube
   gives, and an open gate has no collision at all. Doors have their own boxes
   too (§2q, 14C-10): one 3-px plane per facing, full height in both halves and
   blind to `half` and `powered`, swung a quarter turn when open. The walk meets
   one from behind, where the empty 13 px before its panel let it cross a cell
   boundary a cube would have stopped it at. Chests have their own boxes too
   (§2r, 14C-11): vanilla's 14-px box, inset 1 px from every side but the floor,
   which lets the walk continue 1 px past a cube's face and is too tall for the
   step. Barrels and the rest are still cubes.

The server-side registry half of `docs/PHASE12.md` lands with step 3, when there
is something that draws it.
