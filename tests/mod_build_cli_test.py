#!/usr/bin/env python3
"""The automated mod build CLI gate.

Covers `plusmc-mod sync-headers` (committed header is in sync, regeneration is
byte-identical, a stale header is rejected), pure-language project detection
(hybrid Cargo.toml + CMakeLists.txt is refused at the root and in nested
directories, missing manifests are refused), and host builds of the sample
pure-Rust and pure-C++ mods.

Run: mod_build_cli_test.py /path/to/plusmc-mod /path/to/repo
"""
from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path


def process_tree_snapshot(pid):
    """Best-effort snapshot of the timed-out process and its descendants."""
    lines = []
    if os.name == "posix":
        try:
            result = subprocess.run(["ps", "-eo", "pid=,ppid=,pgid=,stat=,etime=,command="],
                                    capture_output=True, text=True, timeout=5)
            rows = []
            for line in result.stdout.splitlines():
                fields = line.split(None, 5)
                if len(fields) == 6:
                    rows.append((int(fields[0]), int(fields[1]), int(fields[2]),
                                 fields[3], fields[4], fields[5]))
            keep = {pid}
            changed = True
            while changed:
                changed = False
                for row in rows:
                    if row[1] in keep and row[0] not in keep:
                        keep.add(row[0])
                        changed = True
            for row in rows:
                if row[0] in keep or row[2] == pid:
                    lines.append(f"pid={row[0]} ppid={row[1]} pgid={row[2]} stat={row[3]} "
                                 f"etime={row[4]} {row[5]}")
        except (OSError, subprocess.SubprocessError, ValueError) as error:
            lines.append(f"ps snapshot failed: {error}")
    else:
        try:
            result = subprocess.run(["tasklist", "/FO", "CSV"], capture_output=True,
                                    text=True, timeout=5)
            lines.extend(result.stdout.splitlines()[:80])
        except (OSError, subprocess.SubprocessError) as error:
            lines.append(f"tasklist snapshot failed: {error}")
    return "\n".join(lines) if lines else "(no process rows)"


def kill_process_tree(proc):
    if os.name == "posix":
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
    else:
        subprocess.run(["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                       capture_output=True, timeout=10)
    try:
        proc.kill()
    except (ProcessLookupError, OSError):
        pass


def run(arguments, expect=None, timeout=300):
    command = [str(argument) for argument in arguments]
    extra = {"start_new_session": True} if os.name == "posix" else {
        "creationflags": getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)}
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, encoding="utf-8", errors="replace", **extra)
    try:
        stdout, stderr = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired as error:
        snapshot = process_tree_snapshot(proc.pid)
        partial_out = error.stdout or ""
        partial_err = error.stderr or ""
        if isinstance(partial_out, bytes):
            partial_out = partial_out.decode("utf-8", "replace")
        if isinstance(partial_err, bytes):
            partial_err = partial_err.decode("utf-8", "replace")
        kill_process_tree(proc)
        try:
            tail_out, tail_err = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            tail_out, tail_err = "", ""
        raise AssertionError(
            f"command timed out after {timeout}s: {command}\n"
            f"partial stdout:\n{(partial_out + (tail_out or ''))[-3000:]}\n"
            f"partial stderr:\n{(partial_err + (tail_err or ''))[-3000:]}\n"
            f"process tree snapshot:\n{snapshot}") from error
    result = subprocess.CompletedProcess(command, proc.returncode, stdout, stderr)
    if expect is not None and result.returncode != expect:
        raise AssertionError(
            f"command exited {result.returncode}, expected {expect}: {result.args}\n"
            f"stdout:\n{result.stdout[-3000:]}\nstderr:\n{result.stderr[-3000:]}")
    return result


def host_os():
    if sys.platform.startswith("win"):
        return "windows"
    if sys.platform == "darwin":
        return "macos"
    return "linux"


def main():
    if len(sys.argv) not in (3, 4):
        print("usage: mod_build_cli_test.py <plusmc-mod> <repo> [fake-tool]", file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    repo = Path(sys.argv[2]).resolve()
    abi = repo / "sdk" / "abi" / "client_abi.rs"
    header = repo / "sdk" / "include" / "plusmc" / "generated" / "client_abi.h"
    platform_name = host_os()
    extension = {"windows": ".dll", "macos": ".dylib", "linux": ".so"}[platform_name]

    fake_tool = (Path(sys.argv[3]).resolve() if len(sys.argv) >= 4 else
                 cli.parent / ("plusmc-mod-build-fake-tool" +
                               (".exe" if platform_name == "windows" else "")))
    assert fake_tool.is_file(), f"missing build test fixture {fake_tool}"

    with tempfile.TemporaryDirectory(prefix="plusmc-mod-build-") as temporary:
        root = Path(temporary)

        # 1. The committed generated header matches the Rust ABI declarations.
        result = run([cli, "sync-headers", "--check", "--abi", abi, "--header", header], expect=0)
        assert "header in sync" in result.stdout, result

        # 2. Fresh generation is byte-identical to the committed header.
        generated = root / "generated" / "client_abi.h"
        run([cli, "sync-headers", "--abi", abi, "--header", generated], expect=0)
        assert generated.read_bytes() == header.read_bytes(), \
            "generated client_abi.h differs from the committed header"

        # 3. A stale header is detected by --check, not silently accepted.
        stale = root / "stale" / "client_abi.h"
        stale.parent.mkdir(parents=True)
        stale.write_text(header.read_text().replace("PMC_CLIENT_ABI_VERSION 1u",
                                                    "PMC_CLIENT_ABI_VERSION 2u"))
        result = run([cli, "sync-headers", "--check", "--abi", abi, "--header", stale], expect=1)
        assert "out of date" in (result.stdout + result.stderr), result

        # 4. A root hybrid project (both manifests) is refused.
        hybrid = root / "hybrid"
        hybrid.mkdir()
        (hybrid / "Cargo.toml").write_text('[package]\nname = "hybrid"\nversion = "0.1.0"\n')
        (hybrid / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.24)\n")
        result = run([cli, "build", hybrid, "--targets", "host", "--out", root / "hybrid-out"])
        assert result.returncode != 0, result
        assert "hybrid" in (result.stdout + result.stderr).lower(), result

        # 5. A nested foreign manifest is refused for a pure-language project.
        nested = root / "nested"
        (nested / "src").mkdir(parents=True)
        (nested / "Cargo.toml").write_text('[package]\nname = "nested"\nversion = "0.1.0"\n')
        (nested / "src" / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.24)\n")
        result = run([cli, "build", nested, "--targets", "host", "--out", root / "nested-out"])
        assert result.returncode != 0, result
        assert "CMakeLists.txt" in (result.stdout + result.stderr), result

        # 6. A project with no manifest at all is refused.
        empty = root / "empty"
        empty.mkdir()
        result = run([cli, "build", empty, "--targets", "host"])
        assert result.returncode != 0, result
        assert "no mod project" in (result.stdout + result.stderr).lower(), result

        # 6b. A library name with an extension is refused before any build; the
        # CLI appends the platform suffix itself.
        bad_ext = root / "bad-ext"
        (bad_ext / "src").mkdir(parents=True)
        (bad_ext / "Cargo.toml").write_text(
            '[package]\nname = "bad-ext"\nversion = "0.1.0"\nedition = "2021"\n\n'
            '[lib]\ncrate-type = ["cdylib"]\n')
        (bad_ext / "src" / "lib.rs").write_text("")
        (bad_ext / "+mc-plugin.toml").write_text(
            'name = "bad-ext"\nversion = "0.1.0"\napi = 1\nlibrary = "bad-ext.so"\n'
            'entry = "pmc_plugin_entry"\n')
        result = run([cli, "build", bad_ext, "--targets", "host", "--out", root / "bad-ext-out"])
        assert result.returncode != 0, result
        assert "invalid library name" in (result.stdout + result.stderr), result

        # 6c. A Cargo build script is Rust, so it stays a pure Rust project.
        if shutil.which("cargo") is not None and shutil.which("rustc") is not None:
            build_script = root / "build-script"
            (build_script / "src").mkdir(parents=True)
            (build_script / "Cargo.toml").write_text(
                '[package]\nname = "build-script-check"\nversion = "0.1.0"\nedition = "2021"\n\n'
                '[lib]\nname = "build_script_check"\ncrate-type = ["cdylib"]\n')
            (build_script / "src" / "lib.rs").write_text(
                '#[no_mangle]\npub extern "C" fn pmc_plugin_entry() -> *const core::ffi::c_void {\n'
                '  core::ptr::null()\n}\n')
            (build_script / "build.rs").write_text("fn main() {}\n")
            (build_script / "+mc-plugin.toml").write_text(
                'name = "build-script-check"\nversion = "0.1.0"\napi = 1\n'
                'library = "build-script-check"\nentry = "pmc_plugin_entry"\n')
            script_out = root / "build-script-out"
            run([cli, "build", build_script, "--targets", "host", "--out", script_out], expect=0)
            assert (script_out / platform_name / "build-script-check" /
                    ("build-script-check" + extension)).is_file(), list(script_out.rglob("*"))

        # 7. Compiler/hook output with malformed UTF-8, control characters,
        # quotes, backslashes and large volume must never corrupt --json.
        hook_project = root / "hook-project"
        hook_project.mkdir()
        (hook_project / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.24)\nproject(hook_check LANGUAGES C)\n")
        (hook_project / "+mc-plugin.toml").write_text(
            'name = "hook-check"\nversion = "0.1.0"\napi = 1\n'
            'library = "hook-check"\nentry = "pmc_plugin_entry"\n')
        hook_payload = (
            b'quote " slash \\ newline\n tab\t controls \x01\x1f del \x7f '
            + "snowman \u2603 emoji \U0001f600".encode("utf-8") +
            b' \x80\xbf\xc0\xc1\xf5\xff\xfe'
            b' overlong\xc0\xaf surrogate\xed\xa0\x80'
            b' truncated\xe2\x82 four\xf0\x80\x80\x80 tail'
        )
        hook_env = dict(os.environ)
        hook_env["PLUSMC_FAKE_TOOL_STDERR_HEX"] = hook_payload.hex()
        hook_env["PLUSMC_FAKE_TOOL_EXIT"] = "1"
        env_proc = subprocess.run(
            [str(cli), "build", str(hook_project), "--targets", "host",
             "--root", str(repo), "--cmake", str(fake_tool), "--json"],
            capture_output=True, timeout=120, env=hook_env)
        assert env_proc.returncode == 1, (env_proc.returncode, env_proc.stdout, env_proc.stderr)
        try:
            json_text = env_proc.stdout.decode("utf-8", "strict")
        except UnicodeDecodeError as exc:
            raise AssertionError(f"invalid UTF-8 in --json stdout: {exc}: {env_proc.stdout!r}")
        assert json_text.endswith("\n") and json_text.count("\n") == 1, json_text[:300]
        hook_result = json.loads(json_text)
        assert hook_result["ok"] is False, hook_result
        hook_error = hook_result["error"]
        assert "SDK CMake configure failed" in hook_error, hook_error
        assert 'quote " slash \\ newline\n tab\t controls \x01\x1f del \x7f' in hook_error, hook_error
        assert "snowman \u2603 emoji \U0001f600" in hook_error, hook_error
        assert "\ufffd" in hook_error, hook_error
        assert b"\xff" not in env_proc.stdout and b"\xfe" not in env_proc.stdout
        assert env_proc.stderr == b"", env_proc.stderr[:300]

        # Large malformed output is bounded and stays valid JSON.
        large_env = dict(os.environ)
        large_env["PLUSMC_FAKE_TOOL_STDERR_HEX"] = b"A\xffB".hex()
        large_env["PLUSMC_FAKE_TOOL_REPEAT"] = "30000"
        large_env["PLUSMC_FAKE_TOOL_EXIT"] = "1"
        large_proc = subprocess.run(
            [str(cli), "build", str(hook_project), "--targets", "host",
             "--root", str(repo), "--cmake", str(fake_tool), "--json"],
            capture_output=True, timeout=120, env=large_env)
        assert large_proc.returncode == 1, (large_proc.returncode, large_proc.stderr[:300])
        large_result = json.loads(large_proc.stdout.decode("utf-8", "strict"))
        large_error = large_result["error"]
        assert "bytes truncated" in large_error and len(large_error) <= 8300, len(large_error)
        assert "A\ufffdB" in large_error, large_error[-120:]

        # 8. The sample pure-Rust mod builds for the host and installs its manifest.
        if shutil.which("cargo") is None or shutil.which("rustc") is None:
            print("SKIP: cargo/rustc not installed; Rust mod build not checked")
            return 77
        rust_out = root / "rust-out"
        result = run([cli, "build", repo / "examples" / "rust-greeter",
                      "--targets", "host", "--out", rust_out], expect=0)
        assert "synced:" in result.stdout or "header in sync" in result.stdout, result
        rust_mod = rust_out / platform_name / "rust-greeter"
        assert (rust_mod / "+mc-plugin.toml").is_file(), list(rust_mod.iterdir())
        assert (rust_mod / ("rust-greeter" + extension)).is_file(), \
            f"missing manifest-named artifact rust-greeter{extension}: {list(rust_mod.iterdir())}"

        # 9. The sample pure-C++ mod builds for the host through CMake.
        compiler = next((name for name in ("c++", "g++", "clang++", "cl")
                         if shutil.which(name)), None)
        if shutil.which("cmake") is None or compiler is None:
            print("SKIP: cmake/C++ compiler not installed; C++ mod build not checked")
            return 77
        cpp_source = root / "cpp-hud"
        shutil.copytree(repo / "examples" / "client-cpp", cpp_source)
        cpp_out = root / "cpp-out"
        run([cli, "build", cpp_source, "--targets", "host", "--out", cpp_out], expect=0)
        cpp_mod = cpp_out / platform_name / "cpp-hud"
        assert (cpp_mod / "+mc-client.toml").is_file(), list(cpp_mod.iterdir())
        assert any(path.suffix in (".so", ".dylib", ".dll") for path in cpp_mod.iterdir()), \
            f"no module artifact in {list(cpp_mod.iterdir())}"

    print("PASS mod build CLI: header sync, hybrid refusal, JSON UTF-8, Rust and C++ host builds")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
