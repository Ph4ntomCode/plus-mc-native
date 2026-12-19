#!/usr/bin/env python3
"""Require the data-independent native loader/C ABI gates in each CI build.

This is a narrow platform smoke gate, not full native ecosystem acceptance.
An explicitly configured cross-compiler test is also mandatory when present.
"""
import argparse
import datetime
import json
import platform
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

from native_acceptance import (OUTPUT_ARGUMENTS, discover_tests, inspect_junit,
                               sha256, source_fingerprint)

REQUIRED = ("plugin-loader", "plugin-c-abi", "plugin-native-worker-smoke",
            "plugin-native-worker-hooks")
OPTIONAL = ("plugin-native-cross-compiler",)


def is_relative_to(path, other):
    """Path.is_relative_to without requiring Python 3.9+."""
    try:
        path.relative_to(other)
        return True
    except ValueError:
        return False


def classify_failure(issues):
  """Return a stable primary failure class for CI dashboards and retries."""
  if not issues:
    return None
  joined = "\n".join(str(issue) for issue in issues)
  if "clean source checkout" in joined or "checkout changed during gate" in joined:
    return "checkout"
  if ("CTest selection differs" in joined or "CTest discovery" in joined or
      "CTest has no command" in joined):
    return "configuration"
  if "configured test inputs changed" in joined or "source inputs changed" in joined:
    return "input_integrity"
  if "generated evidence" in joined:
    return "evidence"
  if "CTest returned" in joined:
    return "ctest_failed"
  if ("test did not pass" in joined or "suite reports" in joined or
      "missing test result" in joined or "unexpected test result" in joined or
      "duplicate test result" in joined):
    return "test_result"
  return "internal_error"


def checkout(root):
    def git(*args):
        result = subprocess.run(["git", *args], cwd=root, capture_output=True, text=True, check=False)
        if result.returncode:
            raise ValueError(f"cannot identify native CI checkout: {result.stderr.strip()}")
        return result.stdout.strip()
    revision = git("rev-parse", "--verify", "HEAD")
    if not re.fullmatch(r"[0-9a-f]{40,64}", revision):
        raise ValueError("invalid git revision")
    changes = git("status", "--porcelain", "--untracked-files=all", "--", "CMakeLists.txt",
                  "CMakePresets.json", ".github/workflows/ci.yml", "src", "client", "tests",
                  "examples", "tools", "sdk", "cmake", "docs", ":(exclude)docs/evidence")
    return {"commit": revision, "source_dirty": bool(changes)}


def inputs(build, output, tests, ctest):
    """Hash configured commands and build configuration, excluding evidence."""
    files = {Path(ctest), build / "CMakeCache.txt"}
    files.update(build.rglob("CTestTestfile.cmake"))
    for test in tests:
        command = test["command"]
        working = next((prop["value"] for prop in test.get("properties", [])
                        if prop["name"] == "WORKING_DIRECTORY"), str(build))
        ignored = {index % len(command) for index in OUTPUT_ARGUMENTS.get(test["name"], ())}
        for index, argument in enumerate(command):
            if index in ignored:
                continue
            path = Path(argument)
            if not path.is_absolute():
                path = Path(working) / path
            if index == 0 and not path.is_file():
                executable = shutil.which(argument)
                if executable is None:
                    raise ValueError(f"test executable is missing: {argument}")
                path = Path(executable)
            if path.is_file() and not is_relative_to(path.resolve(), output):
                files.add(path)
    return {str(path.absolute()): {"sha256": sha256(path),
                                   "resolved_path": str(path.resolve())}
            for path in sorted(files)}


def evidence_paths(build, tests):
    for test in tests:
        if test["name"] not in ("plugin-c-abi", "plugin-native-cross-compiler"):
            continue
        path = Path(test["command"][-1])
        if not path.is_absolute():
            working = next((prop["value"] for prop in test.get("properties", [])
                            if prop["name"] == "WORKING_DIRECTORY"), str(build))
            path = Path(working) / path
        yield test["name"], path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--expected-commit", help="Require a clean source checkout at this full Git SHA")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    build, output = args.build.resolve(), args.output.resolve()
    if is_relative_to(root, output) or is_relative_to(build, output):
        parser.error("--output must not contain the source or build directory")
    output.mkdir(parents=True, exist_ok=True)
    for name in ("report.json", "junit.xml", "ctest.log",
                 "plugin-c-abi-evidence.json", "plugin-native-cross-compiler-evidence.json"):
        (output / name).unlink(missing_ok=True)
    report = {"scope": "native loader, worker and standalone C ABI platform smoke gate",
              "ecosystem_status": "partial", "status": "failed", "issues": [],
              "platform": platform.platform(),
              "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
              "known_limits": [
                  "Repository fixtures; no independent publisher or historical ABI acceptance.",
                  "Loader/worker/C ABI smoke only; broader native/gameplay acceptance remains separate.",
                  "Hashes identify observed inputs, not proof binaries were built from current source.",
                  "Transitive system libraries, SDKs and environment are not inventoried."]}
    try:
        report["expected_commit"] = args.expected_commit
        report["checkout_before"] = revision = checkout(root)
        if args.expected_commit and (revision["commit"] != args.expected_commit or revision["source_dirty"]):
            raise ValueError("expected a clean source checkout at the requested commit")
        ctest = shutil.which("ctest")
        if ctest is None:
            raise ValueError("ctest executable is missing")
        expression = "^(" + "|".join(re.escape(name) for name in REQUIRED + OPTIONAL) + ")$"
        discovery = [ctest, "--test-dir", str(build), "-R", expression, "--show-only=json-v1"]
        report["discovery_command"] = discovery
        report["configured_tests"] = tests = discover_tests(discovery, root, REQUIRED, OPTIONAL)
        required = [test["name"] for test in tests]
        report["required_tests"] = required
        generated = list(evidence_paths(build, tests))
        for _, path in generated:
            path.unlink(missing_ok=True)
        command = [ctest, "--test-dir", str(build), "-R", expression,
                   "--output-on-failure", "--no-tests=error", "--timeout", "900",
                   "--output-junit", str(output / "junit.xml")]
        report["command"] = command
        report["inputs_before"] = before = inputs(build, output, tests, ctest)
        report["source_fingerprint_before"] = source_before = source_fingerprint(root, (output,))
        with (output / "ctest.log").open("w", encoding="utf-8") as log:
            result = subprocess.run(command, cwd=root, stdout=log, stderr=subprocess.STDOUT, check=False)
        report["ctest_exit_code"] = result.returncode
        if result.returncode:
            report["issues"].append(f"CTest returned {result.returncode}")
        report["tests"], issues = inspect_junit(output / "junit.xml", required)
        report["issues"].extend(issues)
        report["evidence"] = {}
        for name, path in generated:
            if not path.is_file():
                report["issues"].append(f"missing generated evidence: {name}")
                continue
            destination = output / (name + "-evidence.json")
            shutil.copyfile(path, destination)
            record = json.loads(destination.read_text(encoding="utf-8"))
            if record.get("status") != "passed":
                report["issues"].append(f"generated evidence did not pass: {name}")
            report["evidence"][name] = {"path": str(destination), "sha256": sha256(destination)}
        report["inputs_after"] = after = inputs(build, output, tests, ctest)
        if before != after:
            report["issues"].append("configured test inputs changed during gate")
        report["source_fingerprint_after"] = source_fingerprint(root, (output,))
        if source_before != report["source_fingerprint_after"]:
            report["issues"].append("source inputs changed during gate")
        report["configured_tests_after"] = discover_tests(discovery, root, REQUIRED, OPTIONAL)
        if tests != report["configured_tests_after"]:
            report["issues"].append("configured CTest commands changed during gate")
        report["junit_sha256"] = sha256(output / "junit.xml")
        report["ctest_log_sha256"] = sha256(output / "ctest.log")
        report["checkout_after"] = checkout(root)
        if revision != report["checkout_after"]:
            report["issues"].append("checkout changed during gate")
        if not report["issues"]:
            report["status"] = "passed"
    except (OSError, ValueError, TypeError, KeyError, ET.ParseError) as error:
        report["issues"].append(str(error))
    report["failure_class"] = classify_failure(report["issues"])
    report["finished_utc"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"status": report["status"], "issues": report["issues"],
                      "report": str(output / "report.json")}))
    return 0 if report["status"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
