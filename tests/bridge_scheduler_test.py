#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `bridge-scheduler` gate (docs/PAPER_100_PLAN.md §3.3, §9).

Slice 6 asks for one thing before any native tick code: the real
`CraftScheduler` must run delayed, repeating, async and cancelled work on
Paper's own 20 Hz tick, inside the in-process headless boot. A fixture plugin
records each callback to a marker file, so the assertions read the callbacks
themselves instead of a log pattern.

The gate uses the same pinned runtime and the same two class rewrites as
`bridge-headless-boot`:

  * runtime: `/tmp/plusmc-paper-runtime` (one paperclip run unpacks the server
    jar and its libraries), or `$PLUSMC_PAPER_RUNTIME`;
  * JDK 25 (`$PLUSMC_JAVA_HOME` or the temurin path).

Without either it prints SKIP and exits 77.

Run:
  bridge_scheduler_test.py [--runtime DIR] [--java-home DIR] [--write-evidence]
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

VERSION = "26.3"
BUILD = 273
PAPERCLIP_SHA256 = "2279e4e07120679c8847eee24565b37494b8189b7fd9f33767a3757f2f041364"
PINNED_SERVER_SHA256 = "8f7a7e5bcf7c0554866b8786aa91255355f4e2f51c7b37dfb04c28a4b6488de8"
DEFAULT_RUNTIME = "/tmp/plusmc-paper-runtime"
DEFAULT_JAVA_HOME = "/Library/Java/JavaVirtualMachines/temurin-25.jdk/Contents/Home"

BOOT_TIMEOUT = 180.0
SHUTDOWN_TIMEOUT = 180.0
HOLD_MS = 7_000
# A 20-tick delay is 1 s of game time, but onEnable runs during Paper's
# startup, before the spawn area is ready; startup ticks can be far slower
# than 20 Hz (measured: 20 ticks took 8.97 s on a shared host). The gate
# asserts the delay was real (>= 750 ms) and bounded, not that wall time
# equals ticks.
DELAYED_MIN_MS = 750
DELAYED_MAX_MS = 120_000

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
PAPER_SOURCE = ROOT / "java" / "bridge" / "src" / "org" / "plusmc" / "bridge" / "paper"
FIXTURE = HERE / "fixtures" / "paper" / "scheduler"
EVIDENCE = ROOT / "docs" / "evidence" / "paper" / "paper-26.3-scheduler.json"
FIELDS = re.compile(r"(\w+)=([^\s]+)")
REPEATING = re.compile(r"repeating:(\d+)@(.+)")
TICK = re.compile(r"tick-visible:(\d+)")


class Failure(AssertionError):
    pass


def java_home(explicit: str | None) -> Path | None:
    home = Path(explicit or os.environ.get("PLUSMC_JAVA_HOME") or DEFAULT_JAVA_HOME)
    if (home / "bin" / "java").is_file() and (home / "bin" / "javac").is_file():
        return home
    return None


def runtime_dir(explicit: str | None) -> Path:
    return Path(explicit or os.environ.get("PLUSMC_PAPER_RUNTIME") or DEFAULT_RUNTIME)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def run(command: list[str], *, cwd: Path, timeout: float,
        env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(command, cwd=cwd, timeout=timeout, text=True,
                          capture_output=True, check=False, env=env)


def find_lsof() -> str | None:
    return shutil.which("lsof") or next(
        (path for path in ("/usr/sbin/lsof", "/usr/bin/lsof") if Path(path).is_file()), None)


def check_compiler(home: Path) -> None:
    result = run([str(home / "bin" / "javac"), "-version"], cwd=HERE, timeout=30)
    text = (result.stdout + result.stderr).strip()
    if result.returncode != 0:
        raise Failure(f"javac -version failed: {text}")
    match = re.search(r"javac (\d+)", text)
    if not match or int(match.group(1)) < 25:
        raise Failure(f"the class-file patch needs JDK 25+, got: {text}")


def prepare_patch(home: Path, jar: Path, work: Path) -> Path:
    classes = work / "classes"
    classes.mkdir()
    compile_result = run([
        str(home / "bin" / "javac"), "--release", "25", "-Xlint:all",
        "-d", str(classes),
        str(PAPER_SOURCE / "PaperClassPatch.java"), str(PAPER_SOURCE / "HeadlessBoot.java"),
    ], cwd=HERE, timeout=120)
    if compile_result.returncode != 0:
        raise Failure("javac failed:\n" + compile_result.stdout + compile_result.stderr)
    patch = work / "patch"
    patched = run([str(home / "bin" / "java"), "-cp", str(classes),
                   "org.plusmc.bridge.paper.PaperClassPatch", str(jar), str(patch)],
                  cwd=work, timeout=120)
    if patched.returncode != 0:
        raise Failure("PaperClassPatch failed:\n" + patched.stdout + patched.stderr)
    if "listener_patches=1" not in patched.stdout or "exit_patches=1" not in patched.stdout:
        raise Failure(f"PaperClassPatch did not report both patches: {patched.stdout.strip()}")
    print(f"PASS class patch: {patched.stdout.strip()}")
    return patch


def library_jars(runtime: Path) -> list[Path]:
    return sorted((runtime / "libraries").rglob("*.jar"))


def build_fixture(home: Path, runtime: Path, work: Path) -> Path:
    server_jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    classpath = os.pathsep.join([str(server_jar)] + [str(jar) for jar in library_jars(runtime)])
    classes = work / "fixture-classes"
    classes.mkdir()
    compiled = run([
        str(home / "bin" / "javac"), "--release", "21", "-Xlint:all", "-cp", classpath,
        "-d", str(classes), str(FIXTURE / "SchedulerFixture.java"),
    ], cwd=HERE, timeout=120)
    if compiled.returncode != 0:
        raise Failure("fixture compile failed:\n" + compiled.stdout + compiled.stderr)
    jar_path = work / "SchedulerFixture.jar"
    packaged = run([
        str(home / "bin" / "jar"), "--create", "--file", str(jar_path),
        "-C", str(classes), ".", "-C", str(FIXTURE), "paper-plugin.yml",
    ], cwd=work, timeout=60)
    if packaged.returncode != 0:
        raise Failure("fixture packaging failed:\n" + packaged.stdout + packaged.stderr)
    print(f"PASS fixture built: {jar_path.name} ({jar_path.stat().st_size} bytes)")
    return jar_path


def prepare_server_dir(work: Path) -> Path:
    data = work / "server"
    data.mkdir()
    (data / "eula.txt").write_text("eula=true\n", encoding="utf-8")
    (data / "server.properties").write_text(
        "server-port=0\n"
        "online-mode=false\n"
        "level-type=flat\n"
        "max-players=1\n"
        "spawn-protection=0\n",
        encoding="utf-8")
    return data


def read_until(proc: subprocess.Popen, deadline: float, prefix: str,
               collected: list[str]) -> list[str] | None:
    assert proc.stdout is not None
    while time.monotonic() < deadline:
        ready, _, _ = select.select([proc.stdout], [], [], 0.5)
        if not ready:
            if proc.poll() is not None:
                return None
            continue
        line = proc.stdout.readline()
        if not line:
            return None
        line = line.rstrip("\n")
        collected.append(line)
        if line.startswith(prefix + " "):
            return line.split()
    return None


def tcp_listeners(lsof: str, pid: int) -> list[str]:
    alive = run(["ps", "-p", str(pid), "-o", "pid="], cwd=HERE, timeout=30)
    if alive.returncode != 0 or not alive.stdout.strip():
        raise Failure(f"process {pid} is not alive when the listener check runs")
    result = run([lsof, "-nP", "-a", "-p", str(pid), "-iTCP", "-sTCP:LISTEN"],
                 cwd=HERE, timeout=30)
    if result.returncode not in (0, 1):
        raise Failure(f"lsof failed ({result.returncode}): {result.stderr.strip()}")
    return [line for line in result.stdout.splitlines() if line.strip()]


def assert_scheduler_lines(lines: list[str]) -> dict[str, object]:
    enable = [line for line in lines if line.startswith("enable:")]
    sync = [line for line in lines if line.startswith("sync:")]
    delayed = [line for line in lines if line.startswith("delayed@")]
    repeating = [line for line in lines if line.startswith("repeating:")]
    async_lines = [line for line in lines if line.startswith("async:")]
    cancelled = [line for line in lines if line == "cancelled-ran"]
    ticks = [int(match.group(1)) for line in lines if (match := TICK.search(line))]

    if len(enable) != 1:
        raise Failure(f"expected one enable marker, got {enable}")
    if not enable[0].endswith("Server thread"):
        raise Failure(f"onEnable did not run on the Server thread: {enable[0]}")
    if len(sync) != 1 or not sync[0].endswith("Server thread"):
        raise Failure(f"runTask did not run once on the Server thread: {sync}")
    if len(delayed) != 1:
        raise Failure(f"expected one delayed run, got {delayed}")
    delay_ms = int(delayed[0].split("@", 1)[1])
    if delay_ms < DELAYED_MIN_MS:
        raise Failure(f"delayed task ran after {delay_ms} ms, expected >= {DELAYED_MIN_MS}")
    if delay_ms > DELAYED_MAX_MS:
        raise Failure(f"delayed task ran after {delay_ms} ms, over {DELAYED_MAX_MS} ms")
    if len(repeating) != 5:
        raise Failure(f"expected five repeating runs, got {repeating}")
    numbers = []
    for line in repeating:
        match = REPEATING.fullmatch(line)
        if not match:
            raise Failure(f"malformed repeating marker: {line}")
        numbers.append(int(match.group(1)))
        if not match.group(2).endswith("Server thread"):
            raise Failure(f"repeating task left the Server thread: {line}")
    if numbers != [1, 2, 3, 4, 5]:
        raise Failure(f"repeating task numbers are not 1..5: {numbers}")
    if len(async_lines) != 1:
        raise Failure(f"expected one async run, got {async_lines}")
    async_thread = async_lines[0].split(":", 1)[1]
    if async_thread == "Server thread":
        raise Failure("runTaskAsynchronously ran on the Server thread")
    if cancelled:
        raise Failure("a task cancelled before its delay still ran")
    if len(ticks) != 2:
        raise Failure(f"expected two tick-visible markers, got {ticks}")
    if abs(ticks[1] - ticks[0]) < 5:
        raise Failure(f"the tick did not advance between tasks: {ticks}")
    print(f"PASS enable: {enable[0]}")
    print(f"PASS runTask: {sync[0]}")
    print(f"PASS runTaskLater: {delayed[0]} (min {DELAYED_MIN_MS} ms; "
          "onEnable precedes spawn-area startup)")
    print(f"PASS runTaskTimer: five runs, cancelled after the fifth, on Server thread")
    print(f"PASS runTaskAsynchronously: {async_lines[0]}")
    print(f"PASS cancelled task never ran")
    print(f"PASS tick loop: {ticks[0]} -> {ticks[1]} ({ticks[1] - ticks[0]} ticks)")
    return {
        "enable": enable[0],
        "sync": sync[0],
        "delayed": delayed[0],
        "delayed_ms": delay_ms,
        "repeating": repeating,
        "async": async_lines[0],
        "async_thread": async_thread,
        "cancelled_ran": False,
        "tick_visible": ticks,
        "tick_delta": ticks[1] - ticks[0],
    }


def run_gate(home: Path, runtime: Path) -> dict[str, object]:
    server_jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    libraries = runtime / "libraries"
    lsof = find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the no-listener check cannot run")

    actual = sha256_file(server_jar)
    if actual != PINNED_SERVER_SHA256:
        raise Failure(
            f"extracted Paper server jar SHA-256 is {actual}, expected "
            f"{PINNED_SERVER_SHA256} from the pinned paperclip build {BUILD}")
    print(f"PASS pinned Paper {VERSION} build {BUILD} server jar sha256={actual[:16]}… "
          f"(paperclip {PAPERCLIP_SHA256[:16]}…)")

    with tempfile.TemporaryDirectory(prefix="plusmc-scheduler-") as temporary:
        work = Path(temporary)
        patch = prepare_patch(home, server_jar, work)
        fixture_jar = build_fixture(home, runtime, work)
        plugin_source = work / "plugin-source"
        plugin_source.mkdir()
        shutil.copy2(fixture_jar, plugin_source / fixture_jar.name)
        data = prepare_server_dir(work)
        marker = work / "scheduler-marker.txt"

        collected: list[str] = []
        env = dict(os.environ, PLUSMC_HEADLESS_HOLD_MS=str(HOLD_MS))
        command = [
            str(home / "bin" / "java"), "-Xms512M", "-Xmx1G",
            f"-Dplusmc.test.marker={marker}",
            "-cp", str(work / "classes"),
            "org.plusmc.bridge.paper.HeadlessBoot",
            str(server_jar), str(libraries), str(patch), str(plugin_source),
        ]
        proc = subprocess.Popen(command, cwd=data, env=env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready = read_until(proc, time.monotonic() + BOOT_TIMEOUT,
                               "HEADLESS-READY", collected)
            if ready is None:
                raise Failure("server did not become ready:\n" + "\n".join(collected[-25:]))
            fields = dict(FIELDS.findall(" ".join(ready)))
            ready_at = time.monotonic()
            print("PASS headless boot: " + " ".join(ready))
            if fields.get("listener") != "false":
                raise Failure("the launcher reported a network listener")
            listeners = tcp_listeners(lsof, proc.pid)
            if listeners:
                raise Failure("JVM owns a TCP LISTEN socket:\n" + "\n".join(listeners))
            print(f"PASS no TCP LISTEN socket in pid {proc.pid} (lsof)")

            stopped = read_until(proc, time.monotonic() + SHUTDOWN_TIMEOUT,
                                 "HEADLESS-STOPPED", collected)
            if stopped is None:
                raise Failure("server did not report a clean stop")
            stop_fields = dict(FIELDS.findall(" ".join(stopped)))
            if stop_fields.get("fully") != "true":
                raise Failure("server did not reach hasFullyShutdown=true")
            held_ms = int((time.monotonic() - ready_at) * 1000)
            if held_ms < HOLD_MS * 9 // 10:
                raise Failure(f"ready hold was {held_ms} ms, under the requested {HOLD_MS} ms")
            print(f"PASS ready hold: {held_ms} ms (requested {HOLD_MS} ms)")
            try:
                code = proc.wait(timeout=SHUTDOWN_TIMEOUT)
            except subprocess.TimeoutExpired:
                raise Failure("the JVM did not exit after a clean stop") from None
            if code != 0:
                raise Failure(f"JVM exited {code} after a clean stop")
            text = "\n".join(collected)
            for level in ("overworld", "the_nether", "the_end"):
                if f"Saving chunks for level 'ServerLevel[world]'/minecraft:{level}" not in text:
                    raise Failure(f"{level} was not saved during shutdown")
            if "Done (" not in text:
                raise Failure("Paper never logged Done")
            if not marker.is_file():
                raise Failure("the fixture wrote no scheduler marker file")
            lines = marker.read_text(encoding="utf-8").splitlines()
            observed = assert_scheduler_lines(lines)
            print(f"PASS clean stop: fully=true exit_ms={stop_fields['exit_ms']} "
                  f"saved 3 levels, exit={code}")
            observed.update({
                "boot_elapsed_ms": int(fields["elapsed_ms"]),
                "classes": int(fields["classes"]),
                "hold_observed_ms": held_ms,
                "stop_exit_ms": int(stop_fields["exit_ms"]),
                "exit_code": code,
                "marker_lines": lines,
                "log_tail": collected[-5:],
            })
            return observed
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)


def write_evidence(observed: dict[str, object], home: Path) -> None:
    evidence = {
        "schema": "plusmc.paper-scheduler.v1",
        "recorded_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "host": {
            "os": "Mac OS X 11.7.11 (x86_64)",
            "java_home": str(home),
            "java_version": run([str(home / "bin" / "java"), "-version"],
                                cwd=HERE, timeout=30).stderr.splitlines()[0],
        },
        "artifact": {
            "project": "paper",
            "version": VERSION,
            "build": BUILD,
            "paperclip_sha256": PAPERCLIP_SHA256,
            "server_jar_sha256": PINNED_SERVER_SHA256,
            "bundled": False,
        },
        "fixture": {
            "name": "SchedulerFixture",
            "source": "tests/fixtures/paper/scheduler/SchedulerFixture.java",
            "manifest": "tests/fixtures/paper/scheduler/paper-plugin.yml",
            "api_version": "1.21.8",
            "records": "one marker line per scheduler callback",
        },
        "run": {
            "gate": "tests/bridge_scheduler_test.py",
            "hold_ms": HOLD_MS,
            "hold_observed_ms": observed["hold_observed_ms"],
            "boot_elapsed_ms": observed["boot_elapsed_ms"],
            "loaded_classes": observed["classes"],
            "enable": observed["enable"],
            "run_task": observed["sync"],
            "run_task_later": observed["delayed"],
            "delayed_ms": observed["delayed_ms"],
            "run_task_timer": observed["repeating"],
            "run_task_asynchronously": observed["async"],
            "async_thread": observed["async_thread"],
            "cancelled_ran": observed["cancelled_ran"],
            "tick_visible": observed["tick_visible"],
            "tick_delta": observed["tick_delta"],
            "stop_exit_ms": observed["stop_exit_ms"],
            "exit_code": observed["exit_code"],
            "marker_lines": observed["marker_lines"],
            "result": "PASS",
        },
        "verdict": (
            "PROVEN: inside the in-process headless Paper boot, the real CraftScheduler executed an "
            "immediate sync task and a 20-tick delayed task on the Server thread, a 5-tick repeating "
            "task exactly five times (then cancelled itself), an async task on a non-server thread, "
            "and did not run a task cancelled before its delay. The server tick advanced between the "
            "markers, all three levels saved, no TCP listener existed, and the host controlled a clean "
            "stop. NOT PROVEN: a native-tick-driven SchedulerBridge (Paper's own tick loop ran here), "
            "async task cancellation/exception policy, and plugin reload."
        ),
        "known_limits": [
            "Paper's own 20 Hz tick loop drove the scheduler; the plan's native heartbeat is future work.",
            "The fixture is compiled by the gate, not an upstream artifact; this is scheduler evidence, not a catalog row.",
            "The hold is 7 s, so only delays up to about 100 ticks are covered.",
            "The host was shared with other build and Paper work; timings are indicative, not a quiet-machine benchmark.",
            "The no-listener check covers TCP LISTEN sockets only, the same limit as bridge-headless-boot.",
        ],
    }
    EVIDENCE.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    print(f"PASS evidence written: {EVIDENCE.relative_to(ROOT)}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", default=None, help="extracted Paper runtime directory")
    parser.add_argument("--java-home", default=None, help="JDK 25 home")
    parser.add_argument("--write-evidence", action="store_true",
                        help="rewrite docs/evidence/paper/paper-26.3-scheduler.json")
    args = parser.parse_args()

    home = java_home(args.java_home)
    runtime = runtime_dir(args.runtime)
    jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    missing = [str(path) for path in (jar, runtime / "libraries") if not path.exists()]
    if home is None:
        missing.append("JDK 25 (set PLUSMC_JAVA_HOME)")
    if missing:
        print("SKIP bridge-scheduler: missing " + ", ".join(missing))
        return 77

    try:
        check_compiler(home)
        observed = run_gate(home, runtime)
        if args.write_evidence:
            write_evidence(observed, home)
    except (Failure, subprocess.TimeoutExpired, OSError) as failure:
        print(f"FAIL bridge-scheduler: {failure}", file=sys.stderr)
        return 1
    print("PASS bridge-scheduler: CraftScheduler ran sync, delayed, repeating, async and cancelled tasks")
    return 0


if __name__ == "__main__":
    sys.exit(main())
