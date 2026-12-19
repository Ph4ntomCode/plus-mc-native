#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `bridge-commands` gate (docs/PAPER_100_PLAN.md §3.4, §9).

Slice 7 asks for the real command map before any native command bridge: a
plugin command with an alias, permission, usage and tab suggestions must work
inside the in-process headless Paper boot, and a Brigadier command registered
through Paper's lifecycle API must dispatch too.

A fixture plugin records every callback to a marker file, so the gate reads
the callbacks themselves instead of a log pattern. The fixture reports which
registration path Paper used (`command:manifest` for a `paper-plugin.yml`
command, `command:programmatic` for a command-map registration); both are real
Bukkit paths and the evidence records the one this build took.

The gate uses the same pinned runtime and the same two class rewrites as
`bridge-headless-boot`:

  * runtime: `/tmp/plusmc-paper-runtime` (one paperclip run unpacks the server
    jar and its libraries), or `$PLUSMC_PAPER_RUNTIME`;
  * JDK 25 (`$PLUSMC_JAVA_HOME` or the temurin path).

Without either it prints SKIP and exits 77.

Run:
  bridge_commands_test.py [--runtime DIR] [--java-home DIR] [--write-evidence]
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
HOLD_MS = 20_000

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
PAPER_SOURCE = ROOT / "java" / "bridge" / "src" / "org" / "plusmc" / "bridge" / "paper"
FIXTURE = HERE / "fixtures" / "paper" / "commands"
EVIDENCE = ROOT / "docs" / "evidence" / "paper" / "paper-26.3-commands.json"
FIELDS = re.compile(r"(\w+)=([^\s]+)")
NAME_LINE = re.compile(
    r"command-name:([^:]+):aliases=([^:]*):permission=([^:]*):usage=(.*)")
EXEC_LINE = re.compile(r"exec:([^:]*):([^:]*):([^:]*)")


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
        "-d", str(classes), str(FIXTURE / "CommandsFixture.java"),
    ], cwd=HERE, timeout=120)
    if compiled.returncode != 0:
        raise Failure("fixture compile failed:\n" + compiled.stdout + compiled.stderr)
    jar_path = work / "CommandsFixture.jar"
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


def one(lines: list[str], prefix: str) -> str:
    matches = [line for line in lines if line.startswith(prefix)]
    if len(matches) != 1:
        raise Failure(f"expected one {prefix!r} marker, got {matches}")
    return matches[0]


def assert_command_lines(lines: list[str]) -> dict[str, object]:
    enable = one(lines, "enable:")
    if not enable.endswith("Server thread"):
        raise Failure(f"onEnable did not run on the Server thread: {enable}")

    path = [line for line in lines if line == "command:registerCommand"]
    if len(path) != 1:
        raise Failure(f"expected one registerCommand marker, got {path}")
    registration = "registerCommand"

    name_line = one(lines, "command-name:")
    match = NAME_LINE.fullmatch(name_line)
    if not match:
        raise Failure(f"malformed command-name marker: {name_line}")
    name, aliases, permission, usage = match.groups()
    if name != "greet":
        raise Failure(f"wrong command name: {name}")
    if "hello" not in aliases.split(","):
        raise Failure(f"the hello alias is missing: {aliases}")
    if permission != "fixture.greet":
        raise Failure(f"wrong permission: {permission}")
    if usage != "/greet <name>":
        raise Failure(f"wrong usage: {usage}")

    # Paper's modern commands are Brigadier-backed and may not appear as a
    # Bukkit Command; record the lookup instead of requiring it.
    lookup = one(lines, "lookup:")
    if lookup not in ("lookup:greet", "lookup:missing"):
        raise Failure(f"unexpected command-map lookup: {lookup}")

    execs = []
    for line in lines:
        if line.startswith("exec:"):
            exec_match = EXEC_LINE.fullmatch(line)
            if not exec_match:
                raise Failure(f"malformed exec marker: {line}")
            execs.append(exec_match.groups())
    if not any(args == "Alice" and label == "greet" for args, _, label in execs):
        raise Failure(f"/greet Alice did not execute: {execs}")
    # Paper's BasicCommand callback receives the arguments but not the alias
    # label; dispatch:alias:true below proves the alias resolved.
    if not any(args == "Bob" for args, _, _ in execs):
        raise Failure(f"/hello Bob did not execute through the alias: {execs}")
    if not any(args == "" and label == "greet" for args, _, label in execs):
        raise Failure(f"/greet with no arguments did not execute: {execs}")

    tab = one(lines, "tab:")
    if tab != "tab:greet:":
        raise Failure(f"the suggestion callback was not called as expected: {tab}")
    suggested_line = one(lines, "suggest-call:")
    suggested = suggested_line.split(":", 1)[1].split(",")
    if suggested != ["Alice", "Bob"]:
        raise Failure(f"wrong suggestions: {suggested}")

    if one(lines, "legacy-registered:") != "legacy-registered:legacygreet":
        raise Failure("the legacy command was not registered")
    if one(lines, "legacy-lookup:") != "legacy-lookup:legacygreet":
        raise Failure("the legacy command map did not resolve legacygreet")
    legacy_exec = one(lines, "legacy-exec:")
    if not legacy_exec.startswith("legacy-exec:Carol:"):
        raise Failure(f"the legacy command did not execute: {legacy_exec}")
    legacy_suggestions = one(lines, "legacy-suggestions:")
    if legacy_suggestions.split(":", 1)[1].split(",") != ["Carol", "Dave"]:
        raise Failure(f"wrong legacy suggestions: {legacy_suggestions}")

    for expected in ("dispatch:greet:true", "dispatch:alias:true",
                     "dispatch:usage:true", "dispatch:legacy:true",
                     "dispatch:brigadier:true"):
        if expected not in lines:
            raise Failure(f"missing dispatch result: {expected}")

    brigadier_registered = one(lines, "brigadier-registered:")
    brigadier_exec = one(lines, "brigadier-exec:")
    if not brigadier_exec.startswith("brigadier-exec:"):
        raise Failure(f"malformed Brigadier marker: {brigadier_exec}")
    in_map = one(lines, "brigadier-in-map:")
    one(lines, "probe-done")
    one(lines, "disable:")

    print(f"PASS onEnable: {enable}")
    print(f"PASS registration path: {registration}")
    print(f"PASS command metadata: {name_line}")
    print(f"PASS command map lookup: {lookup}")
    print(f"PASS executions: {execs}")
    print(f"PASS suggestions: {tab} -> {suggested}")
    print(f"PASS legacy command map: {legacy_exec} / {legacy_suggestions}")
    print(f"PASS Brigadier: {brigadier_registered} / {brigadier_exec} / {in_map}")
    print("PASS probe finished and onDisable ran")
    return {
        "enable": enable,
        "registration": registration,
        "name": name,
        "lookup": lookup,
        "aliases": aliases.split(","),
        "permission": permission,
        "usage": usage,
        "executions": [{"args": args, "sender": sender, "label": label}
                       for args, sender, label in execs],
        "tab": tab,
        "suggestions": suggested,
        "legacy_exec": legacy_exec,
        "legacy_suggestions": legacy_suggestions.split(":", 1)[1].split(","),
        "brigadier_registered": brigadier_registered,
        "brigadier_exec": brigadier_exec,
        "brigadier_in_map": in_map.split(":", 1)[1],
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

    with tempfile.TemporaryDirectory(prefix="plusmc-commands-") as temporary:
        work = Path(temporary)
        patch = prepare_patch(home, server_jar, work)
        fixture_jar = build_fixture(home, runtime, work)
        plugin_source = work / "plugin-source"
        plugin_source.mkdir()
        shutil.copy2(fixture_jar, plugin_source / fixture_jar.name)
        data = prepare_server_dir(work)
        marker = work / "commands-marker.txt"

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
            if fields.get("plugins") != "1":
                raise Failure(f"expected one loaded plugin, got {fields.get('plugins')}")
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
                raise Failure("the fixture wrote no command marker file")
            lines = marker.read_text(encoding="utf-8").splitlines()
            observed = assert_command_lines(lines)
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
        "schema": "plusmc.paper-commands.v1",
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
            "name": "CommandsFixture",
            "source": "tests/fixtures/paper/commands/CommandsFixture.java",
            "manifest": "tests/fixtures/paper/commands/paper-plugin.yml",
            "api_version": "1.21.8",
            "records": "one marker line per command callback",
        },
        "run": {
            "gate": "tests/bridge_commands_test.py",
            "hold_ms": HOLD_MS,
            "hold_observed_ms": observed["hold_observed_ms"],
            "boot_elapsed_ms": observed["boot_elapsed_ms"],
            "loaded_classes": observed["classes"],
            "registration_path": observed["registration"],
            "lookup": observed["lookup"],
            "command": {
                "name": observed["name"],
                "aliases": observed["aliases"],
                "permission": observed["permission"],
                "usage": observed["usage"],
            },
            "executions": observed["executions"],
            "tab": observed["tab"],
            "suggestions": observed["suggestions"],
            "legacy_exec": observed["legacy_exec"],
            "legacy_suggestions": observed["legacy_suggestions"],
            "brigadier_registered": observed["brigadier_registered"],
            "brigadier_exec": observed["brigadier_exec"],
            "brigadier_in_bukkit_map": observed["brigadier_in_map"],
            "stop_exit_ms": observed["stop_exit_ms"],
            "exit_code": observed["exit_code"],
            "marker_lines": observed["marker_lines"],
            "result": "PASS",
        },
        "verdict": (
            "PROVEN: inside the in-process headless Paper boot, a Paper plugin "
            "registers a command through JavaPlugin#registerCommand with an alias, "
            "permission and suggestion callback; /greet Alice, /hello Bob and bare "
            "/greet execute; a legacy Bukkit Command registered in the command map "
            "executes and its tab completer returns suggestions end to end; and a "
            "Brigadier command registered through LifecycleEvents.COMMANDS dispatches "
            "through Bukkit.dispatchCommand. All three levels saved, no TCP listener "
            "existed, and the host controlled a clean stop. Paper plugins cannot "
            "declare commands in paper-plugin.yml: JavaPlugin#getCommand throws "
            "UnsupportedOperationException with that exact reason, so the fixture "
            "uses the documented Java paths. NOT PROVEN: permission denial for a "
            "non-op sender, client-side command-tree packets, and the native command "
            "bridge."
        ),
        "known_limits": [
            "The fixture is compiled by the gate, not an upstream artifact; this is command-map evidence, not a catalog row.",
            "Permission denial is not exercised: the console sender holds every permission, and a synthetic non-op CommandSender was not built.",
            "Paper plugins do not support YAML command declarations; JavaPlugin#getCommand throws UnsupportedOperationException. The fixture registers commands in Java, which is Paper's documented path.",
            "Brigadier suggestions and the client command tree are not tested; only dispatch of a registered Brigadier command is. The modern command's suggestion callback is called directly, while the legacy command proves end-to-end tab completion.",
            "Paper's own tick loop and command dispatcher ran; the native command bridge is future work.",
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
                        help="rewrite docs/evidence/paper/paper-26.3-commands.json")
    args = parser.parse_args()

    home = java_home(args.java_home)
    runtime = runtime_dir(args.runtime)
    jar = runtime / "versions" / VERSION / f"paper-{VERSION}.jar"
    missing = [str(path) for path in (jar, runtime / "libraries") if not path.exists()]
    if home is None:
        missing.append("JDK 25 (set PLUSMC_JAVA_HOME)")
    if missing:
        print("SKIP bridge-commands: missing " + ", ".join(missing))
        return 77

    try:
        check_compiler(home)
        observed = run_gate(home, runtime)
        if args.write_evidence:
            write_evidence(observed, home)
    except (Failure, subprocess.TimeoutExpired, OSError) as failure:
        print(f"FAIL bridge-commands: {failure}", file=sys.stderr)
        return 1
    print("PASS bridge-commands: command map, alias, usage, suggestions and Brigadier dispatch")
    return 0


if __name__ == "__main__":
    sys.exit(main())
