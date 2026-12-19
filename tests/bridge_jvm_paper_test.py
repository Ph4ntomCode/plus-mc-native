#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `bridge-jvm-paper` gate (docs/PAPER_100_PLAN.md §2.2, slice 2b).

Slice 2 proved that real Paper boots in-process from a standalone driver. This
gate proves the next claim: +MC's own `JvmHost` starts the bridge JVM, boots the
same genuine Paper classes inside it, opens no TCP listener, stops Paper
through its own save path, and then destroys the JVM.

The Paper server JAR is never on the application class path. The gate builds a
small `plusmc-paper-boot.jar` from `EmbeddedPaper.java` (JDK 25), and the native
host passes it to the bridge loader as a system property. The two
`PaperClassPatch` rewrites are prepared exactly as `bridge-headless-boot` does.

Run:
  bridge_jvm_paper_test.py --host PATH --bridge-jar PATH [--runtime DIR]
                           [--java-home DIR]

Without the Paper runtime or JDK 25 the gate prints SKIP and exits 77.
"""
from __future__ import annotations

import argparse
import hashlib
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
STOP_TIMEOUT = 120.0
HOLD_MS = 4000

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "java" / "bridge" / "src" / "org" / "plusmc" / "bridge" / "paper"
FIELDS = re.compile(r"(\w+)=([^\s]+)")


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


def run(command: list[str], *, cwd: Path, timeout: float) -> subprocess.CompletedProcess:
    return subprocess.run(command, cwd=cwd, timeout=timeout, text=True,
                          capture_output=True, check=False)


def find_lsof() -> str | None:
    return shutil.which("lsof") or next(
        (path for path in ("/usr/sbin/lsof", "/usr/bin/lsof") if Path(path).is_file()), None)


def check_compiler(home: Path) -> None:
    result = run([str(home / "bin" / "javac"), "-version"], cwd=HERE, timeout=30)
    text = (result.stdout + result.stderr).strip()
    match = re.search(r"javac (\d+)", text)
    if result.returncode != 0 or not match or int(match.group(1)) < 25:
        raise Failure(f"the Paper boot classes need JDK 25+, got: {text}")


def prepare(home: Path, runtime: Path, work: Path) -> tuple[Path, Path, Path]:
    jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    actual = sha256_file(jar)
    if actual != PINNED_SERVER_SHA256:
        raise Failure(f"extracted Paper server jar SHA-256 is {actual}, expected "
                      f"{PINNED_SERVER_SHA256} from paperclip build {BUILD}")
    print(f"PASS pinned Paper {VERSION} build {BUILD} server jar "
          f"sha256={actual[:16]}… (paperclip {PAPERCLIP_SHA256[:16]}…)")

    patch_classes = work / "patch-classes"
    patch_classes.mkdir()
    compiled = run([str(home / "bin" / "javac"), "--release", "25", "-d",
                    str(patch_classes), str(SOURCE / "PaperClassPatch.java")],
                   cwd=work, timeout=120)
    if compiled.returncode != 0:
        raise Failure("javac failed:\n" + compiled.stdout + compiled.stderr)
    patch = work / "patch"
    patched = run([str(home / "bin" / "java"), "-cp", str(patch_classes),
                   "org.plusmc.bridge.paper.PaperClassPatch", str(jar), str(patch)],
                  cwd=work, timeout=120)
    if patched.returncode != 0:
        raise Failure("PaperClassPatch failed:\n" + patched.stdout + patched.stderr)
    if "listener_patches=1" not in patched.stdout or "exit_patches=1" not in patched.stdout:
        raise Failure(f"PaperClassPatch did not report both patches: {patched.stdout.strip()}")
    print(f"PASS class patch: {patched.stdout.strip()}")

    boot_classes = work / "boot-classes"
    boot_classes.mkdir()
    compiled = run([str(home / "bin" / "javac"), "--release", "25", "-d",
                    str(boot_classes), str(SOURCE / "EmbeddedPaper.java")],
                   cwd=work, timeout=120)
    if compiled.returncode != 0:
        raise Failure("EmbeddedPaper javac failed:\n" + compiled.stdout + compiled.stderr)
    boot_jar = work / "plusmc-paper-boot.jar"
    archived = run([str(home / "bin" / "jar"), "--create", "--file", str(boot_jar),
                    "-C", str(boot_classes), "."], cwd=work, timeout=120)
    if archived.returncode != 0:
        raise Failure("paper boot jar failed:\n" + archived.stdout + archived.stderr)
    print(f"PASS paper boot jar: {boot_jar.name} ({boot_jar.stat().st_size} bytes)")
    return jar, patch, boot_jar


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
               collected: list[str]) -> str | None:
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
            return line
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


def run_gate(host: Path, bridge: Path, home: Path, runtime: Path) -> None:
    lsof = find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the no-listener claim cannot be checked")
    with tempfile.TemporaryDirectory(prefix="plusmc-jvm-paper-") as temporary:
        work = Path(temporary)
        jar, patch, boot_jar = prepare(home, runtime, work)
        data = prepare_server_dir(work)
        parent = work / "parent"
        parent.mkdir()
        collected: list[str] = []
        command = [
            str(host),
            "--java-home", str(home),
            "--bridge-jar", str(bridge),
            "--paper-boot-jar", str(boot_jar),
            "--server-jar", str(jar),
            "--libraries", str(runtime / "libraries"),
            "--patch-dir", str(patch),
            "--data-dir", str(data),
            "--second-boot-must-fail",
            "--hold-ms", str(HOLD_MS),
        ]
        proc = subprocess.Popen(command, cwd=parent, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready_line = read_until(proc, time.monotonic() + BOOT_TIMEOUT,
                                    "BRIDGE-PAPER-READY", collected)
            if ready_line is None:
                raise Failure("JvmHost did not boot Paper:\n" + "\n".join(collected[-30:]))
            ready_at = time.monotonic()
            fields = dict(FIELDS.findall(ready_line))
            print("PASS JvmHost booted Paper: " + ready_line)
            if fields.get("plugins") != "0":
                raise Failure(f"expected zero plugins, got {fields.get('plugins')}")
            if fields.get("levels") != "3":
                raise Failure(f"expected three levels, got {fields.get('levels')}")
            if fields.get("listener") != "false":
                raise Failure("the embedded boot reported a network listener")
            elapsed = int(fields.get("elapsed_ms", "0"))
            if elapsed <= 0 or elapsed > 120_000:
                raise Failure(f"implausible boot time: {elapsed} ms")

            listeners = tcp_listeners(lsof, proc.pid)
            if listeners:
                raise Failure("JVM owns a TCP LISTEN socket:\n" + "\n".join(listeners))
            print(f"PASS no TCP LISTEN socket in pid {proc.pid} (lsof)")
            leaked = [name for name in ("world", "plugins", "logs", "server.properties")
                      if (parent / name).exists()]
            if leaked:
                raise Failure("Paper wrote into the host working directory: "
                              + ", ".join(leaked))
            print("PASS Paper data stayed out of the host working directory")

            stopped_line = read_until(proc, time.monotonic() + STOP_TIMEOUT,
                                      "BRIDGE-PAPER-STOPPED", collected)
            if stopped_line is None:
                raise Failure("JvmHost did not stop Paper:\n" + "\n".join(collected[-30:]))
            stopped = dict(FIELDS.findall(stopped_line))
            if stopped.get("fully") != "true":
                raise Failure("Paper did not reach hasFullyShutdown=true")
            held_ms = int((time.monotonic() - ready_at) * 1000)
            if held_ms < HOLD_MS * 9 // 10:
                raise Failure(f"ready hold was {held_ms} ms, under {HOLD_MS} ms")
            print(f"PASS Paper stopped: {stopped_line} (held {held_ms} ms)")

            try:
                code = proc.wait(timeout=STOP_TIMEOUT)
            except subprocess.TimeoutExpired:
                raise Failure("the JVM did not exit after Paper stopped") from None
            # The final line can still sit in the pipe buffer after the process
            # exits; select() on the fd does not see it. Drain it explicitly.
            if proc.stdout is not None:
                collected.extend(proc.stdout.read().splitlines())
            text = "\n".join(collected)
            if "BRIDGE-JVM-STOPPED" not in text:
                raise Failure("JvmHost did not report a completed host teardown:\n"
                              + "\n".join(collected[-10:]))
            if "BRIDGE-SECOND-BOOT-REFUSED" not in text:
                raise Failure("a second Paper boot was not refused:\n"
                              + "\n".join(collected[-10:]))
            for expected in ("world", "logs"):
                if not (data / expected).exists():
                    raise Failure(f"Paper did not write {expected}/ into its data directory")
            if code != 0:
                raise Failure(f"plusmc-paper-host exited {code}")
            for level in ("overworld", "the_nether", "the_end"):
                if f"Saving chunks for level 'ServerLevel[world]'/minecraft:{level}" not in text:
                    raise Failure(f"{level} was not saved during shutdown")
            if "Done (" not in text:
                raise Failure("Paper never logged Done")
            print(f"PASS host exit: exit={code}, three levels saved, data dir isolated")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, help="plusmc-paper-host binary")
    parser.add_argument("--bridge-jar", required=True, help="plusmc-bridge.jar")
    parser.add_argument("--runtime", default=None, help="extracted Paper runtime directory")
    parser.add_argument("--java-home", default=None, help="JDK 25 home")
    args = parser.parse_args()

    home = java_home(args.java_home)
    runtime = runtime_dir(args.runtime)
    jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    missing = [str(path) for path in (jar, runtime / "libraries") if not path.exists()]
    if home is None:
        missing.append("JDK 25 (set PLUSMC_JAVA_HOME)")
    if missing:
        print("SKIP bridge-jvm-paper: missing " + ", ".join(missing))
        return 77

    try:
        check_compiler(home)
        run_gate(Path(args.host).resolve(), Path(args.bridge_jar).resolve(), home, runtime)
    except (Failure, subprocess.TimeoutExpired, OSError) as failure:
        print(f"FAIL bridge-jvm-paper: {failure}", file=sys.stderr)
        return 1
    print("PASS bridge-jvm-paper: JvmHost boots and stops real Paper in-process")
    return 0


if __name__ == "__main__":
    sys.exit(main())
