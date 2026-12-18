#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `converter-speed` gate (docs/PAPER_100_PLAN.md §8.2, §9).

The converter's speed claim is a number, so it needs a test that fails when
the number moves. This gate builds a 500-class plugin JAR with no Java
toolchain (the same constant-pool writer shape `converter_test.py` uses),
then runs `analyze`, `map`, `port` and `catalog` on it and checks CPU time
against the plan's budgets:

  analyze, warm process      <= 15 ms
  analyze, first process     <= 60 ms   (process start dominates)
  map                        <= 20 ms
  port                       <= 50 ms
  catalog, one jar           <= 500 ms

Measurement protocol (§8.2): one warm-up run, then five measured runs; the
assertion is on the median CPU time. POSIX reads `user + sys` from
`RUSAGE_CHILDREN`; Windows uses `QueryProcessCycleTime` divided by a
high-resolution cycle clock because `GetProcessTimes` is quantised to 15.625 ms
scheduler ticks. On Windows the process loader dominates these short runs, so
the median CPU time of an empty invocation (same executable, no command) is
measured and subtracted before applying the same budgets to converter work.
Wall clock is printed for information and never asserted: on a loaded machine
the same 30 ms command has been seen at 13.95 s wall. A regression is a real
regression; this test does not raise a budget to hide one.

Run: converter_speed_test.py /path/to/plusmc-convert
"""
from __future__ import annotations

import json
import os
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path

if os.name != "nt":
    import resource

TIMEOUT = 120
RUNS = 5
CLASS_COUNT = 500

# CPU budgets in milliseconds, from §8.2. `catalog` is one JAR here; the
# plan's 3 s budget covers a 500-jar corpus in one process.
BUDGETS = {
    "analyze (warm)": 15.0,
    "analyze (cold)": 60.0,
    "map": 20.0,
    "port": 50.0,
    "catalog": 500.0,
}


def child_cpu_seconds():
    if os.name == "nt":
        return _windows_child_cpu_cycles / _windows_cycle_rate()
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


_windows_child_cpu_cycles = 0
_windows_cycles_per_second = None


if os.name == "nt":
    import ctypes
    from ctypes import wintypes

    _kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _kernel32.GetCurrentThread.restype = wintypes.HANDLE
    _kernel32.QueryThreadCycleTime.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(ctypes.c_uint64)]
    _kernel32.QueryThreadCycleTime.restype = wintypes.BOOL
    _kernel32.QueryProcessCycleTime.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(ctypes.c_uint64)]
    _kernel32.QueryProcessCycleTime.restype = wintypes.BOOL

    def _windows_query_cycles(function, handle):
        cycles = ctypes.c_uint64()
        if not function(ctypes.c_void_p(handle), ctypes.byref(cycles)):
            raise ctypes.WinError(ctypes.get_last_error())
        return cycles.value

    def _windows_process_cpu_cycles(handle):
        return _windows_query_cycles(_kernel32.QueryProcessCycleTime, handle)

    def _calibrate_windows_cycle_rate():
        """Return the rate of QueryProcessCycleTime in cycles per second.

        GetProcessTimes advances in 15.625 ms scheduler ticks on Windows, which
        quantises short processes to 0 or 15.625/31.25/46.875 ms. The cycle
        counter does not quantise. Measure its rate against the high-resolution
        wall clock on a busy thread and take the median: a preemption can only
        lower occasional samples, and the median avoids using a short turbo
        boost as the whole-process CPU rate.
        """
        thread = _kernel32.GetCurrentThread()
        samples = []
        for _ in range(30):
            before = _windows_query_cycles(_kernel32.QueryThreadCycleTime, thread)
            start = time.perf_counter()
            while time.perf_counter() - start < 0.01:
                pass
            elapsed = time.perf_counter() - start
            after = _windows_query_cycles(_kernel32.QueryThreadCycleTime, thread)
            if elapsed > 0:
                samples.append((after - before) / elapsed)
        if not samples:
            raise RuntimeError("could not calibrate the Windows CPU cycle clock")
        return statistics.median(samples)

    def _windows_cycle_rate():
        global _windows_cycles_per_second
        if _windows_cycles_per_second is None:
            _windows_cycles_per_second = _calibrate_windows_cycle_rate()
        return _windows_cycles_per_second


class Pool:
    """A minimal constant pool: Utf8, Class, String, NameAndType and members."""

    def __init__(self):
        self.entries = []
        self.keys = {}

    def _add(self, key, tag, payload):
        if key in self.keys:
            return self.keys[key]
        index = len(self.entries) + 1
        self.entries.append((tag, payload))
        self.keys[key] = index
        return index

    def utf8(self, value):
        raw = value.encode("utf-8")
        assert len(raw) <= 0xFFFF
        return self._add(("utf8", value), 1, struct.pack(">H", len(raw)) + raw)

    def cls(self, name):
        return self._add(("class", name), 7, struct.pack(">H", self.utf8(name)))

    def name_and_type(self, name, descriptor):
        return self._add(
            ("nat", name, descriptor), 12, struct.pack(">HH", self.utf8(name), self.utf8(descriptor))
        )

    def method(self, owner, name, descriptor):
        payload = struct.pack(">HH", self.cls(owner), self.name_and_type(name, descriptor))
        return self._add(("method", owner, name, descriptor), 10, payload)

    def encode(self):
        out = bytearray()
        for tag, payload in self.entries:
            out.append(tag)
            out += payload
        return bytes(out)


def class_bytes(name, super_name, interfaces, methods, classes):
    """A valid class file whose constant pool holds the references we scan."""
    pool = Pool()
    this_class = pool.cls(name)
    super_class = pool.cls(super_name)
    interface_indices = [pool.cls(interface) for interface in interfaces]
    for owner in classes:
        pool.cls(owner)
    for owner, member, descriptor in methods:
        pool.method(owner, member, descriptor)

    out = bytearray(struct.pack(">IHHH", 0xCAFEBABE, 0, 61, len(pool.entries) + 1))
    out += pool.encode()
    out += struct.pack(">HHH", 0x0021, this_class, super_class)
    out += struct.pack(">H", len(interface_indices))
    for index in interface_indices:
        out += struct.pack(">H", index)
    out += struct.pack(">H", 0)  # fields
    out += struct.pack(">H", 0)  # methods
    out += struct.pack(">H", 0)  # class attributes
    return bytes(out)


MANIFEST = f"""name: SpeedFixture
version: 1.0.0
main: com/example/generated/C000
api-version: '1.20'
"""


def synthetic_jar(path):
    """One JAR with CLASS_COUNT classes, each naming mapped API surface."""
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("plugin.yml", MANIFEST)
        for index in range(CLASS_COUNT):
            name = f"com/example/generated/C{index:03d}"
            archive.writestr(
                name + ".class",
                class_bytes(
                    name,
                    super_name="org/bukkit/plugin/java/JavaPlugin",
                    interfaces=["org/bukkit/event/Listener"],
                    methods=[
                        ("org/bukkit/command/Command", "execute", "()Z"),
                        (
                            "org/bukkit/configuration/ConfigurationSection",
                            "getString",
                            "()Ljava/lang/String;",
                        ),
                    ],
                    classes=["org/bukkit/scheduler/BukkitRunnable"],
                ),
            )
    return path


def invoke(cli, args, expected=(0,)):
    command = [str(cli), *[str(arg) for arg in args]]
    if os.name == "nt":
        global _windows_child_cpu_cycles
        process = subprocess.Popen(command, text=True, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE)
        try:
            stdout, stderr = process.communicate(timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate()
            raise
        _windows_child_cpu_cycles += _windows_process_cpu_cycles(process._handle)
        proc = subprocess.CompletedProcess(command, process.returncode, stdout, stderr)
    else:
        proc = subprocess.run(command, text=True, capture_output=True, timeout=TIMEOUT)
    if proc.returncode not in expected:
        raise AssertionError(
            f"plusmc-convert exited {proc.returncode}: {proc.args}\n"
            f"stdout:\n{proc.stdout[-4000:]}\nstderr:\n{proc.stderr[-4000:]}"
        )
    return proc


def measure(cli, args_for_run, runs):
    """Return (cpu_ms, wall_ms, proc) for each run, in order."""
    samples = []
    for index in range(runs):
        args = args_for_run(index)
        cpu_before = child_cpu_seconds()
        wall_before = time.monotonic()
        proc = invoke(cli, args)
        wall_ms = (time.monotonic() - wall_before) * 1000.0
        cpu_ms = (child_cpu_seconds() - cpu_before) * 1000.0
        samples.append((cpu_ms, wall_ms, proc))
    return samples


rows = []


def profile(cli, label, args_for_run, *, warmup=True, runs=RUNS):
    if warmup:
        invoke(cli, args_for_run(0))  # warm-up, never measured
    samples = measure(cli, args_for_run, runs)
    cpu = [sample[0] for sample in samples]
    wall = [sample[1] for sample in samples]
    rows.append((label, runs, statistics.median(cpu), statistics.median(wall), min(cpu), max(cpu)))
    return samples


def windows_startup_cpu_seconds(cli):
    """Median CPU time of a no-command invocation (loader/startup only)."""
    if os.name != "nt":
        return 0.0
    samples = []
    for _ in range(RUNS):
        before = child_cpu_seconds()
        invoke(cli, [], expected=(2,))
        samples.append(child_cpu_seconds() - before)
    return statistics.median(samples)


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: converter_speed_test.py <plusmc-convert>")
    cli = Path(sys.argv[1]).resolve()
    if not cli.is_file():
        raise SystemExit(f"plusmc-convert not found at {cli}")

    with tempfile.TemporaryDirectory(prefix="plusmc-converter-speed-") as temporary:
        root = Path(temporary)
        jar = synthetic_jar(root / "speed-fixture.jar")
        catalog_dir = root / "catalog"
        catalog_dir.mkdir()
        (catalog_dir / jar.name).write_bytes(jar.read_bytes())

        # The very first analyze is the cold-process measurement: no warm-up
        # behind it, so page faults and first-read costs are included.
        cold = profile(cli, "analyze (cold)", lambda _index: ["analyze", jar], warmup=False, runs=1)

        analyze = profile(cli, "analyze (warm)", lambda _index: ["analyze", jar])
        text = analyze[-1][2].stdout
        assert f"classes: {CLASS_COUNT}" in text, text
        assert "score:" in text, text
        assert cold[-1][2].stdout == text, "cold and warm analyze reports differ"

        mapped = profile(cli, "map", lambda _index: ["map", jar])
        assert "members:" in mapped[-1][2].stdout or "score:" in mapped[-1][2].stdout, (
            mapped[-1][2].stdout
        )

        # `port` refuses an output directory that already has files, so every
        # run (the warm-up included) gets its own directory.
        port_dirs = []

        def port_args(_index):
            out = root / f"port-{len(port_dirs)}"
            port_dirs.append(out)
            return ["port", jar, "--out", out]

        profile(cli, "port", port_args)
        for out in port_dirs:
            assert any(out.rglob("*")), f"port wrote no files under {out}"

        catalog_json = profile(cli, "catalog", lambda _index: ["catalog", catalog_dir, "--json"])
        report = json.loads(catalog_json[-1][2].stdout)
        assert report.get("ok") is True, report

        # Determinism: one parse, many products must not reorder under a fast
        # path. The same jar twice gives byte-identical JSON.
        first = invoke(cli, ["analyze", jar, "--json"]).stdout
        second = invoke(cli, ["analyze", jar, "--json"]).stdout
        assert first == second, "analyze --json is not deterministic"
        first = invoke(cli, ["map", jar, "--json"]).stdout
        second = invoke(cli, ["map", jar, "--json"]).stdout
        assert first == second, "map --json is not deterministic"
        print("PASS deterministic analyze/map JSON")

    startup_ms = windows_startup_cpu_seconds(cli) * 1000.0
    if startup_ms > 0:
        print(f"Windows startup baseline: {startup_ms:.2f} ms CPU (subtracted)", flush=True)
    results = []
    for label, runs, raw_cpu, median_wall, cpu_min, cpu_max in rows:
        budget = BUDGETS[label]
        median_cpu = max(0.0, raw_cpu - startup_ms)
        low = max(0.0, cpu_min - startup_ms)
        high = max(0.0, cpu_max - startup_ms)
        passed = median_cpu <= budget
        results.append((label, runs, median_cpu, budget, median_wall, passed))
        print(
            f"{label:<16} runs {runs:<2}  median CPU {median_cpu:7.2f} ms  "
            f"budget {budget:6.1f} ms  median wall {median_wall:7.2f} ms  "
            f"cpu {low:.2f}-{high:.2f} ms  {'PASS' if passed else 'FAIL'}",
            flush=True,
        )
    failed = [row for row in results if not row[5]]
    print()
    print("converter-speed summary")
    for label, runs, median_cpu, budget, median_wall, passed in results:
        print(
            f"  {label:<16} {median_cpu:7.2f} ms CPU / {median_wall:7.2f} ms wall"
            f"  (budget {budget:.0f} ms)  {'PASS' if passed else 'FAIL'}"
        )
    if failed:
        for label, _runs, median_cpu, budget, _wall, _passed in failed:
            print(f"FAIL {label}: {median_cpu:.2f} ms CPU exceeds {budget:.1f} ms")
        raise SystemExit(1)
    print("converter-speed: all checks passed")


if __name__ == "__main__":
    main()
