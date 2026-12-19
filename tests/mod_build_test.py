#!/usr/bin/env python3
"""Full native mod build gate: ABI sync, pure-language refusal, cross-builds.

Builds the sample pure-Rust server mod (`examples/rust-greeter`) and the sample
pure-C++ client mod (`examples/client-cpp`) through `plusmc-mod build` for the
host and the other two desktop operating systems, using Zig as the cross
linker. Every produced module is checked for its container format, target
architecture and exported ABI entry point.

Run: mod_build_test.py <plusmc-mod> <repo> <zig>
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TARGETS = {
    "macos-x86_64": ("macos", "x86_64", ".dylib", "Mach-O 64-bit x86-64"),
    "macos-aarch64": ("macos", "aarch64", ".dylib", "Mach-O 64-bit arm64"),
    "windows-x86_64": ("windows", "x86_64", ".dll", "PE32+ x86-64"),
    "windows-aarch64": ("windows", "aarch64", ".dll", "PE32+ arm64"),
    "linux-x86_64": ("linux", "x86_64", ".so", "ELF 64-bit x86-64"),
    "linux-aarch64": ("linux", "aarch64", ".so", "ELF 64-bit aarch64"),
}


def run(arguments, expect=None, timeout=600):
    proc = subprocess.run([str(argument) for argument in arguments],
                          capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=timeout)
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"command exited {proc.returncode}, expected {expect}: {proc.args}\n"
            f"stdout:\n{proc.stdout[-3000:]}\nstderr:\n{proc.stderr[-3000:]}")
    return proc


def host_target(cli):
    proc = run([cli, "host"], expect=0)
    target = proc.stdout.strip().splitlines()[-1].strip()
    if target not in TARGETS:
        raise AssertionError(f"unexpected host target from plusmc-mod host: {target!r}")
    return target


def expected_all_targets(host):
    host_os = TARGETS[host][0]
    expected = {host}
    for name, (os_name, arch, _, _) in TARGETS.items():
        # `--targets all` means the host plus x86_64 for the other two desktop
        # operating systems; the implementation keeps that contract on both
        # x86_64 and aarch64 hosts.
        if os_name != host_os and arch == "x86_64":
            expected.add(name)
    return expected


def magic_matches(path, target):
    data = path.read_bytes()[:64]
    os_name, arch = TARGETS[target][0], TARGETS[target][1]
    if os_name == "macos":
        cputype = int.from_bytes(data[4:8], "little")
        expected = 0x0100000C if arch == "aarch64" else 0x01000007
        return data[:4] == b"\xcf\xfa\xed\xfe" and cputype == expected
    if os_name == "linux":
        machine = int.from_bytes(data[18:20], "little")
        expected = 183 if arch == "aarch64" else 62
        return data[:4] == b"\x7fELF" and machine == expected
    if os_name == "windows":
        if data[:2] != b"MZ":
            return False
        pe_offset = int.from_bytes(data[0x3c:0x40], "little")
        with path.open("rb") as handle:
            handle.seek(pe_offset)
            header = handle.read(6)
        machine = int.from_bytes(header[4:6], "little")
        expected = 0xAA64 if arch == "aarch64" else 0x8664
        return header[:4] == b"PE\0\0" and machine == expected
    return False


def exported_symbol(path, target, symbol, zig):
    os_name = TARGETS[target][0]
    if os_name == "windows":
        proc = run([zig, "objdump", "--exports", path], timeout=60)
        return symbol in proc.stdout
    if os_name == "linux":
        for tool in (["objdump", "-T"], ["nm", "-D"], ["nm", "-g"], ["readelf", "-Ws"]):
            if shutil.which(tool[0]) is None:
                continue
            proc = subprocess.run([*tool, str(path)], capture_output=True, text=True,
                                  encoding="utf-8", errors="replace", timeout=60)
            if proc.returncode == 0 and symbol in proc.stdout:
                return True
        return symbol.encode() in path.read_bytes()
    if os_name == "macos":
        for tool in (["nm", "-g"], ["llvm-nm", "-g"]):
            if shutil.which(tool[0]) is None:
                continue
            proc = subprocess.run([*tool, str(path)], capture_output=True, text=True,
                                  timeout=60)
            if proc.returncode == 0 and symbol in proc.stdout:
                return True
        return symbol.encode() in path.read_bytes()
    return False


def check_artifacts(result, expected_targets, out_dir, manifest_name, symbol, zig):
    assert result.get("ok") is True, result
    artifacts = result.get("artifacts", [])
    by_target = {artifact["target"]: artifact for artifact in artifacts}
    assert set(by_target) == expected_targets, (
        f"artifact targets {sorted(by_target)} != expected {sorted(expected_targets)}")
    for target, artifact in by_target.items():
        os_name, _, suffix, format_name = TARGETS[target]
        path = Path(artifact["path"])
        assert path.is_file(), f"missing artifact {path}"
        assert path.parent == out_dir / target / result["name"], (
            f"artifact {path} not under <out>/<target>/<name>")
        assert path.name == result["library"] + suffix, (
            f"artifact {path.name} does not use manifest library name {result['library']}")
        assert path.stat().st_size == artifact["size"], f"size mismatch for {path}"
        assert format_name in artifact["format"], (target, artifact["format"])
        assert magic_matches(path, target), f"{path} is not a {format_name} module"
        manifest = path.parent / manifest_name
        assert manifest.is_file(), f"manifest {manifest_name} not staged beside {path}"
        assert exported_symbol(path, target, symbol, zig), (
            f"{path} does not export {symbol}")


def main():
    if len(sys.argv) != 4:
        print("usage: mod_build_test.py <plusmc-mod> <repo> <zig>", file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    repo = Path(sys.argv[2]).resolve()
    zig = Path(sys.argv[3]).resolve()
    if not zig.is_file():
        print(f"SKIP: Zig executable not found: {zig}", flush=True)
        return 77
    abi = repo / "sdk" / "abi" / "client_abi.rs"
    header = repo / "sdk" / "include" / "plusmc" / "generated" / "client_abi.h"
    host = host_target(cli)
    expected = expected_all_targets(host)

    with tempfile.TemporaryDirectory(prefix="plusmc-mod-build-full-") as temporary:
        root = Path(temporary)

        # 1. Header sync: committed header is current, fresh output is identical,
        #    and a stale header is rejected.
        result = run([cli, "sync-headers", "--check", "--abi", abi, "--header", header],
                     expect=0)
        assert "header in sync" in result.stdout, result
        generated = root / "generated" / "client_abi.h"
        run([cli, "sync-headers", "--abi", abi, "--header", generated], expect=0)
        assert generated.read_bytes() == header.read_bytes(), \
            "fresh client_abi.h differs from the committed header"
        stale = root / "stale" / "client_abi.h"
        stale.parent.mkdir(parents=True)
        stale.write_text(header.read_text().replace("PMC_CLIENT_ABI_VERSION 1u",
                                                    "PMC_CLIENT_ABI_VERSION 2u"))
        result = run([cli, "sync-headers", "--check", "--abi", abi, "--header", stale],
                     expect=1)
        assert "out of date" in (result.stdout + result.stderr), result

        # 2. Pure-language enforcement and argument validation.
        hybrid = root / "hybrid"
        hybrid.mkdir()
        (hybrid / "Cargo.toml").write_text('[package]\nname = "hybrid"\nversion = "0.1.0"\n')
        (hybrid / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.24)\n")
        result = run([cli, "build", hybrid, "--targets", "host", "--out", root / "hybrid-out"])
        assert result.returncode != 0 and "hybrid" in (result.stdout + result.stderr).lower(), result

        nested = root / "nested"
        (nested / "src").mkdir(parents=True)
        (nested / "Cargo.toml").write_text('[package]\nname = "nested"\nversion = "0.1.0"\n')
        (nested / "src" / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.24)\n")
        result = run([cli, "build", nested, "--targets", "host", "--out", root / "nested-out"])
        assert result.returncode != 0 and "CMakeLists.txt" in (result.stdout + result.stderr), result

        empty = root / "empty"
        empty.mkdir()
        result = run([cli, "build", empty, "--targets", "host"])
        assert result.returncode != 0 and "no mod project" in (result.stdout + result.stderr).lower(), result

        result = run([cli, "build", repo / "examples" / "rust-greeter",
                      "--targets", "solaris-x86_64", "--out", root / "bad-target"])
        assert result.returncode != 0 and "unknown target" in (result.stdout + result.stderr), result

        # 3. Pure-Rust server sample cross-builds for all three desktop OSes.
        rust_out = root / "rust-out"
        result = run([cli, "build", repo / "examples" / "rust-greeter",
                      "--targets", "all", "--out", rust_out, "--zig", zig, "--jobs", "4",
                      "--json"], expect=0, timeout=900)
        rust_result = json.loads(result.stdout.strip().splitlines()[-1])
        assert rust_result.get("language") == "rust", rust_result
        assert rust_result.get("kind") == "server", rust_result
        assert rust_result.get("name") == "rust-greeter", rust_result
        assert rust_result.get("version") == "1.0.0", rust_result
        assert rust_result.get("library") == "rust-greeter", rust_result
        check_artifacts(rust_result, expected, rust_out, "+mc-plugin.toml",
                        "pmc_plugin_entry", zig)
        assert (rust_out / host / "rust-greeter" / "+mc-plugin.toml").read_bytes() == \
            (repo / "examples" / "rust-greeter" / "+mc-plugin.toml").read_bytes()

        # 4. Pure-C++ client sample cross-builds for all three desktop OSes.
        cpp_source = root / "cpp-hud"
        shutil.copytree(repo / "examples" / "client-cpp", cpp_source)
        cpp_out = root / "cpp-out"
        result = run([cli, "build", cpp_source, "--targets", "all", "--out", cpp_out,
                      "--zig", zig, "--jobs", "4", "--json"], expect=0, timeout=900)
        cpp_result = json.loads(result.stdout.strip().splitlines()[-1])
        assert cpp_result.get("language") == "cpp", cpp_result
        assert cpp_result.get("kind") == "client", cpp_result
        assert cpp_result.get("name") == "cpp-hud", cpp_result
        assert cpp_result.get("version") == "1.0.0", cpp_result
        assert cpp_result.get("library") == "cpp-hud", cpp_result
        check_artifacts(cpp_result, expected, cpp_out, "+mc-client.toml",
                        "pmc_client_mod_entry", zig)
        assert (cpp_out / host / "cpp-hud" / "+mc-client.toml").read_bytes() == \
            (repo / "examples" / "client-cpp" / "+mc-client.toml").read_bytes()

    print(f"PASS mod build: header sync, pure-language refusal, Rust and C++ "
          f"cross-builds for {', '.join(sorted(expected))}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
