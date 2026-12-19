#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `.pmcmod` preflight, pack, extract and server-load gate.

The test builds real archives and signs them with `plusmc-mod keygen` / `sign`,
then proves the verifier accepts a matching host module and refuses the cases
that matter before a native module is ever loaded. It also packs a staging
directory, checks deterministic bytes, extracts it, and boots the real server
with `--mods` so the packaged module is loaded through the same gate.

Run: mod_package_test.py /path/to/plusmc-mod /path/to/greeter.dylib /path/to/plusmc
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import wire_client  # noqa: E402
import plugin_test  # noqa: E402

TIMEOUT = 30


def run(args, expect=0):
    proc = subprocess.run(
        [str(arg) for arg in args],
        text=True,
        capture_output=True,
        timeout=TIMEOUT,
    )
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"command exited {proc.returncode}, expected {expect}: {proc.args}\n"
            f"stdout:\n{proc.stdout[-3000:]}\nstderr:\n{proc.stderr[-3000:]}"
        )
    return proc


def host_target(cli):
    return run([cli, "host"]).stdout.strip()


def make_key(cli, root, name):
    private = root / f"{name}.pem"
    public = root / f"{name}.pub.pem"
    run([cli, "keygen", "--private", private, "--public", public])
    return private, public


def manifest_for(host, module_path, module_bytes, **overrides):
    manifest = {
        "schema": 2,
        "id": "com.example.modtest",
        "name": "Mod test",
        "version": "1.0.0",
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
    }
    manifest.update(overrides)
    return manifest


def make_package(
    cli,
    root,
    *,
    manifest,
    module_path,
    module_bytes,
    private_key,
    signature=None,
    extra_entries=None,
    compression=zipfile.ZIP_STORED,
    package_name="test.pmcmod",
):
    payloads = {
        "+mc-plugin.toml": (
            b'name = "modtest"\nversion = "1.0.0"\napi = 1\nlibrary = "greeter"\n'
        ),
        module_path: module_bytes,
        **(extra_entries or {}),
    }
    manifest = dict(manifest)
    manifest["files"] = {
        name: {"sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
        for name, data in payloads.items()
    }
    manifest_bytes = json.dumps(manifest, sort_keys=True, separators=(",", ":")).encode()
    manifest_file = root / "mod.json"
    manifest_file.write_bytes(manifest_bytes)
    if signature is None:
        signature_file = root / "mod.sig"
        run([cli, "sign", "--key", private_key, "--in", manifest_file, "--out", signature_file])
        signature = signature_file.read_bytes()
    package = root / package_name
    with zipfile.ZipFile(package, "w", compression) as archive:
        archive.writestr("mod.json", manifest_bytes)
        archive.writestr("mod.sig", signature)
        for name, data in payloads.items():
            archive.writestr(name, data)
    return package


def verify(cli, package, *extra, expect=0):
    return run([cli, "verify", package, *extra], expect=expect)


def native_header(target):
    """A minimal binary with the format and architecture `target` promises.

    The gate reads only the header (docs/MOD_DISTRIBUTION.md §3 step 4), so a
    few dozen bytes are enough to exercise every promised target on every
    runner -- including the ones this machine cannot build for.
    """
    os_name, arch = target.split("-", 1)
    if os_name == "linux":
        header = bytearray(64)
        header[0:4] = b"\x7fELF"
        header[4] = 2  # 64-bit
        header[5] = 1  # little-endian
        struct.pack_into("<H", header, 18, 183 if arch == "aarch64" else 62)
        return bytes(header)
    if os_name == "macos":
        header = bytearray(32)
        header[0:4] = b"\xcf\xfa\xed\xfe"
        struct.pack_into("<I", header, 4, 0x0100000C if arch == "aarch64" else 0x01000007)
        return bytes(header)
    header = bytearray(96)
    header[0:2] = b"MZ"
    struct.pack_into("<I", header, 0x3C, 64)
    header[64:68] = b"PE\0\0"
    struct.pack_into("<H", header, 68, 0xAA64 if arch == "aarch64" else 0x8664)
    struct.pack_into("<H", header, 88, 0x20B)  # PE32+
    return bytes(header)


def oversized_entry(root, package):
    """The same archive with one entry's declared size over the per-entry cap.

    A zip bomb is refused from the central directory, before anything is
    inflated, so the file stays tiny and the bytes behind the claim are never
    read. Patching the size here is what makes the claim hostile rather than
    the writer truthful.
    """
    data = bytearray(package.read_bytes())
    central = data.find(b"PK\x01\x02")
    assert central >= 0, "the test package has no central directory"
    struct.pack_into("<I", data, central + 24, 64 * 1024 * 1024 + 1)
    output = root / "bomb.pmcmod"
    output.write_bytes(bytes(data))
    return output


def rewrite_archive(source, destination, *, replacements=None, additions=None, duplicate=None):
    """Rewrite a ZIP while preserving signed entries and optionally corrupting its inventory."""
    replacements = replacements or {}
    additions = additions or {}
    with zipfile.ZipFile(source, "r") as original, zipfile.ZipFile(
        destination, "w", zipfile.ZIP_STORED
    ) as rewritten:
        for item in original.infolist():
            rewritten.writestr(item.filename, replacements.get(item.filename, original.read(item)))
        for name, data in additions.items():
            rewritten.writestr(name, data)
        if duplicate is not None:
            name, data = duplicate
            rewritten.writestr(name, data)
    return destination


def wait_for_log(path, needle, timeout=TIMEOUT):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except FileNotFoundError:
            text = ""
        if needle in text:
            return text
        time.sleep(0.05)
    raise AssertionError(f"'{needle}' never reached the server log: {path.read_text(errors='replace')[-2000:]}")


def start_server(binary, mods_dir, cache, public_key, log_path):
    env = wire_client.server_env(None)
    handle = open(log_path, "wb")
    try:
        process = wire_client.start_process(
            [
                binary,
                "--host",
                "127.0.0.1",
                "--port",
                "0",
                "--offline-mode",
                "--gamemode",
                "0",
                "--data",
                Path(__file__).resolve().parents[1] / "data" / "vanilla",
                "--mods",
                mods_dir,
                "--mod-key",
                public_key,
                "--mods-cache",
                cache,
            ],
            stdout=handle,
            stderr=subprocess.STDOUT,
            env=env,
        )
    except BaseException:
        handle.close()
        raise
    return process, handle


def stop_server(process, handle):
    handle.flush()
    process.terminate()
    try:
        code = process.wait(timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=5)
        raise AssertionError("plusmc did not exit after a console stop request")
    finally:
        handle.close()
    return code


def make_staging_package(cli, root, host, greeter, private_key):
    stage = root / "stage"
    module_dir = stage / "server" / host
    module_dir.mkdir(parents=True)
    module_name = greeter.name
    shutil.copyfile(greeter, module_dir / module_name)
    manifest = {
        "schema": 2,
        "id": "com.example.packed",
        "name": "Packed greeter",
        "version": "1.0.0",
        "server": {
            "api": ">=1 <2",
            "engine": ">=0.1.0 <1",
            "targets": {host: {"module": f"server/{host}/{module_name}"}},
        },
    }
    (stage / "mod.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    (stage / "+mc-plugin.toml").write_text(
        'name = "greeter"\n'
        'version = "1.8.0"\n'
        "api = 1\n"
        f'library = "server/{host}/greeter"\n',
        encoding="utf-8",
    )
    package = root / "packed.pmcmod"
    run([cli, "pack", "--dir", stage, "--out", package, "--key", private_key])
    return package, stage


def make_runtime_package(
    cli, root, host, module_file, private_key, *, package_id, runtime_name,
    version="1.0.0", depends=None,
):
    module_path = f"server/{host}/{module_file.name}"
    manifest = manifest_for(
        host,
        module_path,
        module_file.read_bytes(),
        id=package_id,
        name=runtime_name,
        version=version,
        **({"depends": depends} if depends is not None else {}),
    )
    runtime_manifest = (
        f'name = "{runtime_name}"\n'
        f'version = "{version}"\n'
        "api = 1\n"
        f'library = "{module_path[:-len(module_file.suffix)]}"\n'
        'entry = "pmc_plugin_entry"\n'
    ).encode()
    return make_package(
        cli,
        root,
        manifest=manifest,
        module_path=module_path,
        module_bytes=module_file.read_bytes(),
        private_key=private_key,
        extra_entries={"+mc-plugin.toml": runtime_manifest},
        package_name=f"{package_id.replace('.', '-')}.pmcmod",
    )


def main():
    if len(sys.argv) != 4:
        raise SystemExit(
            "usage: mod_package_test.py <plusmc-mod> <greeter-module> <plusmc>"
        )
    cli = Path(sys.argv[1]).resolve()
    greeter = Path(sys.argv[2]).resolve()
    server_binary = Path(sys.argv[3]).resolve()
    module_bytes = greeter.read_bytes()
    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    with tempfile.TemporaryDirectory(prefix="plusmc-mod-test-") as temporary:
        root = Path(temporary)
        private, public = make_key(cli, root, "key")
        module_path = f"server/{host}/{greeter.name}"
        manifest = manifest_for(host, module_path, module_bytes)
        package = make_package(
            cli,
            root,
            manifest=manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
        )

        ready = verify(cli, package, "--key", public).stdout
        assert "status: ready" in ready, ready
        assert f"host: {host}" in ready, ready
        assert f"target: {host}" in ready, ready
        assert f"module: {module_path}" in ready, ready
        assert "signature: signed" in ready, ready
        print("PASS ready package")

        deflated = make_package(
            cli,
            root,
            manifest=manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            compression=zipfile.ZIP_DEFLATED,
        )
        assert "status: ready" in verify(cli, deflated, "--key", public).stdout
        print("PASS deflated archive")

        other = "linux-x86_64" if host != "linux-x86_64" else "macos-x86_64"
        other_module_path = f"server/{other}/{Path(module_path).name}"
        wrong_host = make_package(
            cli,
            root,
            manifest=manifest_for(other, other_module_path, module_bytes),
            module_path=other_module_path,
            module_bytes=module_bytes,
            private_key=private,
        )
        refused = verify(cli, wrong_host, "--key", public, expect=1).stdout
        assert "status: refused" in refused, refused
        assert "no module for host" in refused, refused
        print("PASS wrong host")

        mismatch_manifest = manifest_for(host, module_path, b"\0" * len(module_bytes))
        mismatch = make_package(
            cli,
            root,
            manifest=mismatch_manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
        )
        refused = verify(cli, mismatch, "--key", public, expect=1).stdout
        assert "SHA-256 mismatch" in refused, refused
        print("PASS hash mismatch")

        bad_binary = make_package(
            cli,
            root,
            manifest=manifest_for(host, module_path, b"not a shared library"),
            module_path=module_path,
            module_bytes=b"not a shared library",
            private_key=private,
        )
        refused = verify(cli, bad_binary, "--key", public, expect=1).stdout
        assert "module is not" in refused, refused
        print("PASS binary header")

        # G1: every promised host target is exercised with a fixture binary,
        # on every runner, including targets this machine cannot build for.
        # The check is the header against the declared target, not the file
        # name, so a renamed module fails here rather than at dlopen.
        for target in (
            "macos-aarch64",
            "macos-x86_64",
            "linux-x86_64",
            "linux-aarch64",
            "windows-x86_64",
        ):
            header = native_header(target)
            target_module_path = f"server/{target}/{Path(module_path).name}"
            fixture = make_package(
                cli,
                root,
                manifest=manifest_for(target, target_module_path, header),
                module_path=target_module_path,
                module_bytes=header,
                private_key=private,
            )
            report = verify(cli, fixture, "--key", public, "--host", target).stdout
            assert "status: ready" in report, report
            assert f"target: {target}" in report, report
            assert f"host: {target}" in report, report
        print("PASS all five host targets")

        # The header is checked against the target, not merely against its own
        # format: a correct ELF named as Windows is refused before load.
        foreign_path = f"server/windows-x86_64/{Path(module_path).name}"
        foreign = make_package(
            cli,
            root,
            manifest=manifest_for("windows-x86_64", foreign_path, native_header("linux-x86_64")),
            module_path=foreign_path,
            module_bytes=native_header("linux-x86_64"),
            private_key=private,
        )
        refused = verify(
            cli, foreign, "--key", public, "--host", "windows-x86_64", expect=1
        ).stdout
        assert "module is not a PE binary" in refused, refused

        wrong_arch_path = f"server/macos-aarch64/{Path(module_path).name}"
        wrong_arch = make_package(
            cli,
            root,
            manifest=manifest_for("macos-aarch64", wrong_arch_path, native_header("macos-x86_64")),
            module_path=wrong_arch_path,
            module_bytes=native_header("macos-x86_64"),
            private_key=private,
        )
        refused = verify(
            cli, wrong_arch, "--key", public, "--host", "macos-aarch64", expect=1
        ).stdout
        assert "Mach-O architecture does not match macos-aarch64" in refused, refused
        print("PASS foreign format and architecture")

        # G2: a size claim over the per-entry cap is refused from the central
        # directory, not after allocating what it claims.
        bomb = oversized_entry(root, package)
        refused = verify(cli, bomb, "--key", public, expect=1).stdout
        assert "archive entry is too large" in refused, refused
        print("PASS zip bomb refused")

        native_client = make_package(
            cli,
            root,
            manifest=manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            extra_entries={"client/evil.dll": b"not allowed"},
        )
        refused = verify(cli, native_client, "--key", public, expect=1).stdout
        assert "native client entry" in refused, refused
        print("PASS native client entry refused")

        signed = make_package(
            cli,
            root,
            manifest=manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            package_name="signed.pmcmod",
        )
        bad_signature = make_package(
            cli,
            root,
            manifest=manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            signature=b"\0" * 64,
        )
        refused = verify(cli, bad_signature, "--key", public, expect=1).stdout
        assert "signature does not match" in refused, refused
        print("PASS bad signature")

        # Same byte length as the original payload so the stale inventory is
        # rejected on the SHA-256 check; the runtime library stays the declared
        # host module stem (D2).
        changed_config = (
            b'name = "modtest"\nversion = "1.0.1"\napi = 1\nlibrary = "greeter"\n'
        )
        changed_payload = rewrite_archive(
            signed,
            root / "changed-payload.pmcmod",
            replacements={"+mc-plugin.toml": changed_config},
        )
        refused = verify(cli, changed_payload, "--key", public, expect=1).stdout
        assert "SHA-256 mismatch for +mc-plugin.toml" in refused, refused
        print("PASS altered payload refused by signed inventory")

        # A trusted publisher can update the payload only by also updating and
        # signing its inventory entry. The verifier then accepts the pair.
        with zipfile.ZipFile(signed, "r") as archive:
            signed_manifest = json.loads(archive.read("mod.json"))
        signed_manifest["files"]["+mc-plugin.toml"] = {
            "sha256": hashlib.sha256(changed_config).hexdigest(),
            "size": len(changed_config),
        }
        changed_manifest = root / "changed-mod.json"
        changed_manifest.write_text(
            json.dumps(signed_manifest, sort_keys=True, separators=(",", ":")),
            encoding="utf-8",
        )
        changed_signature = root / "changed-mod.sig"
        run([cli, "sign", "--key", private, "--in", changed_manifest, "--out", changed_signature])
        resigned_payload = rewrite_archive(
            signed,
            root / "resigned-changed-payload.pmcmod",
            replacements={
                "mod.json": changed_manifest.read_bytes(),
                "mod.sig": changed_signature.read_bytes(),
                "+mc-plugin.toml": changed_config,
            },
        )
        accepted = verify(cli, resigned_payload, "--key", public).stdout
        assert "status: ready" in accepted, accepted
        print("PASS re-signed payload inventory accepted")
        unlisted_payload = rewrite_archive(
            signed,
            root / "unlisted-payload.pmcmod",
            additions={"payload/hidden.bin": b"not signed"},
        )
        refused = verify(cli, unlisted_payload, "--key", public, expect=1).stdout
        assert "not listed in files inventory" in refused, refused
        duplicate_payload = rewrite_archive(
            signed,
            root / "duplicate-payload.pmcmod",
            duplicate=("+mc-plugin.toml", b"second copy"),
        )
        refused = verify(cli, duplicate_payload, "--key", public, expect=1).stdout
        assert "duplicate archive entry" in refused, refused
        print("PASS signed payload inventory and duplicate rejection")

        schema_one_manifest = manifest_for(host, module_path, module_bytes)
        schema_one_manifest["schema"] = 1
        schema_one = make_package(
            cli,
            root,
            manifest=schema_one_manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
        )
        refused = verify(cli, schema_one, "--key", public, expect=1).stdout
        assert "unsupported mod.json schema (expected 2)" in refused, refused
        print("PASS schema 1 package refused")

        _, other_public = make_key(cli, root, "other")
        refused = verify(cli, signed, "--key", other_public, expect=1).stdout
        assert "signature does not match" in refused, refused
        print("PASS wrong trusted key")

        unsigned = make_package(
            cli,
            root,
            manifest=manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            signature=b"",
        )
        refused = verify(cli, unsigned, "--key", public, expect=1).stdout
        assert "mod.sig must be exactly 64 bytes" in refused, refused
        unsigned_path = root / "unsigned.pmcmod"
        with zipfile.ZipFile(signed, "r") as source, zipfile.ZipFile(
            unsigned_path, "w", zipfile.ZIP_STORED
        ) as target:
            for item in source.infolist():
                if item.filename != "mod.sig":
                    target.writestr(item, source.read(item.filename))
        refused = verify(cli, unsigned_path, "--key", public, expect=1).stdout
        assert "unsigned" in refused, refused
        accepted = verify(cli, unsigned_path, "--allow-unsigned").stdout
        assert "status: ready" in accepted, accepted
        assert "signature: unsigned" in accepted, accepted
        print("PASS unsigned policy")

        old_engine = make_package(
            cli,
            root,
            manifest=manifest_for(
                host,
                module_path,
                module_bytes,
                server={
                    "api": ">=1 <2",
                    "engine": ">=99 <100",
                    "targets": manifest["server"]["targets"],
                },
            ),
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
        )
        refused = verify(cli, old_engine, "--key", public, expect=1).stdout
        assert "engine check failed" in refused, refused
        print("PASS engine range")

        package_dependency = make_package(
            cli,
            root,
            manifest=manifest_for(
                host,
                module_path,
                module_bytes,
                depends=[{"id": "com.example.core", "range": ">=2.0 <3"}],
            ),
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
        )
        dependency_ready = verify(cli, package_dependency, "--key", public).stdout
        assert "status: ready" in dependency_ready, dependency_ready
        print("PASS valid dependency declaration retained for graph resolution")

        malformed_dependency = make_package(
            cli,
            root,
            manifest=manifest_for(
                host,
                module_path,
                module_bytes,
                depends=[{"id": "com.example.core", "range": ">=2.x"}],
            ),
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            package_name="malformed-dependency.pmcmod",
        )
        refused = verify(cli, malformed_dependency, "--key", public, expect=1).stdout
        assert "bad dependency range" in refused, refused
        print("PASS malformed dependency version range refused")

        malformed_package_version = make_package(
            cli,
            root,
            manifest=manifest_for(host, module_path, module_bytes, version="1.x"),
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            package_name="malformed-version.pmcmod",
        )
        refused = verify(cli, malformed_package_version, "--key", public, expect=1).stdout
        assert "invalid package version" in refused, refused
        print("PASS malformed package version refused")

        traversal = make_package(
            cli,
            root,
            manifest=manifest,
            module_path=module_path,
            module_bytes=module_bytes,
            private_key=private,
            extra_entries={"../escape": b"no"},
        )
        refused = verify(cli, traversal, "--key", public, expect=1).stdout
        assert "path traversal" in refused, refused
        print("PASS path traversal")

        packed, _ = make_staging_package(cli, root, host, greeter, private)
        packed_again = root / "packed-again.pmcmod"
        run(
            [
                cli,
                "pack",
                "--dir",
                root / "stage",
                "--out",
                packed_again,
                "--key",
                private,
            ]
        )
        assert packed.read_bytes() == packed_again.read_bytes(), "pack is not deterministic"
        ready = verify(cli, packed, "--key", public).stdout
        assert "status: ready" in ready, ready
        print("PASS deterministic pack")

        for path in ("assets/Minecraft/textures/test.png", "nested/data/minecraft/recipe/test.json",
                     "assets/objects/aa/abcdef", "client/game.JAR", "server/Game.class"):
            forbidden = root / "stage" / path
            forbidden.parent.mkdir(parents=True, exist_ok=True)
            forbidden.write_bytes(b"synthetic marker")
            blocked = run([cli, "pack", "--dir", root / "stage", "--out", packed,
                           "--key", private], expect=2)
            assert "game resources" in blocked.stdout + blocked.stderr
            assert packed.read_bytes() == packed_again.read_bytes()
            forbidden.unlink()
            foreign = make_package(cli, root, manifest=manifest, module_path=module_path,
                                   module_bytes=module_bytes, private_key=private,
                                   package_name="foreign.pmcmod", extra_entries={path: b"marker"})
            assert "game resources" in verify(cli, foreign, "--key", public, expect=1).stdout
        print("PASS game resources refused during packing and signed verification")

        stale_pack = Path(str(packed) + ".tmp")
        stale_pack.write_bytes(b"unrelated operator file")
        run([cli, "pack", "--dir", root / "stage", "--out", packed, "--key", private])
        assert packed.read_bytes() == packed_again.read_bytes()
        assert stale_pack.read_bytes() == b"unrelated operator file"
        assert not list(root.glob("packed.pmcmod.pack-tmp-*"))
        assert not list(root.glob("packed.pmcmod.previous-*"))
        blocked_output = root / "output-is-directory.pmcmod"
        blocked_output.mkdir()
        (blocked_output / "keep").write_bytes(b"existing directory data")
        blocked = run([cli, "pack", "--dir", root / "stage", "--out", blocked_output,
                       "--key", private], expect=2)
        assert "not a regular file" in blocked.stdout + blocked.stderr
        assert (blocked_output / "keep").read_bytes() == b"existing directory data"
        print("PASS archive replacement preserves unrelated paths and refuses directory output")

        extracted = root / "extracted"
        result = run([cli, "extract", packed, "--out", extracted, "--key", public]).stdout
        assert "status: extracted" in result, result
        assert (extracted / "+mc-plugin.toml").is_file()
        assert (extracted / module_path).read_bytes() == module_bytes
        print("PASS verified extract")

        # A stale path matching the old fixed staging name is operator data,
        # not scratch space. Trailing separators must also be normalized so
        # replacement installs the package at the requested directory itself.
        replace_destination = root / "replace-target"
        replace_destination.mkdir()
        (replace_destination / "old.txt").write_text("old", encoding="utf-8")
        stale_stage = root / "replace-target.extract-tmp"
        stale_stage.mkdir()
        (stale_stage / "keep.txt").write_text("keep", encoding="utf-8")
        result = run([
            cli, "extract", packed, "--out", str(replace_destination) + os.sep,
            "--key", public, "--replace",
        ]).stdout
        assert "status: extracted" in result, result
        assert (replace_destination / module_path).read_bytes() == module_bytes
        assert (stale_stage / "keep.txt").read_text(encoding="utf-8") == "keep"
        print("PASS extraction preserves unrelated staging-like path and normalizes destination")

        # The real server path: --mods verifies/extracts, then the existing
        # plugin host loads the packaged module.
        mods_dir = root / "mods"
        mods_dir.mkdir()
        shutil.copyfile(packed, mods_dir / packed.name)
        cache = root / "cache"
        log_path = root / "server.log"
        process, handle = start_server(server_binary, mods_dir, cache, public, log_path)
        bot = None
        try:
            wait_for_log(log_path, "mods: verified")
            wait_for_log(log_path, "plugins: loaded greeter 1.8.0")
            wait_for_log(log_path, "plugins: enabled greeter")
            listening = wait_for_log(log_path, "listening on")
            port_match = re.search(r"listening on 127\.0\.0\.1:(\d+)", listening)
            assert port_match, listening[-1000:]
            bot = plugin_test.Bot("ModPackageBot", int(port_match.group(1)))
            bot.join()
            replies = plugin_test.wait_for_chat(
                bot,
                lambda line: "Hello, Package! (from the greeter example plugin)" in line,
                command="/greet Package",
                what="the packaged plugin's live command reply",
            )
            assert any("Hello, Package! (from the greeter example plugin)" in line
                       for line in replies), replies
        except BaseException:
            if bot is not None:
                bot.close()
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            handle.close()
            raise
        bot.close()
        code = stop_server(process, handle)
        log = log_path.read_text(encoding="utf-8", errors="replace")
        assert code == 0, f"server exited {code} after loading a package:\n{log[-3000:]}"
        assert "plugins: unloaded greeter" in log, log[-3000:]
        cache_entries = list(cache.iterdir())
        assert len(cache_entries) == 1, cache_entries
        assert (cache_entries[0] / ".plusmc-verified").is_file()
        print("PASS server --mods load and live /greet command over a real client")

        # A hash-named directory plus a marker is not proof that its extracted
        # files still match the verified archive. A later boot must restore a
        # modified runtime manifest before handing the package to the plugin host.
        private_data = cache_entries[0] / "data" / "runtime-state.bin"
        private_data.parent.mkdir(parents=True, exist_ok=True)
        private_data.write_bytes(b"retain-on-cache-refresh")
        cached_manifest = cache_entries[0] / "+mc-plugin.toml"
        cached_manifest.write_text(
            'name = "greeter"\nversion = "1.8.0"\napi = 1\nlibrary = "tampered"\n',
            encoding="utf-8",
        )
        repair_log = root / "cache-repair.log"
        process, handle = start_server(server_binary, mods_dir, cache, public, repair_log)
        try:
            wait_for_log(repair_log, "plugins: enabled greeter")
        except BaseException:
            handle.close()
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            raise
        code = stop_server(process, handle)
        assert code == 0, repair_log.read_text(encoding="utf-8", errors="replace")[-3000:]
        assert 'library = "server/' in cached_manifest.read_text(encoding="utf-8")
        assert private_data.read_bytes() == b"retain-on-cache-refresh", (
            "cache refresh discarded mutable plugin data")
        print("PASS modified extracted cache is repaired before plugin load")

        # G1's server half: a refused package is a package-level failure. The
        # same boot must still verify the good one, load its plugin and reach
        # the listener, with the refusal's reason in the log.
        mixed_dir = root / "mods-mixed"
        mixed_dir.mkdir()
        shutil.copyfile(packed, mixed_dir / packed.name)
        other_target = "linux-aarch64" if host != "linux-aarch64" else "windows-x86_64"
        refused_module_path = f"server/{other_target}/{Path(module_path).name}"
        refused_package = make_package(
            cli,
            root,
            manifest=manifest_for(other_target, refused_module_path, module_bytes),
            module_path=refused_module_path,
            module_bytes=module_bytes,
            private_key=private,
        )
        shutil.copyfile(refused_package, mixed_dir / "bad.pmcmod")
        mixed_log_path = root / "mixed.log"
        process, handle = start_server(server_binary, mixed_dir, cache, public, mixed_log_path)
        try:
            wait_for_log(mixed_log_path, "mods: 1 ready, 1 refused")
            wait_for_log(mixed_log_path, "no module for host")
            wait_for_log(mixed_log_path, "plugins: loaded greeter 1.8.0")
            wait_for_log(mixed_log_path, "listening on")
        except BaseException:
            handle.close()
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            raise
        code = stop_server(process, handle)
        mixed_log = mixed_log_path.read_text(encoding="utf-8", errors="replace")
        assert code == 0, f"a refused package stopped the server (rc {code}):\n{mixed_log[-3000:]}"
        assert "plugins: enabled greeter" in mixed_log, mixed_log[-3000:]
        print("PASS refused package does not stop the server")

        # Dependency resolution happens for the complete verified package set:
        # dependencies load first, malformed graph branches are refused, and
        # unrelated packages still start.
        suffix = greeter.suffix
        sibling_modules = {name: greeter.with_name(name + suffix)
                           for name in ("caretaker", "announcer")}
        for name, path in sibling_modules.items():
            if not path.is_file():
                raise AssertionError(f"dependency integration needs built {name} plugin: {path}")
        graph_dir = root / "mods-dependency-graph"
        graph_dir.mkdir()
        graph_packages = [
            make_runtime_package(
                cli, root, host, greeter, private, package_id="org.test.core",
                runtime_name="greeter", version="2.4.0",
            ),
            make_runtime_package(
                cli, root, host, sibling_modules["caretaker"], private,
                package_id="org.test.dependent", runtime_name="caretaker",
                depends=[{"id": "org.test.core", "range": ">=2 <3"}],
            ),
            make_runtime_package(
                cli, root, host, sibling_modules["announcer"], private,
                package_id="org.test.independent", runtime_name="announcer",
            ),
            make_runtime_package(
                cli, root, host, greeter, private, package_id="org.test.missing",
                runtime_name="missing", depends=[{"id": "org.test.absent", "range": ">=1"}],
            ),
            make_runtime_package(
                cli, root, host, greeter, private, package_id="org.test.blocked",
                runtime_name="greeter",
                depends=[{"id": "org.test.missing", "range": ">=1"}],
            ),
            make_runtime_package(
                cli, root, host, greeter, private, package_id="org.test.version",
                runtime_name="wrongversion",
                depends=[{"id": "org.test.core", "range": ">=3"}],
            ),
            make_runtime_package(
                cli, root, host, greeter, private, package_id="org.test.cyclea",
                runtime_name="cyclea",
                depends=[{"id": "org.test.cycleb", "range": ">=1"}],
            ),
            make_runtime_package(
                cli, root, host, greeter, private, package_id="org.test.cycleb",
                runtime_name="cycleb",
                depends=[{"id": "org.test.cyclea", "range": ">=1"}],
            ),
        ]
        for graph_package in graph_packages:
            shutil.copyfile(graph_package, graph_dir / graph_package.name)
        graph_log_path = root / "dependency-graph.log"
        process, handle = start_server(server_binary, graph_dir, cache, public, graph_log_path)
        try:
            wait_for_log(graph_log_path, "mods: 3 ready, 5 refused")
            wait_for_log(graph_log_path, "plugins: loaded greeter 2.4.0")
            wait_for_log(graph_log_path, "plugins: loaded caretaker 1.0.0")
            wait_for_log(graph_log_path, "plugins: loaded announcer 1.0.0")
        except BaseException:
            handle.close()
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            raise
        code = stop_server(process, handle)
        graph_log = graph_log_path.read_text(encoding="utf-8", errors="replace")
        assert code == 0, f"dependency graph stopped the server (rc {code}):\n{graph_log[-4000:]}"
        assert "missing dependency 'org.test.absent'" in graph_log, graph_log[-4000:]
        assert "dependency 'org.test.missing' was refused" in graph_log, graph_log[-4000:]
        assert "does not satisfy '>=3'" in graph_log, graph_log[-4000:]
        assert "dependency graph contains a cycle" in graph_log, graph_log[-4000:]
        loaded_order = [
            graph_log.index("plugins: loaded greeter 2.4.0"),
            graph_log.index("plugins: loaded caretaker 1.0.0"),
            graph_log.index("plugins: loaded announcer 1.0.0"),
        ]
        assert loaded_order == sorted(loaded_order), graph_log[-4000:]
        assert "plugins: enabled greeter" in graph_log
        assert "plugins: enabled caretaker" in graph_log
        assert "plugins: enabled announcer" in graph_log
        print("PASS dependency order, missing/version/cycle refusals and independent load")

        # A previously verified package can become impossible to refresh.
        # Preserve that install, block its dependent, and still start an
        # unrelated native package through the full server path.
        core_cache = cache / hashlib.sha256(graph_packages[0].read_bytes()).hexdigest()
        core_manifest = (core_cache / "+mc-plugin.toml").read_bytes()
        core_data = core_cache / "data"
        if core_data.is_dir():
            core_data.rename(root / "saved-core-data")
        core_data.write_bytes(b"unusable data directory sentinel")
        extract_failure_log = root / "extraction-failure.log"
        process, handle = start_server(
            server_binary, graph_dir, cache, public, extract_failure_log)
        try:
            wait_for_log(extract_failure_log, "mods: 1 ready, 7 refused")
            wait_for_log(extract_failure_log, "existing plugin data path is not a regular directory")
            wait_for_log(extract_failure_log, "dependency 'org.test.core' was not extracted")
            wait_for_log(extract_failure_log, "plugins: enabled announcer")
            wait_for_log(extract_failure_log, "listening on")
        except BaseException:
            handle.close()
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            raise
        code = stop_server(process, handle)
        failure_log = extract_failure_log.read_text(encoding="utf-8", errors="replace")
        assert code == 0, failure_log[-4000:]
        assert "plugins: enabled greeter" not in failure_log, failure_log[-4000:]
        assert "plugins: enabled caretaker" not in failure_log, failure_log[-4000:]
        assert (core_cache / "+mc-plugin.toml").read_bytes() == core_manifest
        assert core_data.read_bytes() == b"unusable data directory sentinel"
        assert not list(cache.glob(core_cache.name + ".extract-tmp-*"))
        print("PASS extraction failure retains prior install, blocks dependents and enables independent mod")

    print("mod-package: all checks passed")


if __name__ == "__main__":
    main()
