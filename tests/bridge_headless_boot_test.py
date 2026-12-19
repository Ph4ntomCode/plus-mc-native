#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `bridge-headless-boot` gate (docs/PAPER_100_PLAN.md §2.2, §5 slice 2).

Slice 0 proved that a real Paper 26.3 process boots headless. This gate proves
the next claim: the same genuine Paper classes boot *inside one JVM* with no
network listener, zero plugins, three prepared levels, and a shutdown the host
controls.

The two needed behaviours have no Paper switch, so `PaperClassPatch` rewrites
two classes before load (the JDK 25 class-file API, no ByteBuddy):

  * `ServerConnectionListener.startTcpServerListener(SocketAddress)` becomes a
    plain return, so no TCP socket is bound.
  * `DedicatedServer.onServerExit()` still saves and drains, but its
    `System.exit` call is dropped, so Paper cannot end the host process.

The gate then holds the ready server for a few seconds while it asks `lsof`
for a TCP LISTEN socket owned by the JVM. A listener is a failure, not a
warning. A boot without the patch, or a Paper update that moves either method,
fails closed in `PaperClassPatch`.

Run:
  bridge_headless_boot_test.py [--runtime DIR] [--java-home DIR]

The default runtime is `$PLUSMC_PAPER_RUNTIME` or /tmp/plusmc-paper-runtime:
the extracted Paper server jar plus its libraries, which `tools/paper_artifact.py`
and one paperclip run prepare. Without it the gate prints SKIP and exits 77.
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
import zipfile
from pathlib import Path

VERSION = "26.3"
BUILD = 273
# The paperclip artifact (pinned by `paper-artifact`) is 2279e4e0…; it extracts
# and patches `versions/26.3/paper-26.3.jar`, which is what a bridge class path
# loads. That derived jar is deterministic for a pinned paperclip build, so it
# is pinned separately: a changed server jar must fail, not boot silently.
PAPERCLIP_SHA256 = "2279e4e07120679c8847eee24565b37494b8189b7fd9f33767a3757f2f041364"
PINNED_SERVER_SHA256 = "8f7a7e5bcf7c0554866b8786aa91255355f4e2f51c7b37dfb04c28a4b6488de8"
DEFAULT_RUNTIME = "/tmp/plusmc-paper-runtime"
DEFAULT_JAVA_HOME = "/Library/Java/JavaVirtualMachines/temurin-25.jdk/Contents/Home"

BOOT_TIMEOUT = 120.0
SHUTDOWN_TIMEOUT = 120.0
BOOT_CEILING_MS = 90_000
SHUTDOWN_CEILING_MS = 120_000
HOLD_MS = 8_000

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
        str(SOURCE / "PaperClassPatch.java"), str(SOURCE / "HeadlessBoot.java"),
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
    # The patch must refuse a jar that does not contain Paper's classes: an
    # unpatched boot would bind a socket or let Paper exit the host, so a
    # silent pass here is a real regression, not a hypothetical one.
    empty = work / "not-paper.jar"
    with zipfile.ZipFile(empty, "w") as archive:
        archive.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\n")
    refused = run([str(home / "bin" / "java"), "-cp", str(classes),
                   "org.plusmc.bridge.paper.PaperClassPatch", str(empty),
                   str(work / "refused-patch")], cwd=work, timeout=120)
    output = refused.stdout + refused.stderr
    if refused.returncode == 0 or "not in Paper jar" not in output:
        raise Failure("PaperClassPatch did not fail closed on a jar without the "
                      "Paper classes: " + output.strip())
    print("PASS patch fails closed on a jar without the Paper classes")
    return patch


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
    """Read stdout lines until `prefix=` appears, or the deadline passes."""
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
    assert_alive = run(["ps", "-p", str(pid), "-o", "pid="], cwd=HERE, timeout=30)
    if assert_alive.returncode != 0 or not assert_alive.stdout.strip():
        raise Failure(f"process {pid} is not alive when the listener check runs")
    result = run([lsof, "-nP", "-a", "-p", str(pid), "-iTCP", "-sTCP:LISTEN"],
                 cwd=HERE, timeout=30)
    if result.returncode not in (0, 1):
        raise Failure(f"lsof failed ({result.returncode}): {result.stderr.strip()}")
    return [line for line in result.stdout.splitlines() if line.strip()]


def run_gate(home: Path, runtime: Path) -> None:
    jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    libraries = runtime / "libraries"
    lsof = find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the no-listener claim cannot be checked")

    actual = sha256_file(jar)
    if actual != PINNED_SERVER_SHA256:
        raise Failure(
            f"extracted Paper server jar SHA-256 is {actual}, expected "
            f"{PINNED_SERVER_SHA256} from the pinned paperclip build {BUILD}")
    print(f"PASS pinned Paper {VERSION} build {BUILD} server jar "
          f"sha256={actual[:16]}… (paperclip {PAPERCLIP_SHA256[:16]}…)")

    with tempfile.TemporaryDirectory(prefix="plusmc-headless-boot-") as temporary:
        work = Path(temporary)
        patch = prepare_patch(home, jar, work)
        data = prepare_server_dir(work)
        collected: list[str] = []
        env = dict(os.environ, PLUSMC_HEADLESS_HOLD_MS=str(HOLD_MS))
        command = [
            str(home / "bin" / "java"), "-Xms512M", "-Xmx1G",
            "-cp", str(work / "classes"),
            "org.plusmc.bridge.paper.HeadlessBoot",
            str(jar), str(libraries), str(patch),
        ]
        proc = subprocess.Popen(command, cwd=data, env=env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready = read_until(proc, time.monotonic() + BOOT_TIMEOUT,
                               "HEADLESS-READY", collected)
            if ready is None:
                tail = "\n".join(collected[-25:])
                raise Failure("server did not become ready:\n" + tail)
            fields = dict(FIELDS.findall(" ".join(ready)))
            ready_at = time.monotonic()
            print("PASS headless boot: " + " ".join(ready))
            if int(fields["pid"]) != proc.pid:
                raise Failure(f"ready pid {fields['pid']} is not the gate process {proc.pid}")
            if fields["plugins"] != "0":
                raise Failure(f"expected zero plugins, got {fields['plugins']}")
            if fields["levels"] != "3":
                raise Failure(f"expected three prepared levels, got {fields['levels']}")
            if fields["listener"] != "false":
                raise Failure("the launcher reported a network listener")
            classes = int(fields["classes"])
            if not 20_000 <= classes <= 40_000:
                raise Failure(f"class count {classes} is outside the expected Paper range")
            elapsed = int(fields["elapsed_ms"])
            if elapsed > BOOT_CEILING_MS:
                raise Failure(f"boot took {elapsed} ms, over the {BOOT_CEILING_MS} ms ceiling")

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
            exit_ms = int(stop_fields["exit_ms"])
            if exit_ms > SHUTDOWN_CEILING_MS:
                raise Failure(f"shutdown took {exit_ms} ms, over the {SHUTDOWN_CEILING_MS} ms ceiling")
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
            if "FAILED TO BIND" in text:
                raise Failure("Paper tried to bind a port")
            print(f"PASS clean stop: fully=true exit_ms={exit_ms} saved 3 levels, exit={code}")
            print(f"PASS boot timing: elapsed_ms={elapsed} classes={classes} "
                  f"budget_ms={BOOT_CEILING_MS}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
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
        print("SKIP bridge-headless-boot: missing " + ", ".join(missing))
        return 77

    try:
        check_compiler(home)
        run_gate(home, runtime)
    except (Failure, subprocess.TimeoutExpired, OSError) as failure:
        print(f"FAIL bridge-headless-boot: {failure}", file=sys.stderr)
        return 1
    print("PASS bridge-headless-boot: real Paper boots in-process, headless, and stops cleanly")
    return 0


if __name__ == "__main__":
    sys.exit(main())
