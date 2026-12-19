#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 13B: the launcher's prompt, launch, rollback and removal flows.

The launcher is exercised against a real server and two signed revisions of the
same package, with a fixed host:port so both revisions share one profile:

  * `--prompt` installs and launches, or launches a vanilla profile without
    downloading when the player chooses "play without mods";
  * a new revision is activated only after the launched client exits 0; a
    failed launch leaves the previous revision active;
  * `--rollback` returns to the previous verified revision;
  * `--remove` removes the active revision and falls back to the one before it;
  * `--clear-cache` removes the whole store.

The client is a small script for the choice/rollback arms, and the real
`plusmc-client` for one successful launch. The script records the exact argv and
PLUSMC_* environment the launcher handed it, so the test can assert the profile
boundary rather than only the launcher's own log line.

Usage: launcher_flows_test.py <plusmc-mod> <greeter-module> <plusmc> \
       <plusmc-launch> <plusmc-client>
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from launcher_test import (  # noqa: E402
    CountingHandler,
    client_pack,
    DATA,
    HOST,
    launch,
    serve,
    start_server,
    stop_server,
    wait_listening,
)
from wasm_component_run_test import logging_component, set_block_component
from mod_package_test import host_target, make_key, make_package, manifest_for, verify, run  # noqa: E402
import wire_client as wire  # noqa: E402

FAKE_CLIENT = """\
import json
import os
import sys

record = {
    "argv": sys.argv[1:],
    "profile": os.environ.get("PLUSMC_PROFILE"),
    "server": os.environ.get("PLUSMC_SERVER"),
    "sha256": os.environ.get("PLUSMC_PACK_SHA256"),
}
with open(os.environ["FAKE_RECORD"], "w", encoding="utf-8") as handle:
    json.dump(record, handle)
raise SystemExit(int(os.environ.get("FAKE_EXIT", "0")))
"""


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind((HOST, 0))
        return int(sock.getsockname()[1])


def package_for(cli: Path, root: Path, host: str, greeter: Path, private: Path,
                version: str, component: bytes | None = None,
                mod_id: str = "com.example.modtest") -> Path:
    directory = root / f"package-{version.replace('.', '_')}"
    directory.mkdir()
    module_bytes = greeter.read_bytes()
    module_path = f"server/{host}/{greeter.name}"
    if component is None:
        component = logging_component()
    descriptor = {"mode": "required", "module": {
        "path": "client/hud.wasm", "sha256": hashlib.sha256(component).hexdigest(),
        "size": len(component)}}
    return make_package(
        cli,
        directory,
        manifest=manifest_for(host, module_path, module_bytes, id=mod_id, version=version,
                              client=descriptor),
        extra_entries={"client/hud.wasm": component},
        module_path=module_path,
        module_bytes=module_bytes,
        private_key=private,
    )


def publish(root: Path, package: Path, label: str) -> tuple[object, str]:
    directory = root / f"served-{label}"
    directory.mkdir()
    shutil.copyfile(package, directory / "addon.pmcmod")
    server, port = serve(directory)
    return server, f"http://{HOST}:{port}/addon.pmcmod"


def mods_for(root: Path, package: Path, label: str) -> Path:
    directory = root / f"mods-{label}"
    directory.mkdir()
    shutil.copyfile(package, directory / "addon.pmcmod")
    return directory


def sha256(path: Path) -> str:
    return __import__("hashlib").sha256(path.read_bytes()).hexdigest()


def profile_path(cache: Path, port: int) -> Path:
    return cache / f"{HOST}_{port}"


def active(cache: Path, port: int) -> str | None:
    marker = profile_path(cache, port) / "active"
    if not marker.is_file():
        return None
    return marker.read_text(encoding="utf-8").strip()


def fake_env(record: Path, exit_code: int = 0) -> dict[str, str]:
    environment = os.environ.copy()
    environment["FAKE_RECORD"] = str(record)
    environment["FAKE_EXIT"] = str(exit_code)
    return environment


def fake_args(fake: Path) -> list[str]:
    return ["--launch", sys.executable, "--launch-arg", str(fake)]


def profile_in(record: Path) -> str:
    return json.loads(record.read_text(encoding="utf-8"))["profile"]


def case_clear_cache_path_safety(launcher: Path, root: Path) -> None:
    """Cleanup must never escape the selected cache through aliases."""
    root.mkdir(parents=True)
    parent = root / "safe-parent"
    cache = parent / "cache"
    (cache / "child").mkdir(parents=True)
    sentinel = parent / "keep.txt"
    sentinel.write_text("outside cache", encoding="utf-8")
    inside = cache / "installed.pack"
    inside.write_text("cache data", encoding="utf-8")

    traversing = subprocess.run(
        [str(launcher), "--clear-cache", "--cache", str(cache / "child" / "..")],
        text=True, capture_output=True, timeout=30)
    assert traversing.returncode != 0, (traversing.stdout, traversing.stderr)
    assert ".." in traversing.stderr, traversing.stderr
    assert sentinel.read_text(encoding="utf-8") == "outside cache"
    assert inside.read_text(encoding="utf-8") == "cache data"
    print("  OK clear-cache refuses parent traversal and preserves the cache's parent")

    relative_root = root / "relative"
    relative_root.mkdir()
    relative_cache = relative_root / "cache"
    relative_cache.mkdir()
    (relative_cache / "entry").write_text("delete", encoding="utf-8")
    relative_sentinel = relative_root / "keep.txt"
    relative_sentinel.write_text("keep", encoding="utf-8")
    relative = subprocess.run(
        [str(launcher), "--clear-cache", "--cache", "cache"], cwd=relative_root,
        text=True, capture_output=True, timeout=30)
    assert relative.returncode == 0, (relative.stdout, relative.stderr)
    assert not relative_cache.exists()
    assert relative_sentinel.read_text(encoding="utf-8") == "keep"
    print("  OK relative cache paths clear only the selected directory")

    target = root / "linked-target"
    target.mkdir()
    target_sentinel = target / "keep.txt"
    target_sentinel.write_text("keep target", encoding="utf-8")
    alias = root / "linked-cache"
    try:
        alias.symlink_to(target, target_is_directory=True)
    except (NotImplementedError, OSError):
        print("  SKIP symlink cache-path case (symlink creation is unavailable)")
    else:
        linked = subprocess.run(
            [str(launcher), "--clear-cache", "--cache", str(alias)],
            text=True, capture_output=True, timeout=30)
        assert linked.returncode != 0, (linked.stdout, linked.stderr)
        assert "symbolic link" in linked.stderr, linked.stderr
        assert alias.is_symlink()
        assert target_sentinel.read_text(encoding="utf-8") == "keep target"
        print("  OK clear-cache refuses a final symlink and preserves its target")

    for label, unsafe in (("empty", ""), ("filesystem root", Path(root.anchor))):
        result = subprocess.run(
            [str(launcher), "--clear-cache", "--cache", str(unsafe)],
            text=True, capture_output=True, timeout=30)
        assert result.returncode != 0, f"{label}: {result.stdout} {result.stderr}"
    print("  OK clear-cache refuses empty and filesystem-root paths")


def start(binary: Path, root: Path, label: str, mods: Path | None, public: Path | None,
          url: str | None, port: int, required: bool = False):
    extra: list[str] = []
    if url is not None:
        extra += ["--mods-url", url]
    if required:
        extra.append("--mods-required")
    return start_server(binary, root / f"cfg-{label}", mods, public, *extra, port=port)


def main() -> int:
    if len(sys.argv) != 6:
        print("usage: launcher_flows_test.py <plusmc-mod> <greeter-module> <plusmc> "
              "<plusmc-launch> <plusmc-client>", file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    greeter = Path(sys.argv[2]).resolve()
    binary = Path(sys.argv[3]).resolve()
    launcher = Path(sys.argv[4]).resolve()
    client = Path(sys.argv[5]).resolve()

    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    with tempfile.TemporaryDirectory(prefix="plusmc-launcher-flows-") as temporary:
        root = Path(temporary)
        case_clear_cache_path_safety(launcher, root / "clear-cache-safety")
        private, public = make_key(cli, root, "author")
        package_v1 = package_for(cli, root, host, greeter, private, "1.0.0")
        package_v2 = package_for(cli, root, host, greeter, private, "1.1.0")
        client_v1 = client_pack(cli, package_v1, public)
        client_v2 = client_pack(cli, package_v2, public)
        sha_v1 = sha256(client_v1)
        sha_v2 = sha256(client_v2)
        assert sha_v1 != sha_v2
        root_key, root_public = make_key(cli, root, "catalog-root")
        author = verify(cli, package_v1, "--key", public).stdout.split("author sha256: ")[1].splitlines()[0]
        catalog = root / "catalog.json"
        policy = ("--key", str(public), "--catalog", str(catalog), "--catalog-key", str(root_public))
        packages = [{"id": "com.example.modtest", "version": version, "author": author,
                     "sha256": digest} for version, digest in [
                         ("1.0.0", sha_v1), ("1.1.0", sha_v2),
                         ("1.0.0", sha256(package_v1)), ("1.1.0", sha256(package_v2))]]

        def sign_policy(**changes):
            doc = dict(schema=1, expires=4102444800, packages=packages,
                       revoked_authors=[], revoked_archives=[])
            doc.update(changes)
            catalog.write_text(json.dumps(doc), encoding="utf-8")
            run([cli, "sign", "--key", root_key, "--in", catalog, "--out", str(catalog) + ".sig"])

        for change, reason in [({"expires": 1}, "expired"), ({"packages": []}, "not authorized"),
                               ({"revoked_authors": [author]}, "revoked this author"),
                               ({"revoked_archives": [sha256(package_v1)]}, "revoked this archive"),
                               ({"revoked_archives": ["oops"]}, "invalid catalog")]:
            sign_policy(**change)
            assert reason in verify(cli, package_v1, *policy, expect=1).stdout
        sign_policy()
        verify(cli, package_v1, *policy)
        verify(cli, package_v1, *policy[:-1], public, expect=1)
        catalog.write_bytes(catalog.read_bytes() + b" ")
        verify(cli, package_v1, *policy, expect=1)
        sign_policy()
        print("  OK signed catalog pins publisher, archive and expiry and rejects tampering")
        http_v1, url_v1 = publish(root, client_v1, "v1")
        http_v2, url_v2 = publish(root, client_v2, "v2")
        mods_v1 = mods_for(root, package_v1, "v1")
        mods_v2 = mods_for(root, package_v2, "v2")
        server_policy = ("--mod-catalog", str(catalog), "--mod-catalog-key", str(root_public))
        sign_policy(revoked_archives=[sha256(package_v1)])
        proc, log = start_server(binary, root / "cfg-revoked", mods_v1, public, *server_policy,
                                 "--mods-url", url_v1, "--mods-required")
        try:
            assert proc.wait(timeout=30) != 0
            text = log.read_text(errors="replace")
            assert "revoked this archive" in text and "listening on" not in text, text[-1500:]
        finally:
            stop_server(proc)
        sign_policy()
        port = free_port()
        cache = root / "cache"
        profile = profile_path(cache, port)
        fake = root / "fake_client.py"
        fake.write_text(FAKE_CLIENT, encoding="utf-8")

        try:
            # --- prompt: install and launch --------------------------------
            proc, log = start(binary, root, "v1", mods_v1, public, url_v1, port)
            try:
                assert wait_listening(proc, log) == port
                retry_cache = root / "retry-cache"
                for attempt in range(2):
                    failed = launch(launcher, port, retry_cache, "--accept", "--key", str(public),
                                    *fake_args(fake), env=fake_env(root / "retry.json", exit_code=7))
                    assert failed.returncode == 7 and active(retry_cache, port) is None, failed
                retry_profile = profile_path(retry_cache, port)
                assert not (retry_profile / ".plusmc-policy.json").exists()
                (retry_profile / "active").mkdir()
                blocked = launch(launcher, port, retry_cache, "--accept", "--key", str(public))
                assert blocked.returncode == 1 and "cannot activate" in blocked.stderr, blocked
                assert (retry_profile / "active").is_dir() and not list(retry_profile.glob(".active-*"))
                assert not (retry_profile / ".plusmc-policy.json").exists()
                (retry_profile / "active").rmdir()
                assert launch(launcher, port, retry_cache, "--remove").returncode == 0
                assert not (retry_profile / sha_v1).exists()
                print("  OK repeated failed first launches and blocked marker replacement stay inactive")
                record = root / "record-install.json"
                result = launch(
                    launcher, port, cache, "--prompt", "--key", str(public), *fake_args(fake),
                    input_text="i\n", env=fake_env(record))
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "Installed 1 pack(s) for " in result.stdout, result.stdout
                assert active(cache, port) == sha_v1
                assert profile_in(record) == str(profile / sha_v1)
                assert "--profile" in json.loads(record.read_text())["argv"]
                print("  OK prompt installs, launches the selected revision and activates it")

                redirected = root / "redirected"
                redirected.mkdir()
                if os.name != "nt":
                    profile_path(redirected, port).symlink_to(profile, target_is_directory=True)
                    refused = launch(launcher, port, redirected, "--remove")
                    assert refused.returncode == 1 and active(cache, port) == sha_v1, refused
                CountingHandler.requests.clear()
                result = launch(launcher, port, cache, "--vanilla", *fake_args(fake),
                                env=fake_env(root / "desktop-vanilla.json"))
                assert result.returncode == 0 and not CountingHandler.requests, result
                assert active(cache, port) == sha_v1
                assert profile_in(root / "desktop-vanilla.json") == str(profile / "vanilla")
                print("  OK a vanilla session preserves the selected revision without loading it")

                # --- prompt: play without mods ---------------------------------
                cleared = launch(launcher, port, cache, "--clear-cache")
                assert cleared.returncode == 0, cleared.stderr
                CountingHandler.requests.clear()
                vanilla_record = root / "record-vanilla.json"
                result = launch(
                    launcher, port, cache, "--prompt", *fake_args(fake), input_text="p\n",
                    env=fake_env(vanilla_record))
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert CountingHandler.requests == [], CountingHandler.requests
                assert active(cache, port) is None
                assert profile_in(vanilla_record) == str(profile / "vanilla")
                assert json.loads(vanilla_record.read_text())["sha256"] is None
                print("  OK prompt play-without-mods launches vanilla and downloads nothing")

                # --- prompt: cancel --------------------------------------------
                cleared = launch(launcher, port, cache, "--clear-cache")
                assert cleared.returncode == 0, cleared.stderr
                CountingHandler.requests.clear()
                result = launch(launcher, port, cache, "--prompt", *fake_args(fake),
                              input_text="c\n")
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "Cancelled" in result.stdout, result.stdout
                assert CountingHandler.requests == [], CountingHandler.requests
                assert active(cache, port) is None
                print("  OK prompt cancel leaves no pack and makes no request")

                # --- the real native client launches through the launcher -------
                # The real client cannot complete configuration without the
                # extracted Mojang client-config tree; all the scripted-client
                # flows above have already run, so report the missing external
                # input as the repository's skip code instead of a failure.
                if not wire.require_vanilla_data(DATA):
                    return 77
                cleared = launch(launcher, port, cache, "--clear-cache")
                assert cleared.returncode == 0, cleared.stderr
                CountingHandler.requests.clear()
                result = launch(
                    launcher, port, cache, "--accept", "--key", str(public),
                    "--launch", str(client), "--launch-arg", "--no-chat")
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "Launched the client" in result.stdout, result.stdout
                assert active(cache, port) == sha_v1
                assert CountingHandler.requests == ["/addon.pmcmod"], CountingHandler.requests
                print("  OK the launcher starts plusmc-client with the verified profile")

                # --- explicit rollback with no older revision ------------------
                result = launch(launcher, port, cache, "--rollback")
                assert result.returncode == 1, (result.stdout, result.stderr)
                assert "no previous verified revision" in (result.stdout + result.stderr)
                print("  OK rollback with one revision is a clear error")

                # --- remove the only revision ----------------------------------
                result = launch(launcher, port, cache, "--remove")
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert active(cache, port) is None
                assert not (profile / sha_v1).exists()
                print("  OK remove deletes the active revision")

                # Keep a v1 revision for the update/rollback cases.
                result = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v1
            finally:
                assert stop_server(proc) == 0

            # --- a v2 revision whose client fails must not become active ------
            proc, log = start(binary, root, "v2", mods_v2, public, url_v2, port)
            try:
                assert wait_listening(proc, log) == port
                failed_record = root / "record-failed.json"
                result = launch(
                    launcher, port, cache, "--accept", "--key", str(public), *fake_args(fake),
                    env=fake_env(failed_record, exit_code=1))
                assert result.returncode == 1, (result.stdout, result.stderr)
                assert "stayed inactive" in result.stdout, result.stdout
                assert active(cache, port) == sha_v1
                assert (profile / sha_v2).is_dir()
                state = json.loads((profile / ".plusmc-policy.json").read_text())
                assert [floor["version"] for floor in state["floors"]
                        if floor["id"] == "com.example.modtest"] == ["1.0.0"], state
                print("  OK a failed launch leaves the previous revision active and the version floor intact")

                # Installing without a launch activates the new revision.
                result = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v2
                state = json.loads((profile / ".plusmc-policy.json").read_text())
                assert [floor["version"] for floor in state["floors"]
                        if floor["id"] == "com.example.modtest"] == ["1.1.0"], state
                print("  OK a non-launch install activates the new revision")

                sign_policy(revoked_archives=[sha_v1])
                result = launch(launcher, port, cache, "--rollback", *policy)
                assert result.returncode == 1 and "revoked" in result.stderr, result
                assert active(cache, port) == sha_v2
                sign_policy()
                # Explicit rollback and removal fall back in order.
                result = launch(launcher, port, cache, "--rollback", *policy)
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v1
                result = launch(launcher, port, cache, "--remove", *policy)
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v2
                assert not (profile / sha_v1).exists()
                result = launch(launcher, port, cache, "--remove")
                assert result.returncode == 0, result.stderr
                assert active(cache, port) is None
                assert [p.name for p in profile.iterdir() if p.name != ".plusmc-policy.json"] == []
                assert (profile / ".plusmc-policy.json").is_file()
                print("  OK rollback and removal fall back to the previous revision")

                # --- clear-cache and a no-pack removal -------------------------
                result = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v2
                result = launch(launcher, port, cache, "--clear-cache")
                assert result.returncode == 0, result.stderr
                assert not cache.exists()
                result = launch(launcher, port, cache, "--remove")
                assert result.returncode == 0, result.stderr
                assert "No pack is installed" in result.stdout
                print("  OK clear-cache removes the store and remove handles an empty cache")
            finally:
                assert stop_server(proc) == 0

            # --- required pack: prompt permits only install or cancel --------
            proc, log = start_server(binary, root / "cfg-v1-required", mods_v1, public,
                                     *server_policy, "--mods-url", url_v1, "--mods-required", port=port)
            try:
                assert wait_listening(proc, log) == port
                result = launch(launcher, port, cache, "--clear-cache")
                assert result.returncode == 0, result.stderr
                CountingHandler.requests.clear()
                result = launch(launcher, port, cache, "--prompt", *fake_args(fake),
                              input_text="p\nc\n")
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "Please choose i or c" in result.stdout, result.stdout
                assert "Cancelled" in result.stdout, result.stdout
                assert CountingHandler.requests == [], CountingHandler.requests
                assert active(cache, port) is None
                print("  OK a required pack cannot be declined in the prompt")
                refused = launch(launcher, port, cache, "--vanilla", *fake_args(fake),
                                 env=fake_env(root / "forbidden-vanilla.json"))
                assert refused.returncode == 1 and not (root / "forbidden-vanilla.json").exists()
                assert not CountingHandler.requests
                companion = ("--accept", *policy, "--launch", str(client), "--launch-arg", "--no-chat")
                result = launch(launcher, port, cache, *companion)
                assert result.returncode == 0 and "Pack: hi" in result.stderr, result
                environment = dict(os.environ, PLUSMC_PROFILE=str(profile / sha_v1),
                                   PLUSMC_PACK_SHA256=sha_v1, PLUSMC_SERVER=f"{HOST}:0",
                                   PLUSMC_TRUST=json.dumps(dict(keys=[str(public)], catalog=str(catalog),
                                                               root=str(root_public))))
                result = subprocess.run([client, "--host", HOST, "--port", str(port), "--profile",
                                         profile / sha_v1, "--no-chat"], env=environment,
                                        text=True, capture_output=True, timeout=30)
                assert result.returncode != 0 and "Pack: hi" not in result.stderr, result
                result = launch(launcher, port, cache, *companion, "--launch-arg", "--safe-mode")
                assert result.returncode != 0 and "Pack: hi" not in result.stderr, result
                sign_policy(revoked_authors=[author])
                result = launch(launcher, port, cache, *companion)
                assert result.returncode != 0 and "revoked" in result.stderr, result
                assert "Pack: hi" not in result.stderr
                sign_policy()
                print("  OK required profile runs signed HUD component, safe mode and revocation refuse")
            finally:
                assert stop_server(proc) == 0

            other_port = free_port()
            while other_port == port:
                other_port = free_port()
            proc, log = start(binary, root, "vanilla-other", None, None, None, other_port)
            try:
                assert wait_listening(proc, log) == other_port
                CountingHandler.requests.clear()
                other = launch(launcher, other_port, cache, "--vanilla", "--launch", str(client),
                               "--launch-arg", "--no-chat")
                assert other.returncode == 0 and "Pack: hi" not in other.stderr, other
                assert (profile_path(cache, other_port) / "vanilla").is_dir()
                assert active(cache, other_port) is None and not CountingHandler.requests
                assert launch(launcher, other_port, cache, "--remove").returncode == 0
                assert active(cache, port) == sha_v1 and (profile / sha_v1).is_dir()
                print("  OK a second server has no HUD or selected pack and cannot remove the first")
            finally:
                assert stop_server(proc) == 0

            # A valid author signature cannot grant a client world-write access.
            forbidden = package_for(cli, root, host, greeter, private, "1.2.0", set_block_component())
            refused_pack = client_pack(cli, forbidden, public)
            http_forbidden, url = publish(root, refused_pack, "forbidden")
            try:
                proc, log = start(binary, root, "forbidden", mods_for(root, forbidden, "forbidden"),
                                  public, url, port, required=True)
                try:
                    assert wait_listening(proc, log) == port
                    result = launch(launcher, port, cache, "--accept", "--key", str(public),
                                    "--launch", str(client), "--launch-arg", "--no-chat")
                    assert result.returncode != 0 and active(cache, port) == sha_v1, result
                    assert (profile / sha256(refused_pack)).is_dir(), result
                    removed = launch(launcher, port, cache, "--remove", "--key", str(public))
                    assert removed.returncode == 0 and active(cache, port) is None, removed
                    assert (profile / sha256(refused_pack)).is_dir()
                    print("  OK removal never selects a failed first launch as fallback")
                finally:
                    assert stop_server(proc) == 0
            finally:
                http_forbidden.shutdown()
                http_forbidden.server_close()

            # --- no pack: a configured client still starts vanilla -------------
            proc, log = start(binary, root, "none", None, None, None, port)
            try:
                assert wait_listening(proc, log) == port
                no_pack_record = root / "record-no-pack.json"
                result = launch(launcher, port, cache, "--accept", *fake_args(fake),
                                env=fake_env(no_pack_record))
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "publishes no content pack" in result.stdout, result.stdout
                assert profile_in(no_pack_record) == str(profile / "vanilla")
                print("  OK a server without a pack launches the vanilla profile")
            finally:
                assert stop_server(proc) == 0
        finally:
            http_v1.shutdown()
            http_v2.shutdown()

    print("launcher flows: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
