#!/usr/bin/env python3
"""Pins bench/soak.py's generation summary and its CPU accounting."""
import importlib.util
import math
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("soak", ROOT / "bench" / "soak.py")
soak = importlib.util.module_from_spec(spec)
spec.loader.exec_module(soak)

checks = 0


def check(value, message):
    global checks
    checks += 1
    if not value:
        raise AssertionError(message)


# A run with three gain intervals separated by an idle gap.  The gap's CPU is
# excluded from cpu_fill_s because only positive-gain intervals count.
metrics = [
    {"at": 100.0, "world_chunks_stored": 0, "tps": 20.0},
    {"at": 101.0, "world_chunks_stored": 10, "tps": 20.0},
    {"at": 102.0, "world_chunks_stored": 20, "tps": 19.0},
    {"at": 103.0, "world_chunks_stored": 20, "tps": 20.0},
    {"at": 105.0, "world_chunks_stored": 20, "tps": 20.0},  # idle gap
    {"at": 106.0, "world_chunks_stored": 30, "tps": 18.0},
    {"at": 107.0, "world_chunks_stored": 30, "tps": 20.0},
]
# CPU advances 4s in [100,102], 2s while idle [102,106], 1s in [106,107].
cpu = [(100.0, 0.0), (101.0, 1.0), (102.0, 4.0), (106.0, 6.0), (107.0, 7.0)]
summary = soak.summarize_generation(metrics, cpu, server_cpu_s=99.0)
check(summary is not None, "summary exists")
check(summary["counter"] == "world_chunks_stored", "counter choice")
check(summary["columns"] == 30, "gained columns")
check(len(summary["generation_intervals"]) == 3, "generation intervals")
check(summary["generating_seconds"] == 3.0, "generating seconds skip idle")
check(summary["cpu_fill_s"] == 4.5, "fill CPU sums only positive-gain intervals")
check(summary["cpu_fill_s"] != 99.0, "never falls back to total CPU")
check(summary["cpu_unavailable_reason"] is None, "no reason on complete data")
check(math.isclose(summary["columns_per_cpu_s"], round(30 / 4.5, 2)), "columns per fill CPU")
check(summary["fill_seconds"] == 6.0, "fill window ends at last gain")
check(summary["tps_min"] == 18.0, "tps min over gain window")
check(summary["shutdown_at"] is None, "shutdown default")

# A post-signal metrics row is clamped to shutdown_at: its columns count but
# its wall time cannot extend the window.
clamped = [
    {"at": 10.0, "world_chunks_stored": 0},
    {"at": 11.0, "world_chunks_stored": 5},
    {"at": 12.0, "world_chunks_stored": 10},
    {"at": 18.0, "world_chunks_stored": 12},  # printed during shutdown
]
csum = soak.summarize_generation(clamped, [(10.0, 0.0), (12.0, 2.0), (18.0, 8.0)], 8.0,
                                  shutdown_at=12.0)
check(csum is not None, "clamped summary exists")
check(csum["last_sample_at"] == 12.0, "post-shutdown row timestamp clamped")
check(csum["fill_seconds"] == 2.0, "clamped fill window stays within signal")
check(csum["columns"] == 10, "same-time clamped row contributes no gain interval")
check(csum["shutdown_at"] == 12.0, "shutdown recorded")
check(csum["cpu_fill_s"] == 2.0, "only positive-gain CPU counted")

# Unsorted CPU samples are sorted, and raw series exposes that sorted order.
unsorted = soak.summarize_generation(
    [{"at": 0.0, "world_chunks_stored": 0}, {"at": 1.0, "world_chunks_stored": 2},
     {"at": 2.0, "world_chunks_stored": 4}],
    [(2.0, 2.0), (0.0, 0.0), (1.0, 1.0)], 2.0)
check(unsorted["cpu_series"] == [[0.0, 0.0], [1.0, 1.0], [2.0, 2.0]], "CPU samples sorted")
check(unsorted["cpu_fill_s"] == 2.0, "sorted CPU yields fill CPU")

# Unavailable CPU: too few samples, unbracketed, backwards, and non-advancing.
basic = [{"at": 0.0, "world_chunks_stored": 0}, {"at": 1.0, "world_chunks_stored": 2},
         {"at": 2.0, "world_chunks_stored": 4}]
few = soak.summarize_generation(basic, [(0.0, 0.0)], 8.0)
check(few["cpu_fill_s"] is None and few["columns_per_cpu_s"] is None, "too few samples")
check(few["cpu_unavailable_reason"] == "not enough CPU samples", "few reason")
few_none = soak.summarize_generation(basic, None, 8.0)
check(few_none["cpu_fill_s"] is None, "missing series has no fill CPU")
check(few_none["cpu_unavailable_reason"], "missing series carries reason")

unbracketed = soak.summarize_generation(basic, [(0.0, 0.0), (1.0, 1.0)], 8.0)
check(unbracketed["cpu_fill_s"] is None, "unbracketed CPU rejected")
check("bracket" in unbracketed["cpu_unavailable_reason"], "bracket reason")

backwards = soak.summarize_generation(basic, [(0.0, 3.0), (2.0, 1.0)], 8.0)
check(backwards["cpu_fill_s"] is None, "backwards CPU rejected")
check("backwards" in backwards["cpu_unavailable_reason"], "backwards reason")

flat = soak.summarize_generation(basic, [(0.0, 2.0), (2.0, 2.0)], 8.0)
check(flat["cpu_fill_s"] == 0.0 or flat["cpu_fill_s"] is None, "flat CPU has no positive value")
check(flat["cpu_unavailable_reason"] == "CPU time did not advance during generation",
      "flat reason")
check(flat["columns_per_cpu_s"] is None, "flat CPU has no ratio")

# Degenerate metric streams are rejected rather than divided by zero.
check(soak.summarize_generation([], [], 1.0) is None, "no metrics")
check(soak.summarize_generation(
    [{"at": 0.0, "world_chunks_stored": 0}, {"at": 1.0, "world_chunks_stored": 1}],
    [], 1.0) is None, "fewer than three rows")
no_gain = [{"at": 1.0, "world_chunks_stored": 5}, {"at": 2.0, "world_chunks_stored": 5},
           {"at": 3.0, "world_chunks_stored": 5}]
check(soak.summarize_generation(no_gain, [], 1.0) is None, "no positive gain")

# Old resident gauge is supported when the cumulative counter is absent.
gauge = [{"at": 0.0, "world_chunks": 1}, {"at": 1.0, "world_chunks": 3},
         {"at": 2.0, "world_chunks": 5}]
gs = soak.summarize_generation(gauge, [(0.0, 0.0), (2.0, 2.0)], 2.0)
check(gs["counter"] == "world_chunks", "gauge fallback counter")
check(gs["columns"] == 4, "gauge gain")

print(f"soak_generation_summary_test: {checks} checks passed")
