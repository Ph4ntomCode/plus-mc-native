#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run one pinned upstream Paper/Bukkit anchor in the PlusMC bridge process.

The profile pins immutable artifact hashes and expected observed states. A
successful runner assertion only means that the expected result was observed;
it never marks an ecosystem or feature complete. Optional probes may exercise
commands/gameplay and emit JSON checks on stdout (see --help).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


CRITERIA = (
    "dependency_resolution", "lifecycle", "api_calls", "event_registration",
    "event_dispatch_and_cancellation", "commands_and_suggestions", "permissions",
    "configuration", "persistence", "scheduler_and_threading", "gameplay",
    "multiple_plugins",
)
STATUS_RE = re.compile(r"^\[[^\]]+\] bridge: (.+?) (ENABLED|FAILED|NOT_ENABLED): (.*)$",
                       re.MULTILINE)
PORT_RE = re.compile(r"listening on [^\r\n:]+:(\d+)")


class AcceptanceFailure(RuntimeError):
    pass


def digest(path: Path, algorithm: str = "sha256") -> str:
    value = hashlib.new(algorithm)
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def resolve_file(value: str, what: str) -> Path:
    path = Path(value).expanduser().resolve(strict=True)
    if not path.is_file():
        raise AcceptanceFailure(f"{what} is not a file: {path}")
    return path


def run_probe(command: list[str], values: dict[str, str], cwd: Path,
              timeout: int) -> dict[str, Any]:
    expanded = [part.format_map(values) for part in command]
    completed = subprocess.run(expanded, cwd=cwd, capture_output=True, text=True,
                               timeout=timeout, check=False)
    result: dict[str, Any] = {
        "command": expanded,
        "exit_code": completed.returncode,
        "stdout": completed.stdout,
        "stderr": completed.stderr,
    }
    if completed.returncode != 0:
        raise AcceptanceFailure(f"acceptance probe exited {completed.returncode}: "
                                f"{completed.stderr[-2000:]}")
    try:
        payload = json.loads(completed.stdout)
    except json.JSONDecodeError as failure:
        raise AcceptanceFailure("acceptance probe stdout must be one JSON object") from failure
    if not isinstance(payload, dict) or not isinstance(payload.get("checks", {}), dict):
        raise AcceptanceFailure("acceptance probe JSON must contain an object named 'checks'")
    result["checks"] = payload.get("checks", {})
    result["details"] = payload.get("details", {})
    return result


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", required=True, help="JSON anchor/runtime profile")
    parser.add_argument("--server", required=True, help="PlusMC server executable")
    parser.add_argument("--data", required=True, help="vanilla data directory for the selected target")
    parser.add_argument("--java-home", required=True, help="JDK home used by the embedded JVM")
    parser.add_argument("--bridge-jar", required=True, help="bridge bootstrap JAR")
    parser.add_argument("--jar", required=True, action="append", dest="jars",
                        help="unmodified anchor JAR; repeat once per profile plugin")
    parser.add_argument("--output", required=True, help="JSON evidence output path")
    parser.add_argument("--timeout", type=int, default=180, help="server boot/probe timeout seconds")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    report: dict[str, Any] = {
        "schema": "plusmc.paper-plugin-acceptance.v1",
        "recorded_at": datetime.now(timezone.utc).isoformat(),
        "runner_assertion": "pending",
        "compatibility_completion_claim": False,
        "artifacts": [],
        "criteria": {name: "not_tested" for name in CRITERIA},
    }
    output = Path(args.output).expanduser().resolve()
    try:
        profile_path = resolve_file(args.profile, "profile")
        profile = json.loads(profile_path.read_text())
        if not isinstance(profile, dict) or profile.get("schema") != "plusmc.paper-anchor-profile.v1":
            raise AcceptanceFailure("profile schema must be plusmc.paper-anchor-profile.v1")
        plugins = profile.get("plugins")
        if (not isinstance(plugins, list) or not plugins
                or any(not isinstance(item, dict) for item in plugins)):
            raise AcceptanceFailure("profile must contain at least one plugin")
        if not isinstance(profile.get("required_checks", []), list):
            raise AcceptanceFailure("profile required_checks must be an array")
        if len(args.jars) != len(plugins):
            raise AcceptanceFailure(f"profile contains {len(plugins)} plugin(s), received "
                                    f"{len(args.jars)} --jar argument(s)")

        server = resolve_file(args.server, "server executable")
        data = Path(args.data).expanduser().resolve(strict=True)
        java_home = Path(args.java_home).expanduser().resolve(strict=True)
        bridge_jar = resolve_file(args.bridge_jar, "bridge JAR")
        java = java_home / "bin" / "java"
        if not java.is_file() or not (java_home / "bin" / "javac").is_file():
            raise AcceptanceFailure(f"--java-home must identify a JDK: {java_home}")
        if not data.is_dir():
            raise AcceptanceFailure(f"--data is not a directory: {data}")
        java_version = subprocess.run([str(java), "-version"], capture_output=True,
                                      text=True, timeout=60, check=False)
        if java_version.returncode:
            raise AcceptanceFailure(f"JDK version check failed: {java_version.stderr[-1000:]}")

        artifacts: list[tuple[Path, dict[str, Any]]] = []
        for path_arg, item in zip(args.jars, plugins, strict=True):
            source = resolve_file(path_arg, "plugin JAR")
            expected_basename = item.get("artifact")
            if expected_basename and source.name != expected_basename:
                raise AcceptanceFailure(f"expected artifact filename {expected_basename!r}, "
                                        f"got {source.name!r}")
            expected_hash = str(item.get("sha256", "")).lower()
            if not re.fullmatch(r"[0-9a-f]{64}", expected_hash):
                raise AcceptanceFailure(f"profile has no valid pinned SHA-256 for {source.name}")
            actual_hash = digest(source)
            if actual_hash != expected_hash:
                raise AcceptanceFailure(f"SHA-256 mismatch for {source.name}: expected "
                                        f"{expected_hash}, got {actual_hash}")
            record = {
                "plugin": item.get("name", ""),
                "version": item.get("version", ""),
                "source": item.get("source", ""),
                "artifact": source.name,
                "input_path": str(source),
                "size_bytes": source.stat().st_size,
                "sha256": actual_hash,
                "sha512": digest(source, "sha512"),
                "expected_state": item.get("expected_state"),
                "expected_reason_contains": item.get("expected_reason_contains", ""),
            }
            artifacts.append((source, item))
            report["artifacts"].append(record)

        report["profile"] = profile
        report["runtime"] = {
            "server": str(server),
            "data": str(data),
            "java_home": str(java_home),
            "java_version": (java_version.stdout + java_version.stderr).strip(),
            "bridge_jar": str(bridge_jar),
            "bridge_jar_sha256": digest(bridge_jar),
            "server_sha256": digest(server),
            "target": profile.get("target", {}),
        }

        with tempfile.TemporaryDirectory(prefix="plusmc-paper-acceptance-") as temporary:
            root = Path(temporary)
            config = root / "config"
            plugins_dir = config / "plugins"
            plugins_dir.mkdir(parents=True)
            copied: list[Path] = []
            for source, item in artifacts:
                destination = plugins_dir / source.name
                shutil.copyfile(source, destination)
                if digest(destination) != item["sha256"]:
                    raise AcceptanceFailure(f"staged artifact changed while copying: {source.name}")
                copied.append(destination)

            log_path = config / "server.log"
            with log_path.open("w") as log:
                target = profile.get("target", {})
                if not isinstance(target, dict):
                    raise AcceptanceFailure("profile target must be an object")
                version_label = str(target.get("server_version_name")
                                     or f"{target.get('minecraft_version', 'unknown')}-acceptance")
                command = [str(server), "--host", "127.0.0.1", "--port", "0",
                           "--protocol", "777", "--version-name", version_label,
                           "--offline-mode", "--worldgen", "42", "--data", str(data),
                           "--config-dir", str(config), "--accept-eula",
                           "--bridge-jvm", str(java_home), "--bridge-classpath", str(bridge_jar),
                           "--bridge-plugins", str(plugins_dir)]
                report["runtime"]["command"] = command
                process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                           text=True, cwd=config)
                runner_requested_shutdown = False
                start_deadline = time.monotonic() + args.timeout
                try:
                    while time.monotonic() < start_deadline:
                        if process.poll() is not None:
                            startup_log = log_path.read_text(errors="replace")
                            report["server_log"] = startup_log
                            raise AcceptanceFailure(
                                f"server exited {process.returncode} before listening; "
                                f"log tail: {startup_log[-4000:]}"
                            )
                        log.flush()
                        current_log = log_path.read_text(errors="replace")
                        if "listening on " in current_log:
                            break
                        time.sleep(0.05)
                    else:
                        raise AcceptanceFailure("server did not reach listening state before timeout")

                    current_log = log_path.read_text(errors="replace")
                    port_match = PORT_RE.search(current_log)
                    if not port_match:
                        raise AcceptanceFailure("could not parse the server's listening port")
                    report["observed"] = {"listening": True, "port": int(port_match.group(1))}

                    probe_command = profile.get("probe_command")
                    if probe_command:
                        if not isinstance(probe_command, list) or not all(
                                isinstance(part, str) for part in probe_command):
                            raise AcceptanceFailure("profile probe_command must be an argument array")
                        values = {
                            "server": str(server), "port": str(report["observed"]["port"]),
                            "plugins": str(plugins_dir), "output": str(root),
                            "profile": str(profile_path),
                        }
                        report["probe"] = run_probe(probe_command, values, config, args.timeout)
                        for name, value in report["probe"]["checks"].items():
                            if name in report["criteria"]:
                                report["criteria"][name] = value
                    elif profile.get("required_checks"):
                        raise AcceptanceFailure("profile requires behavior checks but has no probe_command")
                finally:
                    if process.poll() is None:
                        runner_requested_shutdown = True
                        process.terminate()
                        try:
                            process.wait(timeout=10)
                        except subprocess.TimeoutExpired:
                            process.kill()
                            process.wait()
                    log.flush()
                    report["server_log"] = log_path.read_text(errors="replace")
                log_text = log_path.read_text(errors="replace")
                report["server_log"] = log_text
                report["observed"]["shutdown"] = {
                    "requested_by_runner": runner_requested_shutdown,
                    "signal": "SIGTERM" if runner_requested_shutdown else None,
                    "exit_code": process.returncode,
                }
                signal_exit = -getattr(signal, "SIGTERM", 15)
                if (process.returncode != 0
                        and not (runner_requested_shutdown and process.returncode == signal_exit)):
                    raise AcceptanceFailure(f"server exited {process.returncode} after shutdown")

        observations: dict[str, dict[str, str]] = {}
        for match in STATUS_RE.finditer(report["server_log"]):
            reason = match.group(3)
            observation = {"state": match.group(2), "reason": reason}
            reference_marker = "static preflight only detected references: "
            if reference_marker in reason:
                references = reason.split(reference_marker, 1)[1]
                observation["static_api_references"] = [
                    value.strip() for value in references.split(",") if value.strip()
                ]
            observations[match.group(1)] = observation
        report["observed"]["plugins"] = observations
        for _, item in artifacts:
            name = item.get("name", "")
            actual = observations.get(name)
            if actual is None:
                raise AcceptanceFailure(f"server did not report a JVM load result for {name!r}")
            expected_state = item.get("expected_state")
            if expected_state not in {"ENABLED", "FAILED", "NOT_ENABLED"}:
                raise AcceptanceFailure(f"profile has invalid expected_state for {name!r}")
            if actual["state"] != expected_state:
                raise AcceptanceFailure(f"{name}: expected {expected_state}, observed "
                                        f"{actual['state']}: {actual['reason']}")
            expected_reason = item.get("expected_reason_contains", "")
            if expected_reason and expected_reason not in actual["reason"]:
                raise AcceptanceFailure(f"{name}: expected diagnostic containing "
                                        f"{expected_reason!r}, observed {actual['reason']!r}")
        required_checks = profile.get("required_checks", [])
        checks = report.get("probe", {}).get("checks", {})
        for check in required_checks:
            if checks.get(check) not in (True, "passed", "pass"):
                raise AcceptanceFailure(f"required behavior check {check!r} did not pass")

        report["runner_assertion"] = "passed"
        if all(item.get("expected_state") == "NOT_ENABLED" for item in plugins):
            report["compatibility_observation"] = "upstream artifact refused as unsupported"
        else:
            report["compatibility_observation"] = "tested behavior recorded; ecosystem completion unclaimed"
    except (OSError, ValueError, KeyError, subprocess.TimeoutExpired, AcceptanceFailure) as failure:
        report["runner_assertion"] = "failed"
        report["failure"] = str(failure)

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    print(json.dumps({
        "runner_assertion": report["runner_assertion"],
        "compatibility_completion_claim": False,
        "evidence": str(output),
        "failure": report.get("failure"),
    }, sort_keys=True))
    return 0 if report["runner_assertion"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
