# Building +MC on Linux: what the first real Linux run found

`docs/PLAN.md` §3.5 makes Linux a first-class secondary platform and puts Phase 5
scale/ops validation there first, but until this run **no test in this repo had
ever executed on Linux** and `metrics.cpp`'s `/proc/self/statm` branch had never
run. This is what a first real gcc/Linux build costs: six source changes, one of
them a workaround for a compiler bug — and the suite results are at the bottom.

The run was a headless Ubuntu 24.04 VM (QEMU + `hvf`, 2 vCPU, 4 GB RAM) sharing
the checkout, with **no root**: zlib and OpenSSL come from their distro packages,
unpacked under `$HOME` and pointed at with `-isystem`/`CMAKE_PREFIX_PATH`.

## What did not compile, and why

Everything here is invisible to clang/libc++ (the macOS reference build) and hard
under gcc/libstdc++, because libc++ pulls these declarations in transitively and
libstdc++ does not.

| File | Symptom under gcc | Fix |
| --- | --- | --- |
| `tests/enchant_test.cpp` | `'binary_search' is not a member of 'std'` | `#include <algorithm>` |
| `tests/fire_test.cpp` | `'min' is not a member of 'std'` | `#include <algorithm>` |
| `src/world/anvil.cpp` | `'min' is not a member of 'std'` | `#include <algorithm>` |
| `src/world/trade.cpp` | `'make_shared' is not a member of 'std'` | `#include <memory>` |
| `src/server/session.cpp:237` | **`internal compiler error: in gimplify_var_or_parm_decl`** | see below |
| `src/main.cpp:40` | `'namespace log = mc::mc::log;' redeclared as different kind of entity` | rename the alias: **not yet fixed, see below** |

The first four are ordinary include hygiene: the header was working by accident
through a transitive include. The fifth is not our bug, but our code has to work
around it.

## The gcc 13 ICE, reduced

`gcc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`, `-O3 -DNDEBUG -std=c++20`, on
`src/server/session.cpp`:

```
src/server/session.cpp:15575:40: internal compiler error: in gimplify_var_or_parm_decl, at gimplify.cc:3059
```

What it is **not** (each ruled out by experiment, not by reading):

- **not** the designated initializer `Player me{...}` — rewriting it as
  `Player me{};` plus assignments moves the crash to `me{}` and keeps it;
- **not** the shape or size of `Player` (43 members including `std::weak_ptr`,
  `std::unordered_set`, `std::set`, `std::optional` members) — a synthetic struct
  with the same member types compiles clean;
- **not** the position of the construction in `run_play` — moving it to the top of
  the function keeps the ICE.

It reduces to a five-member struct and **one line**:

```cpp
#include <vector>

struct Item {                 // any non-trivial class element type
  std::vector<int> v;
};

struct Player {
  Item armor[4]{};            // <-- the trigger
};

Player construct() {
  Player me{};                // <-- the aggregate brace-init that reaches it
  return me;
}
```

The trigger is a **C array of class type carrying a brace default member
initializer**, reached by brace-initializing the enclosing aggregate. The
spellings gcc accepts, all of which were compiled on the VM:

| Member declaration | gcc 13.3 |
| --- | --- |
| `Item armor[4]{};` | **ICE** |
| `Item armor[4] = {};` | **ICE** |
| `Item armor[kArmorSlots]{};` | **ICE** |
| `Item armor[4];` | ok |
| `std::array<Item, 4> armor{};` | ok |
| `Item armor{};` (scalar) | ok |
| `int armor[4]{};` (trivial element) | ok |
| `std::vector<Item> armor{};` | ok |

### The fix, and why it is semantics-preserving

`src/server/session.cpp:237` lost its `{}`:

```cpp
mc::world::ItemStack armor[mc::world::kArmorSlots];
```

For a **class-typed** array, default-initialization and value-initialization both
run each element's default constructor, so the `{}` was redundant: `ItemStack`
carries its own member initializers (`item = kAirItemId`, `count = 0`, …) and its
implicit default constructor applies them either way. That matters because
`Player` is also **default**-initialized (not brace-initialized) at two sites —
`Player player;` and `Player self;` — which the `{}` on the array did not affect
and this change does not either. The local mirror of the same array in the same
file, `mc::world::ItemStack sent_armor[mc::world::kArmorSlots];`, is already
spelled this way. A comment at the declaration records the reason so the braces
are not "restored" later.

This is the **only** instance of that member shape in the tree (`grep` over
`src/`, `tests/`, `tools/`, `bench/`); the other brace-initialized arrays are
`uint8_t[16]{}` — trivial element type, which gcc accepts.

Verified: the real 16.5k-line `session.cpp` compiles under gcc 13.3 at `-O3` with
the workspace's own flags (`rc=0`, 0 errors) after the change, and clang still
compiles it on macOS. A search of GCC Bugzilla found no PR matching this exact
reproducer (the nearest symptom-level hits, PR c/117212 and PR c++/108773, could
not be matched to it), so this is worth filing upstream with the snippet above.

## A global `log` alias collides with glibc's `log()`

`src/main.cpp:40` aliases the logging namespace at global scope:

```cpp
namespace log = mc::log;
```

libc++ (macOS) does not export the C math functions at global scope, so this is
fine there. glibc's `<cmath>` does export them, so on Linux the alias collides
with `double log(double)`:

```
src/main.cpp:40:24: error: ‘namespace log = mc::mc::log;’ redeclared as different kind of entity
  In file included from /usr/include/features.h:502,
                   from .../c++/13/bits/os_defines.h:39,
```

(The `mc::mc::log` in that message is gcc's diagnostic rendering, not the source:
the file on disk, its md5, and the preprocessor all agree the declaration is
`namespace log = mc::log;`. Reproduced standalone:)

```cpp
#include <cmath>
namespace mc { namespace log { inline void info(const char*) {} } }
namespace log = mc::log;   // gcc: error; rename it and gcc is happy
```

**Fixed** (on the owner's instruction, after the file's own session was idle for
~40 minutes): the alias is now `namespace logging = mc::log;`, with its 64 call
sites renamed and qualified `mc::log::set_level` calls deliberately left alone.
The rename is the *whole* fix. A copy of the real file renamed this way compiled
under gcc 13.3 at `-O3` with rc=0 and zero errors before the edit was made, and
the edit itself was re-verified against the file's *later* revision (which had
grown by ~700 lines of other work in the meantime): `ninja` rebuilt
`src/main.cpp.o` and linked `src/plusmc` with rc=0 and zero errors.

## Reproducing the environment

Headless Ubuntu cloud image, 2 vCPU, no root:

```sh
qemu-system-x86_64 -machine q35,accel=hvf -cpu host -smp 2 -m 4096 \
  -drive file=disk.qcow2,if=virtio,format=qcow2 \
  -device virtio-net-pci,netdev=n0 -netdev user,id=n0,hostfwd=tcp::2222-:22 \
  -display none -serial file:serial.log -daemonize
```

Dependencies without root — unpack the `.deb`s, keep the paths:

```sh
dpkg -x zlib1g-dev_*.deb  ~/zlib      # -isystem ~/zlib/usr/include
dpkg -x libssl-dev_*.deb  ~/ssl       # -isystem ~/ssl/usr/include
```

**Gotcha**: Ubuntu's OpenSSL headers are split across two directories. `libssl-dev`
puts `configuration.h` and `opensslconf.h` under
`usr/include/x86_64-linux-gnu/openssl/`, so a single `-isystem ~/ssl/usr/include`
fails with `openssl/opensslconf.h: No such file or directory`. Merge that
directory into the prefix (or add it as a second `-isystem`).

Then the ordinary CMake configure with `-DOPENSSL_ROOT_DIR` / `CMAKE_PREFIX_PATH`
pointing at the two prefixes, and `ninja -k 0` — `-k 0` matters, because the
point of the first run is to collect every gcc-only error in one pass instead of
one per run.

**Sizing note**: `session.cpp` alone needs several minutes at `-O3` on 2 vCPU, and
a single `cc1plus` on it holds well over a gigabyte, so keep the number of big
TUs in flight low (two or three at once is what made a first pass look stalled).
Give the guest 6 GB rather than 4 if it has to build the whole suite — not
because anything crashed (see the note below), but because the headroom is cheap
here and `cc1plus` on the largest TU routinely passes a gigabyte.

**A caution about reading the guest's state**: two losses in this work looked
like guest instability and were not. A build that vanished mid-run had been
killed by *my own* `qemu` restart (the boot list, `journalctl --list-boots`,
shows the guest booting only when the VM is started), and probe logs that
"disappeared" from `/tmp` were never written to those names — a mis-quoted shell
loop had failed to export its loop variable. Check `journalctl --list-boots` and
`free -m` before concluding a guest rebooted; `~/.bash_history`-free one-off
compiles leave no other trace.

## The Linux build is green, and the suite has run

The build completes: `src/plusmc` (9.4 MB) and 55 test binaries link, 112 ctest
tests are registered, and no TU ICEs. **The first suite run passed 106 of 112 on
Linux** (1028 s of wall clock, one ctest process). All six have since been run
to ground; the two sections below are the diagnoses, the fixes and the re-runs.

| Test | First Linux run | After | What it was |
| --- | --- | --- | --- |
| `worldgen` | 4480/151571 checks fail | **passes** 151571/151571 | one shared-generator draw order gcc resolves the other way |
| `worldgen-feature` | fails (`rooms_seen` 1, want 2) | **passes** 281 checks | five more sites of the same rule |
| `worldgen-wire` | 119/98304 cells | **passes** | inherited from the noise stage |
| `item-pickup-wire` | fails alone | **passes** 6/6 | the read window closed between the take and the menu resync |
| `tier-b-gate` | fails at step 10 | **passes** 4/4 (19 s) | step 9's own water flooded the world for the rest of the session |
| `mob-roster` | fails packed, passes alone | **passes** 2/2 | the same read-window race, at the summon reply |
| `breeding-wire` | fails packed, passed alone | **fails on macOS too** | a tree-wide regression, not this work |

(`metrics-file` failed on the first run only because my sync had not carried
`docs/` over; with `docs/metrics.schema.json` present it passes. My sync helper
now force-touches every file that changed since its stamp — `tar` preserves the
*host* mtime, so a sibling's edit can otherwise arrive older than the object the
guest already built from it, and ninja links the stale object. That is exactly
how `release_free_pages` went undefined.)

### The worldgen divergence: unspecified argument evaluation order

**Named and fixed.** The port was reading a different aquifer centre under gcc
than under clang, and the cause is a C++ rule rather than an arithmetic one.

A probe outside the checkout (`~/plusmc-vm/wg_probe.cpp`, linked against the
already-built `libplusmc-core.a` on each side) replays
`WgNoiseChunk::fill_chunk`'s loop verbatim to chunk (0,0) block (6,26,15) — one
of the 119 cells the fixture reports — and prints, in hex float, the fill
loop's own interpolated density, the aquifer's four noise inputs, the four
nearest centres with their distances, each centre's `FluidStatus`, the three
pressure reads, the final `compute_substance` answer, and the code the real
`fill_chunk` produced on a second instance as ground truth.

Everything upstream matched to the bit on both compilers — the interpolated
density, `aquifer.barrier`, `floodedness`, `spread`, `lava`, `global_fluid`,
`skip_sampling_above_y`, and every noise primitive. The **distances** were the
first difference: `nearest[0].index` was 88 on both sides, with distance 35 on
clang and 49 on gcc. Decoding the cached centre showed the guest's location had
its **x and z draws swapped** — and the same swap on all twelve candidates.

The site is `WgAquifer::compute_substance`'s centre draw
([src/world/worldgen_chunk.cpp](src/world/worldgen_chunk.cpp)), which was
written as

```cpp
location = pack_block_pos(from_grid_x(spaced_grid_x, random.next_int(kGridXSamples)),
                          from_grid_y(spaced_grid_y, random.next_int(kGridYSamples)),
                          from_grid_z(spaced_grid_z, random.next_int(kGridZSamples)));
```

Those three `next_int` calls advance **one shared generator**, so which draw
lands in which parameter depends on the order the compiler evaluates the
argument list — which C++ leaves unspecified. Clang runs it left to right, gcc
right to left. A five-line reproducer of the rule itself, compiled on both
sides at `-O0` *and* `-O2`, prints `123` under clang and `321` under gcc, so
this is **unspecified evaluation order — undefined behaviour in the
"compiler's choice, and it is observable" sense — not a miscompiled constant,
and not a gcc bug.** Java, which the port reproduces, orders those calls left to
right, so left-to-right is both the faithful order and the fixed one.

The fix pulls each draw into its own statement. It is the only worldgen edit
needed for this: `worldgen`, `worldgen-feature` and `worldgen-wire` all pass on
Linux afterwards, the host still passes `151571/151571` and `281` checks, and
the four surface fixtures' mismatch counts were inherited from the noise stage
(`surface_seed42_c0_0` at 119/98304 is exactly `noise_seed42_c0_0`'s 119), so
they went with it.

**Re-measured from the source line itself.** The divergence can be reproduced
without touching the checkout: a copy of `worldgen_chunk.cpp` with only that
hunk reverted (`~/plusmc-vm/worldgen_chunk_prefix.cpp`), compiled at the build's
own `-O3 -DNDEBUG` on each side and linked *ahead of* the already-built archive
(so the linker takes its `compute_substance` instead of the archive's), gives two
answers from the same text at the failing cell — chunk (0,0) block (6,26,15),
whose nearest centre is grid (0,2,1). The dumps are
`probe_prefix_clang.txt` / `probe_prefix_gcc.txt` beside it, and everything
upstream of the centre draw — interpolated density, barrier, floodedness,
spread, lava, global fluid — is identical in the two; the first differing line
is `nearest[0].distance`:

| Pre-fix TU built by | centre | distance | `real_fill` at the cell |
| --- | --- | --- | --- |
| clang 13, `-O3` | (1,29,16) | 35 | stone |
| gcc 13.3, `-O3` | (0,29,17) | 49 | water |

The generator's three draws are `1,5,0`. Clang assigns them left to right
(x←1, y←5, z←0, so x offset 1 and z offset 0); gcc assigns them right to left
(x←0, z←1) — exactly the **swap** of the x and z offsets, and the distance 49
the fixture reported. The
five-line ordering reproducer (`~/plusmc-vm/eval_order.cpp`) prints `123` under
clang and `321` under gcc at **`-O0`, `-O2` and `-O3` alike**, so this is not an
optimiser miscompilation: `321` is a legal reading of the same expression, and
it is the compiler's choice of evaluation order, not a wrong constant. In
standard terms C++ leaves function-argument evaluation *unspecified* (C++17
even makes it indeterminately sequenced rather than unsequenced); here the
choice is observable because the arguments share a stateful generator — the
"undefined behaviour, the compiler is free to pick" bucket, **not a miscompiled
constant**. The fixed build makes both compilers print the identical 54-line
probe dump, byte for byte.

One detail worth keeping: the probe itself had the same bug in its own report.
Its `draw=` column re-drew the three values inside one `printf` argument list,
and before that was sequenced it printed x/z swapped on the guest while every
*computed* field — interpolated density, the four noise inputs, centres,
distances, statuses, pressures, `compute_substance` — already matched. A probe
for this rule has to obey it.

The same rule appears nine times in the tree (`grep` will not find the aquifer's
— its three draws are on three separate lines). A scan that groups every draw by
its innermost enclosing expression (`~/plusmc-vm/scan_rng_order.py`) reports
eight more, and two of those are load-bearing:

- `worldgen_feature.cpp` × 5 — `scattered_offset`'s `next_float() - next_float()`
  (the operand order flips the sign under gcc), the block pile's
  `roll * 10 - roll * 6`, seagrass's `nextInt(8) - nextInt(8)` pair per axis,
  `tree_height`'s two draws, and `InSquarePlacement`'s two draws inside one
  braced initialiser. With those sequenced, `worldgen-feature` passes on Linux
  (281 checks, 3442 changed cells, 2 monster rooms) and on the host.
- `mob_spawn.cpp` × 2 — the spawn walk's two draws per axis, same shape. The
  3712-row golden spawn replay passes on both platforms afterwards.

All eight now follow the host's order, so no fixture or golden file moved.

### The two failures that were not load: both are drain-window races

`item-pickup-wire` and `tier-b-gate` were the pair that failed with the machine
to itself. Neither is a Linux behaviour difference in the server; both are the
*test* attributing a packet to the wrong read window, and both are now fixed and
verified.

**`item-pickup-wire`** failed at `no player-menu container_set_content arrived
after the take`. A diagnostic copy of the test
(`~/plusmc-vm/ip_diag.py`) showed the take window holding two packets (0x23 and
0x7C) and the very next window holding one — a correct `container_set_content`,
window 0, 46 slots, hotbar 0 carrying two dirt. The server sends the take and
the menu resync back to back in one tick (`drain_item_pickups`, then
`send_container_content`); the client's window closes at the first gap in the
conversation, so on a 2-vCPU guest the window can end between the two frames.
Measured: **3 of 6 failing on the guest, 6 of 6 passing on the host**, always at
that assertion. The test now keeps ticking until the menu resync arrives — the
assertion itself is unchanged — and runs **6 of 6** on the guest and 3 of 3 on
the host.

**`tier-b-gate`** failed at step 10, `a powered piston must extend`. A
transcript of the failing run (`PLUSMC_TRANSCRIPT_DIR`, bucketed by second)
showed step 9's own water starting a cascade: 2,682 block updates in the step's
second and 1,000–8,700 in every second after it, 45,416 distinct cells at a
median of two writes each, right through to shutdown. The two sources were
placed **in the open air beside** the 7×7 platform — which is a slab over a flat
world's void — so they fall ~60 blocks and pool on the world floor. Steps 10+
then assert inside that torrent: the piston's `/setblock` went out at t=10.2 s
and the server did not answer it until t=29.8 s, past the step's 20 s poll. With
the water step skipped entirely the whole test passed, which is what identified
it. The step now places the two sources in a walled one-cell basin *on* the
platform, with exactly one open cell to reach; it still asserts a spread into a
neighbour (the assertion has teeth — it failed when the sources were placed in
the wrong order and nothing spread), and the cascade is gone. **4 of 4 runs pass
on the guest** (19 s each, against >90 s while the flood ran) and 2 of 2 on the
host.

The same race accounts for `mob-roster`, which was red on the guest in three
consecutive runs at `minecraft:<mob>: ''` — an empty reply. A transcript of a
failing run holds the missing `Summoned 1 minecraft:ghast` line, so the reply
was sent and the test's 3 s pump window had returned without it: its stop
condition waited for the entity packets but not for the command's own chat,
where its sibling `despawn` waits for both. With the reply added to the
condition, `mob-roster` passes 2 of 2 on the guest and on the host.

### Re-verified on a fresh boot

After a VM restart the whole chain was re-run rather than trusted: full guest
build (131/131 targets, 5 min), `worldgen` + `worldgen-feature` +
`worldgen-wire` **3/3 pass** (23 s), the probe dump byte-identical across the
two compilers (54 lines, `diff` empty), `item-pickup-wire` **6/6 pass** (6–16 s
each) and `tier-b-gate` **2/2 pass** (19.0 s and 19.1 s), with `ctest -V`
showing `[ 9] fluids: a water source spread to a neighbour cell` and
`[10] pistons: a powered piston extended` actually executing. The host passes
both again too (19.5 s / 18.2 s), so the test edits cost the reference platform
nothing. `breeding-wire`, re-measured at the same time, now passes on the host
(74 s) but is **flaky on the guest** — 1 pass in 3 runs — and is noted below.

## Still open

- `breeding-wire` was the red test on **both** platforms at the previous
  revision (host: `the goal's own scan range is eight blocks: 8.42`). A fix
  landed elsewhere in the tree since; on the host it now **passes** (74 s), but
  on the guest it is **intermittent — 1 pass in 3 runs** (63 s, 82 s, 111 s),
  failing one of two ways at the child's walk:
  `the child never came within scan of eid 12: 14.40 blocks` or
  `the child must live in the nearer parent's three-block ball: it got 6.38
  blocks from eid 2 (mean 3.56)`. Both readings are of the same tick-by-tick
  approach on a guest whose runs take 1.5–2x the host's wall clock, so the first
  thing to check is the same cadence/window class as the two fixes above — but
  it is **not diagnosed here** and is not part of them.
- The Linux soak that would finally execute `metrics.cpp`'s `/proc/self/statm`
  branch — the reason this VM exists — is still not run.
- The upstream gcc 13 bug report, with the ICE snippet above.
- `docs/WINDOWS_PORT.md` is the sibling document for the third platform.
