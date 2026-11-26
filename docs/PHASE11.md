# Phase 11 — Hardening → 1.0

**Status: closed, with two named owner items (packaging and the data-refresh
upgrade story, §6 and §7).** Three slices landed: the serverbound chat/command
bound (§2), the deterministic robustness suite (§3), and the sanitizer + fuzz +
soak pass (§4). The sanitizer pass found no server defect; the defects it did
find were in this project's own test harnesses and are fixed (§5). Every claim
below carries the command that produces it.

The phase's definition of done is `docs/PLAN.md` §11: a full fuzz/security pass,
a crash/leak soak, documentation, packaging, and an upgrade story across data
refreshes — 1.0 meaning §3.1's gate (Tier A + Tier B green, Tier C ≥ 90 %
measured). The gate is measured here and green (`ctest -L tier-a`,
`tier-b-gate`, `tier-coverage`).

## 1. What the phase covers

| # | Slice | Artifact | Evidence |
|---|---|---|---|
| 1 | Serverbound chat/command bounds | `tests/hostile_command_test.py` (CTest `hostile-command`) | §2 |
| 2 | Deterministic robustness suite | `tests/protocol_robustness_test.py` (CTest `protocol-robustness`) | §3 |
| 3 | ASan/UBSan build, fuzz target, soak | `fuzz/frame_reader_fuzz.cpp` + corpus, `tests/soak_cycles_test.py` (CTest `soak-cycles`, `fuzz-frame`) | §4 |

## 2. Slice 1 — serverbound chat and command strings are bounded

The security pass found a real amplification hole on the canonical play path:
the 256-character bound on a serverbound chat message was applied **after** a
`/`-prefixed message had been routed to the command dispatcher, and the two
dedicated command packets (0x07, 0x08) had no bound at all — while an unknown
command is echoed back to its sender as `Unknown command '/<everything>'`. One
frame at the 8 MiB frame cap became a reply of the same order.

Vanilla's 256-character bound now applies before anything else on all three
packets: a debug-level drop, no reply, and no info-level log flood. The live test
sends a 400 000-character string on 0x07, 0x08 and 0x09 and requires no SystemChat
over 4 KiB and no echo, then `/time` and ordinary chat on the same connection.

## 3. Slice 2 — the deterministic robustness suite

`ctest -R protocol-robustness` (37–96 s depending on how loaded the development
box is; its ceiling is a hang backstop, see the note after the list): 69
serverbound play ids × 6 seeded bodies
(fixed seed `0x5EED`), 11 attacker-controlled slot/entity/block/window cases,
oversized string lengths and a real 1 MiB message, eight malformed frames (zero
length, past the cap, `dataLength` 0/high/low, corrupt zlib, a 64 MiB
decompression bomb, a body truncated mid-frame), play ids in status and login,
empty/over-long names, protocol 1, duplicated and out-of-order
teleport/keep-alive/pong acks and NaN/Inf moves — then a fresh join and `/time`.
It found no server defect: every probe targets a bound that already exists
(`read_frame`'s cap/chunked reads/bounded inflate, `Reader::string`'s `remaining`,
`ItemRegistry::by_id`, `Inventory::valid`, the finite/±30 000 000 clamps).

The pass's whole-run ceiling (`TOTAL_BUDGET`, once 150 s) is a hang backstop, not
a performance gate: every hostile case already has its own 4 s deadline and every
reply read the harness's own, so a case that blocks fails by name. On a loaded
box the pass legitimately costs minutes — 316 s inside a full 209-test run while
two other builds saturated the CPUs, with every functional check printing PASS —
so the 150 s ceiling was reporting the machine, not the server. It is 600 s now:
more than six times the solo pass, still bounded, and only a genuine hang reaches
it. No functional assertion changed (same cases, same 4 s per-case deadline, same
`REPLY_BOUND`).

## 4. Slice 3 — sanitizer build, fuzz target, soak

### 4.1 The sanitizer build

```sh
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DPLUSMC_BUILD_FUZZERS=ON -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
      -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --target plusmc plusmc-wasm plusmc-wasm-adapt \
      plusmc-bridge-plan fuzz-frame-standalone -j8      # 16/16, RC=0, zero errors
```

Apple clang 13.0.0 (x86_64-apple-darwin20.6.0). Every ctest group was then run
with `ASAN_OPTIONS=abort_on_error=1:detect_leaks=0` and
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`, so an out-of-bounds access,
a use-after-free or **any** UBSan diagnostic aborts the server and fails the
test. All green:

| Group | Result |
|---|---|
| t0-config, t1-config, status-t1 | 1/1 each |
| wasm | 6/6 |
| neighbour | 6/6 |
| tier-a-gate, tier-b-gate, tier-coverage | 3/3 |
| commands | 1/1 (the cross-session windows are sanitizer-scaled; see §5) |
| hostile-command, protocol-robustness | 1/1 each |
| bridge-loader, bridge-startup | 1/1 each |
| fuzz-frame | 1/1 |

### 4.2 The fuzz target (and why not libFuzzer)

libFuzzer cannot link on this toolchain, and the attempt proves it:

```sh
printf 'extern "C" int LLVMFuzzerTestOneInput(const unsigned char*d, unsigned long s){return 0;}\n' > f.cpp
clang++ -fsanitize=fuzzer -o f f.cpp
# ld: file not found: /Library/Developer/CommandLineTools/usr/lib/clang/13.0.0/lib/darwin/libclang_rt.fuzzer_osx.a
# clang: error: linker command failed with exit code 1
```

CMake's `PLUSMC_HAS_LIBFUZZER` probe reports the same at configure time
(`-- fuzz: compiler cannot link -fsanitize=fuzzer; building fuzz-frame-standalone only`),
which is why `fuzz/CMakeLists.txt` has always shipped the deterministic
standalone driver. This slice extended that target and corpus:

- **Dispatch entry**: every parsed frame's first VarInt is now resolved through
  `serverbound_packet` for all five states; a resolved id must name its packet.
- **Corpus directory**: the driver accepts a directory and reads it in sorted
  order, so the committed corpus is the whole input.
- **Five new seeds** in `fuzz/corpus/frame_reader/`: `17_compressed_bomb` (a
  stream inflating to 64 MiB behind an 8 MiB `dataLength`), `18_raw_data_length_zero`
  (the legal under-threshold branch), `19_oversized_string_length`,
  `20_frame_length_past_cap`, `21_varint_continuation_run`.

The bounded run, under ASan+UBSan:

```sh
cd build-asan && ASAN_OPTIONS=abort_on_error=1:detect_leaks=0 \
  UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ./fuzz/fuzz-frame-standalone ../fuzz/corpus/frame_reader --iters 30000 --seed 51966
# corpus files: 21, iters: 30000, max-len: 4096, seed: 51966
# done: 30000 inputs, no crashes
# RC=0
```

`ctest -R fuzz-frame` is the per-sweep form: 3000 iterations at the same seed,
~19 s, CTest timeout 180 s.

### 4.3 The soak

`tests/soak_cycles_test.py` builds `--cycles` sessions, each a real join, a
`/time` reply that must arrive, a chat message, then a leave whose log line is
waited for before the server's RSS is sampled. Verdict is growth against the
post-warm-up sample, not an absolute figure.

```sh
python3 tests/soak_cycles_test.py build-buffy/src/plusmc data/vanilla --cycles 30
# cycle 0: 29 MiB ... cycle 29: 37 MiB
# baseline 29 MiB, peak growth 11 MiB, final growth 7 MiB over 30 cycles
# PASS 30 join/play/disconnect cycles, no abort, no unbounded growth
```

The resident set rises for the first few sessions (generation pool, page cache,
command tree) and then oscillates in a 37-40 MiB band for the remaining two
dozen cycles: no leak. Under the sanitizer build the same test with ASan's
quarantine bounded:

```sh
ASAN_OPTIONS=abort_on_error=1:detect_leaks=0:quarantine_size_mb=64:\
thread_local_quarantine_size_kb=1024 \
  python3 tests/soak_cycles_test.py build-asan/src/plusmc data/vanilla \
          --cycles 20 --max-growth-kb 262144
# baseline 202 MiB ... final growth 101 MiB over 20 cycles, plateau 297-304 MiB
# PASS 20 join/play/disconnect cycles, no abort, no unbounded growth
```

That plateau is ASan's shadow memory plus redzones, not live data: with the
default 256 MiB quarantine the same run climbs to ~712 MiB in 10 cycles, which
is exactly what a quarantine does, and it is why the leak verdict is taken from
the release binary (LeakSanitizer is not supported on Darwin — see §7).

## 5. What the pass changed (and what it did not)

No server defect was found, so no server code was changed for this pass.

Three defects **in this project's test harnesses** were exposed once the suites
ran against a sanitizer build an order of magnitude slower, and all are fixed:

- `tests/commands_test.py`: `suggest()` judged the tab-completion reply against a
  single quiet-window drain (which ends at the first gap, not the timeout), so a
  slow server looked like "no reply". It now waits against a deadline.
- `tests/hostile_command_test.py`: it began its hostile frames before the join
  burst had drained and then waited one fixed window for `/time`. It now settles
  the burst and waits for the reply on a deadline, like the robustness suite.
- `tests/commands_test.py` again, for the teleport steps: a pending `/tpa`
  request expires in three seconds by design, and the old flow pumped a fixed
  window twice before accepting, so an instrumented server outlived the request
  ("No pending teleport request"). The steps now wait for the target's
  notification and accept or deny immediately (`pump_until`), and the pump window
  is scaled when `ASAN_OPTIONS` is set so a release run keeps its timing.

One false alarm is recorded for honesty: the first sanitizer run failed
`commands` on `/tags BLOCKS`. That binary had been linked before the concurrent
editor's latest change to the tag lookup; after relinking from the current
source the same test passes. Nothing was changed to make it pass.

## 6. Packaging — options and recommendation

| Option | Contents | Trade-off |
|---|---|---|
| **A. Source only (current)** | `cmake` + Ninja build; vanilla data extracted locally with `tools/vanilla-data` | No redistribution question, but nobody can "just run" it |
| **B. Per-platform archive (recommended)** | `plusmc-<server-version>-<data-release>-<os>-<arch>.tar.gz`: the binary, the data extract it was built against, a default config, `LICENSE`, `THIRD-PARTY-NOTICES` | Needs an owner decision on redistributing Mojang-derived data and a target platform list |
| C. OS packages / container image | Homebrew formula, apt, `ghcr.io` image | Defer until B exists: it needs a maintainer and a release cadence |

**Recommendation: B**, with `server version + data release` in the file name so a
build never silently pairs with the wrong data, and A kept as the supported
developer path. It cannot be built today without the owner's answer on data
redistribution — the tree has no licence text for the extracted data, and
shipping it is a legal decision, not an engineering one.

## 7. Data-refresh upgrade story — options and recommendation

Worlds are Anvil and already carry a key: `level.dat` and each chunk record a
`DataVersion` (5023 for 26.3), written by `src/world/anvil.cpp` and
`src/world/chunk.cpp`.

| Option | Behaviour | Trade-off |
|---|---|---|
| **A. Refuse on mismatch (recommended now)** | At open, compare the world's `DataVersion` with the build's; refuse with a message naming both | Safe and explicit; forces a deliberate upgrade step |
| B. Migrate on open | Remap block/item ids from the old release to the new | Correct long-term answer, but needs both extracts, a mapping and a fixture world per release — neither exists |
| C. Best-effort load | Unknown ids become air | Rejected: silent corruption of saved worlds |

**Recommendation: A now, B when a second data release actually ships** (keep both
extracts side by side and a world saved under the older one as a test fixture).
Neither is implemented in this pass: with one data release there is nothing to
migrate *from*, and writing the refusal without a second release to test against
would be an untestable rule.

## 8. Remaining owner items

| Item | State | Exact blocker / owner instruction |
|---|---|---|
| libFuzzer in CI | Implemented as the deterministic standalone target; the real runtime cannot link here | On a Linux CI runner: `cmake -B build-fuzz -DPLUSMC_BUILD_FUZZERS=ON -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_FLAGS="-fsanitize=fuzzer,address,undefined"` then `./build-fuzz/fuzz/fuzz-frame-reader fuzz/corpus/frame_reader -max_total_time=60 -seed=51966`. CMake adds that target automatically when the probe passes. |
| LeakSanitizer soak | Not available on Darwin (ASan here has no leak detector); RSS soak passes on both builds | On Linux: run `ctest -R soak-cycles` with `ASAN_OPTIONS=detect_leaks=1:abort_on_error=1` against an ASan build; the process exit code then carries the leak verdict. |
| Packaging | Options written, recommendation made | Owner decision: data redistribution terms + target platform list (§6). |
| Data-refresh upgrade | Options written, recommendation made | Owner decision: policy (§7); implementation needs a second extracted release and a fixture world. |

## 9. Commands

```sh
# Phase 11 suites, release build.
ctest -R 'hostile-command|protocol-robustness|soak-cycles' --output-on-failure

# Sanitizer build + fuzz + soak (see §4 for the exact flags).
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DPLUSMC_BUILD_FUZZERS=ON -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --target plusmc fuzz-frame-standalone -j8
ASAN_OPTIONS=abort_on_error=1:detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
  ./build-asan/fuzz/fuzz-frame-standalone fuzz/corpus/frame_reader --iters 30000 --seed 51966
ASAN_OPTIONS=abort_on_error=1:detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir build-asan --output-on-failure
```
