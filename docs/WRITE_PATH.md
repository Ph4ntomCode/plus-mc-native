# The write path: ordering, sharing, and what the numbers actually say

This slice is the review's item #2, the crowded-mover bottleneck: at 200
clustered movers the record showed 118.9 ms of work per tick and a peak far
above it, and the architecture explained why the cost grew faster than the
player count.

Four things caused it, and all four were in the path between "the tick decided
something" and "bytes are on a socket":

1. one global `g_write_mutex` in `session.cpp` serialised every socket write, so
   every connection queued behind every other one;
2. a chunk body was compressed once per recipient, even when sixty players were
   looking at the same column;
3. the compressed frame was thrown away after each write, so the next viewer
   paid the compression again;
4. `broadcast_mob_spawn` rebuilt the spawn packet inside the recipient loop.

## What changed

**Ordering is now a property of a connection, not of the server.**
`Connection::write_all` (`src/net/tcp_server.h/.cpp`) takes a per-connection
mutex, and `CipherStream::write_all` takes its own: encryption is
encrypt-then-write, and the CFB8 keystream is shared by every writer of that
connection (session thread, tick relay, keep-alive), so a race there corrupts
every later frame rather than merely interleaving bytes. `Session`'s
`write()` and the verbatim path no longer touch a global mutex.

The global lock is still reachable as an A/B arm:
`PLUSMC_WRITE_LOCK=global` reinstates it. That is the only reason it still
exists; it is not a supported configuration.

**One compression, many connections.** `src/protocol/framing.{h,cpp}` gained a
split:

- `encode_frame(payload, threshold)` returns the bytes `write_frame` would have
  written — length varint, optional `0x00` zlib marker, compressed body;
- `write_encoded_frame(stream, frame)` writes those bytes verbatim.

`write_frame` is now the composition of the two, so the reader-facing format has
exactly one definition. `tests/framing_test.cpp` pins the equality byte for
byte across compression off, on-under-threshold and on-over-threshold, and at
the sizes the engine sends (tens of bytes for movement, tens of KiB for a chunk
body), plus the edges: a zero-length payload frames as a single zero length and
the reader refuses it, a refused write reports failure, and two connections
written the same frame get identical bytes.

**The chunk cache keeps the frame, not just the body.** `CachedChunkBody` now
carries the encoded frame and the threshold it was encoded at, keyed by the
world and the column's content token exactly as the body was. A viewer whose
compression threshold matches gets the compressed bytes written verbatim; the
stream still encrypts them per connection, which no cache can share. The counter
`g_chunk_frame_hits` is incremented only on that path, and a frame hit
*supersedes* a body hit — so total reuse is `(bodies + frames) / sends`, not the
sum of two independent rates.

**The cap is one view.** The default is now 384 entries / 6 MiB, up from 64
entries / 512 KiB. A view-distance-8 view is 289 columns, so 384 is one view
plus its overlap with a neighbour; the old cap held fewer bodies than a single
view, which is why the walk-after-walk case never hit. Measured on 24 clustered
movers, view distance 4, 10 s, same binary, only the caps changed (3,663 sends,
609 distinct chunks):

<!-- check:numbers
bench/baseline/2026-10-17-i5-4570-24bots-loop-void-spread64-vd4-writepath-cap64-512k.json
bench/baseline/2026-10-17-i5-4570-24bots-loop-void-spread64-vd4-writepath-cap256-4m.json
bench/baseline/2026-10-17-i5-4570-24bots-loop-void-spread64-vd4-writepath-cap384-6m.json
bench/baseline/2026-10-17-i5-4570-24bots-loop-void-spread64-vd4-writepath-cap512-8m.json
-->

| entries / bytes | frame reuse | RSS |
|---|---|---|
| 64 / 512 KiB (old) | 45.3 % | 35.2 MB |
| 256 / 4 MiB | 57.0 % | 40.1 MB |
| **384 / 6 MiB (new)** | **60.6 %** | **42.8 MB** |
| 512 / 8 MiB | 62.8 % | 45.1 MB |

The knee is 384: the last 128 entries buy 2.2 points for 2.3 MB while the first
320 buy 15.3. The four rows are the records above, checked by
`tools/check_phase5_numbers.py docs/WRITE_PATH.md` like PHASE5's anchored tables;
the RSS column is each record's `rss_bytes.last` (the end of the loaded window),
which is what the labels' "RSS" means here. One label is looser than the others:
`PLUSMC_CHUNK_CACHE_MB=0` is not a byte cap, it falls back to the default, so
the 64-entry arm ran with the *new* 6 MiB default beside its 64-entry cap — its
byte cap cannot bind in this workload (64 entries x ~50 KB of bodies is under
every arm's 6 MiB here), which is why the row still reads as the old entry cap,
but the 512 KiB of the old pair is not what was set. The knobs stay runtime values (`PLUSMC_CHUNK_CACHE_ENTRIES`,
`PLUSMC_CHUNK_CACHE_MB`) so the next workload can be re-measured rather than
argued about.

**The spawn packet is built once.** `broadcast_mob_spawn` encodes the spawn
packet before the recipient loop and writes the same payload to each viewer.
Only the framing/encryption is per connection now.

**Shutdown drains sessions.** `TcpServer::shutdown` registers connections
before their threads exist, erases and closes them together under one mutex, and
then force-closes whatever is left (`SHUT_RD`, then `SHUT_RDWR` after the first
bound) while waiting for the registry to empty. A 200-bot mover soak reproduced
the abort this fixes — `mutex lock failed: Invalid argument`, SIGABRT, with
`main` already back in its caller — because detached session threads outlived
`main` and used the engine's namespace-scope mutexes during static destruction.
The drain also produces the chunk-sharing line below, from a clean teardown
rather than from a crash.

## Measured

**Sharing is a counter, not a tick time.** `chunk_share_report` (declared in
`session.h`, printed by `main` at shutdown) reports sends, body reuses and frame
reuses, so the cache question is answered by a ratio a busy box cannot move:

```
[info ] shutdown: chunk sharing: 3663 sends, 89 bodies reused (2.4%), 2220 frames reused (60.6%)
```

That shape is a 24-bot clustered run. Twelve bots at spread 64 / view distance 4
produced `1719 sends, 86 bodies (5.0%), 727 frames (42.3%)`; the same run with
`PLUSMC_CHUNK_FRAME_CACHE=0` produced `0 frames reused` while the body count
rose to 43.6 % — the body hit that the frame hit normally supersedes. That is
the red check for the counters: with the frame half off, the frame rate is
exactly zero and the body rate takes over, so the number is measuring the cache
and not something else.

**What one chunk costs to build and compress (22 Oct).** The frame cache decides
how often a column is encoded; the encoder and the deflate decide how much it
costs when it is. Both moved: `encode_chunk_body` now makes one pass over a
section's cells (each cell's rank is applied as its packed word is written, and
a `uniform` section — most of a generated column — is not read at all), and the
frame compressor runs at zlib level 4 instead of 6. Per column that is **1.19 →
0.35 ms** of encode and **0.93 → 0.46 ms** of deflate, at 4,193 → 4,350 B of
payload (+3.7% bytes for half the compression CPU). Nine columns are what a
drain holds `stream_mu` for, so the lock window a tick can wait on goes from
19 ms of work to 7.3. `PLUSMC_WIRE_ZLEVEL=1..9` is the arm; docs/PHASE5.md's
22 Oct section has the level ladder, the byte-identity check (the encoded body
hash is unchanged) and the cold-read measurement that came with it.

**Tick time: not established, and this box cannot establish it.** The A/B is
one binary with one environment variable, three paired reps per arm, 20 s
windows, 60 and 200 clustered movers. Medians:

| arm | bots | work avg | work peak | tps |
|---|---|---|---|---|
| `PLUSMC_WRITE_LOCK=global` | 60 movers | 5.02 ms | 34.0 ms | 21.2 |
| per-connection (new) | 60 movers | 6.08 ms | 31.7 ms | 24.3 |
| `PLUSMC_WRITE_LOCK=global` | 200 clustered | 15.96 ms | 118.7 ms | 26.8 |
| per-connection (new) | 200 clustered | 16.69 ms | 133.9 ms | 26.3 |

The ambient one-minute load was 10-52 across those reps, and the streaming arms
sat at 37-79; the frame totals and delivered chunk counts differ between paired
reps as well. So the honest reading is: **removing the global lock did not
produce a measurable tick-time win under this load, in either direction.** The
structure is still the right one — hundreds of sockets no longer share one
mutex, and a slow client can no longer stall a tick's broadcast — but the number
that would prove it on a quiet box does not exist yet. That is review item #0,
and it is a prerequisite for judging this slice, not a footnote to it.

The streaming A/B (`PLUSMC_CHUNK_FRAME_CACHE=0` against the default) is not
usable for tick time at all: the two arms delivered 12,040 against 8,969 chunks
and the box moved from load 37 to 58 between them. It is reported here as not
measured rather than as a win; the counters above are the result that survives.

## The gate that now holds this

Because the tick-time A/B cannot be trusted on a shared box, the slice ships
with a gate that can: `ctest -R perf-gate-loaded`
(`tests/perf_gate_loaded_test.py`) joins sixteen real clients in one cluster,
walks them for 12 s, and reads the server's own shutdown counters. Two floors
are load-independent — chunk sends served from any cached bytes (`reuse_min`)
and from a shared *compressed frame* (`frame_share_min`) — plus PLAN §8's
sustained-mspt ceiling and the TPS floor for the loaded window. Measured
reference on this box: 4.0–6.3 ms work per tick, 20.0 TPS, 82–84 % chunk reuse
of which 78–81 % frames.

Its red check is the regression, not a threshold edit: with
`PLUSMC_CHUNK_FRAME_CACHE=0` the total reuse stays at 89.6 % (a body hit takes
over) while the frame share is 0.0 %, so the gate fails naming "compression is
happening per recipient again". That asymmetry is why both floors exist; a gate
on total reuse alone would pass the regression.

## Limits

- Still one thread per connection and a blocking write: a per-connection
  outbound ring plus a writer thread is the next step, and it is what makes
  replacing threads with an epoll reactor cheap. Until then a client that stops
  reading parks its session thread inside `send`, bounded by the send timeout.
- Non-chunk packets are still framed (and therefore compressed) per recipient.
  Movement broadcasts to sixty viewers still encode sixty frames; sharing those
  needs a per-tick outbound batch, not a per-packet cache.
- The cache is process-wide and holds bodies for whatever worlds are attached;
  it is bounded in bytes and entries, but there is no per-world cap.
- Only the body + frame pair is cached. Light, entity data and block-entity
  data are rebuilt per send as before.

## Reproduce

```
# 24 clustered movers, the cache-cap table
PLUSMC_CHUNK_CACHE_ENTRIES=384 PLUSMC_CHUNK_CACHE_MB=6 \
  python3 bench/soak.py --bin build/src/plusmc --bots 24 --seconds 10 \
  --view-distance 4 --spread 64 --settle 2 --log /tmp/w.log
grep "chunk sharing" /tmp/w.log

# the lock A/B (three reps each; read work_peak_ms, not one rep)
PLUSMC_WRITE_LOCK=global python3 bench/soak.py ... --json /tmp/g.json
python3 bench/soak.py ... --json /tmp/p.json

# the frame-cache red check: frames must be 0 %
PLUSMC_CHUNK_FRAME_CACHE=0 python3 bench/soak.py ... --log /tmp/nf.log
grep "chunk sharing" /tmp/nf.log
```
