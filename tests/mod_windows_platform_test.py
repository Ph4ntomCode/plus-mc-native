#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Windows platform checks for D9/D2/D8 package handling.

Runs only on Windows. Covers owner-only keygen ACLs, a private key replacing an
existing broadly-readable file, case-insensitive cache extraction, case-variant
archive rejection, long destination paths (> MAX_PATH), DLL locking against a
cache replacement with rollback, and successful replacement after unlock.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

TIMEOUT = 120


def run(args, expect=None, env=None, timeout=TIMEOUT):
    proc = subprocess.run([str(arg) for arg in args], capture_output=True, text=True, encoding="utf-8", errors="replace",
                          timeout=timeout, env=env)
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
    return private, public


def native_header(target):
    arch = target.split("-", 1)[1]
    header = bytearray(96)
    header[0:2] = b"MZ"
    header[0x3C:0x40] = (64).to_bytes(4, "little")
    header[64:68] = b"PE\0\0"
    header[68:70] = (0xAA64 if arch == "aarch64" else 0x8664).to_bytes(2, "little")
    header[88:90] = (0x20B).to_bytes(2, "little")
    return bytes(header)


def make_package(cli, root, private, *, host, package_id="org.test.win", version="1.0.0",
                 payloads=None, package_name="package.pmcmod"):
    module_path = f"server/{host}/greeter.dll"
    module_bytes = native_header(host)
    runtime_manifest = (
        'name = "greeter"\nversion = "1.0.0"\napi = 1\n'
        f'library = "server/{host}/greeter"\nentry = "pmc_plugin_entry"\n'
    ).encode()
    all_payloads = {"+mc-plugin.toml": runtime_manifest, module_path: module_bytes}
    all_payloads.update(payloads or {})
    manifest = {
        "schema": 2,
        "id": package_id,
        "name": "Windows test",
        "version": version,
        "server": {
            "api": ">=1 <2",
            "engine": ">=0.1.0 <1",
            "targets": {
                host: {
                    "module": module_path,
                    "sha256": hashlib.sha256(module_bytes).hexdigest(),
                    "size": len(module_bytes),
                }
            },
        },
        "files": {
            name: {"sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
            for name, data in all_payloads.items()
        },
    }
    manifest_bytes = json.dumps(manifest, sort_keys=True, separators=(",", ":"),
                                ensure_ascii=False).encode()
    manifest_file = root / (package_name + ".json")
    signature_file = root / (package_name + ".sig")
    manifest_file.write_bytes(manifest_bytes)
    run([cli, "sign", "--key", private, "--in", manifest_file, "--out", signature_file],
        expect=0)
    package = root / package_name
    with zipfile.ZipFile(package, "w", zipfile.ZIP_STORED) as archive:
        archive.writestr("mod.json", manifest_bytes)
        archive.writestr("mod.sig", signature_file.read_bytes())
        for name, data in all_payloads.items():
            archive.writestr(name, data)
    return package


def extended(path: Path) -> Path:
    text = str(path)
    if not text.startswith("\\\\?\\"):
        text = "\\\\?\\" + os.path.abspath(text)
    return Path(text)


def leftovers(destination: Path):
    # The extended prefix is required when the destination path exceeds MAX_PATH.
    parent = extended(destination).parent
    found = []
    if not parent.exists():
        return found
    for entry in parent.iterdir():
        if entry.name.startswith(destination.name + ".extract-tmp-") or \
                entry.name.startswith(destination.name + ".previous-"):
            found.append(entry.name)
    return found


def check_key_acl(private: Path, public: Path):
    assert private.is_file() and public.is_file(), "keygen did not write both keys"
    assert "PRIVATE KEY" in private.read_text(encoding="utf-8"), "private key is not PEM"
    assert "PUBLIC KEY" in public.read_text(encoding="utf-8"), "public key is not PEM"
    powershell = (
        "$ErrorActionPreference = 'Stop'\n"
        "$acl = Get-Acl -LiteralPath $env:PLUSMC_ACL_PATH\n"
        "$me = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name\n"
        "$rules = @($acl.Access)\n"
        "$ids = @($rules | ForEach-Object { $_.IdentityReference.Value })\n"
        "if (-not $acl.AreAccessRulesProtected) { Write-Error 'DACL is not protected'; exit 2 }\n"
        "if ($ids.Count -ne 1 -or $ids[0] -ne $me) {\n"
        "  Write-Error \"unexpected private key ACL: $($ids -join ', ')\"; exit 3\n"
        "}\n"
        "if (@($rules | Where-Object { $_.AccessControlType -ne 'Allow' }).Count -ne 0) {\n"
        "  Write-Error 'private key ACL contains a deny rule'; exit 4\n"
        "}\n"
    )
    env = dict(os.environ)
    env["PLUSMC_ACL_PATH"] = str(private)
    run(["powershell", "-NoProfile", "-NonInteractive", "-Command", powershell],
        expect=0, env=env)


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: mod_windows_platform_test.py <plusmc-mod> <repo>")
    cli = Path(sys.argv[1]).resolve()
    Path(sys.argv[2]).resolve()
    if os.name != "nt":
        print("SKIP: Windows platform checks require Windows; not counted as Windows evidence")
        return 77
    host = host_target(cli)
    assert host in ("windows-x86_64", "windows-aarch64"), host
    with tempfile.TemporaryDirectory(prefix="plusmc-win-platform-") as temporary:
        root = Path(temporary)
        private = root / "private.pem"
        public = root / "public.pem"
        # Pre-create a broadly inherited file, then prove keygen replaces its
        # DACL with a protected owner-only one before writing the key.
        private.write_text("stale placeholder", encoding="utf-8")
        run([cli, "keygen", "--private", private, "--public", public], expect=0)
        check_key_acl(private, public)
        print("PASS Windows keygen owner-only protected ACL")

        package = make_package(cli, root, private, host=host, payloads={"assets/hello.txt": b"hello"})
        newer = make_package(cli, root, private, host=host, package_id="org.test.win.new",
                             version="2.0.0", payloads={"assets/hello.txt": b"new"},
                             package_name="newer.pmcmod")

        # Case-insensitive archive collisions are rejected before extraction.
        collision = make_package(cli, root, private, host=host,
                                 payloads={"assets/Foo.txt": b"a", "assets/foo.txt": b"b"},
                                 package_name="collision.pmcmod")
        refused = run([cli, "verify", collision, "--key", public], expect=1).stdout
        assert "portable path collision" in refused, refused
        print("PASS Windows case-collision archive rejection")

        # Case-variant destinations are the same directory and must serialize.
        case_parent = root / "case-parent"
        case_parent.mkdir()
        variants = [case_parent / ("Entry" if i % 2 == 0 else "eNTry") for i in range(4)]
        procs = [subprocess.Popen([str(cli), "extract", str(package), "--out", str(dest),
                                    "--key", str(public), "--replace", "--preserve-data"],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace")
                 for dest in variants]
        for proc in procs:
            stdout, stderr = proc.communicate(timeout=TIMEOUT)
            assert proc.returncode == 0, f"case-variant extract failed: {stdout}\n{stderr}"
        assert (case_parent / "entry" / ".plusmc-verified").is_file()
        assert not leftovers(case_parent / "entry"), leftovers(case_parent / "entry")
        print("PASS Windows case-variant cache extraction serializes")

        # Long destination path (> MAX_PATH) extracts and replaces with data preserved.
        long_destination = (root / ("long_" + "a" * 70) / ("b" * 70) / ("c" * 70) /
                            "entry")
        assert len(str(long_destination)) > 260, len(str(long_destination))
        run([cli, "extract", package, "--out", long_destination, "--key", public], expect=0)
        long_ext = extended(long_destination)
        assert (long_ext / ".plusmc-verified").is_file()
        assert (long_ext / "assets" / "hello.txt").read_bytes() == b"hello"
        (long_ext / "data").mkdir()
        (long_ext / "data" / "state.bin").write_bytes(b"runtime-state")
        run([cli, "extract", newer, "--out", long_destination, "--key", public,
             "--replace", "--preserve-data"], expect=0)
        info = json.loads((long_ext / ".plusmc-verified").read_text(encoding="utf-8"))
        assert info["id"] == "org.test.win.new", info
        assert (long_ext / "data" / "state.bin").read_bytes() == b"runtime-state"
        assert not leftovers(long_destination), leftovers(long_destination)
        # Remove the >MAX_PATH subtree through its extended path so the short-path
        # TemporaryDirectory cleanup does not have to walk it.
        shutil.rmtree(extended(root / ("long_" + "a" * 70)))
        print("PASS Windows long-path extraction and replace")

        # A loaded DLL inside the cache can be renamed with its directory but
        # cannot be deleted. Replacing must refuse before touching the old
        # install, leave the old install + data + DLL bytes intact, and succeed
        # after the DLL is unloaded. The DLL is nested to exercise recursion.
        import ctypes
        cache = root / "locked-cache" / "entry"
        run([cli, "extract", package, "--out", cache, "--key", public], expect=0)
        (cache / "data").mkdir()
        (cache / "data" / "state.bin").write_bytes(b"runtime-state")
        system_dll = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "version.dll"
        assert system_dll.is_file(), system_dll
        locked_dll = cache / "nested" / "locked.dll"
        locked_dll.parent.mkdir()
        shutil.copyfile(system_dll, locked_dll)
        locked_digest = hashlib.sha256(locked_dll.read_bytes()).hexdigest()
        handle = ctypes.WinDLL(str(locked_dll))
        try:
            refused_proc = run([cli, "extract", newer, "--out", cache, "--key", public,
                                "--replace", "--preserve-data"], expect=1)
            output = refused_proc.stdout + refused_proc.stderr
            assert "status: refused" in output or "cannot" in output, output
            info = json.loads((cache / ".plusmc-verified").read_text(encoding="utf-8"))
            assert info["id"] == "org.test.win", info
            assert (cache / "data" / "state.bin").read_bytes() == b"runtime-state"
            assert locked_dll.is_file(), "locked DLL was removed by refusal"
            assert hashlib.sha256(locked_dll.read_bytes()).hexdigest() == locked_digest, \
                "locked DLL bytes changed during refusal"
            assert not leftovers(cache), leftovers(cache)
        finally:
            ctypes.windll.kernel32.FreeLibrary(ctypes.c_void_p(handle._handle))
        run([cli, "extract", newer, "--out", cache, "--key", public,
             "--replace", "--preserve-data"], expect=0)
        info = json.loads((cache / ".plusmc-verified").read_text(encoding="utf-8"))
        assert info["id"] == "org.test.win.new", info
        assert (cache / "data" / "state.bin").read_bytes() == b"runtime-state"
        assert not locked_dll.exists()
        assert not locked_dll.parent.exists()
        assert not leftovers(cache), leftovers(cache)
        print("PASS Windows nested DLL locking, refusal and post-unlock replacement")

    print("PASS Windows platform checks")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
