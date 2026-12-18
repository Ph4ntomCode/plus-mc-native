#!/usr/bin/env python3
"""Compile a C11 plugin from source, then load it in a real server.

This is intentionally independent of the CMake module target: it proves that
the checked-in public header and source can be consumed by a standalone C
compiler and that the resulting module completes the native lifecycle.
"""
import hashlib
import json
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
import native_toolchain  # noqa: E402


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def compile_command(compiler, source, include_dir, module, system):
    """Compile a standalone C consumer with the configured compiler driver."""
    return native_toolchain.compile_command(compiler, source, include_dir, module, 'c', system)


def wait_for_log(path, text, timeout=30.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            content = path.read_text(encoding="utf-8", errors="replace")
        except FileNotFoundError:
            content = ""
        if text in content:
            return content
        time.sleep(0.05)
    raise AssertionError(f"{text!r} not found in {path.read_text(errors='replace')[-1500:]}")


def main():
    if len(sys.argv) not in (6, 7):
        print("usage: native_c_abi_test.py <server> <source> <header> <include> <compiler> [evidence]",
              file=sys.stderr)
        return 2
    binary, source, header, include_dir = (Path(value).resolve() for value in sys.argv[1:5])
    compiler = Path(sys.argv[5])
    evidence = Path(sys.argv[6]) if len(sys.argv) > 6 else None
    record = {
        "source": str(source),
        "source_sha256": digest(source),
        "header": str(header),
        "header_sha256": digest(header),
        "platform": platform.platform(),
        "compiler": str(compiler),
    }
    with tempfile.TemporaryDirectory(prefix="plusmc-c-abi-") as temporary:
        root = Path(temporary)
        suffix = native_toolchain.module_suffix()
        module = root / ("c-abi" + suffix)
        command = compile_command(compiler, source, include_dir, module, sys.platform)
        # Keep MSVC's auxiliary import/object files inside the disposable root.
        compiler_run = subprocess.run(command, cwd=root, capture_output=True, text=True)
        record["compile_command"] = command
        record["compiler_version"] = native_toolchain.compiler_version(compiler)
        if compiler_run.returncode:
            record["status"] = "failed"
            record["compile_stdout"] = compiler_run.stdout
            record["compile_stderr"] = compiler_run.stderr
            if evidence:
                evidence.parent.mkdir(parents=True, exist_ok=True)
                evidence.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
            raise AssertionError("standalone C11 compile failed: " +
                                 compiler_run.stdout + compiler_run.stderr)
        record["module_sha256"] = digest(module)

        plugins = root / "plugins" / "c-abi"
        plugins.mkdir(parents=True)
        shutil.copyfile(Path(__file__).parent / "fixtures" / "c_abi_plugin.toml",
                        plugins / "+mc-plugin.toml")
        shutil.copyfile(module, plugins / module.name)
        log_path = root / "server.log"
        with log_path.open("wb") as log:
            process = wire_client.start_process(
                [str(binary), "--host", "127.0.0.1", "--port", "0",
                 "--offline-mode", "--plugins", str(root / "plugins")],
                stdout=log, stderr=subprocess.STDOUT, env=wire_client.server_env(None))
        try:
            content = wait_for_log(log_path, "c-abi fixture: data dir ")
            marker = "c-abi fixture: data dir "
            data_dir = Path(content.split(marker, 1)[1].splitlines()[0].strip())
            assert data_dir.is_dir(), f"C plugin data_dir was not created: {data_dir}"
            wait_for_log(log_path, "c-abi fixture: on_load called from C11")
            wait_for_log(log_path, "c-abi fixture: on_enable called from C11")
            wait_for_log(log_path, "plugins: enabled c-abi")
            wait_for_log(log_path, "listening on")
        finally:
            process.terminate()
            try:
                code = process.wait(timeout=30)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
                raise AssertionError("plusmc did not exit after a console stop request")
        content = log_path.read_text(encoding="utf-8", errors="replace")
        assert code == 0, content[-1500:]
        assert "c-abi fixture: on_disable called from C11" in content, content[-1500:]
        assert "c-abi fixture: on_unload called from C11" in content, content[-1500:]
        assert "plugins: disabled c-abi" in content, content[-1500:]
        assert "plugins: unloaded c-abi" in content, content[-1500:]
        record["status"] = "passed"
        record["server_exit_code"] = code
        record["lifecycle_markers"] = [
            "c-abi fixture: on_load called from C11",
            "plugins: enabled c-abi",
            "plugins: disabled c-abi",
            "plugins: unloaded c-abi",
        ]
        if evidence:
            evidence.parent.mkdir(parents=True, exist_ok=True)
            evidence.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
        print("PASS: standalone C11 module loaded, enabled, disabled and unloaded")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
