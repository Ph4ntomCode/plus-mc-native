#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Process-tree cancellation and orphan-pipe regression tests (D9).

POSIX uses a fake `--cmake` Python script that leaves a child holding stdout
after the direct process exits, sleeps past `--command-timeout-ms`, or waits for
the test to send SIGTERM to the CLI. Windows uses the compiled fake tool with
the same modes (descendant holding the pipe, timeout, CTRL_BREAK cancellation).
Both verify the CLI returns, reports partial output, and kills the whole child
process tree.
"""
from __future__ import annotations

import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def pid_alive(pid: int) -> bool:
    if os.name == "nt":
        import ctypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.restype = ctypes.c_void_p
        kernel32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
        kernel32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ulong)]
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        process_query_limited_information = 0x1000
        still_active = 259
        handle = kernel32.OpenProcess(process_query_limited_information, False, pid)
        if not handle:
            return False
        try:
            code = ctypes.c_ulong()
            ok = kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
            return bool(ok) and code.value == still_active
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    # A killed child can briefly remain a zombie until reaped by init.
    try:
        status = Path(f"/proc/{pid}/stat").read_text()
        if ") Z " in status:
            return False
    except OSError:
        pass
    return True


def wait_dead(pid: int, timeout=3.0) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if not pid_alive(pid):
            return True
        time.sleep(0.05)
    return not pid_alive(pid)


def read_pids(path: Path):
    return [int(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]


def wait_for_pids(paths, timeout=10.0):
    """Wait until every pid file is non-empty and fully written."""
    deadline = time.time() + timeout
    last_error = None
    while time.time() < deadline:
        try:
            groups = [read_pids(path) for path in paths]
            if all(groups):
                return groups
        except (OSError, ValueError) as error:
            last_error = error
        time.sleep(0.02)
    raise AssertionError(f"pid files were not written in time: {paths}: {last_error}")


def main_posix(cli, repo):
    fixture = Path(__file__).resolve().parent / "fixtures" / "mod_process" / "hanging_cmake.py"
    fixture.chmod(0o755)
    with tempfile.TemporaryDirectory(prefix="plusmc-mod-process-") as temporary:
        root = Path(temporary)
        project = root / "project"
        project.mkdir()
        (project / "+mc-plugin.toml").write_text(
            'name = "cancel-test"\nversion = "0.1.0"\napi = 1\n'
            'library = "cancel-test"\nentry = "pmc_plugin_entry"\n', encoding="utf-8")
        (project / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.24)\nproject(cancel-test)\n", encoding="utf-8")
        base_cmd = [str(cli), "build", str(project), "--targets", "host",
                    "--out", str(root / "out"), "--root", str(repo),
                    "--cmake", str(fixture)]

        # 1. Orphan holds stdout after the direct child exits: baseline read-to-EOF
        # hung forever here.
        env = dict(os.environ)
        env.update({"PLUSMC_TEST_PROCESS_MODE": "orphan",
                    "PLUSMC_TEST_CHILD_PID": str(root / "orphan.pid")})
        started = time.time()
        proc = subprocess.run(base_cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=15)
        elapsed = time.time() - started
        assert elapsed < 10, f"orphan pipe hung for {elapsed:.1f}s"
        output = proc.stdout + proc.stderr
        assert "SDK install did not produce" in output, output
        orphan = int((root / "orphan.pid").read_text())
        assert wait_dead(orphan), f"orphan process {orphan} survived"
        print("PASS orphan pipe drained and process group terminated")

        # 2. Command timeout kills the process group and reports partial output.
        env = dict(os.environ)
        env.update({"PLUSMC_TEST_PROCESS_MODE": "hang",
                    "PLUSMC_TEST_CHILD_PID": str(root / "timeout.pid")})
        started = time.time()
        proc = subprocess.run([*base_cmd, "--command-timeout-ms", "600"],
                              capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=15)
        elapsed = time.time() - started
        output = proc.stdout + proc.stderr
        assert proc.returncode != 0, output
        assert elapsed < 10, f"timeout took {elapsed:.1f}s"
        assert "command timed out after 600 ms" in output, output
        assert "plusmc fake cmake partial output" in output, output
        child = int((root / "timeout.pid").read_text())
        assert wait_dead(child), f"timed-out child {child} survived"
        print("PASS command timeout kills tree and includes partial output")

        # 3. SIGTERM to the CLI cancels the active child group promptly.
        env = dict(os.environ)
        env.update({"PLUSMC_TEST_PROCESS_MODE": "marker",
                    "PLUSMC_TEST_CHILD_PID": str(root / "cancel.pid"),
                    "PLUSMC_TEST_READY": str(root / "ready")})
        proc = subprocess.Popen(base_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, encoding="utf-8", errors="replace", env=env)
        deadline = time.time() + 10
        while not (root / "ready").exists() and time.time() < deadline:
            time.sleep(0.05)
        assert (root / "ready").exists(), "fake cmake never started"
        child = int((root / "cancel.pid").read_text())
        proc.send_signal(signal.SIGTERM)
        try:
            stdout, stderr = proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            raise AssertionError("CLI did not cancel after SIGTERM")
        output = stdout + stderr
        assert proc.returncode != 0, output
        assert "command cancelled" in output, output
        assert "plusmc fake cmake partial output" in output, output
        assert wait_dead(child), f"cancelled child {child} survived"
        print("PASS SIGTERM cancels child process tree")

    print("PASS mod process cancellation tests")
    return 0


def main_windows(cli, repo):
    fake_tool = cli.parent / "plusmc-mod-build-fake-tool.exe"
    assert fake_tool.is_file(), f"missing compiled fake tool {fake_tool}"
    partial = "plusmc fake cmake partial output\n"
    with tempfile.TemporaryDirectory(prefix="plusmc-mod-process-") as temporary:
        root = Path(temporary)
        project = root / "project"
        project.mkdir()
        (project / "+mc-plugin.toml").write_text(
            'name = "cancel-test"\nversion = "0.1.0"\napi = 1\n'
            'library = "cancel-test"\nentry = "pmc_plugin_entry"\n', encoding="utf-8")
        (project / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.24)\nproject(cancel-test)\n", encoding="utf-8")
        base_cmd = [str(cli), "build", str(project), "--targets", "host",
                    "--out", str(root / "out"), "--root", str(repo),
                    "--cmake", str(fake_tool)]

        # 1. The direct fake compiler exits while its child keeps the inherited
        # stdout pipe open. The runner must drain and kill the whole job.
        orphan_child = root / "orphan.pid"
        orphan_direct = root / "orphan-direct.pid"
        env = dict(os.environ)
        env.update({"PLUSMC_FAKE_TOOL_CHAIN_DEPTH": "1",
                    "PLUSMC_FAKE_TOOL_ORPHAN": "1",
                    "PLUSMC_FAKE_TOOL_STDOUT_HEX": partial.encode().hex(),
                    "PLUSMC_FAKE_TOOL_DESCENDANT_PID_FILE": str(orphan_child),
                    "PLUSMC_FAKE_TOOL_PID_FILE": str(orphan_direct)})
        started = time.time()
        proc = subprocess.run(base_cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=20)
        elapsed = time.time() - started
        assert elapsed < 10, f"orphan pipe hung for {elapsed:.1f}s"
        output = proc.stdout + proc.stderr
        assert "SDK install did not produce" in output, output
        assert orphan_child.exists(), "orphan descendant never wrote its pid"
        assert orphan_direct.exists(), "direct fake tool never wrote its pid"
        for pid in read_pids(orphan_child):
            assert wait_dead(pid), f"orphan descendant {pid} survived"
        for pid in read_pids(orphan_direct):
            assert wait_dead(pid), f"orphan direct process {pid} survived"
        print("PASS Windows orphan pipe drained and job tree terminated")

        # 2. Timeout terminates the direct tool and its descendant and reports
        # the captured partial output.
        timeout_child = root / "timeout.pid"
        timeout_direct = root / "timeout-direct.pid"
        env = dict(os.environ)
        env.update({"PLUSMC_FAKE_TOOL_CHAIN_DEPTH": "1",
                    "PLUSMC_FAKE_TOOL_STDOUT_HEX": partial.encode().hex(),
                    "PLUSMC_FAKE_TOOL_DESCENDANT_PID_FILE": str(timeout_child),
                    "PLUSMC_FAKE_TOOL_PID_FILE": str(timeout_direct)})
        started = time.time()
        proc = subprocess.run([*base_cmd, "--command-timeout-ms", "600"],
                              capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=20)
        elapsed = time.time() - started
        output = proc.stdout + proc.stderr
        assert proc.returncode != 0, output
        assert elapsed < 10, f"timeout took {elapsed:.1f}s"
        assert "command timed out after 600 ms" in output, output
        assert "plusmc fake cmake partial output" in output, output
        for pid in read_pids(timeout_child) + read_pids(timeout_direct):
            assert wait_dead(pid), f"timed-out Windows process {pid} survived"
        print("PASS Windows timeout kills job tree and includes partial output")

        # 3. CTRL_BREAK to the CLI process group cancels the active job.
        cancel_child = root / "cancel.pid"
        cancel_direct = root / "cancel-direct.pid"
        env = dict(os.environ)
        env.update({"PLUSMC_FAKE_TOOL_CHAIN_DEPTH": "1",
                    "PLUSMC_FAKE_TOOL_STDOUT_HEX": partial.encode().hex(),
                    "PLUSMC_FAKE_TOOL_DESCENDANT_PID_FILE": str(cancel_child),
                    "PLUSMC_FAKE_TOOL_PID_FILE": str(cancel_direct)})
        proc = subprocess.Popen(base_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, encoding="utf-8", errors="replace", env=env,
                                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
        pids = wait_for_pids([cancel_child, cancel_direct])
        proc.send_signal(signal.CTRL_BREAK_EVENT)
        try:
            stdout, stderr = proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            raise AssertionError("CLI did not cancel after CTRL_BREAK")
        output = stdout + stderr
        assert proc.returncode != 0, output
        assert "command cancelled" in output, output
        assert "plusmc fake cmake partial output" in output, output
        for pid in pids[0] + pids[1]:
            assert wait_dead(pid), f"cancelled Windows process {pid} survived"
        print("PASS Windows CTRL_BREAK cancels job tree")

    print("PASS mod process cancellation tests (Windows)")
    return 0


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: mod_process_cancel_test.py <plusmc-mod> <repo>")
    cli = Path(sys.argv[1]).resolve()
    repo = Path(sys.argv[2]).resolve()
    if os.name == "nt":
        return main_windows(cli, repo)
    return main_posix(cli, repo)


if __name__ == "__main__":
    raise SystemExit(main())
