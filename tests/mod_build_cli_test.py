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

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def _text(value):
    if isinstance(value, bytes):
        return value.decode("utf-8", errors="replace")
    return value or ""


def run(arguments, expect=None, timeout=300):
    try:
        proc = subprocess.run([str(argument) for argument in arguments],
                              capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired as error:
        raise AssertionError(
            f"command timed out after {timeout}s: {error.cmd}\n"
            f"stdout:\n{_text(error.stdout)[-3000:]}\n"
            f"stderr:\n{_text(error.stderr)[-3000:]}") from error
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"command exited {proc.returncode}, expected {expect}: {proc.args}\n"
            f"stdout:\n{proc.stdout[-3000:]}\nstderr:\n{proc.stderr[-3000:]}")
    return proc


def host_os():
    if sys.platform.startswith("win"):
        return "windows"
    if sys.platform == "darwin":
        return "macos"
    return "linux"


def main():
    if len(sys.argv) != 3:
        print("usage: mod_build_cli_test.py <plusmc-mod> <repo>", file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    repo = Path(sys.argv[2]).resolve()
    abi = repo / "sdk" / "abi" / "client_abi.rs"
    header = repo / "sdk" / "include" / "plusmc" / "generated" / "client_abi.h"
    platform_name = host_os()
    extension = {"windows": ".dll", "macos": ".dylib", "linux": ".so"}[platform_name]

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

        # 7. The sample pure-Rust mod builds for the host and installs its manifest.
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

        # 8. The sample pure-C++ mod builds for the host through CMake.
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

    print("PASS mod build CLI: header sync, hybrid refusal, Rust and C++ host builds")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
