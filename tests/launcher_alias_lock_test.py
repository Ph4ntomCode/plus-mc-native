#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 1.2 profile-lock alias regression harness.

Reproduces the audit's real-path/symlink profile lock bypass and checks that
every alias spelling converges on one physical lock before policy or active
state is read or changed. Also covers concurrent first-time cache/profile
creation, independent profiles, SIGKILL release, and every launcher entry
point that can interact with profile state.

Usage: launcher_alias_lock_test.py <plusmc-mod> <greeter-module> <plusmc> \
       <plusmc-launch> <plusmc-client>
"""
from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from launcher_test import HOST, launch  # noqa: E402
from launcher_flows_test import active, fake_args, fake_env, free_port, profile_path  # noqa: E402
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


SLEEPER = (
    "import os, time\n"
    "with open(os.environ['FAKE_RECORD'], 'w', encoding='utf-8') as h:\n"
    "    h.write('launching')\n"
    "deadline = time.time() + 30\n"
    "while time.time() < deadline and not os.path.exists(os.environ['FAKE_RELEASE']):\n"
    "    time.sleep(0.02)\n"
)


def wait_for(path: Path, process: subprocess.Popen, timeout: float = 30) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if path.exists():
            return
        if process.poll() is not None:
            out, err = process.communicate(timeout=5)
            raise AssertionError(f"process exited before marker: {out!r} {err!r}")
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {path}")


def raw_launcher(launcher: Path, port: int, cache: str, *args: str,
                 cwd: Path | None = None, env: dict[str, str] | None = None,
                 input_text: str | None = None) -> subprocess.CompletedProcess:
    command = [str(launcher), "--host", HOST, "--port", str(port), "--cache", cache, *args]
    return subprocess.run(command, cwd=cwd, text=True, input=input_text,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          env=env, timeout=60)


def start_sleeper(launcher: Path, port: int, cache: str, key: Path, sleeper: Path,
                  record: Path, release: Path, cwd: Path | None = None) -> subprocess.Popen:
    env = fake_env(record)
    env["FAKE_RELEASE"] = str(release)
    command = [str(launcher), "--host", HOST, "--port", str(port), "--cache", cache,
               "--accept", "--key", str(key), "--launch", sys.executable,
               "--launch-arg", str(sleeper), "--json"]
    return subprocess.Popen(command, cwd=cwd, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, env=env)


def stop_sleeper(process: subprocess.Popen, release: Path) -> tuple[str, str]:
    try:
        release.write_text("go", encoding="utf-8")
    except OSError:
        pass
    try:
        return process.communicate(timeout=30)
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate(timeout=10)


def expect_busy(launcher: Path, port: int, cache: str, key: Path, *args: str,
                cwd: Path | None = None, env: dict[str, str] | None = None,
                input_text: str | None = None, command_cache: str | None = None) -> None:
    result = raw_launcher(launcher, port, command_cache if command_cache is not None else cache,
                          *args, cwd=cwd, env=env, input_text=input_text)
    assert result.returncode == 1, (args, result.returncode, result.stdout, result.stderr)
    text = result.stdout + result.stderr
    if "--json" in args:
        report = json.loads(result.stdout)
        assert report.get("error_code") == "profile_busy", (args, result.stdout, result.stderr)
    else:
        assert "another launcher operation is using this profile" in text, (
            args, result.stdout, result.stderr)


def main() -> int:
    if len(sys.argv) != 6:
        print("usage: launcher_alias_lock_test.py <plusmc-mod> <greeter-module> "
              "<plusmc> <plusmc-launch> <plusmc-client>", file=sys.stderr)
        return 2
    cli, greeter, binary, launcher, client = (Path(arg).resolve() for arg in sys.argv[1:])
    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    http_servers = []
    with tempfile.TemporaryDirectory(prefix="plusmc-alias-lock-") as temporary:
        root = Path(temporary)
        private, public = make_key(cli, root, "author")
        v1 = build_package(cli, root, host, greeter, public, private, "v1", "1.0.0")
        v2 = build_package(cli, root, host, greeter, public, private, "v2", "2.0.0")
        url = publish_template(root, "all", [v1, v2], http_servers)
        mods_v1 = mods_dir(root, "v1", [v1["package"]])
        mods_v2 = mods_dir(root, "v2", [v2["package"]])
        fake = root / "fake_client.py"
        fake.write_text(
            "import os, sys\n"
            "with open(os.environ['FAKE_RECORD'], 'w', encoding='utf-8') as h:\n"
            "    h.write(repr(sys.argv))\n",
            encoding="utf-8")
        sleeper = root / "sleeper_client.py"
        sleeper.write_text(SLEEPER, encoding="utf-8")

        real_parent = root / "real"
        real_parent.mkdir()
        cache = real_parent / "cache"
        cache.mkdir()
        (real_parent / "sub").mkdir()

        # Aliases: final directory symlink, parent symlink, two nested
        # symlinks, trailing slash/dot spelling, and a '..' spelling.
        alias_cache = root / "alias-cache"
        alias_parent = root / "alias-parent"
        nested_one = root / "nested-one"
        nested_two = root / "nested-two"
        alias_cache.symlink_to(cache, target_is_directory=True)
        alias_parent.symlink_to(real_parent, target_is_directory=True)
        nested_one.symlink_to(alias_parent, target_is_directory=True)
        nested_two.symlink_to(nested_one, target_is_directory=True)
        through_parent = str(alias_parent / "cache")
        through_nested = str(nested_two / "cache")
        through_dots = str(real_parent / "sub" / ".." / "cache")
        through_dot = str(cache) + "/./"
        relative_cache = "real/cache/./"
        relative_dots = "real/sub/../cache"

        try:
            # Original attack shape: one process holds the profile lock through
            # its client session via the real path; a second process must not
            # enter through any alias or entry point.
            port = free_port()
            with ServerRun(binary, root, "v2", mods_v2, public, url, port):
                initial = install(launcher, port, cache, "--key", str(public), "--json")
                assert initial.returncode == 0, (initial.stdout, initial.stderr)
                assert active(cache, port) == v2["sha"]
                floor_v2 = policy_floor(cache, port, "com.example.modtest")
                assert floor_v2["version"] == "2.0.0"

                # Contention through every alias family, repeated rounds.
                variants = [
                    ("real-vs-final-symlink", str(cache), str(alias_cache), None, None),
                    ("final-symlink-vs-nested", str(alias_cache), through_nested, None, None),
                    ("relative-vs-dots", relative_cache, relative_dots, root, root),
                    ("parent-symlink-vs-trailing", through_parent, through_dot, None, None),
                ]
                for round_index, (label, holder, attacker, holder_cwd, attacker_cwd) in \
                        enumerate(variants + variants[:1]):
                    record = root / f"record-{round_index}.txt"
                    release = root / f"release-{round_index}.txt"
                    for stale in (record, release):
                        if stale.exists():
                            stale.unlink()
                    process = start_sleeper(launcher, port, holder, public, sleeper,
                                            record, release, cwd=holder_cwd)
                    try:
                        wait_for(record, process)
                        busy_args = ["--accept", "--key", str(public), "--json"]
                        if attacker_cwd is None:
                            expect_busy(launcher, port, attacker, public, *busy_args)
                        else:
                            expect_busy(launcher, port, attacker, public, *busy_args,
                                        cwd=attacker_cwd)
                        # Every launcher entry point that touches profile state
                        # observes the same lock through the alias.
                        if round_index == 0:
                            prompt = raw_launcher(
                                launcher, port, attacker, "--prompt", "--key", str(public),
                                input_text="i\n", cwd=attacker_cwd)
                            assert prompt.returncode == 1, (prompt.stdout, prompt.stderr)
                            assert "another launcher operation is using this profile" in \
                                (prompt.stdout + prompt.stderr), (prompt.stdout, prompt.stderr)

                            rollback = raw_launcher(launcher, port, attacker, "--rollback",
                                                    "--json", cwd=attacker_cwd)
                            assert rollback.returncode == 1, (rollback.stdout, rollback.stderr)
                            assert json.loads(rollback.stdout)["error_code"] == "profile_busy"
                            remove = raw_launcher(launcher, port, attacker, "--remove",
                                                  "--json", cwd=attacker_cwd)
                            assert remove.returncode == 1, (remove.stdout, remove.stderr)
                            assert json.loads(remove.stdout)["error_code"] == "profile_busy"

                            vanilla_record = root / "vanilla-blocked.txt"
                            vanilla = raw_launcher(
                                launcher, port, attacker, "--vanilla", "--key", str(public),
                                *fake_args(fake), "--json", cwd=attacker_cwd,
                                env=fake_env(vanilla_record))
                            assert vanilla.returncode == 1, (vanilla.stdout, vanilla.stderr)
                            assert json.loads(vanilla.stdout)["error_code"] == "profile_busy"
                            assert not vanilla_record.exists()

                            clear = subprocess.run(
                                [str(launcher), "--clear-cache", "--cache", through_parent],
                                text=True, capture_output=True, timeout=30)
                            assert clear.returncode != 0, (clear.stdout, clear.stderr)
                            assert "another launcher operation is using this cache" in \
                                clear.stderr, (clear.stdout, clear.stderr)
                            assert cache.exists() and active(cache, port) == v2["sha"]

                            offer = launch(launcher, port, cache, "--inspect", "--json")
                            assert offer.returncode == 0, (offer.stdout, offer.stderr)
                            revision = json.loads(offer.stdout)["revision"]
                            expected = raw_launcher(
                                launcher, port, attacker, "--accept", "--key", str(public),
                                "--expect-revision", revision, "--json", cwd=attacker_cwd)
                            assert expected.returncode == 1, (expected.stdout, expected.stderr)
                            assert json.loads(expected.stdout)["error_code"] == "profile_busy"
                        assert active(cache, port) == v2["sha"]
                        assert policy_floor(cache, port, "com.example.modtest") == floor_v2
                        out, err = stop_sleeper(process, release)
                        assert process.returncode == 0, (out, err)
                        assert json.loads(out)["launched"] is True
                    finally:
                        if process.poll() is None:
                            process.kill()
                            process.communicate(timeout=10)
                print("  OK real, symlink, nested, relative, dot and '..' aliases share one lock across all entry points")

                # Separate genuinely different profiles stay concurrently usable
                # under the shared cache lock.
                port_two = free_port()
                with ServerRun(binary, root, "v2-second", mods_v2, public, url, port_two):
                    record = root / "record-separate.txt"
                    release = root / "release-separate.txt"
                    for stale in (record, release):
                        if stale.exists():
                            stale.unlink()
                    process = start_sleeper(launcher, port, through_nested, public, sleeper,
                                            record, release)
                    try:
                        wait_for(record, process)
                        other = install(launcher, port_two, through_parent,
                                        "--key", str(public), "--json")
                        assert other.returncode == 0, (other.stdout, other.stderr)
                        assert active(cache, port_two) == v2["sha"]
                        out, err = stop_sleeper(process, release)
                        assert process.returncode == 0, (out, err)
                    finally:
                        if process.poll() is None:
                            process.kill()
                            process.communicate(timeout=10)
                print("  OK separate profiles operate concurrently under one cache")

                # Concurrent first-time creation through two aliases: exactly
                # one process acquires the profile lock, the other fails closed.
                fresh_real = root / "fresh-real"
                fresh_real.mkdir()
                fresh_alias = root / "fresh-alias"
                fresh_alias.symlink_to(fresh_real, target_is_directory=True)
                fresh_cache_real = fresh_real / "fresh-cache"
                fresh_cache_alias = fresh_alias / "fresh-cache"
                record = root / "fresh-record.txt"
                release = root / "fresh-release.txt"
                for stale in (record, release):
                    if stale.exists():
                        stale.unlink()
                first = start_sleeper(launcher, port, str(fresh_cache_real), public, sleeper,
                                      record, release)
                second = start_sleeper(launcher, port, str(fresh_cache_alias), public, sleeper,
                                       record, release)
                try:
                    deadline = time.time() + 30
                    while time.time() < deadline and not record.exists() and \
                            (first.poll() is None or second.poll() is None):
                        time.sleep(0.02)
                    assert record.exists(), (first.poll(), second.poll())
                    deadline = time.time() + 15
                    while time.time() < deadline and first.poll() is None and second.poll() is None:
                        time.sleep(0.02)
                    assert (first.poll() is None) != (second.poll() is None), (
                        first.poll(), second.poll(), record.exists())
                    loser = second if first.poll() is None else first
                    loser_out, loser_err = loser.communicate(timeout=10)
                    assert loser.returncode == 1, (loser_out, loser_err)
                    assert json.loads(loser_out)["error_code"] == "profile_busy", loser_out
                    winner = first if first.poll() is None else second
                    out, err = stop_sleeper(winner, release)
                    assert winner.returncode == 0, (out, err)
                    assert active(fresh_cache_real, port) == v2["sha"]
                finally:
                    for process in (first, second):
                        if process.poll() is None:
                            process.kill()
                            process.communicate(timeout=10)
                print("  OK concurrent first-time profile creation selects one lock owner")

                # SIGKILL releases the lock and recovery leaves a usable profile.
                kill_cache = root / "kill-cache"
                record = root / "kill-record.txt"
                release = root / "kill-release.txt"
                for stale in (record, release):
                    if stale.exists():
                        stale.unlink()
                victim = start_sleeper(launcher, port, str(kill_cache), public, sleeper,
                                       record, release)
                wait_for(record, victim)
                os.kill(victim.pid, signal.SIGKILL)
                victim.wait(timeout=10)
                # The launched client inherits the pipe handles; release it
                # separately so cleanup does not wait on its sleep loop.
                release.write_text("go", encoding="utf-8")
                assert victim.returncode != 0
                after = install(launcher, port, kill_cache, "--key", str(public), "--json")
                assert after.returncode == 0, (after.stdout, after.stderr)
                assert active(kill_cache, port) == v2["sha"]
                assert not (profile_path(kill_cache, port) /
                            ".plusmc-activation.pending").exists()
                print("  OK SIGKILL releases the lock and the next launcher recovers cleanly")

                # A symlinked profile directory is rejected rather than
                # followed into another profile's lock/policy identity.
                redirect_cache = root / "redirect-cache"
                redirect_cache.mkdir()
                outside = root / "outside-profile"
                outside.mkdir()
                (redirect_cache / f"{HOST}_{port}").symlink_to(outside, target_is_directory=True)
                redirected = raw_launcher(launcher, port, str(redirect_cache), "--accept",
                                          "--key", str(public), "--json")
                assert redirected.returncode == 1, (redirected.stdout, redirected.stderr)
                assert "redirected" in (redirected.stdout + redirected.stderr)
                assert not any(outside.iterdir())
                print("  OK symlinked profile directories fail closed")

            # Downgrade attempts through every launcher entry point and alias
            # spelling keep the v2.0.0 floor and active revision.
            with ServerRun(binary, root, "v1", mods_v1, public, url, port):
                for cache_spelling in (str(alias_cache), through_parent,
                                       through_nested, through_dots):
                    refused = install(launcher, port, cache_spelling, "--key", str(public),
                                      "--json")
                    assert refused.returncode == 1, (cache_spelling, refused.stdout, refused.stderr)
                    assert json.loads(refused.stdout)["error_code"] == "downgrade_blocked", \
                        (cache_spelling, refused.stdout)
                refused_prompt = raw_launcher(
                    launcher, port, through_nested, "--prompt", "--key", str(public),
                    input_text="i\n")
                assert refused_prompt.returncode == 1, (refused_prompt.stdout, refused_prompt.stderr)
                assert "lower than the accepted version" in \
                    (refused_prompt.stdout + refused_prompt.stderr)
                fake_record = root / "downgrade-launch.txt"
                if fake_record.exists():
                    fake_record.unlink()
                refused_launch = raw_launcher(
                    launcher, port, through_parent, "--accept", "--key", str(public),
                    *fake_args(fake), "--json", env=fake_env(fake_record))
                assert refused_launch.returncode == 1, (refused_launch.stdout, refused_launch.stderr)
                assert json.loads(refused_launch.stdout)["error_code"] == "downgrade_blocked"
                assert not fake_record.exists()
                offer = launch(launcher, port, cache, "--inspect", "--json")
                assert offer.returncode == 0, (offer.stdout, offer.stderr)
                v1_revision = json.loads(offer.stdout)["revision"]
                refused_expected = raw_launcher(
                    launcher, port, through_dots, "--accept", "--key", str(public),
                    "--expect-revision", v1_revision, "--json")
                assert refused_expected.returncode == 1, (refused_expected.stdout, refused_expected.stderr)
                assert json.loads(refused_expected.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) == v2["sha"]
                assert policy_floor(cache, port, "com.example.modtest") == floor_v2
                assert policy_doc(cache, port)["floors"][0]["version"] == "2.0.0"
                print("  OK v1 downgrade through alias is refused on install, prompt, launch and expect-revision")

                # Vanilla launch is locked, leaves the policy/active state
                # untouched, and runs only its separate vanilla profile.
                vanilla_record = root / "vanilla-ok.txt"
                vanilla = raw_launcher(
                    launcher, port, through_nested, "--vanilla", "--key", str(public),
                    *fake_args(fake), "--json", env=fake_env(vanilla_record))
                assert vanilla.returncode == 0, (vanilla.stdout, vanilla.stderr)
                assert json.loads(vanilla.stdout)["launched"] is True
                assert vanilla_record.exists()
                assert "vanilla" in vanilla_record.read_text(encoding="utf-8")
                assert active(cache, port) == v2["sha"]
                assert policy_floor(cache, port, "com.example.modtest") == floor_v2

                # Prompt play-without-mods (no launch client) cannot alter
                # policy/active and returns without installing.
                prompt_vanilla = raw_launcher(
                    launcher, port, through_dots, "--prompt", "--key", str(public),
                    input_text="p\n")
                assert prompt_vanilla.returncode == 0, (prompt_vanilla.stdout, prompt_vanilla.stderr)
                assert "Playing without mods" in prompt_vanilla.stdout
                assert active(cache, port) == v2["sha"]
                assert policy_floor(cache, port, "com.example.modtest") == floor_v2
                print("  OK vanilla launch and prompt play-without-mods do not alter policy or active")

            # clear-cache through an alias uses the exclusive cache lock and
            # removes only the selected cache after holders release it.
            disposable_real = root / "disposable-real"
            disposable_real.mkdir()
            disposable_cache = disposable_real / "cache"
            disposable_cache.mkdir()
            (disposable_cache / "entry.txt").write_text("data", encoding="utf-8")
            disposable_alias = root / "disposable-alias"
            disposable_alias.symlink_to(disposable_real, target_is_directory=True)
            cleared = subprocess.run(
                [str(launcher), "--clear-cache", "--cache", str(disposable_alias / "cache")],
                text=True, capture_output=True, timeout=30)
            assert cleared.returncode == 0, (cleared.stdout, cleared.stderr)
            assert not disposable_cache.exists()
            assert disposable_real.exists()
            print("  OK clear-cache locks and removes only the selected cache through an alias")
        finally:
            for server in http_servers:
                server.shutdown()
                server.server_close()

    print("launcher alias lock: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
