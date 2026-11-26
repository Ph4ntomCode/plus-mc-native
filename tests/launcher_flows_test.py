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

import json
import os
import shutil
import socket
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from launcher_test import (  # noqa: E402
    CountingHandler,
    DATA,
    HOST,
    launch,
    serve,
    start_server,
    stop_server,
    wait_listening,
)
from mod_package_test import host_target, make_key, make_package, manifest_for  # noqa: E402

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
                version: str) -> Path:
    directory = root / f"package-{version.replace('.', '_')}"
    directory.mkdir()
    module_bytes = greeter.read_bytes()
    module_path = f"server/{host}/{greeter.name}"
    return make_package(
        cli,
        directory,
        manifest=manifest_for(host, module_path, module_bytes, version=version),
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
        private, public = make_key(cli, root, "author")
        package_v1 = package_for(cli, root, host, greeter, private, "1.0.0")
        package_v2 = package_for(cli, root, host, greeter, private, "1.1.0")
        sha_v1 = sha256(package_v1)
        sha_v2 = sha256(package_v2)
        assert sha_v1 != sha_v2
        http_v1, url_v1 = publish(root, package_v1, "v1")
        http_v2, url_v2 = publish(root, package_v2, "v2")
        mods_v1 = mods_for(root, package_v1, "v1")
        mods_v2 = mods_for(root, package_v2, "v2")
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
                record = root / "record-install.json"
                result = launch(
                    launcher, port, cache, "--prompt", "--key", str(public), *fake_args(fake),
                    input_text="i\n", env=fake_env(record))
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "Installed com.example.modtest 1.0.0" in result.stdout, result.stdout
                assert active(cache, port) == sha_v1
                assert profile_in(record) == str(profile / sha_v1)
                assert "--profile" in json.loads(record.read_text())["argv"]
                print("  OK prompt installs, launches the selected revision and activates it")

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
                print("  OK a failed launch leaves the previous revision active")

                # Installing without a launch activates the new revision.
                result = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v2
                print("  OK a non-launch install activates the new revision")

                # Explicit rollback and removal fall back in order.
                result = launch(launcher, port, cache, "--rollback")
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v1
                result = launch(launcher, port, cache, "--remove")
                assert result.returncode == 0, result.stderr
                assert active(cache, port) == sha_v2
                assert not (profile / sha_v1).exists()
                result = launch(launcher, port, cache, "--remove")
                assert result.returncode == 0, result.stderr
                assert active(cache, port) is None
                assert not profile.exists() or not any(profile.iterdir())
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
            proc, log = start(binary, root, "v1-required", mods_v1, public, url_v1, port,
                              required=True)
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
            finally:
                assert stop_server(proc) == 0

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
