#!/usr/bin/env python3
"""Ensure acceptance reports cannot treat missing/skipped results as passes."""
import importlib.util
import json
import contextlib
import io
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SPEC = importlib.util.spec_from_file_location(
    "native_acceptance", Path(__file__).resolve().parents[1] / "tools/native_acceptance.py")
acceptance = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(acceptance)


class AcceptanceReportTest(unittest.TestCase):
    def inspect(self, cases, required=("required",), suite_attributes=""):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "results.xml"
            path.write_text("<testsuite" + suite_attributes + ">" + cases + "</testsuite>",
                            encoding="utf-8")
            return acceptance.inspect_junit(path, required)

    def test_complete_pass(self):
        cases, issues = self.inspect('<testcase name="required" status="run" time="1.2"/>')
        self.assertEqual(issues, [])
        self.assertTrue(cases["required"]["passed"])

    def test_missing_is_failure(self):
        self.assertIn("missing test result: required", self.inspect("")[1])

    def test_suite_failures_cannot_be_hidden_by_passing_case(self):
        for counter in ("failures", "errors", "skipped", "disabled"):
            for value in ("1", "-1", "invalid"):
                with self.subTest(counter=counter, value=value):
                    _, issues = self.inspect(
                        '<testcase name="required" status="run"/>',
                        suite_attributes=f' {counter}="{value}"')
                    self.assertIn(f"suite reports {counter}: {value}", issues)

    def test_skips_errors_and_failures_are_failures(self):
        for tag in ("skipped", "failure", "error"):
            with self.subTest(tag=tag):
                cases, issues = self.inspect(
                    f'<testcase name="required" status="run"><{tag}/></testcase>')
                self.assertFalse(cases["required"]["passed"])
                self.assertTrue(issues)
        self.assertTrue(self.inspect('<testcase name="required" status="notrun"/>')[1])

    def test_duplicate_and_unexpected_are_failures(self):
        _, issues = self.inspect('<testcase name="required"/><testcase name="required"/>'
                                '<testcase name="unrequested"/>')
        self.assertIn("duplicate test result: required", issues)
        self.assertIn("unexpected test result: unrequested", issues)

    def test_interruption_cannot_leave_previous_passing_report(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            report = output / "report.json"
            report.write_text('{"status": "passed"}', encoding="utf-8")
            junit = output / "junit.xml"
            junit.write_text("<testsuite/>", encoding="utf-8")
            with mock.patch("sys.argv", ["native_acceptance.py", "--output", str(output)]), \
                 mock.patch.object(acceptance.platform, "platform", return_value="test-platform"), \
                 mock.patch.object(acceptance.shutil, "which", return_value="/ctest"), \
                 mock.patch.object(acceptance, "discover_tests", return_value=[]), \
                 mock.patch.object(acceptance, "input_inventory", return_value={}), \
                 mock.patch.object(acceptance, "source_fingerprint", side_effect=KeyboardInterrupt):
                with self.assertRaises(KeyboardInterrupt):
                    acceptance.main()
            self.assertFalse(report.exists())
            self.assertFalse(junit.exists())

    def test_report_self_check_is_mandatory(self):
        self.assertIn("native-acceptance-report", acceptance.REQUIRED_TESTS)
        self.assertIn("plugin-lifecycle-dependency-recheck", acceptance.REQUIRED_TESTS)
        for name in ("native-ci-gate-report", "native-toolchain", "plugin-api-contract",
                     "plugin-config-retirement", "mod-package", "mod-package-install",
                     "mod-package-persistence", "native-sdk-docs", "native-sdk", "native-sdk-install", "config-document", "inventory-save",
                     "plugin-command-tree", "plugin-stack", "native-stack", "plugin-write-contract", "plugin-native-command-tree",
                     "plugin-native-player-damage", "native-frost", "item-stack-read"):
            with self.subTest(name=name):
                self.assertIn(name, acceptance.REQUIRED_TESTS)
        self.assertEqual(acceptance.OUTPUT_ARGUMENTS["mod-package-persistence"], (-1,))
        self.assertEqual(acceptance.OUTPUT_ARGUMENTS["native-frost"], (-1,))

    def test_source_fingerprint_tracks_sdk_and_docs_but_not_evidence(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "CMakeLists.txt").write_text("project(fixture)")
            for name in ("sdk/CMakeLists.txt", "cmake/sdk.cmake", "docs/NATIVE_SDK.md",
                         "src/pluginapi/plugin.hpp", "docs/evidence/run.md"):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("original")
            baseline = acceptance.source_fingerprint(root)
            evidence = root / "docs/evidence/run.md"
            evidence.write_text("new evidence")
            self.assertEqual(acceptance.source_fingerprint(root), baseline)
            for name in ("sdk/CMakeLists.txt", "cmake/sdk.cmake", "docs/NATIVE_SDK.md",
                         "src/pluginapi/plugin.hpp"):
                with self.subTest(name=name):
                    path = root / name
                    path.write_text("changed")
                    self.assertNotEqual(acceptance.source_fingerprint(root), baseline)
                    path.write_text("original")

    def test_optional_cross_compiler_is_required_when_configured_or_requested(self):
        optional = "plugin-native-cross-compiler"
        scenarios = (
            (False, False, False, 0),
            (True, False, True, 0),
            (True, False, False, 1),
            (False, True, False, 1),
            (True, True, True, 0),
        )
        for configured, requested, result_present, expected in scenarios:
            with self.subTest(configured=configured, requested=requested,
                              result_present=result_present), tempfile.TemporaryDirectory() as temporary:
                output = Path(temporary) / "evidence"
                selected = [{"name": "required", "command": ["tool"]}]
                if configured:
                    selected.append({"name": optional, "command": ["tool"]})
                executed = []
                def fake_run(command, **kwargs):
                    if "--show-only=json-v1" in command:
                        return mock.Mock(returncode=0, stdout=json.dumps({"tests": selected}))
                    executed.append(command.copy())
                    cases = '<testcase name="required"/>'
                    if result_present:
                        cases += f'<testcase name="{optional}"/>'
                    (output / "junit.xml").write_text("<testsuite>" + cases + "</testsuite>")
                    return mock.Mock(returncode=0)
                arguments = ["native_acceptance.py", "--output", str(output)]
                if requested:
                    arguments.append("--require-cross-compiler")
                with mock.patch("sys.argv", arguments), \
                     mock.patch.object(acceptance.platform, "platform", return_value="test-platform"), \
                     mock.patch.object(acceptance, "REQUIRED_TESTS", ("required",)), \
                     mock.patch.object(acceptance.shutil, "which", return_value="/ctest"), \
                     mock.patch.object(acceptance, "input_inventory", return_value={}), \
                     mock.patch.object(acceptance, "source_fingerprint", return_value="source"), \
                     mock.patch.object(acceptance, "sha256", return_value="stable"), \
                     mock.patch.object(acceptance.subprocess, "run", side_effect=fake_run), \
                     contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(acceptance.main(), expected)
                report = json.loads((output / "report.json").read_text())
                self.assertEqual(optional in report["required_tests"], configured or requested)
                if requested and not configured:
                    self.assertEqual(executed, [])
                else:
                    self.assertEqual(re.fullmatch(executed[0][4], optional) is not None, configured)
                if configured and not result_present:
                    self.assertIn(f"missing test result: {optional}", report["issues"])

    def test_discovery_rejects_missing_duplicate_and_empty_commands(self):
        for tests in ([], [{"name": "required", "command": []}],
                      [{"name": "required", "command": ["tool"]}] * 2):
            with self.subTest(tests=tests), mock.patch.object(acceptance.subprocess, "run") as run:
                run.return_value = mock.Mock(returncode=0, stdout=json.dumps({"tests": tests}))
                with self.assertRaises(ValueError):
                    acceptance.discover_tests([], Path("."), ["required"])

    def test_inventory_tracks_input_changes_and_excludes_outputs_and_cache(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            build = root / "build"
            build.mkdir()
            output = root / "evidence"
            output.mkdir()
            vanilla = root / "data" / "vanilla" / "version"
            vanilla.mkdir(parents=True)
            profile = vanilla / "version.json"
            profile.write_text("profile")
            cache = vanilla / "_cache"
            cache.mkdir()
            (cache / "download.jar").write_text("cache")
            paths = {}
            for name in ("ctest", "script.py", "module.so", "CMakeCache.txt", "CTestTestfile.cmake"):
                paths[name] = build / name
                paths[name].write_text(name)
            generated = build / "previous-evidence.json"
            generated.write_text("old output")
            tests = [{"name": "plugin-native-reload-preflight",
                      "command": [str(paths["ctest"]), str(paths["script.py"]),
                                  str(paths["module.so"]), str(generated)]}]
            inventory = acceptance.input_inventory(root, build, output, tests, paths["ctest"])
            self.assertTrue(all(str(path) in inventory for path in paths.values()))
            self.assertIn(str(profile), inventory)
            self.assertNotIn(str(generated), inventory)
            self.assertFalse(any("download.jar" in path for path in inventory))
            generated.write_text("new output")
            (cache / "download.jar").write_text("new cache")
            self.assertEqual(inventory, acceptance.input_inventory(
                root, build, output, tests, paths["ctest"]))
            paths["module.so"].write_text("changed executable fixture")
            self.assertNotEqual(inventory, acceptance.input_inventory(
                root, build, output, tests, paths["ctest"]))

    def test_changed_recorded_input_fails_otherwise_passing_run(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / "evidence"
            def fake_run(*args, **kwargs):
                (output / "junit.xml").write_text(
                    '<testsuite><testcase name="required" status="run"/></testsuite>')
                return mock.Mock(returncode=0)
            with mock.patch("sys.argv", ["native_acceptance.py", "--output", str(output)]), \
                 mock.patch.object(acceptance.platform, "platform", return_value="test-platform"), \
                 mock.patch.object(acceptance, "REQUIRED_TESTS", ("required",)), \
                 mock.patch.object(acceptance.shutil, "which", return_value="/ctest"), \
                 mock.patch.object(acceptance, "discover_tests", return_value=[]), \
                 mock.patch.object(acceptance, "input_inventory", side_effect=[{"module": "before"},
                                                                             {"module": "after"}]), \
                 mock.patch.object(acceptance, "source_fingerprint", return_value="source"), \
                 mock.patch.object(acceptance, "sha256", return_value="stable"), \
                 mock.patch.object(acceptance.subprocess, "run", side_effect=fake_run), \
                 contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(acceptance.main(), 1)
            report = json.loads((output / "report.json").read_text())
            self.assertEqual(report["status"], "failed")
            self.assertIn("recorded CTest inputs or vanilla data changed during acceptance",
                          report["issues"])


if __name__ == "__main__":
    unittest.main()
