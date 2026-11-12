# Phase 11 — Hardening → 1.0

**Status: two slices landed. Slice 1 bounded the serverbound chat/command strings
(an amplification hole). Slice 2 is the deterministic robustness suite that
drives malformed and hostile traffic through the real server binary — it found
no remaining server defect, and the evidence for that is in §3. Remaining: the
fuzz pass in CI, the crash/leak soak, packaging and the data-refresh upgrade
story, each blocked on an artifact or an owner decision named in §4.**

The phase's definition of done is `docs/PLAN.md` §11: a full fuzz/security pass,
a crash/leak soak, documentation, packaging, and an upgrade story across data
refreshes — with 1.0 meaning §3.1's gate (Tier A + Tier B green on the Parity
Suite, Tier C ≥ 90 % measured). That gate is already measurable here
(`ctest -L tier-a`, `tier-b-gate`, `tier-coverage`); this phase is the work that
makes shipping it safe.

## 1. Slice 1 — serverbound chat and command strings are bounded

Found while starting the security pass, and a real amplification hole:

- `handle_chat_message` bounds a chat message at 256 characters — but applied the
  bound **after** routing a `/`-prefixed message to the command dispatcher.
- `handle_chat_command` (0x07) and `handle_chat_command_signed` (0x08) had no
  bound at all.
- An unknown command is answered with `Unknown command '/<the whole string>'`.

So one hostile frame of the size the frame cap allows (`kMaxFrameSize`, 8 MiB)
reached the tokenizer, the per-command logging and the feedback writer, and came
back to the sender as a SystemChat of the same order — CPU and bandwidth the
sender pays one frame for.

The fix applies vanilla's 256-character bound before anything else happens, on
all three packets, with a debug log naming the length and no reply. Ordinary
chat and commands are unchanged; a dropped message does not desynchronise the
session.

`tests/hostile_command_test.py` (CTest `hostile-command`) drives a real server
with a real join: it sends a 400 000-character string on 0x07, 0x08 and 0x09 and
requires no SystemChat reply over 4 KiB and no echo of the payload; then, on the
same connection, `/time query daytime` must answer and a normal chat message must
broadcast. It also requires the payload to be absent from the server log and no
log line to grow with it — the drop itself is logged at debug, so that rejected
input is never an info-level log-flood vector and the absence of a reply is what
proves the drop.

## 2. Slice 2 — the deterministic robustness suite

`tests/protocol_robustness_test.py` (CTest `protocol-robustness`, label
`static`, 400 s CTest timeout, ~37 s wall) boots the real binary with
`--view-distance 1` (the smallest radius the server accepts — a join is the only
slow part of a case) and drives it through the real entry point:

| Group | What it sends | What it requires |
|---|---|---|
| Every declared serverbound play id (0x00-0x44) | six bodies each from a fixed seed: empty, 1-7 random bytes, 9-47 random bytes, a maximal VarInt followed by zeros, a run of `0xFF`, a run of `0x80` continuation bytes | server alive after each; no SystemChat reply over 4 KiB |
| Attacker-controlled slots, ids and positions (11 cases) | creative slot 32767 / −1, creative stack count 2³¹−1, attack and interact with entity 2³¹−1, use-item-on a block at 2⁶⁰, trade selection 2³¹−1, rename with a 64-byte name, sign text with 16 `0xFF`, window id 255 slot 32767, recipe id 2³¹−1 | server alive; the session still answers `/time` afterwards |
| Oversized string lengths | declared lengths of 2²⁶ with no bytes on chat, chat_command, custom_payload, edit_book; a real 1 MiB chat message | alive; the 1 MiB message is dropped, not echoed |
| Malformed frames (8 cases) | zero length, length past the 8 MiB cap, `dataLength = 0` (legal raw framing — must be *accepted*), `dataLength` too high, too low, corrupt zlib, a 64 MiB decompression bomb claiming 8 MiB, a frame truncated mid-body | each case bounded by a 4 s wall clock; rejected (closed) or accepted; server alive; if the session survived it still answers `/time` |
| Wrong state | play ids during status and login, empty and 40-character player names, protocol 1 | refused with a close (a JSON disconnect is the documented refusal) |
| Duplicates / out of order | accept-teleportation twice and with a stale id, keep-alive twice with a wrong payload, NaN and infinite moves, a truncated move body, client_command, player_action | server alive; the session still answers `/time` |
| After all of it | a fresh client joins and runs `/time` | the server is still serving, and the log carries no abort/sanitizer marker |

Every case is bounded: the whole pass asserts it finished inside 150 s, and the
frame cases assert each rejection arrived inside 4 s. The seed is fixed
(`0x5EED`) and nothing in the suite is timing-dependent beyond the settle windows
that wait for the spawn burst to go quiet.

## 3. What the harness found

**No remaining server defect.** Everything the suite aimed at is already bounded
in the tree, and the harness's own first runs produced three harness bugs, not
server bugs — recorded here because they are evidence about where the bounds
already are:

- The server refuses protocol 1 with a JSON disconnect and closes; the harness
  was reporting "not refused" because it consumed the disconnect payload as if it
  were an open connection.
- `dataLength = 0` is legal framing (an under-threshold raw packet, the branch
  `read_frame` documents and `append_frame` writes). The harness had hand-built a
  frame whose declared length was one byte shorter than its body, which is a
  desync by construction, not a server bug.
- A joined bot's reader thread owns the socket, so the EOF of a rejected session
  shows up as a reader error, not as a readable close from another thread.

The places the suite probes and the tree already bounds:

- `read_frame` (`src/protocol/framing.cpp`): 8 MiB cap, chunked reads so a claimed
  length cannot force an allocation, `dataLength` accepted only inside the body,
  inflate bounded by the declared and maximum sizes, regenerated per frame.
- `net::Reader::string`: every read is bounded by `remaining(len)` against the
  frame, so an absurd length cannot over-read.
- `ItemRegistry::by_id`: `id < 0 || id >= kItemCount` before the array index, and
  `handle_set_creative_slot` gates on creative mode, an existing item id and the
  stack's own maximum.
- `Inventory::set`/`get`: `valid(slot)` gates every write, and
  `handle_set_creative_slot` additionally bounds the slot to the player's own
  1..45 window.
- Movement: `movement_is_finite` / `rotation_is_finite` drop NaN and infinity,
  and the block-interaction paths clamp to ±30 000 000.

## 4. Remaining items and the exact missing artifact

| Item | Missing artifact / decision |
|---|---|
| Fuzz pass in CI | The target and corpus exist (`fuzz/frame_reader_fuzz.cpp`, `fuzz/corpus/`) but `PLUSMC_BUILD_FUZZERS` is OFF and no job runs them: needs libFuzzer (clang `-fsanitize=fuzzer`) plus a decision on the per-run time budget and the job's schedule. |
| Crash/leak soak | Needs a quiet Linux runner (the numbers taken on a loaded box are documented as unusable in `docs/WRITE_PATH.md`/`docs/PHASE5.md`) and an ASan repetition run; `tools/soak_linux.sh` and the soak ctests exist but are not a long-run leak gate. |
| Packaging | Needs a human decision on what a release contains (binary + which data release + licence/NOTICE payload) and the target platform list from §3.5; nothing here is invented as a "default" artifact. |
| Upgrade story across data refreshes | Needs a second extracted release kept side by side in CI and a supported-window decision; `tools/vanilla-data` can produce the diff, the policy of what an upgrade guarantees is a product decision. |
| 1.0 release criterion | Tier A/B gates and Tier C coverage are already measured and green; the release itself needs the packaging and soak items above. |

None of these is substituted with a fabricated slice: the phase's remaining work
needs a CI runner, a quiet measurement box, or a release decision from the owner.

## 5. Commands

```sh
# The two Phase 11 suites, against a real server.
ctest -R 'hostile-command|protocol-robustness' --output-on-failure

# The 1.0 gate as it stands.
ctest -L tier-a --output-on-failure
ctest -R tier-b-gate --output-on-failure
ctest -R tier-coverage --output-on-failure
```
