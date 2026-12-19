#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 1.2 policy/activation crash, cleanup and persistence-failure harness.

Simulates every policy write/rename/unlink stage, interrupted and repeated
recovery, first installation, update, rollback, corrupt/incomplete journals,
blocked filesystem paths and read-only profiles. Process-crash recovery is
tested directly; OS-crash/power-loss durability relies on the platform sync
primitives documented in docs/PHASE13.md and is not physically simulated.

Usage: launcher_durability_test.py <plusmc-mod> <greeter-module> <plusmc> \
       <plusmc-launch> <plusmc-client>
"""
from __future__ import annotations

import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from launcher_test import HOST, launch  # noqa: E402
from launcher_flows_test import active, free_port, profile_path  # noqa: E402
from launcher_security_test import (  # noqa: E402
    ServerRun,
    build_package,
    install,
    mods_dir,
    policy_doc,
    policy_floor,
    publish_template,
)
from mod_package_test import host_target, make_key  # noqa: E402


def recover(launcher: Path, port: int, cache: Path,
            key: Path | None = None) -> subprocess.CompletedProcess:
    # --rollback runs recover_policy_commit under the profile lock before
    # deciding whether any previous revision exists.
    extra = ["--rollback", "--json"]
    if key is not None:
        extra += ["--key", str(key)]
    return launch(launcher, port, cache, *extra)


def set_active(cache: Path, port: int, value: str | None) -> None:
    path = profile_path(cache, port) / "active"
    if value is None:
        if path.is_dir():
            shutil.rmtree(path)
        elif path.exists() or path.is_symlink():
            path.unlink()
    else:
        if path.is_dir():
            shutil.rmtree(path)
        path.write_text(value + "\n", encoding="utf-8")


def write_policy(cache: Path, port: int, document: dict) -> None:
    (profile_path(cache, port) / ".plusmc-policy.json").write_text(
        json.dumps(document), encoding="utf-8")


def journal_text(sha: str, had_previous: bool) -> str:
    return json.dumps({"schema": 1, "new_active": sha, "had_previous": had_previous}) + "\n"


def copy_cache(source: Path, target: Path) -> Path:
    if target.exists():
        shutil.rmtree(target)
    shutil.copytree(source, target)
    return target


def temp_debris(profile: Path) -> list[Path]:
    prefixes = (".plusmc-policy.json.tmp-", ".plusmc-activation.pending.tmp-",
                ".plusmc-policy.previous.tmp-", "active.tmp-")
    return [entry for entry in profile.iterdir()
            if any(entry.name.startswith(prefix) for prefix in prefixes)]


def main() -> int:
    if len(sys.argv) != 6:
        print("usage: launcher_durability_test.py <plusmc-mod> <greeter-module> "
              "<plusmc> <plusmc-launch> <plusmc-client>", file=sys.stderr)
        return 2
    cli, greeter, binary, launcher, client = (Path(arg).resolve() for arg in sys.argv[1:])
    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    http_servers = []
    with tempfile.TemporaryDirectory(prefix="plusmc-durability-") as temporary:
        root = Path(temporary)
        private, public = make_key(cli, root, "author")
        v1 = build_package(cli, root, host, greeter, public, private, "v1", "1.0.0")
        v2 = build_package(cli, root, host, greeter, public, private, "v2", "2.0.0")
        url = publish_template(root, "all", [v1, v2], http_servers)
        mods_v1 = mods_dir(root, "v1", [v1["package"]])
        mods_v2 = mods_dir(root, "v2", [v2["package"]])
        try:
            port = free_port()
            seed_cache = root / "seed-cache"
            with ServerRun(binary, root, "seed-v1", mods_v1, public, url, port):
                seeded = install(launcher, port, seed_cache, "--key", str(public), "--json")
                assert seeded.returncode == 0, (seeded.stdout, seeded.stderr)
                assert active(seed_cache, port) == v1["sha"]
            profile_seed = profile_path(seed_cache, port)
            old_policy = policy_doc(seed_cache, port)
            new_policy = json.loads(json.dumps(old_policy))
            assert len(new_policy["floors"]) == 1
            new_policy["floors"][0]["version"] = "2.0.0"
            new_policy["floors"][0]["sha256"] = v2["sha"]
            new_policy["floors"][0]["signer"] = v2["author"]

            with ServerRun(binary, root, "v2", mods_v2, public, url, port):
                # First installation and existing-profile update.
                first_cache = root / "first-install"
                first = install(launcher, port, first_cache, "--key", str(public), "--json")
                assert first.returncode == 0, (first.stdout, first.stderr)
                first_profile = profile_path(first_cache, port)
                assert active(first_cache, port) == v2["sha"]
                assert not (first_profile / ".plusmc-policy.previous").exists()
                assert not (first_profile / ".plusmc-activation.pending").exists()
                assert not temp_debris(first_profile)
                assert not (first_profile / f".inactive-{v2['sha']}").exists()
                print("  OK first installation publishes active/policy and cleans temporary state")

                update_cache = copy_cache(seed_cache, root / "update-cache")
                updated = install(launcher, port, update_cache, "--key", str(public), "--json")
                assert updated.returncode == 0, (updated.stdout, updated.stderr)
                update_profile = profile_path(update_cache, port)
                assert active(update_cache, port) == v2["sha"]
                assert policy_floor(update_cache, port, "com.example.modtest")["version"] == "2.0.0"
                assert not (update_profile / ".plusmc-policy.previous").exists()
                assert not (update_profile / ".plusmc-activation.pending").exists()
                assert not temp_debris(update_profile)
                assert not (update_profile / f".inactive-{v2['sha']}").exists()
                print("  OK existing-profile update keeps no journal, backup or temporary debris")

                # Real rollback changes active but never lowers the floor.
                rollback_cache = copy_cache(update_cache, root / "rollback-cache")
                rolled = launch(launcher, port, rollback_cache, "--rollback",
                                "--key", str(public), "--json")
                assert rolled.returncode == 0, (rolled.stdout, rolled.stderr)
                report = json.loads(rolled.stdout)
                assert report["to"] == v1["sha"]
                assert active(rollback_cache, port) == v1["sha"]
                assert policy_floor(rollback_cache, port, "com.example.modtest")["version"] == "2.0.0"
                again = recover(launcher, port, rollback_cache, public)
                assert again.returncode == 1
                assert active(rollback_cache, port) == v1["sha"]
                assert policy_floor(rollback_cache, port, "com.example.modtest")["version"] == "2.0.0"
                print("  OK rollback keeps the floor and repeated recovery is stable")

                # Every simulated crash stage of an existing-profile update.
                stage_backup = copy_cache(seed_cache, root / "stage-backup")
                p = profile_path(stage_backup, port)
                (p / ".plusmc-policy.previous").write_text(json.dumps(old_policy), encoding="utf-8")
                result = recover(launcher, port, stage_backup)
                assert result.returncode == 1  # no previous revision
                assert active(stage_backup, port) == v1["sha"]
                assert not (p / ".plusmc-policy.previous").exists()
                assert policy_floor(stage_backup, port, "com.example.modtest")["version"] == "1.0.0"
                print("  OK crash after backup write before journal is cleaned without lowering active")

                stage_journal = copy_cache(seed_cache, root / "stage-journal")
                p = profile_path(stage_journal, port)
                (p / ".plusmc-policy.previous").write_text(json.dumps(old_policy), encoding="utf-8")
                (p / ".plusmc-activation.pending").write_text(journal_text(v2["sha"], True), encoding="utf-8")
                result = recover(launcher, port, stage_journal)
                assert result.returncode == 1
                assert active(stage_journal, port) == v1["sha"]
                assert policy_floor(stage_journal, port, "com.example.modtest")["version"] == "1.0.0"
                assert not (p / ".plusmc-policy.previous").exists()
                assert not (p / ".plusmc-activation.pending").exists()
                print("  OK crash after journal write before policy write restores the old policy")

                stage_policy = copy_cache(seed_cache, root / "stage-policy")
                p = profile_path(stage_policy, port)
                (p / ".plusmc-policy.previous").write_text(json.dumps(old_policy), encoding="utf-8")
                write_policy(stage_policy, port, new_policy)
                (p / ".plusmc-activation.pending").write_text(journal_text(v2["sha"], True), encoding="utf-8")
                result = recover(launcher, port, stage_policy)
                assert result.returncode == 1
                assert active(stage_policy, port) == v1["sha"]
                assert policy_floor(stage_policy, port, "com.example.modtest")["version"] == "1.0.0"
                assert not (p / ".plusmc-policy.previous").exists()
                assert not (p / ".plusmc-activation.pending").exists()
                print("  OK crash after policy write before active write restores the old policy")

                stage_active = copy_cache(update_cache, root / "stage-active")
                p = profile_path(stage_active, port)
                (p / ".plusmc-policy.previous").write_text(json.dumps(old_policy), encoding="utf-8")
                (p / ".plusmc-activation.pending").write_text(journal_text(v2["sha"], True), encoding="utf-8")
                result = recover(launcher, port, stage_active, public)
                # Recovery finalized the new policy and cleaned up before the
                # explicit rollback switched active to v1.
                assert result.returncode == 0
                assert active(stage_active, port) == v1["sha"]
                assert policy_floor(stage_active, port, "com.example.modtest")["version"] == "2.0.0"
                assert not (p / ".plusmc-policy.previous").exists()
                assert not (p / ".plusmc-activation.pending").exists()
                print("  OK crash after active write before cleanup keeps the committed policy and removes debris")

                # First-installation crash: journal had_previous=false.
                first_crash = root / "first-crash"
                p = profile_path(first_crash, port)
                p.mkdir(parents=True)
                (p / ".plusmc-policy.json").write_text("{partial", encoding="utf-8")
                (p / ".plusmc-activation.pending").write_text(journal_text(v2["sha"], False), encoding="utf-8")
                removed = launch(launcher, port, first_crash, "--remove", "--json")
                assert removed.returncode == 0, (removed.stdout, removed.stderr)
                assert json.loads(removed.stdout)["removed"] is False
                assert not (p / ".plusmc-policy.json").exists()
                assert not (p / ".plusmc-activation.pending").exists()
                installed = install(launcher, port, first_crash, "--key", str(public), "--json")
                assert installed.returncode == 0, (installed.stdout, installed.stderr)
                assert active(first_crash, port) == v2["sha"]
                assert policy_floor(first_crash, port, "com.example.modtest")["version"] == "2.0.0"
                print("  OK first-install crash removes partial policy and recovers into a clean install")

                # Temporary debris and repeated cleanup, including non-regular
                # debris refusing to be unlinked silently.
                cleanup_cache = copy_cache(seed_cache, root / "cleanup-cache")
                p = profile_path(cleanup_cache, port)
                debris = []
                for prefix in (".plusmc-policy.json.tmp-", ".plusmc-activation.pending.tmp-",
                               ".plusmc-policy.previous.tmp-", "active.tmp-"):
                    path = p / f"{prefix}stale"
                    path.write_text("stale", encoding="utf-8")
                    debris.append(path)
                result = recover(launcher, port, cleanup_cache)
                assert result.returncode == 1
                assert all(not path.exists() for path in debris)
                assert not temp_debris(p)
                assert active(cleanup_cache, port) == v1["sha"]
                assert policy_floor(cleanup_cache, port, "com.example.modtest")["version"] == "1.0.0"
                result = recover(launcher, port, cleanup_cache)
                assert result.returncode == 1
                assert not temp_debris(p)
                blocker = p / ".plusmc-policy.json.tmp-blocker"
                blocker.mkdir()
                (blocker / "child").write_text("keep", encoding="utf-8")
                blocked = recover(launcher, port, cleanup_cache)
                assert blocked.returncode == 1
                assert "refusing non-regular temporary policy path" in \
                    (blocked.stdout + blocked.stderr)
                assert policy_floor(cleanup_cache, port, "com.example.modtest")["version"] == "1.0.0"
                assert active(cleanup_cache, port) == v1["sha"]
                shutil.rmtree(blocker)
                after_blocker = recover(launcher, port, cleanup_cache)
                assert after_blocker.returncode == 1
                assert not temp_debris(p)
                assert policy_floor(cleanup_cache, port, "com.example.modtest")["version"] == "1.0.0"
                print("  OK temporary debris cleanup is safe, idempotent and refuses non-regular paths")

                # A valid backup is never deleted while the live policy is
                # invalid, and recovery does not silently accept the corrupt copy.
                backup_cache = copy_cache(seed_cache, root / "backup-preserve")
                p = profile_path(backup_cache, port)
                backup = p / ".plusmc-policy.previous"
                backup.write_text(json.dumps(old_policy), encoding="utf-8")
                (p / ".plusmc-policy.json").write_text("{corrupt", encoding="utf-8")
                blocked_install = install(launcher, port, backup_cache, "--key", str(public), "--json")
                assert blocked_install.returncode == 1, (blocked_install.stdout, blocked_install.stderr)
                report = json.loads(blocked_install.stdout)
                assert report["error_code"] == "policy_invalid", report
                assert backup.exists(), "only valid policy copy must survive invalid live policy"
                assert json.loads(backup.read_text(encoding="utf-8")) == old_policy
                assert active(backup_cache, port) == v1["sha"]
                print("  OK recovery preserves the only valid backup when live policy is invalid")

                # Invalid, incomplete and non-regular journals fail closed.
                for label, journal in (
                    ("corrupt", "{broken"),
                    ("missing-field", json.dumps({"schema": 1, "new_active": v2["sha"]})),
                    ("wrong-schema", json.dumps({"schema": 2, "new_active": v2["sha"],
                                                  "had_previous": True})),
                ):
                    bad_cache = copy_cache(seed_cache, root / f"journal-{label}")
                    p = profile_path(bad_cache, port)
                    (p / ".plusmc-policy.previous").write_text(json.dumps(old_policy), encoding="utf-8")
                    (p / ".plusmc-activation.pending").write_text(journal, encoding="utf-8")
                    result = recover(launcher, port, bad_cache)
                    assert result.returncode == 1, (label, result.stdout, result.stderr)
                    assert active(bad_cache, port) == v1["sha"], label
                    assert policy_floor(bad_cache, port, "com.example.modtest")["version"] == "1.0.0", label
                    assert (p / ".plusmc-policy.previous").exists(), label
                    assert (p / ".plusmc-activation.pending").exists(), label
                dir_cache = copy_cache(seed_cache, root / "journal-dir")
                p = profile_path(dir_cache, port)
                (p / ".plusmc-activation.pending").mkdir()
                result = recover(launcher, port, dir_cache)
                assert result.returncode == 1
                assert "refusing non-regular activation journal" in \
                    (result.stdout + result.stderr)
                assert active(dir_cache, port) == v1["sha"]
                assert policy_floor(dir_cache, port, "com.example.modtest")["version"] == "1.0.0"
                print("  OK corrupt, incomplete and non-regular journals fail closed without mutation")

                # Incomplete recovery: active matches journal but policy is
                # missing; it fails closed and succeeds once policy is restored.
                incomplete_cache = copy_cache(update_cache, root / "incomplete-cache")
                p = profile_path(incomplete_cache, port)
                (p / ".plusmc-policy.json").unlink()
                (p / ".plusmc-activation.pending").write_text(journal_text(v2["sha"], True), encoding="utf-8")
                incomplete = recover(launcher, port, incomplete_cache)
                assert incomplete.returncode == 1
                assert active(incomplete_cache, port) == v2["sha"]
                assert (p / ".plusmc-activation.pending").exists()
                write_policy(incomplete_cache, port, new_policy)
                recovered = recover(launcher, port, incomplete_cache, public)
                assert recovered.returncode == 0
                assert not (p / ".plusmc-activation.pending").exists()
                assert active(incomplete_cache, port) == v1["sha"]
                assert policy_floor(incomplete_cache, port, "com.example.modtest")["version"] == "2.0.0"
                print("  OK incomplete recovery fails closed and completes idempotently after repair")

                # Non-regular backup path refuses cleanup and preserves policy.
                nonregular_backup = copy_cache(seed_cache, root / "nonregular-backup")
                p = profile_path(nonregular_backup, port)
                (p / ".plusmc-policy.previous").mkdir()
                (p / ".plusmc-policy.previous" / "child").write_text("x", encoding="utf-8")
                result = recover(launcher, port, nonregular_backup)
                assert result.returncode == 1
                assert "refusing non-regular previous policy backup" in \
                    (result.stdout + result.stderr)
                assert policy_floor(nonregular_backup, port, "com.example.modtest")["version"] == "1.0.0"
                shutil.rmtree(p / ".plusmc-policy.previous")
                result = recover(launcher, port, nonregular_backup)
                assert result.returncode == 1
                assert policy_floor(nonregular_backup, port, "com.example.modtest")["version"] == "1.0.0"
                print("  OK non-regular backup path refuses cleanup without touching live policy")

                # Simulated persistence failures: blocked journal, blocked
                # backup, blocked active replacement and a read-only profile.
                blocked_journal = copy_cache(seed_cache, root / "blocked-journal")
                p = profile_path(blocked_journal, port)
                journal_dir = p / ".plusmc-activation.pending"
                journal_dir.mkdir()
                (journal_dir / "child").write_text("keep", encoding="utf-8")
                failed = install(launcher, port, blocked_journal, "--key", str(public), "--json")
                assert failed.returncode == 1, (failed.stdout, failed.stderr)
                report = json.loads(failed.stdout)
                # Recovery rejects a non-regular journal before policy load.
                assert report["error_code"] == "policy_invalid", report
                assert active(blocked_journal, port) == v1["sha"]
                assert policy_floor(blocked_journal, port, "com.example.modtest")["version"] == "1.0.0"
                shutil.rmtree(journal_dir)
                retried = install(launcher, port, blocked_journal, "--key", str(public), "--json")
                assert retried.returncode == 0, (retried.stdout, retried.stderr)
                assert active(blocked_journal, port) == v2["sha"]
                assert policy_floor(blocked_journal, port, "com.example.modtest")["version"] == "2.0.0"
                assert not (p / ".plusmc-policy.previous").exists()
                print("  OK blocked/non-regular journal fails closed and retry succeeds after repair")

                blocked_backup = copy_cache(seed_cache, root / "blocked-backup")
                p = profile_path(blocked_backup, port)
                backup_dir = p / ".plusmc-policy.previous"
                backup_dir.mkdir()
                (backup_dir / "child").write_text("keep", encoding="utf-8")
                failed = install(launcher, port, blocked_backup, "--key", str(public), "--json")
                assert failed.returncode == 1, (failed.stdout, failed.stderr)
                report = json.loads(failed.stdout)
                # Recovery refuses the non-regular backup before policy load.
                assert report["error_code"] == "policy_invalid", report
                assert active(blocked_backup, port) == v1["sha"]
                assert policy_floor(blocked_backup, port, "com.example.modtest")["version"] == "1.0.0"
                assert not (p / ".plusmc-activation.pending").exists()
                shutil.rmtree(backup_dir)
                retried = install(launcher, port, blocked_backup, "--key", str(public), "--json")
                assert retried.returncode == 0, (retried.stdout, retried.stderr)
                assert active(blocked_backup, port) == v2["sha"]
                print("  OK blocked/non-regular backup fails closed without a journal or active change")

                blocked_active = copy_cache(seed_cache, root / "blocked-active")
                p = profile_path(blocked_active, port)
                active_path = p / "active"
                active_path.unlink()
                active_path.mkdir()
                (active_path / "child").write_text("keep", encoding="utf-8")
                failed = install(launcher, port, blocked_active, "--key", str(public), "--json")
                assert failed.returncode == 1, (failed.stdout, failed.stderr)
                report = json.loads(failed.stdout)
                assert report["error_code"] == "activation_failed", report
                # The journaled policy write is rolled back to the old policy.
                assert policy_floor(blocked_active, port, "com.example.modtest")["version"] == "1.0.0"
                assert not (p / ".plusmc-activation.pending").exists()
                assert not (p / ".plusmc-policy.previous").exists()
                shutil.rmtree(active_path)
                active_path.write_text(v1["sha"] + "\n", encoding="utf-8")
                retried = install(launcher, port, blocked_active, "--key", str(public), "--json")
                assert retried.returncode == 0, (retried.stdout, retried.stderr)
                assert active(blocked_active, port) == v2["sha"]
                assert policy_floor(blocked_active, port, "com.example.modtest")["version"] == "2.0.0"
                print("  OK blocked active write rolls the journaled policy back and retry succeeds")

                if os.name != "nt":
                    readonly_cache = copy_cache(seed_cache, root / "readonly-cache")
                    p = profile_path(readonly_cache, port)
                    original_mode = stat.S_IMODE(p.stat().st_mode)
                    try:
                        p.chmod(original_mode & ~0o222)
                        failed = install(launcher, port, readonly_cache, "--key", str(public), "--json")
                        assert failed.returncode == 1, (failed.stdout, failed.stderr)
                        assert active(readonly_cache, port) == v1["sha"]
                        assert policy_floor(readonly_cache, port, "com.example.modtest")["version"] == "1.0.0"
                    finally:
                        p.chmod(original_mode)
                    retried = install(launcher, port, readonly_cache, "--key", str(public), "--json")
                    assert retried.returncode == 0, (retried.stdout, retried.stderr)
                    assert active(readonly_cache, port) == v2["sha"]
                    print("  OK read-only profile write failure leaves active/policy intact and retry succeeds")
                else:
                    print("  SKIP read-only profile failure simulation on Windows")
        finally:
            for server in http_servers:
                server.shutdown()
                server.server_close()

    print("launcher durability: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
