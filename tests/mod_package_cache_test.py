#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression gate for D2/D3/D5/D6/D8 package validation and extraction.

Builds real signed archives with the CLI and covers:
  * D2 unsigned-runtime library/stem validation and declared-target mapping;
  * D3 parallel extraction into one cache destination;
  * D5 staged extraction, fault injection, rollback/preservation and cache reuse;
  * D6 marker validation on cache reuse and tampered cache repair;
  * D8 portable path collisions, reserved game resources and hidden binaries.
"""
from __future__ import annotations

import hashlib
import json
import os
import stat
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

TIMEOUT = 60


def run(args, expect=None):
    proc = subprocess.run([str(arg) for arg in args], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=TIMEOUT)
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"command exited {proc.returncode}, expected {expect}: {proc.args}\n"
            f"stdout:\n{proc.stdout[-3000:]}\nstderr:\n{proc.stderr[-3000:]}")
    return proc


def host_target(cli):
    return run([cli, "host"], expect=0).stdout.strip()


def make_key(cli, root, name="key"):
    private = root / f"{name}.pem"
    public = root / f"{name}.pub.pem"
    run([cli, "keygen", "--private", private, "--public", public], expect=0)
    if os.name != "nt":
        assert stat.S_IMODE(private.stat().st_mode) == 0o600, oct(private.stat().st_mode)
    return private, public


def native_header(target):
    os_name, arch = target.split("-", 1)
    if os_name == "linux":
        header = bytearray(64)
        header[0:4] = b"\x7fELF"
        header[4] = 2
        header[5] = 1
        struct_arch = 183 if arch == "aarch64" else 62
        header[18:20] = struct_arch.to_bytes(2, "little")
        return bytes(header)
    if os_name == "macos":
        header = bytearray(32)
        header[0:4] = b"\xcf\xfa\xed\xfe"
        header[4:8] = (0x0100000C if arch == "aarch64" else 0x01000007).to_bytes(4, "little")
        return bytes(header)
    header = bytearray(96)
    header[0:2] = b"MZ"
    header[0x3C:0x40] = (64).to_bytes(4, "little")
    header[64:68] = b"PE\0\0"
    header[68:70] = (0xAA64 if arch == "aarch64" else 0x8664).to_bytes(2, "little")
    header[88:90] = (0x20B).to_bytes(2, "little")
    return bytes(header)


def make_package(cli, root, private, *, host, package_id="org.test.package",
                 version="1.0.0", runtime_name="greeter", runtime_version="1.0.0",
                 engine=">=0.1.0 <1", api=">=1 <2", runtime_library=None,
                 module_path=None, module_bytes=None, payloads=None,
                 targets=None, depends=None, package_name="package.pmcmod"):
    module_path = module_path or f"server/{host}/greeter.so"
    module_bytes = module_bytes if module_bytes is not None else native_header(host)
    if runtime_library is None:
        runtime_library = module_path[:-len(Path(module_path).suffix)]
    runtime_manifest = (
        f'name = "{runtime_name}"\nversion = "{runtime_version}"\napi = 1\n'
        f'library = "{runtime_library}"\nentry = "pmc_plugin_entry"\n'
    ).encode()
    all_payloads = {"+mc-plugin.toml": runtime_manifest, module_path: module_bytes}
    for name, data in (payloads or {}).items():
        all_payloads[name] = data
    if targets is None:
        targets = {host: {"module": module_path}}
    normalized_targets = {}
    for target_name, target_spec in targets.items():
        spec = dict(target_spec)
        data = all_payloads[spec["module"]]
        spec.setdefault("sha256", hashlib.sha256(data).hexdigest())
        spec.setdefault("size", len(data))
        normalized_targets[target_name] = spec
    targets = normalized_targets
    manifest = {
        "schema": 2,
        "id": package_id,
        "name": "Test package",
        "version": version,
        "server": {"api": api, "engine": engine, "targets": targets},
        "files": {
            name: {"sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
            for name, data in all_payloads.items()
        },
    }
    if depends is not None:
        manifest["depends"] = depends
    manifest_bytes = json.dumps(manifest, sort_keys=True, separators=(",", ":"),
                                ensure_ascii=False).encode()
    manifest_file = root / "mod.json"
    manifest_file.write_bytes(manifest_bytes)
    signature_file = root / "mod.sig"
    run([cli, "sign", "--key", private, "--in", manifest_file, "--out", signature_file], expect=0)
    package = root / package_name
    with zipfile.ZipFile(package, "w", zipfile.ZIP_STORED) as archive:
        archive.writestr("mod.json", manifest_bytes)
        archive.writestr("mod.sig", signature_file.read_bytes())
        for name, data in all_payloads.items():
            archive.writestr(name, data)
    return package


def marker(directory):
    return json.loads((directory / ".plusmc-verified").read_text(encoding="utf-8"))


def leftovers(destination):
    parent = destination.parent
    prefix = destination.name + ".extract-tmp-"
    backups = destination.name + ".previous-"
    found = []
    for entry in parent.iterdir():
        if entry.name.startswith(backups):
            found.append(entry.name)
        if entry.name.startswith(prefix) and entry.name[len(prefix):].replace("-", "").isdigit():
            found.append(entry.name)
    return found


def verify_reject(cli, public, package, needle):
    proc = run([cli, "verify", package, "--key", public], expect=1)
    output = proc.stdout + proc.stderr
    assert needle in output, f"expected {needle!r} in:\n{output}"
    return output


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: mod_package_cache_test.py <plusmc-mod> <repo>")
    cli = Path(sys.argv[1]).resolve()
    repo = Path(sys.argv[2]).resolve()
    with tempfile.TemporaryDirectory(prefix="plusmc-mod-cache-test-") as temporary:
        root = Path(temporary)
        private, public = make_key(cli, root)
        host = host_target(cli)
        if not host or host == "unsupported":
            raise AssertionError(f"unsupported host target {host!r}")

        # D2: valid bare and declared library paths are accepted.
        (root / "valid").mkdir()
        valid_bare = make_package(cli, root / "valid", private, host=host,
                                  runtime_library="greeter", package_name="bare.pmcmod")
        assert "status: ready" in run([cli, "verify", valid_bare, "--key", public], expect=0).stdout
        valid_path = make_package(cli, root / "valid", private, host=host,
                                  runtime_library=f"server/{host}/greeter",
                                  package_name="path.pmcmod")
        assert "status: ready" in run([cli, "verify", valid_path, "--key", public], expect=0).stdout
        print("PASS D2 declared runtime library")

        (root / "d2").mkdir()
        for label, library, needle in [
            ("foreign", "server/other/greeter",
             "does not match the selected host target module"),
            ("stem", "other", "does not match the selected host target module"),
            ("absolute", f"/server/{host}/greeter", "absolute entry path"),
            ("traversal", f"server/{host}/../greeter", "path traversal"),
            ("colon", f"server/{host}/greeter:evil", "colon"),
            ("reserved", f".plusmc-verified", "reserved plusmc metadata"),
        ]:
            package = make_package(cli, root / "d2", private, host=host,
                                   runtime_library=library,
                                   package_name=f"d2-{label}.pmcmod")
            verify_reject(cli, public, package, needle)
        print("PASS D2 foreign/absolute/traversal library rejection")

        # Multi-target: one manifest carries server/<target>/ modules, but the
        # runtime library must name the host target's selected module. Every
        # declared target module must live under its own server/<target>/ tree.
        other = "windows-x86_64" if host != "windows-x86_64" else "linux-x86_64"
        other_module = f"server/{other}/different.so"
        multi = make_package(
            cli, root / "d2", private, host=host,
            targets={host: {"module": f"server/{host}/greeter.so"},
                     other: {"module": other_module}},
            payloads={other_module: native_header(other)},
            package_name="multi.pmcmod")
        output = run([cli, "verify", multi, "--key", public, "--host", host], expect=0).stdout
        assert "status: ready" in output, output
        foreign_library = make_package(
            cli, root / "d2", private, host=host,
            runtime_library=f"server/{other}/different",
            targets={host: {"module": f"server/{host}/greeter.so"},
                     other: {"module": other_module}},
            payloads={other_module: native_header(other)},
            package_name="foreign-library.pmcmod")
        verify_reject(cli, public, foreign_library,
                      "does not match the selected host target module")
        wrong_module = "server/other/wrong.so"
        wrong_target = make_package(cli, root / "d2", private, host=host,
                                    module_path=wrong_module,
                                    module_bytes=native_header(host),
                                    package_name="wrong-target-path.pmcmod")
        verify_reject(cli, public, wrong_target, f"must be under server/{host}/")
        only_other_module = f"server/{other}/greeter.so"
        missing_host = make_package(
            cli, root / "d2", private, host=host, module_path=only_other_module,
            module_bytes=native_header(other),
            targets={other: {"module": only_other_module}},
            runtime_library=f"server/{host}/greeter", package_name="missing-host.pmcmod")
        verify_reject(cli, public, missing_host, f"no module for host {host}")
        print("PASS D2 multi-target host selection and foreign/missing target refusal")

        # D4: strict SemVer package versions and dependency ranges, including
        # prerelease precedence and build metadata.
        (root / "d4").mkdir()
        semver_ok = make_package(
            cli, root / "d4", private, host=host,
            package_id="org.test.semver.dependent", version="2.0.0-rc.2+build.7",
            depends=[{"id": "org.test.semver.core", "range": ">=2.0.0-rc.1 <2.0.0"}],
            package_name="semver-ok.pmcmod")
        assert "status: ready" in run([cli, "verify", semver_ok, "--key", public],
                                      expect=0).stdout
        for bad_version in ("2.0.0-01", "2.0.0+", "2.0", "v2.0.0"):
            bad = make_package(cli, root / "d4", private, host=host,
                               version=bad_version, package_name="bad-version.pmcmod")
            verify_reject(cli, public, bad, "invalid package version")
        bad_range = make_package(
            cli, root / "d4", private, host=host, version="2.0.0+build.1",
            depends=[{"id": "org.test.semver.core", "range": ">=2.0.0-01"}],
            package_name="bad-range.pmcmod")
        verify_reject(cli, public, bad_range, "bad dependency range")
        print("PASS D4 strict SemVer package versions and ranges")

        # D8: portable path collisions.
        (root / "d8").mkdir()
        hostile_cases = [
            ("case", {"assets/Foo.txt": b"a", "assets/foo.txt": b"b"},
             "portable path collision"),
            ("nfc-nfd", {"assets/\u00e9.txt": b"a", "assets/e\u0301.txt": b"b"},
             "portable path collision"),
            ("prefix", {"assets/a": b"a", "assets/a/b": b"b"},
             "portable path prefix collision"),
            ("game-minecraft", {"assets/minecraft/foo.json": b"{}"},
             "game resources and Java binaries"),
            ("game-minecraft-case", {"assets/MiNeCrAfT/foo.json": b"{}"},
             "game resources and Java binaries"),
            ("game-data", {"data/minecraft/foo.json": b"{}"},
             "game resources and Java binaries"),
            ("game-objects", {"assets/objects/ab/cd": b"x"},
             "game resources and Java binaries"),
            ("jar", {"assets/tool.jar": b"PK\x03\x04"},
             "game resources and Java binaries"),
            ("class", {"assets/Evil.class": b"\xca\xfe\xba\xbe"},
             "game resources and Java binaries"),
            ("native-magic", {"assets/hidden.txt": b"\x7fELF" + b"\x00" * 60},
             "native binary outside declared server module"),
            ("mz-magic", {"assets/readme.txt": b"MZ" + b"\x00" * 80},
             "native binary outside declared server module"),
            ("traversal", {"../escape.txt": b"x"}, "path traversal"),
            ("backslash", {"assets\\evil.txt": b"x"}, "backslash"),
            ("colon", {"assets/evil:stream": b"x"}, "colon"),
            ("ads", {"assets/evil.txt:stream": b"x"}, "colon"),
            ("control", {"assets/evil\x01.txt": b"x"}, "control character"),
            ("reserved-con", {"assets/CON.txt": b"x"}, "Windows reserved device name"),
            ("reserved-com1", {"assets/com1": b"x"}, "Windows reserved device name"),
            ("reserved-lpt9", {"assets/sub/LPT9.tar": b"x"},
             "Windows reserved device name"),
            ("reserved-nul", {"server/aux/NUL.so": b"x"}, "Windows reserved device name"),
            ("trailing-dot", {"assets/name.": b"x"}, "trailing dot or space"),
            ("trailing-space", {"assets/name ": b"x"}, "trailing dot or space"),
            ("empty-segment", {"assets//file.txt": b"x"}, "empty path segment"),
            ("dot-segment", {"assets/./file.txt": b"x"}, "'.' segment"),
            ("percent", {"assets/%2e%2e/escape.txt": b"x"}, "percent-encoded"),
            ("plusmc-marker", {".plusmc-verified": b"x"}, "reserved plusmc metadata"),
            ("long-segment", {"assets/" + "a" * 256: b"x"}, "path segment is too long"),
            ("extensionless-elf", {"assets/helper": b"\x7fELF" + b"\x00" * 60},
             "native binary outside declared server module"),
            ("extensionless-macho", {"assets/helper": b"\xcf\xfa\xed\xfe" + b"\x00" * 60},
             "native binary outside declared server module"),
            ("extensionless-pe", {"assets/helper": b"MZ" + b"\x00" * 80},
             "native binary outside declared server module"),
        ]
        for label, payloads, needle in hostile_cases:
            package = make_package(cli, root / "d8", private, host=host, payloads=payloads,
                                   package_name=f"d8-{label}.pmcmod")
            verify_reject(cli, public, package, needle)
        print("PASS D8 collision/game-resource/native-payload policy")

        # D5/D6: clean extraction writes marker v2, preserves data, reuses a
        # matching cache entry, and repairs tampered cache entries.
        cache = root / "cache" / "entry"
        package = valid_bare
        reference = run([cli, "verify", package, "--key", public], expect=0).stdout
        archive_hash = reference.split("archive sha256: ", 1)[1].splitlines()[0]
        run([cli, "extract", package, "--out", cache, "--key", public], expect=0)
        info = marker(cache)
        assert info == {
            "version": 2, "id": "org.test.package", "package_version": "1.0.0",
            "archive_sha256": archive_hash, "engine_range": ">=0.1.0 <1",
            "signature": "signed"}, info
        (cache / "data").mkdir()
        (cache / "data" / "state.bin").write_bytes(b"runtime-state")
        second = run([cli, "extract", package, "--out", cache, "--key", public,
                      "--replace", "--preserve-data"], expect=0).stdout
        assert "cache: hit" in second, second
        assert (cache / "data" / "state.bin").read_bytes() == b"runtime-state"
        # Marker invalid -> not a cache hit; rebuild and restore data.
        (cache / ".plusmc-verified").write_text('{"version":1}', encoding="utf-8")
        third = run([cli, "extract", package, "--out", cache, "--key", public,
                     "--replace", "--preserve-data"], expect=0).stdout
        assert "cache: rebuilt" in third, third
        assert marker(cache)["id"] == "org.test.package"
        assert (cache / "data" / "state.bin").read_bytes() == b"runtime-state"
        # Unexpected cache file -> not a cache hit; removed by fresh extraction.
        (cache / "unexpected.txt").write_text("stale", encoding="utf-8")
        run([cli, "extract", package, "--out", cache, "--key", public,
             "--replace", "--preserve-data"], expect=0)
        assert not (cache / "unexpected.txt").exists()
        assert (cache / "data" / "state.bin").read_bytes() == b"runtime-state"
        # D6: an engine change invalidates reuse/refresh before anything on disk
        # changes; the existing verified cache and private data stay intact.
        engine_changed = run([cli, "extract", package, "--out", cache, "--key", public,
                              "--engine", "2.0.0", "--replace", "--preserve-data"],
                             expect=1)
        assert "engine check failed" in engine_changed.stdout, engine_changed.stdout
        assert marker(cache)["id"] == "org.test.package", marker(cache)
        assert (cache / "data" / "state.bin").read_bytes() == b"runtime-state"
        print("PASS D5/D6 marker v2, cache reuse, tamper and engine-change repair")

        # D3: parallel extraction to the same destination serializes and leaves
        # a complete valid cache with no staging/backup litter.
        parallel = root / "parallel" / "entry"
        # At least eight independent processes contend for the same cache key.
        procs = [subprocess.Popen([str(cli), "extract", str(package), "--out", str(parallel),
                                   "--key", str(public), "--replace", "--preserve-data"],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                  encoding="utf-8", errors="replace")
                 for _ in range(8)]
        for proc in procs:
            stdout, stderr = proc.communicate(timeout=TIMEOUT)
            assert proc.returncode == 0, f"parallel extract failed: {stdout}\n{stderr}"
        assert marker(parallel)["id"] == "org.test.package"
        assert not leftovers(parallel), leftovers(parallel)
        # Stale numeric staging is removed; an operator-named staging directory
        # is not mistaken for ours.
        stale = parallel.parent / (parallel.name + ".extract-tmp-123-0-0")
        stale.mkdir()
        (stale / "junk").write_text("x")
        foreign = parallel.parent / (parallel.name + ".extract-tmp-notes")
        foreign.mkdir()
        run([cli, "extract", package, "--out", parallel, "--key", public,
             "--replace", "--preserve-data"], expect=0)
        assert not stale.exists()
        assert foreign.exists()
        print("PASS D3 parallel extraction and stale staging cleanup")

        # D5: injected failures at each transaction stage leave the previous
        # install intact, clean staging/backup paths, and preserve data.
        old = root / "transaction" / "entry"
        run([cli, "extract", package, "--out", old, "--key", public], expect=0)
        (old / "data").mkdir()
        (old / "data" / "state.bin").write_bytes(b"runtime-state")
        newer = make_package(cli, root / "valid", private, host=host,
                             package_id="org.test.new", version="9.9.9",
                             payloads={"assets/version.txt": b"new"},
                             runtime_library="greeter", package_name="newer.pmcmod")
        for fault in ("extract", "marker", "publish"):
            proc = run([cli, "extract", newer, "--out", old, "--key", public,
                        "--replace", "--preserve-data", "--test-fault", fault], expect=1)
            assert "status: refused" in proc.stdout, proc.stdout
            assert marker(old)["id"] == "org.test.package", fault
            assert not (old / "assets" / "version.txt").exists(), fault
            assert (old / "data" / "state.bin").read_bytes() == b"runtime-state", fault
            assert not leftovers(old), (fault, leftovers(old))
        run([cli, "extract", newer, "--out", old, "--key", public,
             "--replace", "--preserve-data"], expect=0)
        assert marker(old)["id"] == "org.test.new"
        assert marker(old)["package_version"] == "9.9.9"
        assert (old / "assets" / "version.txt").read_bytes() == b"new"
        assert (old / "data" / "state.bin").read_bytes() == b"runtime-state"
        assert not leftovers(old), leftovers(old)
        print("PASS D5 transactional extraction fault injection")

        # D5b: an interrupted directory-cache replacement leaves
        # `<destination>.previous-.../package` (a directory) with the
        # destination missing. The next extract restores that directory backup
        # and preserves its private data instead of orphaning it.
        recover = root / "recover" / "entry"
        run([cli, "extract", package, "--out", recover, "--key", public], expect=0)
        (recover / "data").mkdir()
        (recover / "data" / "state.bin").write_bytes(b"recovered-state")
        backup_package = recover.parent / "entry.previous-9001-0" / "package"
        backup_package.parent.mkdir()
        recover.rename(backup_package)
        output = run([cli, "extract", package, "--out", recover, "--key", public,
                      "--replace", "--preserve-data"], expect=0).stdout
        assert "status: extracted" in output, output
        assert marker(recover)["id"] == "org.test.package", marker(recover)
        assert (recover / "data" / "state.bin").read_bytes() == b"recovered-state"
        assert not backup_package.parent.exists(), "directory recovery left backup behind"
        assert not leftovers(recover), leftovers(recover)
        print("PASS interrupted directory-backup recovery")

    print("PASS mod package cache/path policy tests")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
