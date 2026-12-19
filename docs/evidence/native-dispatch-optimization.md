# Native event-dispatch optimization evidence

This record compares the native plugin host's previous listener scan with the
per-event listener buckets now used by `Host::fire`. The benchmark loads an
ABI module through the real `Host` loader, registers the requested listeners,
warms up the host, measures repeated chat dispatches, and checks callback
totals through the plugin command before unloading the module.

## Reproduction

The measurements were run from the repository checkout on 2026-12-11 with
the `build-verify` Release build on Darwin x86_64 (`Darwin Kernel Version
20.6.0`). The exact commands were:

```sh
cmake --build build-verify --target plusmc-native-dispatch-benchmark \
  plusmc-plugin-dispatch-benchmark-fixture -j 4
./build-verify/plusmc-native-dispatch-benchmark \
  ./build-verify/native-dispatch-benchmark.so \
  docs/evidence/native-dispatch-baseline.json 100000 10 5000
./build-verify/plusmc-native-dispatch-benchmark \
  ./build-verify/native-dispatch-benchmark.so \
  docs/evidence/native-dispatch-after.json 100000 10 5000
```

The baseline was captured before the listener-bucket change. The post-change
run uses the same executable arguments and fixture. The raw records are
[`native-dispatch-baseline.json`](native-dispatch-baseline.json) and
[`native-dispatch-after.json`](native-dispatch-after.json).

The post-change correctness assertions were rerun after extending the fixture.
The reproducible short run recorded in
[`native-dispatch-current.json`](native-dispatch-current.json) is:

```sh
cmake --build build-verify --target plusmc-native-dispatch-benchmark \
  plusmc-plugin-dispatch-benchmark-fixture -j 4
./build-verify/plusmc-native-dispatch-benchmark \
  ./build-verify/native-dispatch-benchmark.so \
  docs/evidence/native-dispatch-current.json 10000 7 1000
ctest --test-dir build-verify -R '^plugin-dispatch-benchmark$' \
  --output-on-failure --no-tests=error
```

Every case in that record has `ordering_and_cancellation_verified: true` and
`unload_verified: true`; the CTest command passed 1/1.

## Results

Values are nanoseconds per `Host::fire` call; percentages are post-change
relative to the baseline. Callback totals matched in every case and no case
was cancelled.

The multi-event cases register listeners round-robin over ten event IDs
(`1,2,3,10,11,12,20,21,30,40`). The benchmark fires chat (event ID `10`).
Thus one listener is assigned to event `1` and is expected to receive zero
chat callbacks; eight listeners yield one chat callback, 64 yield seven, and
256 yield 26. A ten-listener run would yield exactly one chat callback, but
ten listeners were not one of the recorded case sizes. The zero-callback
single-listener row is an intentional nonmatching-event case, not a failed
dispatch.

| Registered listeners | Event IDs | Median before | Median after | Median delta | p95 before | p95 after | p95 delta |
|---:|---|---:|---:|---:|---:|---:|---:|
| 1 | `10` | 176.889 | 185.606 | +4.9% | 232.039 | 191.386 | -17.5% |
| 8 | `10` | 1,209.06 | 617.694 | -48.9% | 1,341.07 | 622.327 | -53.6% |
| 64 | `10` | 5,229.29 | 3,732.98 | -28.6% | 6,054.94 | 4,158.16 | -31.3% |
| 256 | `10` | 16,494.1 | 14,790 | -10.3% | 19,173.7 | 14,946.8 | -22.0% |
| 1 | `1,2,3,10,11,12,20,21,30,40` | 25.4376 | 27.7781 | +9.2% | 26.8469 | 29.2425 | +8.9% |
| 8 | `1,2,3,10,11,12,20,21,30,40` | 170.83 | 166.92 | -2.3% | 182.76 | 172.359 | -5.7% |
| 64 | `1,2,3,10,11,12,20,21,30,40` | 991.004 | 507.884 | -48.8% | 1,034.6 | 519.134 | -49.8% |
| 256 | `1,2,3,10,11,12,20,21,30,40` | 2,442.24 | 1,655.09 | -32.2% | 2,473.82 | 1,676.14 | -32.2% |

The optimization therefore improves the measured multi-listener cases, with
the largest gains when listeners are distributed across event IDs. A single
listener has a small measured regression because the bucket copy and event-ID
check remain overhead; this is not a universal speedup claim.

## Regression gate

After the change, the native-focused CTest selection passed 8/8:

```sh
ctest --test-dir build-verify -R \
  '^(plugin-dispatch-benchmark|plugin-loader|plugin-load|plugin-abi|plugin-permission|plugin-async-context|plugin-config-roundtrip|plugin-c-abi)$' \
  --output-on-failure
```

The gate covers the benchmark smoke case, loader/lifecycle behavior, ABI
validation, permission checks, asynchronous callback ownership, config
round-tripping, and a C-authored ABI consumer. It does not establish support
for every native plugin API or for third-party plugin catalogs; those limits
remain tracked in [`../PLUGIN_ACCEPTANCE.md`](../PLUGIN_ACCEPTANCE.md).

The `plugin-load` integration case checks that a chat listener can cancel the
broadcast while a later audit listener still receives that event. The
implementation keeps each event bucket in registration order. The loader
integration cases check clean disable/unload and refusal cleanup after a
plugin registered callbacks; they also verify queued async work does not run
after retirement and running work drains before module unload. There is no
separate assertion that records the relative order of multiple same-event
callbacks, so exact callback ordering has not been independently measured by
this gate.
