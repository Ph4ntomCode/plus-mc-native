#!/usr/bin/env python3
"""Run the required native fixture gate and retain evidence without counting skips.

This verifies repository fixtures only. A successful run does not satisfy the
independent publisher, platform, or historical ABI release requirements.
"""
import argparse
import datetime
import hashlib
import json
import platform
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


REQUIRED_TESTS = (
    "native-acceptance-report", "native-ci-gate-report", "native-toolchain",
    "native-sdk-docs", "native-sdk", "native-sdk-install", "config-document", "inventory-save",
    "item-stack-read", "plugin-command-tree", "plugin-stack",
    "plugin-abi", "plugin-api-contract", "plugin-write-contract", "plugin-permission", "plugin-async-context",
    "plugin-scheduler-cancel", "plugin-scheduler-ownership",
    "plugin-async-unload-isolation", "plugin-event-envelope",
    "plugin-scheduler-command", "plugin-config-roundtrip", "plugin-config-retirement",
    "plugin-manifest-api", "plugin-entity-visitor-contract",
    "plugin-enable-failure", "plugin-dispatch-benchmark", "plugin-loader",
    "plugin-registration-lifecycle", "plugin-inflight-lifecycle",
    "plugin-lifecycle-dependency-recheck",
    "plugin-c-abi", "plugin-native-worker-smoke", "plugin-native-worker", "plugin-native-multi", "plugin-native-reload-preflight",
    "plugin-native-data-persistence", "plugin-native-permissions-live",
    "plugin-native-player-op-level-live", "plugin-native-item-use",
    "plugin-native-consumable-use", "plugin-seeds", "plugin-load",
    "plugin-native-command-tree", "plugin-native-player-damage", "native-stack",
    "mod-package", "mod-package-install", "mod-package-persistence", "native-frost",
    "launcher", "launcher-flows", "mods-advert", "wasm-component-run",
)
OPTIONAL_TESTS = ("plugin-native-cross-compiler",)

# These positional arguments are generated evidence, never executable inputs.
OUTPUT_ARGUMENTS = {
    "plugin-dispatch-benchmark": (2,),
    **{name: (-1,) for name in (
        "plugin-c-abi", "plugin-native-multi", "plugin-native-reload-preflight",
        "plugin-native-data-persistence", "plugin-native-permissions-live",
        "plugin-native-player-op-level-live", "plugin-native-item-use",
        "plugin-native-consumable-use", "plugin-native-cross-compiler",
        "plugin-native-command-tree", "plugin-native-player-damage", "native-stack",
        "mod-package-persistence", "native-frost")},
}
CACHE_DIRECTORIES = {"_cache", "cache", ".cache", "__pycache__"}


def is_relative_to(path, other):
    """Path.is_relative_to without requiring Python 3.9+."""
    try:
        path.relative_to(other)
        return True
    except ValueError:
        return False


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def inspect_junit(path, required):
    """Fail closed on absent, duplicate, skipped, errored, or failed cases."""
    cases = {}
    issues = []
    root = ET.parse(path).getroot()
    for suite in root.iter():
        if suite.tag not in ("testsuite", "testsuites"):
            continue
        for counter in ("failures", "errors", "skipped", "disabled"):
            value = suite.get(counter)
            if value is not None and value != "0":
                issues.append(f"suite reports {counter}: {value}")
    for case in root.iter("testcase"):
        name = case.get("name", "")
        if name in cases:
            issues.append(f"duplicate test result: {name}")
        status = case.get("status", "")
        passed = (status in ("", "run", "passed")
                  and all(case.find(tag) is None for tag in ("skipped", "failure", "error")))
        cases[name] = {"passed": passed, "status": status,
                       "seconds": case.get("time", ""),
                       "output": case.findtext("system-out", "")}
        if not passed:
            issues.append(f"test did not pass: {name} ({status or 'failure/error/skip'})")
    for name in required:
        if name not in cases:
            issues.append(f"missing test result: {name}")
    for name in cases.keys() - set(required):
        issues.append(f"unexpected test result: {name}")
    return cases, issues


def source_fingerprint(root, excluded=()):
    """Fingerprint executable inputs; evidence files may legitimately change."""
    inputs = [root / "CMakeLists.txt"]
    for directory in ("src", "client", "tests", "examples", "tools", "sdk", "cmake"):
        inputs.extend(path for path in (root / directory).rglob("*")
                      if path.is_file() and "__pycache__" not in path.parts
                      and path.suffix != ".pyc"
                      and not any(is_relative_to(path.resolve(), item) for item in excluded))
    inputs.extend(path for path in (root / "docs").rglob("*.md")
                  if "evidence" not in path.relative_to(root / "docs").parts)
    digest = hashlib.sha256()
    for path in sorted(inputs):
        digest.update(str(path.relative_to(root)).encode("utf-8") + b"\0")
        digest.update(sha256(path).encode("ascii") + b"\0")
    return digest.hexdigest()


def discover_tests(command, root, required, optional=()):
    """Ask CTest for the exact configured commands without executing tests."""
    result = subprocess.run(command, cwd=root, capture_output=True, text=True, check=False)
    if result.returncode:
        raise ValueError(f"CTest discovery returned {result.returncode}: {result.stderr}")
    tests = json.loads(result.stdout).get("tests", [])
    names = [test.get("name") for test in tests]
    if (len(names) != len(set(names)) or not set(required).issubset(names)
            or not set(names).issubset(set(required) | set(optional))):
        raise ValueError(f"CTest selection differs from mandatory tests: {names}")
    for test in tests:
        if not test.get("command"):
            raise ValueError(f"CTest has no command for {test['name']}")
    return sorted(tests, key=lambda test: test["name"])


def tree_files(directory, excluded=()):
    """Walk immutable profile files, pruning download/runtime caches and outputs."""
    import os
    for current, directories, files in os.walk(directory):
        directories[:] = sorted(name for name in directories
                                if name not in CACHE_DIRECTORIES
                                and not any(is_relative_to((Path(current) / name).resolve(), item)
                                            for item in excluded))
        for name in sorted(files):
            path = Path(current) / name
            if name.endswith(".pyc") or any(is_relative_to(path.resolve(), item) for item in excluded):
                continue
            if path.is_file():
                yield path


def input_inventory(root, build, output, tests, ctest):
    """Record configured command inputs and data, excluding known output positions."""
    files = {Path(ctest), build / "CMakeCache.txt"}
    files.update(build.rglob("CTestTestfile.cmake"))
    vanilla = root / "data" / "vanilla"
    if not vanilla.is_dir():
        raise ValueError(f"vanilla data profile is missing: {vanilla}")
    files.update(tree_files(vanilla, (output,)))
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
    # Symlink targets are recorded as well as bytes so retargeting is visible.
    return {str(path.absolute()): {"sha256": sha256(path),
                                   "resolved_path": str(path.resolve())}
            for path in sorted(files)
            if not is_relative_to(path.resolve(), output)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path("build-verify"))
    parser.add_argument("--output", type=Path, required=True,
                        help="directory for report.json, ctest.log and junit.xml")
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--require-cross-compiler", action="store_true",
                        help="fail unless plugin-native-cross-compiler is configured")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    root = Path(__file__).resolve().parent.parent
    build = args.build.resolve()
    output = args.output.resolve()
    if any(is_relative_to(path, output) for path in (root, build, root / "data" / "vanilla")):
        parser.error("--output must not contain the source, build, or vanilla profile directory")
    output.mkdir(parents=True, exist_ok=True)
    # Remove stale results before launch so a failed CTest invocation cannot
    # reuse a passing report from an earlier run.
    (output / "report.json").unlink(missing_ok=True)
    junit = output / "junit.xml"
    junit.unlink(missing_ok=True)
    server = build / "src" / ("plusmc.exe" if sys.platform == "win32" else "plusmc")
    ctest = shutil.which("ctest")
    required = REQUIRED_TESTS + (OPTIONAL_TESTS if args.require_cross_compiler else ())
    command = [ctest or "ctest", "--test-dir", str(build), "-R",
               "^(" + "|".join(re.escape(name) for name in REQUIRED_TESTS + OPTIONAL_TESTS) + ")$",
               "--output-on-failure", "--no-tests=error", "--timeout", "900",
               "-j", str(args.jobs), "--output-junit", str(junit)]
    report = {"scope": "native repository-fixture acceptance",
              "ecosystem_status": "partial", "status": "failed",
              "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
              "platform": platform.platform(), "command": command,
              "required_tests": list(required), "issues": [],
              "known_limits": [
                  "Repository-authored modules; no independent publisher artifact.",
                  "This gate runs one local platform; historical-host evidence is recorded separately.",
                  "Input hashes identify observed files, not proof binaries were built from current source.",
                  "Command inputs and vanilla profiles are hashed; transitive system libraries, SDKs and environment are not.",
                  "Only the assertions in the named tests are verified.",
                  "A passing fixture gate does not mark ecosystem acceptance complete."]}
    try:
        if ctest is None:
            raise ValueError("ctest executable is missing")
        discovery_command = command[:5] + ["--show-only=json-v1"]
        report["configured_tests"] = tests = discover_tests(
            discovery_command, root, required, OPTIONAL_TESTS)
        required = REQUIRED_TESTS + tuple(name for name in OPTIONAL_TESTS
                                         if any(test["name"] == name for test in tests))
        report["required_tests"] = list(required)
        command[4] = "^(" + "|".join(re.escape(name) for name in required) + ")$"
        report["input_hashes_before"] = inputs_before = input_inventory(root, build, output, tests, ctest)
        report["vanilla_data_profile"] = {
            "root": str(root / "data" / "vanilla"),
            "excluded_cache_directory_names": sorted(CACHE_DIRECTORIES),
            "scope": "all non-cache files under the vanilla root, including version/client configuration data"}
        before = source_fingerprint(root, (output,))
        report["source_fingerprint_before"] = before
        report["server_sha256"] = sha256(server)
        with (output / "ctest.log").open("w", encoding="utf-8") as log:
            result = subprocess.run(command, cwd=root, stdout=log,
                                    stderr=subprocess.STDOUT, check=False)
        report["ctest_exit_code"] = result.returncode
        if result.returncode:
            report["issues"].append(f"CTest returned {result.returncode}")
        if junit.is_file():
            cases, issues = inspect_junit(junit, required)
            report["tests"] = cases
            report["issues"].extend(issues)
            report["junit_sha256"] = sha256(junit)
        else:
            report["issues"].append("CTest produced no JUnit results")
        report["source_fingerprint_after"] = source_fingerprint(root, (output,))
        if before != report["source_fingerprint_after"]:
            report["issues"].append("source inputs changed during acceptance")
        if report["server_sha256"] != sha256(server):
            report["issues"].append("server executable changed during acceptance")
        report["input_hashes_after"] = inputs_after = input_inventory(root, build, output, tests, ctest)
        if inputs_before != inputs_after:
            report["issues"].append("recorded CTest inputs or vanilla data changed during acceptance")
        report["configured_tests_after"] = discover_tests(
            discovery_command, root, required, OPTIONAL_TESTS)
        if tests != report["configured_tests_after"]:
            report["issues"].append("configured CTest commands changed during acceptance")
        report["ctest_log_sha256"] = sha256(output / "ctest.log")
        if not report["issues"]:
            report["status"] = "passed"
    except (OSError, ET.ParseError, ValueError, KeyError, TypeError) as error:
        report["issues"].append(str(error))
    report["finished_utc"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"status": report["status"], "ecosystem_status": "partial",
                      "report": str(output / "report.json"), "issues": report["issues"]}))
    return 0 if report["status"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
