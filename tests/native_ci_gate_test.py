#!/usr/bin/env python3
"""Prevent vacuous or skipped native CI passes without launching a server."""
import contextlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import native_ci_gate as gate


class NativeCiGateTest(unittest.TestCase):
    def run_gate(self, *, names=gate.REQUIRED, skipped=None, evidence=True, exit_code=0,
                 changed_inputs=False, dirty=False, commit="a" * 40, changed_checkout=False):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            build = root / "build"
            output = build / "native-ci-gate"
            output.mkdir(parents=True)
            selected = []
            generated = []
            for name in names:
                command = ["tool"]
                if name in ("plugin-c-abi", "plugin-native-cross-compiler"):
                    destination = build / (name + ".json")
                    destination.write_text('{"status": "passed"}')
                    generated.append(destination)
                    command += [str(destination)]
                selected.append({"name": name, "command": command})
            (output / "report.json").write_text('{"status": "passed"}')
            (output / "junit.xml").write_text("stale")
            executed = []
            def fake_run(command, **kwargs):
                if "--show-only=json-v1" in command:
                    return mock.Mock(returncode=0, stdout=json.dumps({"tests": selected}))
                executed.append(command)
                self.assertFalse((output / "report.json").exists())
                self.assertFalse((output / "junit.xml").exists())
                self.assertTrue(all(not path.exists() for path in generated))
                cases = ''.join(f'<testcase name="{name}">' +
                                ('<skipped/>' if name == skipped else '') + '</testcase>'
                                for name in names)
                (output / "junit.xml").write_text("<testsuite>" + cases + "</testsuite>")
                if evidence:
                    for path in generated:
                        path.write_text('{"status": "passed"}')
                return mock.Mock(returncode=exit_code)
            inventories = [{"tool": "before"}, {"tool": "after" if changed_inputs else "before"}]
            before = {"commit": commit, "source_dirty": dirty}
            after = dict(before, commit="b" * 40) if changed_checkout else before
            with mock.patch("sys.argv", ["native_ci_gate.py", "--build", str(build),
                                         "--output", str(output), "--expected-commit", "a" * 40]), \
                 mock.patch.object(gate, "checkout", side_effect=[before, after]), \
                 mock.patch.object(gate.platform, "platform", return_value="test-platform"), \
                 mock.patch.object(gate.shutil, "which", return_value="/ctest"), \
                 mock.patch.object(gate, "inputs", side_effect=inventories), \
                 mock.patch.object(gate, "source_fingerprint", return_value="stable"), \
                 mock.patch.object(gate.subprocess, "run", side_effect=fake_run), \
                 contextlib.redirect_stdout(io.StringIO()):
                result = gate.main()
            report = json.loads((output / "report.json").read_text())
            return result, report, executed

    def test_required_platform_gates_pass_and_retain_evidence(self):
        result, report, executed = self.run_gate()
        self.assertEqual(result, 0)
        self.assertEqual(report["status"], "passed")
        self.assertEqual(report["ecosystem_status"], "partial")
        self.assertIn("plugin-c-abi", report["evidence"])
        self.assertIn("--no-tests=error", executed[0])

    def test_checkout_must_match_requested_revision_and_remain_clean(self):
        for change in ({"dirty": True}, {"commit": "c" * 40}):
            result, report, executed = self.run_gate(**change)
            self.assertEqual(result, 1)
            self.assertFalse(executed)
            self.assertIn("clean source checkout", report["issues"][0])
        self.assertEqual(self.run_gate(changed_checkout=True)[0], 1)
        self.assertEqual(self.run_gate(names=("plugin-loader", "plugin-c-abi"))[0], 1)

    def test_missing_required_gate_never_runs_ctest(self):
        for names in ((), ("plugin-loader",), ("plugin-c-abi",)):
            with self.subTest(names=names):
                result, report, executed = self.run_gate(names=names)
                self.assertEqual(result, 1)
                self.assertTrue(report["issues"])
                self.assertEqual(executed, [])

    def test_skip_and_nonzero_exit_fail(self):
        self.assertEqual(self.run_gate(skipped="plugin-loader")[0], 1)
        self.assertEqual(self.run_gate(exit_code=1)[0], 1)

    def test_stale_or_missing_evidence_cannot_pass(self):
        result, report, _ = self.run_gate(evidence=False)
        self.assertEqual(result, 1)
        self.assertIn("missing generated evidence: plugin-c-abi", report["issues"])

    def test_configured_cross_compiler_is_required_and_retained(self):
        names = gate.REQUIRED + gate.OPTIONAL
        result, report, _ = self.run_gate(names=names)
        self.assertEqual(result, 0)
        self.assertIn("plugin-native-cross-compiler", report["required_tests"])
        self.assertIn("plugin-native-cross-compiler", report["evidence"])
        self.assertEqual(self.run_gate(names=names, skipped=gate.OPTIONAL[0])[0], 1)

    def test_mutated_inputs_fail(self):
        result, report, _ = self.run_gate(changed_inputs=True)
        self.assertEqual(result, 1)
        self.assertIn("configured test inputs changed during gate", report["issues"])
        self.assertEqual(report["failure_class"], "input_integrity")

    def test_failure_classes_are_stable_and_specific(self):
        result, report, _ = self.run_gate()
        self.assertEqual(result, 0)
        self.assertIsNone(report["failure_class"])
        self.assertEqual(self.run_gate(dirty=True)[1]["failure_class"], "checkout")
        self.assertEqual(self.run_gate(changed_checkout=True)[1]["failure_class"], "checkout")
        self.assertEqual(self.run_gate(names=("plugin-loader",))[1]["failure_class"],
                         "configuration")
        self.assertEqual(self.run_gate(skipped="plugin-loader")[1]["failure_class"],
                         "test_result")
        self.assertEqual(self.run_gate(exit_code=1)[1]["failure_class"], "ctest_failed")
        self.assertEqual(self.run_gate(evidence=False)[1]["failure_class"], "evidence")
        self.assertEqual(self.run_gate(changed_inputs=True)[1]["failure_class"],
                         "input_integrity")


if __name__ == "__main__":
    unittest.main()
