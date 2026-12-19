#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 1.2 multi-key trust and complete signer visibility tests.

Exercises the real plusmc-launch engine with single- and multi-signer package
sets, explicit approval for new signers, malformed/duplicate/aliased trusted
keys, signer replacement, and distinct verified-signer output.

Usage: launcher_multikey_test.py <plusmc-mod> <greeter-module> <plusmc> \
       <plusmc-launch> <plusmc-client>
"""
from __future__ import annotations

import json
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from launcher_test import launch  # noqa: E402
from launcher_flows_test import active, free_port, profile_path  # noqa: E402
from launcher_security_test import (  # noqa: E402
    ServerRun,
    build_package,
    mods_dir,
    policy_doc,
    policy_floor,
    publish_template,
)
from mod_package_test import host_target, make_key  # noqa: E402


def install(launcher: Path, port: int, cache: Path, *extra: str, **kwargs):
    return launch(launcher, port, cache, "--accept", *extra, **kwargs)


def floor_versions_and_signers(cache: Path, port: int) -> dict[str, tuple[str, str]]:
    document = policy_doc(cache, port)
    return {entry["id"]: (entry["version"], entry["signer"]) for entry in document["floors"]}


def main() -> int:
    if len(sys.argv) != 6:
        print("usage: launcher_multikey_test.py <plusmc-mod> <greeter-module> "
              "<plusmc> <plusmc-launch> <plusmc-client>", file=sys.stderr)
        return 2
    cli, greeter, binary, launcher, client = (Path(arg).resolve() for arg in sys.argv[1:])
    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    http_servers = []
    with tempfile.TemporaryDirectory(prefix="plusmc-multikey-") as temporary:
        root = Path(temporary)
        private1, public1 = make_key(cli, root, "author1")
        private2, public2 = make_key(cli, root, "author2")
        private3, public3 = make_key(cli, root, "author3")

        multi_a = build_package(cli, root, host, greeter, public1, private1,
                                "multi-a", "1.0.0", mod_id="com.example.multi.a")
        multi_c = build_package(cli, root, host, greeter, public2, private2,
                                "multi-c", "1.0.0", mod_id="com.example.multi.c")
        multi_d = build_package(cli, root, host, greeter, public3, private3,
                                "multi-d", "1.0.0", mod_id="com.example.multi.d")
        replace_a = build_package(cli, root, host, greeter, public1, private1,
                                  "replace-a", "1.0.0", mod_id="com.example.replace")
        replace_b = build_package(cli, root, host, greeter, public2, private2,
                                  "replace-b", "2.0.0", mod_id="com.example.replace")
        assert len({multi_a["author"], multi_c["author"], multi_d["author"]}) == 3
        assert replace_a["author"] != replace_b["author"]

        template_all = publish_template(
            root, "all",
            [multi_a, multi_c, multi_d, replace_a, replace_b], http_servers)
        mods = {
            "mixed": mods_dir(root, "mixed", [multi_a["package"], multi_c["package"]]),
            "multi-a": mods_dir(root, "multi-a", [multi_a["package"]]),
            "new-two": mods_dir(root, "new-two", [multi_c["package"], multi_d["package"]]),
            "replace-a": mods_dir(root, "replace-a", [replace_a["package"]]),
            "replace-b": mods_dir(root, "replace-b", [replace_b["package"]]),
        }
        try:
            # Different-signer multi-pack: every package must match its own
            # trusted key; one trusted key must not cover another signer.
            port = free_port()
            cache = root / "cache-different"
            with ServerRun(binary, root, "different", mods["mixed"], public1,
                           template_all, port, extra_keys=[public2]):
                untrusted = install(launcher, port, cache, "--key", str(public1), "--json")
                assert untrusted.returncode == 1, (untrusted.stdout, untrusted.stderr)
                report = json.loads(untrusted.stdout)
                assert "Ed25519 signature does not match" in report["error"], report
                assert active(cache, port) is None
                assert not (profile_path(cache, port) / ".plusmc-policy.json").exists()

                result = install(launcher, port, cache, "--key", str(public1),
                                 "--key", str(public2), "--json")
                assert result.returncode == 0, (result.stdout, result.stderr)
                report = json.loads(result.stdout)
                assert report["packs"] == 2 and report["installed"] is True, report
                reported = {entry["signer"] for entry in report["signers"]}
                assert reported == {multi_a["author"], multi_c["author"]}, report
                active_hash = active(cache, port)
                assert active_hash == report["active"]
                floors = floor_versions_and_signers(cache, port)
                assert floors == {
                    "com.example.multi.a": ("1.0.0", multi_a["author"]),
                    "com.example.multi.c": ("1.0.0", multi_c["author"]),
                }, floors
                members = sorted(policy_doc(cache, port)["members"])
                assert members == ["com.example.multi.a", "com.example.multi.c"], members

                # Duplicate and aliased key paths are deduplicated
                # deterministically and still verify both actual signers.
                alias = root / "author1-alias.pem"
                alias.symlink_to(public1)
                duplicate = install(
                    launcher, port, cache, "--key", str(public1), "--key", str(public1),
                    "--key", str(alias), "--key", str(public2), "--json")
                assert duplicate.returncode == 0, (duplicate.stdout, duplicate.stderr)
                duplicate_report = json.loads(duplicate.stdout)
                assert duplicate_report["already"] is True
                assert {entry["signer"] for entry in duplicate_report["signers"]} == reported
                assert active(cache, port) == active_hash
                assert floor_versions_and_signers(cache, port) == floors

                # A malformed key is never silently ignored, even when the
                # valid keys would verify the package set.
                bad_key = root / "malformed.pem"
                bad_key.write_text("this is not a public key\n", encoding="utf-8")
                malformed = install(
                    launcher, port, cache, "--key", str(public1), "--key", str(public2),
                    "--key", str(bad_key), "--json")
                assert malformed.returncode == 1, (malformed.stdout, malformed.stderr)
                malformed_report = json.loads(malformed.stdout)
                assert "invalid trusted public key" in malformed_report["error"], malformed_report
                assert active(cache, port) == active_hash
                assert floor_versions_and_signers(cache, port) == floors

                # Text output lists each distinct verified signer once and
                # never collapses the rest into a "+N more" count.
                display_cache = root / "cache-display"
                shown = install(launcher, port, display_cache, "--key", str(public1),
                                "--key", str(public2))
                assert shown.returncode == 0, (shown.stdout, shown.stderr)
                assert shown.stdout.count(multi_a["author"]) == 1, shown.stdout
                assert shown.stdout.count(multi_c["author"]) == 1, shown.stdout
                assert "more)" not in shown.stdout and "+1 more" not in shown.stdout
            print("  OK different-signer multi-pack requires both keys, rejects malformed keys and displays every signer")

            # Signer replacement on one package id requires explicit approval
            # and records the new signer floor after approval.
            port = free_port()
            cache = root / "cache-replace"
            with ServerRun(binary, root, "replace-a", mods["replace-a"], public1,
                           template_all, port):
                installed = install(launcher, port, cache, "--key", str(public1), "--json")
                assert installed.returncode == 0, (installed.stdout, installed.stderr)
                old_active = active(cache, port)
            with ServerRun(binary, root, "replace-b", mods["replace-b"], public2,
                           template_all, port):
                refused = install(launcher, port, cache, "--key", str(public1),
                                  "--key", str(public2), "--json")
                assert refused.returncode == 1, (refused.stdout, refused.stderr)
                report = json.loads(refused.stdout)
                assert report["error_code"] == "identity_change_required", report
                assert {entry["signer"] for entry in report["signers"]} == {
                    replace_b["author"]}, report
                assert active(cache, port) == old_active
                assert policy_floor(cache, port, "com.example.replace")["version"] == "1.0.0"
                assert policy_floor(cache, port, "com.example.replace")["signer"] == replace_a["author"]
                approved = install(launcher, port, cache, "--key", str(public1),
                                   "--key", str(public2), "--approve-trust-change", "--json")
                assert approved.returncode == 0, (approved.stdout, approved.stderr)
                report = json.loads(approved.stdout)
                assert report["signer"] == replace_b["author"], report
                assert active(cache, port) == replace_b["sha"]
                floor = policy_floor(cache, port, "com.example.replace")
                assert floor["version"] == "2.0.0" and floor["signer"] == replace_b["author"]
            print("  OK signer replacement requires explicit approval and persists the new signer floor")

            # Multiple newly introduced signers are all listed in the
            # approval failure report before the user approves.
            port = free_port()
            cache = root / "cache-new-signers"
            with ServerRun(binary, root, "single-a", mods["multi-a"], public1,
                           template_all, port):
                installed = install(launcher, port, cache, "--key", str(public1), "--json")
                assert installed.returncode == 0, (installed.stdout, installed.stderr)
                old_active = active(cache, port)
            with ServerRun(binary, root, "two-new", mods["new-two"], public2,
                           template_all, port, extra_keys=[public3]):
                refused = install(launcher, port, cache, "--key", str(public2),
                                  "--key", str(public3), "--json")
                assert refused.returncode == 1, (refused.stdout, refused.stderr)
                report = json.loads(refused.stdout)
                assert report["error_code"] == "identity_change_required", report
                assert report["identity_change_required"] is True, report
                candidates = {entry["signer"] for entry in report["signers"]}
                assert candidates == {multi_c["author"], multi_d["author"]}, report
                assert active(cache, port) == old_active
                before = floor_versions_and_signers(cache, port)
                assert "com.example.multi.c" not in before and "com.example.multi.d" not in before
                approved = install(
                    launcher, port, cache, "--key", str(public2), "--key", str(public3),
                    "--key", str(public1), "--approve-trust-change", "--json")
                assert approved.returncode == 0, (approved.stdout, approved.stderr)
                report = json.loads(approved.stdout)
                assert {entry["signer"] for entry in report["signers"]} == candidates
                assert report["packs"] == 2
                floors = floor_versions_and_signers(cache, port)
                assert floors["com.example.multi.a"] == ("1.0.0", multi_a["author"])
                assert floors["com.example.multi.c"] == ("1.0.0", multi_c["author"])
                assert floors["com.example.multi.d"] == ("1.0.0", multi_d["author"])
                assert sorted(policy_doc(cache, port)["members"]) == [
                    "com.example.multi.c", "com.example.multi.d"]
                assert active(cache, port) == report["active"]
            print("  OK approval reports every newly introduced signer before activation")

            # Backward-compatible single-key profile remains valid.
            port = free_port()
            cache = root / "cache-single"
            with ServerRun(binary, root, "same-single", mods["multi-a"], public1,
                           template_all, port):
                shown = install(launcher, port, cache, "--key", str(public1))
                assert shown.returncode == 0, (shown.stdout, shown.stderr)
                assert shown.stdout.count(multi_a["author"]) == 1, shown.stdout
        finally:
            for server in http_servers:
                server.shutdown()
                server.server_close()

    print("launcher multi-key: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
