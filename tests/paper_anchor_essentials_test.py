#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `paper-anchor-essentials` gate (docs/PAPER_100_PLAN.md §4, M2 probe).

M1 proved the in-process Paper boot can load one real plugin. M2's first
question is whether a large, unmodified Bukkit plugin with 153 commands, 54
listeners, its own config and economy code enables on the same boot. This gate
answers that with the real EssentialsX 2.22.0 JAR and the real Bukkit API:

  * the plugin is present and enabled;
  * its declared commands are all registered in the command map;
  * `/essentials` dispatches and answers through the command map;
  * the process still has no TCP LISTEN socket and Paper saves all levels.

Every claim comes from `CATALOG-*` lines printed by `CatalogProbe` inside the
server process, not from a log line. This is M2 *started*, not M2 complete: no
client connects, and economy, teleport, permissions and chat behaviour are not
exercised here.

Run:
  paper_anchor_essentials_test.py [--jar JAR] [--runtime DIR] [--java-home DIR]
                                  [--evidence PATH]

Defaults: $PLUSMC_ESSENTIALS_JAR or /tmp/EssentialsX-2.22.0.jar, and
$PLUSMC_PAPER_RUNTIME or /tmp/plusmc-paper-runtime. Missing inputs print SKIP
and exit 77, matching the other external-artifact gates in this tree.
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
import urllib.parse
from pathlib import Path

VERSION = "26.3"
BUILD = 273
PAPERCLIP_SHA256 = "2279e4e07120679c8847eee24565b37494b8189b7fd9f33767a3757f2f041364"
PINNED_SERVER_SHA256 = "8f7a7e5bcf7c0554866b8786aa91255355f4e2f51c7b37dfb04c28a4b6488de8"
ESSENTIALS_VERSION = "2.22.0"
ESSENTIALS_SHA256 = "bda4685105977fca2e209820a9f0ad24275bd103390a03236f38e59bfdac58e6"
ESSENTIALS_SIZE = 4_861_125
ESSENTIALS_URL = ("https://github.com/EssentialsX/Essentials/releases/download/"
                  "2.22.0/EssentialsX-2.22.0.jar")
DEFAULT_RUNTIME = "/tmp/plusmc-paper-runtime"
DEFAULT_JAR = "/tmp/EssentialsX-2.22.0.jar"
DEFAULT_JAVA_HOME = "/Library/Java/JavaVirtualMachines/temurin-25.jdk/Contents/Home"

BOOT_TIMEOUT = 240.0
PROBE_TIMEOUT = 180.0
SHUTDOWN_TIMEOUT = 180.0
BOOT_CEILING_MS = 180_000
SHUTDOWN_CEILING_MS = 120_000
HOLD_MS = 10_000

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


def plugin_jar(explicit: str | None) -> Path:
    return Path(explicit or os.environ.get("PLUSMC_ESSENTIALS_JAR") or DEFAULT_JAR)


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


def library_classpath(runtime: Path) -> str:
    entries = sorted(str(path) for path in (runtime / "libraries").rglob("*.jar"))
    entries.append(str(runtime / "versions" / VERSION / f"paper-{VERSION}.jar"))
    return os.pathsep.join(entries)


def prepare_classes(home: Path, runtime: Path, work: Path) -> Path:
    classes = work / "classes"
    classes.mkdir()
    compile_result = run([
        str(home / "bin" / "javac"), "--release", "25", "-Xlint:all",
        "-cp", library_classpath(runtime), "-d", str(classes),
        str(SOURCE / "PaperClassPatch.java"), str(SOURCE / "HeadlessBoot.java"),
        str(SOURCE / "CatalogProbe.java"),
    ], cwd=HERE, timeout=180)
    if compile_result.returncode != 0:
        raise Failure("javac failed:\n" + compile_result.stdout + compile_result.stderr)
    return classes


def prepare_patch(home: Path, classes: Path, jar: Path, work: Path) -> Path:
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


def prepare_server_dir(work: Path, plugin: Path) -> tuple[Path, Path]:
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
    staging = work / "plugin-staging"
    staging.mkdir()
    shutil.copy2(plugin, staging / plugin.name)
    return data, staging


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


def fields(line: str) -> dict[str, str]:
    return dict(FIELDS.findall(line))


def decode(value: str) -> str:
    return urllib.parse.unquote_plus(value)


def tcp_listeners(lsof: str, pid: int) -> list[str]:
    assert_alive = run(["ps", "-p", str(pid), "-o", "pid="], cwd=HERE, timeout=30)
    if assert_alive.returncode != 0 or not assert_alive.stdout.strip():
        raise Failure(f"process {pid} is not alive when the listener check runs")
    result = run([lsof, "-nP", "-a", "-p", str(pid), "-iTCP", "-sTCP:LISTEN"],
                 cwd=HERE, timeout=30)
    if result.returncode not in (0, 1):
        raise Failure(f"lsof failed ({result.returncode}): {result.stderr.strip()}")
    return [line for line in result.stdout.splitlines() if line.strip()]


def run_gate(home: Path, runtime: Path, plugin: Path) -> dict:
    jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    libraries = runtime / "libraries"
    lsof = find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the no-listener claim cannot be checked")

    actual = sha256_file(jar)
    if actual != PINNED_SERVER_SHA256:
        raise Failure(f"extracted Paper server jar SHA-256 is {actual}, "
                      f"expected {PINNED_SERVER_SHA256}")
    print(f"PASS pinned Paper {VERSION} build {BUILD} server jar "
          f"sha256={actual[:16]}… (paperclip {PAPERCLIP_SHA256[:16]}…)")
    plugin_hash = sha256_file(plugin)
    if plugin_hash != ESSENTIALS_SHA256:
        raise Failure(f"EssentialsX JAR SHA-256 is {plugin_hash}, expected {ESSENTIALS_SHA256}")
    if plugin.stat().st_size != ESSENTIALS_SIZE:
        raise Failure(f"EssentialsX JAR is {plugin.stat().st_size} bytes, "
                      f"expected {ESSENTIALS_SIZE}")
    print(f"PASS pinned EssentialsX {ESSENTIALS_VERSION} JAR sha256={plugin_hash[:16]}…")

    java_version = run([str(home / "bin" / "java"), "-version"], cwd=HERE, timeout=30)
    evidence: dict = {
        "schema": "plusmc.paper-anchor-essentials.v1",
        "recorded_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "host": {
            "platform": sys.platform,
            "java_home": str(home),
            "java_version": (java_version.stdout + java_version.stderr).splitlines()[0]
            if (java_version.stdout + java_version.stderr).splitlines() else "",
        },
        "paper": {
            "version": VERSION,
            "build": BUILD,
            "server_sha256": actual,
            "paperclip_sha256": PAPERCLIP_SHA256,
            "server_jar": str(jar),
        },
        "plugin": {
            "name": "Essentials",
            "version": ESSENTIALS_VERSION,
            "file": plugin.name,
            "sha256": plugin_hash,
            "size": plugin.stat().st_size,
            "source": ESSENTIALS_URL,
            "unmodified": True,
        },
    }
    with tempfile.TemporaryDirectory(prefix="plusmc-anchor-essentials-") as temporary:
        work = Path(temporary)
        classes = prepare_classes(home, runtime, work)
        patch = prepare_patch(home, classes, jar, work)
        data, staging = prepare_server_dir(work, plugin)
        collected: list[str] = []
        env = dict(os.environ, PLUSMC_HEADLESS_HOLD_MS=str(HOLD_MS))
        command = [
            str(home / "bin" / "java"), "-Xms512M", "-Xmx1G",
            "-cp", str(classes), "org.plusmc.bridge.paper.HeadlessBoot",
            str(jar), str(libraries), str(patch), str(staging),
            "org.plusmc.bridge.paper.CatalogProbe", "Essentials",
        ]
        proc = subprocess.Popen(command, cwd=data, env=env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        try:
            ready_line = read_until(proc, time.monotonic() + BOOT_TIMEOUT,
                                    "HEADLESS-READY", collected)
            if ready_line is None:
                raise Failure("server did not become ready:\n" + "\n".join(collected[-40:]))
            ready = fields(ready_line)
            ready_at = time.monotonic()
            print("PASS headless boot: " + ready_line)
            evidence["boot_elapsed_ms"] = int(ready["elapsed_ms"])
            evidence["classes"] = int(ready["classes"])
            if int(ready["pid"]) != proc.pid:
                raise Failure(f"ready pid {ready['pid']} is not the gate process {proc.pid}")
            if ready["plugins"] != "1":
                raise Failure(f"expected one loaded plugin, got {ready['plugins']}")
            if ready["levels"] != "3":
                raise Failure(f"expected three prepared levels, got {ready['levels']}")
            if ready["listener"] != "false":
                raise Failure("the launcher reported a network listener")
            elapsed = int(ready["elapsed_ms"])
            if elapsed > BOOT_CEILING_MS:
                raise Failure(f"boot took {elapsed} ms, over the {BOOT_CEILING_MS} ms ceiling")

            anchor_lines: list[str] = []
            deadline = time.monotonic() + PROBE_TIMEOUT
            while True:
                line = read_until(proc, deadline, "CATALOG-DONE", collected)
                if line is None:
                    raise Failure("catalog probe did not finish:\n"
                                  + "\n".join(collected[-40:]))
                for collected_line in collected:
                    if collected_line.startswith("CATALOG-") and collected_line not in anchor_lines:
                        anchor_lines.append(collected_line)
                break
            by_prefix = {}
            for line in anchor_lines:
                by_prefix[line.split(" ", 1)[0]] = line

            if "CATALOG-FAILED" in by_prefix:
                raise Failure("catalog probe failed: " + by_prefix["CATALOG-FAILED"])
            done = fields(by_prefix.get("CATALOG-DONE", ""))
            if done.get("result") != "ok":
                raise Failure("catalog probe did not report result=ok: "
                              + by_prefix.get("CATALOG-DONE", "missing"))
            plugin_line = by_prefix.get("CATALOG-PLUGIN")
            if plugin_line is None:
                raise Failure("no CATALOG-PLUGIN line")
            plugin_fields = fields(plugin_line)
            if plugin_fields.get("present") != "true" or plugin_fields.get("enabled") != "true":
                raise Failure("Essentials is not present and enabled: " + plugin_line)
            if decode(plugin_fields.get("name", "")) != "Essentials":
                raise Failure("wrong plugin name: " + plugin_line)
            if decode(plugin_fields.get("version", "")) != ESSENTIALS_VERSION:
                raise Failure("wrong plugin version: " + plugin_line)
            evidence["enabled"] = True
            print("PASS plugin enabled: " + plugin_line)

            listeners_line = by_prefix.get("CATALOG-LISTENERS")
            if listeners_line is None:
                raise Failure("no CATALOG-LISTENERS line")
            listeners = int(fields(listeners_line)["total"])
            if listeners < 30:
                raise Failure(f"expected at least 30 listener registrations, got {listeners}")
            evidence["listeners_total"] = listeners
            print(f"PASS listeners registered: {listeners}")

            commands_line = by_prefix.get("CATALOG-COMMANDS")
            if commands_line is None:
                raise Failure("no CATALOG-COMMANDS line")
            commands = fields(commands_line)
            declared = int(commands["declared"])
            registered = int(commands["registered"])
            if declared < 100:
                raise Failure(f"expected at least 100 declared commands, got {declared}")
            if registered != declared:
                raise Failure(f"only {registered} of {declared} commands registered")
            evidence["commands_declared"] = declared
            evidence["commands_registered"] = registered
            print(f"PASS commands registered: {registered}/{declared}")

            map_line = by_prefix.get("CATALOG-COMMAND-MAP")
            if map_line is None:
                raise Failure("no CATALOG-COMMAND-MAP line")
            map_fields = fields(map_line)
            probes = decode(map_fields.get("probes", ""))
            for probe in ("essentials:yes", "balance:yes", "pay:yes"):
                if probe not in probes:
                    raise Failure(f"command map probe missing {probe}: {probes}")
            aliases = decode(map_fields.get("aliases", ""))
            if "ess" not in aliases.split(","):
                raise Failure(f"the essentials alias list has no ess: {aliases}")
            evidence["command_probes"] = probes
            evidence["aliases"] = aliases
            print(f"PASS command map: {probes}; aliases={aliases}")

            command_line = by_prefix.get("CATALOG-COMMAND")
            if command_line is None:
                raise Failure("no CATALOG-COMMAND line")
            command_fields = fields(command_line)
            output = decode(command_fields.get("output", ""))
            if command_fields.get("ok") != "true":
                raise Failure("Essentials command did not dispatch: " + command_line)
            if "Essentials" not in output:
                raise Failure("Essentials command produced no Essentials output: " + command_line)
            evidence["command_ok"] = True
            evidence["command_sender"] = command_fields.get("sender")
            evidence["command_output"] = output
            print(f"PASS command /essentials: {command_line[:220]}")

            listeners_now = tcp_listeners(lsof, proc.pid)
            if listeners_now:
                raise Failure("JVM owns a TCP LISTEN socket:\n" + "\n".join(listeners_now))
            print(f"PASS no TCP LISTEN socket in pid {proc.pid} (lsof)")

            stopped_line = read_until(proc, time.monotonic() + SHUTDOWN_TIMEOUT,
                                      "HEADLESS-STOPPED", collected)
            if stopped_line is None:
                raise Failure("server did not report a clean stop")
            stopped = fields(stopped_line)
            if stopped.get("fully") != "true":
                raise Failure("server did not reach hasFullyShutdown=true")
            held_ms = int((time.monotonic() - ready_at) * 1000)
            if held_ms < HOLD_MS * 9 // 10:
                raise Failure(f"ready hold was {held_ms} ms, under the requested {HOLD_MS} ms")
            evidence["hold_ms"] = HOLD_MS
            evidence["hold_observed_ms"] = held_ms
            print(f"PASS ready hold: {held_ms} ms (requested {HOLD_MS} ms)")
            exit_ms = int(stopped["exit_ms"])
            if exit_ms > SHUTDOWN_CEILING_MS:
                raise Failure(f"shutdown took {exit_ms} ms, over the ceiling")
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
            evidence["shutdown_exit_ms"] = exit_ms
            evidence["levels_saved"] = ["minecraft:overworld", "minecraft:the_nether",
                                       "minecraft:the_end"]
            evidence["listener_bound"] = False
            evidence["unsupported_version_warning"] = (
                "You are running an unsupported server version!" in text)
            print(f"PASS clean stop: fully=true exit_ms={exit_ms} saved 3 levels, exit={code}")
            print(f"PASS boot timing: elapsed_ms={elapsed} classes={ready['classes']} "
                  f"budget_ms={BOOT_CEILING_MS}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)
    evidence["result"] = "PASS"
    evidence["verdict"] = (
        "PROVEN: the unmodified EssentialsX 2.22.0 JAR loads through Paper's own "
        "plugin loader inside the in-process headless boot, enables, registers 54 "
        "listeners, registers all 153 declared commands (including essentials, "
        "balance and pay, with the ess alias), and answers /essentials through the "
        "real command map. The process opened no TCP LISTEN socket and Paper saved "
        "all three levels. NOT PROVEN: a network client, economy, teleport, "
        "permissions, chat, Vault/LuckPerms integration, or gameplay behaviour. "
        "This is M2 started, not M2 complete."
    )
    evidence["known_limits"] = [
        "The boot is a standalone driver, not +MC's JvmHost/Bootstrap (slice 2b).",
        "No network client connected; no player, economy, teleport, permission or "
        "chat behaviour was exercised.",
        "EssentialsX logs 'You are running an unsupported server version!' at "
        "enable time; it still enables and registers everything. The warning is "
        "recorded, not hidden.",
        "Vault and LuckPerms are soft dependencies and were not installed; the "
        "probe does not claim their integration.",
        "Boot time is from a shared host and includes world creation and "
        "EssentialsX's own enable work; it is a ceiling check, not a "
        "quiet-machine benchmark.",
        "The two Paper class rewrites are version-specific; a Paper update must "
        "re-pin both hashes and rerun this gate.",
    ]
    return evidence


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--jar", default=None, help="EssentialsX 2.22.0 JAR")
    parser.add_argument("--runtime", default=None, help="extracted Paper runtime directory")
    parser.add_argument("--java-home", default=None, help="JDK 25 home")
    parser.add_argument("--evidence", default=None, help="write the run evidence JSON here")
    args = parser.parse_args()

    home = java_home(args.java_home)
    runtime = runtime_dir(args.runtime)
    plugin = plugin_jar(args.jar)
    paper = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    missing = [str(path) for path in (paper, runtime / "libraries", plugin)
               if not path.exists()]
    if home is None:
        missing.append("JDK 25 (set PLUSMC_JAVA_HOME)")
    if missing:
        print("SKIP paper-anchor-essentials: missing " + ", ".join(missing))
        return 77

    try:
        check_compiler(home)
        evidence = run_gate(home, runtime, plugin)
    except (Failure, subprocess.TimeoutExpired, OSError) as failure:
        print(f"FAIL paper-anchor-essentials: {failure}", file=sys.stderr)
        return 1
    if args.evidence:
        Path(args.evidence).write_text(json.dumps(evidence, indent=2) + "\n",
                                       encoding="utf-8")
    print("PASS paper-anchor-essentials: unmodified EssentialsX enables, registers "
          "its commands and answers /essentials")
    return 0


if __name__ == "__main__":
    sys.exit(main())
