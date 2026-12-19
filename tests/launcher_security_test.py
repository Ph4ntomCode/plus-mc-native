#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 1 security regression tests for anti-rollback and catalog enforcement.

Usage: launcher_security_test.py <plusmc-mod> <greeter-module> <plusmc> \
       <plusmc-launch> <plusmc-client>
"""
from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from launcher_test import (  # noqa: E402
    CountingHandler,
    HOST,
    client_pack,
    launch,
    serve,
    start_server,
    stop_server,
    wait_listening,
)
from launcher_flows_test import (  # noqa: E402
    FAKE_CLIENT,
    active,
    fake_args,
    fake_env,
    free_port,
    profile_path,
)
from mod_package_test import (  # noqa: E402
    host_target,
    make_key,
    make_package,
    manifest_for,
    run,
    verify,
)
from wasm_component_run_test import logging_component  # noqa: E402


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_package(cli: Path, root: Path, host: str, greeter: Path, public: Path,
                  private: Path, label: str, version: str,
                  mod_id: str = "com.example.modtest",
                  extra_asset: tuple[str, bytes] | None = None) -> dict:
    directory = root / f"pkg-{label}"
    directory.mkdir()
    module_bytes = greeter.read_bytes()
    module_path = f"server/{host}/{greeter.name}"
    component = logging_component()
    client = {"mode": "required", "module": {
        "path": "client/hud.wasm", "sha256": hashlib.sha256(component).hexdigest(),
        "size": len(component)}}
    extra = {"client/hud.wasm": component}
    if extra_asset is not None:
        name, data = extra_asset
        client["assets"] = [{"path": name, "size": len(data),
                             "sha256": hashlib.sha256(data).hexdigest()}]
        extra[name] = data
    package = make_package(
        cli, directory,
        manifest=manifest_for(host, module_path, module_bytes, id=mod_id,
                              version=version, client=client),
        extra_entries=extra, module_path=module_path, module_bytes=module_bytes,
        private_key=private)
    pack = client_pack(cli, package, public)
    author = verify(cli, package, "--key", public).stdout.split(
        "author sha256: ")[1].splitlines()[0]
    return {"package": package, "pack": pack, "sha": sha256(pack), "author": author,
            "id": mod_id, "version": version}


def mods_dir(root: Path, label: str, packages: list[Path]) -> Path:
    directory = root / f"mods-{label}"
    directory.mkdir()
    for index, package in enumerate(packages):
        target = directory / f"{label}-{index}.pmcmod"
        target.write_bytes(package.read_bytes())
    return directory


def publish_single(root: Path, label: str, item: dict, http_servers: list) -> str:
    directory = root / f"served-{label}"
    directory.mkdir()
    (directory / "addon.pmcmod").write_bytes(item["pack"].read_bytes())
    server, port = serve(directory)
    http_servers.append(server)
    return f"http://{HOST}:{port}/addon.pmcmod"


def publish_template(root: Path, label: str, items: list[dict],
                     http_servers: list) -> str:
    directory = root / f"served-{label}"
    directory.mkdir()
    for item in items:
        (directory / f"{item['sha']}.pmcmod").write_bytes(item["pack"].read_bytes())
    server, port = serve(directory)
    http_servers.append(server)
    return f"http://{HOST}:{port}/{{sha256}}.pmcmod"


class ServerRun:
    def __init__(self, binary: Path, root: Path, label: str, mods: Path, public: Path,
                 url: str, port: int, required: bool = False,
                 extra_keys: list[Path] | None = None):
        self.binary, self.root, self.label = binary, root, label
        self.mods, self.public, self.url, self.port = mods, public, url, port
        self.required = required
        self.keys = [public, *(extra_keys or [])]
        self.proc = None
        self.log = None

    def __enter__(self):
        extra: list[str] = []
        for key in self.keys:
            extra += ["--mod-key", str(key)]
        extra += ["--mods-url", self.url]
        if self.required:
            extra.append("--mods-required")
        self.proc, self.log = start_server(
            self.binary, self.root / f"cfg-{self.label}", self.mods, None,
            *extra, port=self.port)
        assert wait_listening(self.proc, self.log) == self.port
        return self

    def __exit__(self, *exc):
        if self.proc is not None:
            stop_server(self.proc)
        return False


def install(launcher: Path, port: int, cache: Path, *extra: str, **kwargs):
    return launch(launcher, port, cache, "--accept", *extra, **kwargs)


def policy_doc(cache: Path, port: int) -> dict:
    return json.loads((profile_path(cache, port) / ".plusmc-policy.json").read_text())


def policy_floor(cache: Path, port: int, package_id: str) -> dict:
    for floor in policy_doc(cache, port)["floors"]:
        if floor["id"] == package_id:
            return floor
    raise AssertionError(f"missing floor for {package_id}")


def sign_catalog(cli: Path, root_key: Path, path: Path, entries: list[dict],
                 **changes) -> None:
    document = {
        "schema": 1,
        "expires": 4102444800,
        "packages": entries,
        "revoked_authors": [],
        "revoked_archives": [],
    }
    document.update(changes)
    path.write_text(json.dumps(document), encoding="utf-8")
    run([cli, "sign", "--key", str(root_key), "--in", str(path),
         "--out", str(path) + ".sig"])


def catalog_entries(items: list[dict]) -> list[dict]:
    return [{"id": item["id"], "version": item["version"], "author": item["author"],
             "sha256": item["sha"]} for item in items]


def main() -> int:
    if len(sys.argv) != 6:
        print("usage: launcher_security_test.py <plusmc-mod> <greeter-module> "
              "<plusmc> <plusmc-launch> <plusmc-client>", file=sys.stderr)
        return 2
    cli, greeter, binary, launcher, client = (Path(arg).resolve() for arg in sys.argv[1:])
    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    http_servers = []
    with tempfile.TemporaryDirectory(prefix="plusmc-security-") as temporary:
        root = Path(temporary)
        private1, public1 = make_key(cli, root, "author1")
        private2, public2 = make_key(cli, root, "author2")
        root_key, root_public = make_key(cli, root, "catalog-root")
        fake = root / "fake_client.py"
        fake.write_text(FAKE_CLIENT, encoding="utf-8")
        sleeper = root / "sleeper_client.py"
        sleeper.write_text(
            "import os, time\n"
            "with open(os.environ['FAKE_RECORD'], 'w', encoding='utf-8') as h:\n"
            "    h.write('launching')\n"
            "deadline = time.time() + 20\n"
            "while time.time() < deadline and not os.path.exists(os.environ['FAKE_RELEASE']):\n"
            "    time.sleep(0.02)\n",
            encoding="utf-8")

        v1 = build_package(cli, root, host, greeter, public1, private1, "v1", "1.0.0")
        v2 = build_package(cli, root, host, greeter, public1, private1, "v2", "2.0.0")
        v2_alt = build_package(cli, root, host, greeter, public1, private1, "v2-alt",
                               "2.0.0", extra_asset=("assets/note.txt", b"different"))
        v2_author2 = build_package(cli, root, host, greeter, public2, private2,
                                   "v2-author2", "2.1.0")
        other_id = build_package(cli, root, host, greeter, public2, private2,
                                 "other-id", "1.0.0", mod_id="com.example.other")
        v1_2 = build_package(cli, root, host, greeter, public1, private1, "v1-2", "1.2.0")
        v1_10 = build_package(cli, root, host, greeter, public1, private1, "v1-10", "1.10.0")
        multi_a_v1 = build_package(cli, root, host, greeter, public1, private1,
                                   "multi-a-v1", "1.0.0", mod_id="com.example.multi.a")
        multi_a_v2 = build_package(cli, root, host, greeter, public1, private1,
                                   "multi-a-v2", "2.0.0", mod_id="com.example.multi.a")
        multi_b_v1 = build_package(cli, root, host, greeter, public1, private1,
                                   "multi-b-v1", "1.0.0", mod_id="com.example.multi.b")
        assert v1["sha"] != v2["sha"] and v2["sha"] != v2_alt["sha"]
        assert v1["author"] == v2["author"] and v2["author"] != v2_author2["author"]

        urls = {
            "v1": publish_single(root, "v1", v1, http_servers),
            "v2": publish_single(root, "v2", v2, http_servers),
            "v2-alt": publish_single(root, "v2-alt", v2_alt, http_servers),
            "v2-author2": publish_single(root, "v2-author2", v2_author2, http_servers),
            "other-id": publish_single(root, "other-id", other_id, http_servers),
            "v1-2": publish_single(root, "v1-2", v1_2, http_servers),
            "v1-10": publish_single(root, "v1-10", v1_10, http_servers),
        }
        template_v2 = publish_template(
            root, "multi-v2", [multi_a_v2, multi_b_v1], http_servers)
        template_v1 = publish_template(
            root, "multi-v1", [multi_a_v1, multi_b_v1], http_servers)
        mods = {
            "v1": mods_dir(root, "v1", [v1["package"]]),
            "v2": mods_dir(root, "v2", [v2["package"]]),
            "v2-alt": mods_dir(root, "v2-alt", [v2_alt["package"]]),
            "v2-author2": mods_dir(root, "v2-author2", [v2_author2["package"]]),
            "other-id": mods_dir(root, "other-id", [other_id["package"]]),
            "v1-2": mods_dir(root, "v1-2", [v1_2["package"]]),
            "v1-10": mods_dir(root, "v1-10", [v1_10["package"]]),
            "multi-v2": mods_dir(root, "multi-v2", [multi_a_v2["package"], multi_b_v1["package"]]),
            "multi-v1": mods_dir(root, "multi-v1", [multi_a_v1["package"], multi_b_v1["package"]]),
        }

        try:
            # --- original downgrade reproduction -----------------------------
            port = free_port()
            cache = root / "cache-repro"
            with ServerRun(binary, root, "repro-v2", mods["v2"], public1, urls["v2"], port):
                installed = install(launcher, port, cache, "--key", str(public1), "--json")
                assert installed.returncode == 0, (installed.stdout, installed.stderr)
                assert json.loads(installed.stdout)["version"] == "2.0.0"
                assert active(cache, port) == v2["sha"]
            with ServerRun(binary, root, "repro-v1", mods["v1"], public1, urls["v1"], port):
                refused = install(launcher, port, cache, "--key", str(public1), "--json")
                assert refused.returncode == 1, (refused.stdout, refused.stderr)
                report = json.loads(refused.stdout)
                assert report["error_code"] == "downgrade_blocked", report
                assert "lower than the accepted version" in report["error"], report
                assert active(cache, port) == v2["sha"]
                assert not (profile_path(cache, port) / v1["sha"]).exists()
                assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
                forced = install(launcher, port, cache, "--key", str(public1),
                                 "--approve-trust-change", "--json")
                assert forced.returncode == 1 and json.loads(forced.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) == v2["sha"]
                prompt_refused = launch(launcher, port, cache, "--prompt", "--key",
                                        str(public1), input_text="i\n")
                assert prompt_refused.returncode == 1 and "lower than the accepted version" in (
                    prompt_refused.stdout + prompt_refused.stderr)
                assert active(cache, port) == v2["sha"]
                play_record = root / "play-downgrade.json"
                play_refused = launch(
                    launcher, port, cache, "--accept", "--key", str(public1),
                    *fake_args(fake), "--json", env=fake_env(play_record))
                assert play_refused.returncode == 1
                assert json.loads(play_refused.stdout)["error_code"] == "downgrade_blocked"
                assert not play_record.exists() and active(cache, port) == v2["sha"]
            print("  OK v2-to-v1 downgrade fails for install, auto-accept, prompt and Play; approval cannot bypass it")

            # --- lower, equal, higher, rollback, restart and floor retention --
            port = free_port()
            cache = root / "cache-flow"
            with ServerRun(binary, root, "flow-v1", mods["v1"], public1, urls["v1"], port):
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                assert result.returncode == 0 and active(cache, port) == v1["sha"]
            with ServerRun(binary, root, "flow-v2", mods["v2"], public1, urls["v2"], port):
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                assert result.returncode == 0 and active(cache, port) == v2["sha"]
                assert json.loads(result.stdout)["signer"] == v1["author"]
                equal = install(launcher, port, cache, "--key", str(public1), "--json")
                assert equal.returncode == 0 and json.loads(equal.stdout)["already"] is True
                assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
            with ServerRun(binary, root, "flow-v1-again", mods["v1"], public1, urls["v1"], port):
                lower = install(launcher, port, cache, "--key", str(public1), "--json")
                assert lower.returncode == 1 and json.loads(lower.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) == v2["sha"]
            rollback = launch(launcher, port, cache, "--rollback", "--key", str(public1), "--json")
            assert rollback.returncode == 0, (rollback.stdout, rollback.stderr)
            report = json.loads(rollback.stdout)
            assert report["to"] == v1["sha"] and report["signer"] == v1["author"]
            assert active(cache, port) == v1["sha"]
            assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
            # The exact active revision can still be launched after explicit rollback,
            # and the higher floor is preserved.
            with ServerRun(binary, root, "flow-v1-active", mods["v1"], public1, urls["v1"], port):
                relaunch = install(launcher, port, cache, "--key", str(public1), "--json")
                assert relaunch.returncode == 0 and json.loads(relaunch.stdout)["already"] is True
                assert active(cache, port) == v1["sha"]
                assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
            # Removing every installed revision keeps the floor in the profile.
            assert launch(launcher, port, cache, "--remove", "--key", str(public1)).returncode == 0
            assert launch(launcher, port, cache, "--remove", "--key", str(public1)).returncode == 0
            assert active(cache, port) is None
            assert [p.name for p in profile_path(cache, port).iterdir()] == [".plusmc-policy.json"]
            with ServerRun(binary, root, "flow-v1-after-remove", mods["v1"], public1, urls["v1"], port):
                refused = install(launcher, port, cache, "--key", str(public1), "--json")
                assert refused.returncode == 1 and json.loads(refused.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) is None
                assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
            print("  OK equal/higher versions work, lower versions stay blocked, and explicit rollback persists the floor")

            # --- semantic ordering, not lexical ordering ----------------------
            port = free_port()
            cache = root / "cache-semver"
            with ServerRun(binary, root, "sem-1-2", mods["v1-2"], public1, urls["v1-2"], port):
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                assert result.returncode == 0 and active(cache, port) == v1_2["sha"]
            with ServerRun(binary, root, "sem-1-10", mods["v1-10"], public1, urls["v1-10"], port):
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                assert result.returncode == 0 and active(cache, port) == v1_10["sha"]
                assert policy_floor(cache, port, "com.example.modtest")["version"] == "1.10.0"
            with ServerRun(binary, root, "sem-back", mods["v1-2"], public1, urls["v1-2"], port):
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                assert result.returncode == 1 and json.loads(result.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) == v1_10["sha"]
                policy_file = profile_path(cache, port) / ".plusmc-policy.json"
                document = json.loads(policy_file.read_text())
                document["floors"][0]["version"] = "1.x"
                policy_file.write_text(json.dumps(document), encoding="utf-8")
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                report = json.loads(result.stdout)
                assert result.returncode == 1 and report.get("error_code") == "policy_invalid", (
                    result.returncode, result.stdout, result.stderr)
            print("  OK semantic version ordering and invalid persisted policy fail closed")

            # --- changed signer and changed package identity ------------------
            port = free_port()
            cache = root / "cache-identity"
            with ServerRun(binary, root, "id-v1", mods["v1"], public1, urls["v1"], port):
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                assert result.returncode == 0 and active(cache, port) == v1["sha"]
            with ServerRun(binary, root, "id-signer", mods["v2-author2"], public2,
                           urls["v2-author2"], port):
                play_record = root / "play-identity.json"
                play_refused = launch(
                    launcher, port, cache, "--accept", "--key", str(public1),
                    "--key", str(public2), *fake_args(fake), "--json",
                    env=fake_env(play_record))
                assert play_refused.returncode == 1
                play_report = json.loads(play_refused.stdout)
                assert play_report["error_code"] == "identity_change_required", play_report
                assert "signer changed" in play_report["error"], play_report
                assert not play_record.exists() and active(cache, port) == v1["sha"]
                assert policy_floor(cache, port, "com.example.modtest")["signer"] == v1["author"]
                refused = install(launcher, port, cache, "--key", str(public1),
                                  "--key", str(public2), "--json")
                assert refused.returncode == 1, (refused.stdout, refused.stderr)
                report = json.loads(refused.stdout)
                assert report["error_code"] == "identity_change_required", report
                assert "signer changed" in report["error"], report
                assert active(cache, port) == v1["sha"]
                assert policy_floor(cache, port, "com.example.modtest")["signer"] == v1["author"]
                approved = install(launcher, port, cache, "--key", str(public1),
                                   "--key", str(public2), "--approve-trust-change", "--json")
                assert approved.returncode == 0, (approved.stdout, approved.stderr)
                report = json.loads(approved.stdout)
                assert report["signer"] == v2_author2["author"]
                assert active(cache, port) == v2_author2["sha"]
                floor = policy_floor(cache, port, "com.example.modtest")
                assert floor["version"] == "2.1.0" and floor["signer"] == v2_author2["author"]
            with ServerRun(binary, root, "id-new", mods["other-id"], public2,
                           urls["other-id"], port):
                refused = install(launcher, port, cache, "--key", str(public2), "--json")
                assert refused.returncode == 1 and json.loads(refused.stdout)["error_code"] == "identity_change_required"
                assert "unexpected package id" in json.loads(refused.stdout)["error"]
                assert active(cache, port) == v2_author2["sha"]
                approved = install(launcher, port, cache, "--key", str(public2),
                                   "--approve-trust-change", "--json")
                assert approved.returncode == 0 and active(cache, port) == other_id["sha"]
                document = policy_doc(cache, port)
                assert document["members"] == ["com.example.other"]
                assert {floor["id"] for floor in document["floors"]} == {
                    "com.example.modtest", "com.example.other"}
            with ServerRun(binary, root, "id-old-floor", mods["v1"], public1, urls["v1"], port):
                refused = install(launcher, port, cache, "--key", str(public1),
                                  "--key", str(public2), "--approve-trust-change", "--json")
                assert refused.returncode == 1 and json.loads(refused.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) == other_id["sha"]
            print("  OK changed signers and package ids require explicit approval; removed ids keep their floor")

            # --- equal version with different content -------------------------
            port = free_port()
            cache = root / "cache-equal"
            with ServerRun(binary, root, "eq-v2", mods["v2"], public1, urls["v2"], port):
                assert install(launcher, port, cache, "--key", str(public1),
                               "--json").returncode == 0
            with ServerRun(binary, root, "eq-alt", mods["v2-alt"], public1,
                           urls["v2-alt"], port):
                refused = install(launcher, port, cache, "--key", str(public1), "--json")
                assert refused.returncode == 1 and json.loads(refused.stdout)["error_code"] == "identity_change_required"
                assert "content changed at version" in json.loads(refused.stdout)["error"]
                assert active(cache, port) == v2["sha"]
                approved = install(launcher, port, cache, "--key", str(public1),
                                   "--approve-trust-change", "--json")
                assert approved.returncode == 0 and active(cache, port) == v2_alt["sha"]
                assert policy_floor(cache, port, "com.example.modtest")["sha256"] == v2_alt["sha"]
            print("  OK same-version content changes require approval")

            # --- multi-pack downgrade -----------------------------------------
            port = free_port()
            cache = root / "cache-multi"
            with ServerRun(binary, root, "multi-v2", mods["multi-v2"], public1,
                           template_v2, port):
                result = install(launcher, port, cache, "--key", str(public1), "--json")
                assert result.returncode == 0, (result.stdout, result.stderr)
                report = json.loads(result.stdout)
                assert report["packs"] == 2
                set_v2 = report["active"]
                assert active(cache, port) == set_v2
                assert policy_floor(cache, port, "com.example.multi.a")["version"] == "2.0.0"
            with ServerRun(binary, root, "multi-v1", mods["multi-v1"], public1,
                           template_v1, port):
                refused = install(launcher, port, cache, "--key", str(public1), "--json")
                assert refused.returncode == 1, (refused.stdout, refused.stderr)
                report = json.loads(refused.stdout)
                assert report["error_code"] == "downgrade_blocked", report
                assert "com.example.multi.a" in report["error"]
                assert active(cache, port) == set_v2
                assert policy_floor(cache, port, "com.example.multi.a")["version"] == "2.0.0"
                assert policy_floor(cache, port, "com.example.multi.b")["version"] == "1.0.0"
                assert not (profile_path(cache, port) / multi_a_v1["sha"]).exists()
                forced = install(launcher, port, cache, "--key", str(public1),
                                 "--approve-trust-change", "--json")
                assert forced.returncode == 1 and json.loads(forced.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) == set_v2
            print("  OK multi-pack downgrade attempts are refused without changing active or policy")

            # --- concurrent launchers are serialized per profile ---------------
            port = free_port()
            cache = root / "cache-concurrent"
            with ServerRun(binary, root, "conc-v2", mods["v2"], public1, urls["v2"], port):
                release = root / "release-concurrent"
                record = root / "concurrent-record.txt"
                env = fake_env(record)
                env["FAKE_RELEASE"] = str(release)
                command = [str(launcher), "--host", HOST, "--port", str(port),
                           "--cache", str(cache), "--accept", "--key", str(public1),
                           *fake_args(sleeper), "--json"]
                running = subprocess.Popen(command, text=True, stdout=subprocess.PIPE,
                                           stderr=subprocess.PIPE, env=env)
                try:
                    deadline = time.time() + 30
                    while not record.exists() and running.poll() is None and time.time() < deadline:
                        time.sleep(0.02)
                    assert record.exists(), running.communicate(timeout=5)
                    busy = install(launcher, port, cache, "--key", str(public1), "--json")
                    assert busy.returncode == 1, (busy.stdout, busy.stderr)
                    assert json.loads(busy.stdout).get("error_code") == "profile_busy", busy.stdout
                    assert active(cache, port) is None
                    release.write_text("go", encoding="utf-8")
                    out, err = running.communicate(timeout=30)
                    assert running.returncode == 0, (out, err)
                    assert json.loads(out)["launched"] is True
                    assert active(cache, port) == v2["sha"]
                    assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
                finally:
                    if running.poll() is None:
                        release.write_text("go", encoding="utf-8")
                        running.communicate(timeout=10)
            with ServerRun(binary, root, "conc-v1", mods["v1"], public1, urls["v1"], port):
                refused = install(launcher, port, cache, "--key", str(public1), "--json")
                assert refused.returncode == 1 and json.loads(refused.stdout)["error_code"] == "downgrade_blocked"
                assert active(cache, port) == v2["sha"]
            print("  OK concurrent launcher processes are serialized and cannot lower the floor")

            # --- interrupted activation journal recovery -----------------------
            port = free_port()
            cache = root / "cache-recovery"
            with ServerRun(binary, root, "rec-v1", mods["v1"], public1, urls["v1"], port):
                assert install(launcher, port, cache, "--key", str(public1), "--json").returncode == 0
            with ServerRun(binary, root, "rec-v2", mods["v2"], public1, urls["v2"], port):
                assert install(launcher, port, cache, "--key", str(public1), "--json").returncode == 0
            profile = profile_path(cache, port)
            policy_file = profile / ".plusmc-policy.json"
            backup = profile / ".plusmc-policy.previous"
            journal = profile / ".plusmc-activation.pending"
            backup.write_bytes(policy_file.read_bytes())
            uncommitted = json.loads(policy_file.read_text())
            uncommitted["floors"][0].update(version="9.0.0", signer="a" * 64, sha256="b" * 64)
            policy_file.write_text(json.dumps(uncommitted), encoding="utf-8")
            journal.write_text(json.dumps({"schema": 1, "new_active": "c" * 64,
                                           "had_previous": True}) + "\n", encoding="utf-8")
            recovered = launch(launcher, port, cache, "--rollback", "--key", str(public1), "--json")
            assert recovered.returncode == 0, (recovered.stdout, recovered.stderr)
            assert active(cache, port) == v1["sha"]
            assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
            assert not journal.exists() and not backup.exists()
            # A leftover journal after both writes committed keeps the new floor.
            backup.write_bytes(policy_file.read_bytes())
            journal.write_text(json.dumps({"schema": 1, "new_active": v1["sha"],
                                           "had_previous": True}) + "\n", encoding="utf-8")
            launch(launcher, port, cache, "--rollback", "--key", str(public1))
            assert not journal.exists() and not backup.exists()
            assert policy_floor(cache, port, "com.example.modtest")["version"] == "2.0.0"
            journal.write_text("{broken", encoding="utf-8")
            broken = launch(launcher, port, cache, "--rollback", "--key", str(public1))
            assert broken.returncode == 1 and "corrupt activation journal" in broken.stderr
            journal.unlink()
            print("  OK interrupted activation journals restore the old floor or finalize the committed pair")

            # --- catalog configuration, revocation and fail-closed checks -----
            port = free_port()
            cache = root / "cache-catalog"
            catalog = root / "catalog.json"
            entries = catalog_entries([v1, v2])
            sign_catalog(cli, root_key, catalog, entries)
            cat_args = ("--key", str(public1), "--catalog", str(catalog),
                        "--catalog-key", str(root_public))
            with ServerRun(binary, root, "cat-v1", mods["v1"], public1, urls["v1"], port):
                # Probe receives the same catalog configuration.
                probe = launch(launcher, port, cache, "--inspect", "--json", *cat_args)
                assert probe.returncode == 0, (probe.stdout, probe.stderr)
                offer = json.loads(probe.stdout)
                assert offer["offered"] is True and "signature" not in offer["packs"][0]
                assert active(cache, port) is None and not profile_path(cache, port).exists()
                # Missing, partial and invalid catalog configurations fail closed.
                partial = install(launcher, port, cache, "--key", str(public1),
                                  "--catalog", str(catalog), "--json")
                assert partial.returncode == 1 and "requires" in json.loads(partial.stdout)["error"]
                missing = install(launcher, port, cache, "--key", str(public1),
                                  "--catalog", str(root / "missing.json"),
                                  "--catalog-key", str(root_public), "--json")
                assert missing.returncode == 1 and "missing or invalid" in json.loads(missing.stdout)["error"]
                expired_catalog = root / "expired-catalog.json"
                sign_catalog(cli, root_key, expired_catalog, entries, expires=1)
                expired = install(launcher, port, cache, "--key", str(public1),
                                  "--catalog", str(expired_catalog),
                                  "--catalog-key", str(root_public), "--json")
                assert expired.returncode == 1 and "expired" in json.loads(expired.stdout)["error"]
                probe_expired = launch(launcher, port, cache, "--inspect", "--json",
                                       "--catalog", str(expired_catalog),
                                       "--catalog-key", str(root_public))
                assert probe_expired.returncode == 1 and "expired" in json.loads(probe_expired.stdout)["error"]
                tampered = root / "tampered-catalog.json"
                sign_catalog(cli, root_key, tampered, entries)
                tampered.write_bytes(tampered.read_bytes() + b" ")
                invalid_sig = install(launcher, port, cache, "--key", str(public1),
                                      "--catalog", str(tampered),
                                      "--catalog-key", str(root_public), "--json")
                assert invalid_sig.returncode == 1 and "signature" in json.loads(invalid_sig.stdout)["error"]
                _, wrong_root = make_key(cli, root, "wrong-root")
                wrong_key = launch(launcher, port, cache, "--inspect", "--json",
                                   "--catalog", str(catalog),
                                   "--catalog-key", str(wrong_root))
                assert wrong_key.returncode == 1 and "signature" in json.loads(wrong_key.stdout)["error"]
                allowlist = root / "allowlist-catalog.json"
                sign_catalog(cli, root_key, allowlist, catalog_entries([v2]))
                probe_denied = launch(launcher, port, cache, "--inspect", "--json",
                                      "--catalog", str(allowlist),
                                      "--catalog-key", str(root_public))
                assert probe_denied.returncode == 1 and "not authorized by catalog" in json.loads(probe_denied.stdout)["error"]
                denied = install(launcher, port, cache, "--key", str(public1),
                                 "--catalog", str(allowlist),
                                 "--catalog-key", str(root_public), "--json")
                assert denied.returncode == 1 and "not authorized by catalog" in json.loads(denied.stdout)["error"]
                revoked_archive_probe = root / "revoked-archive-probe.json"
                sign_catalog(cli, root_key, revoked_archive_probe, entries,
                             revoked_archives=[v1["sha"]])
                probe_revoked = launch(launcher, port, cache, "--inspect", "--json",
                                       "--catalog", str(revoked_archive_probe),
                                       "--catalog-key", str(root_public))
                assert probe_revoked.returncode == 1 and "revoked this archive" in json.loads(probe_revoked.stdout)["error"]
                revoked_author = root / "revoked-author-catalog.json"
                sign_catalog(cli, root_key, revoked_author, entries,
                             revoked_authors=[v1["author"]])
                probe_author = launch(launcher, port, cache, "--inspect", "--json",
                                      "--catalog", str(revoked_author),
                                      "--catalog-key", str(root_public))
                assert probe_author.returncode == 1 and "revoked this author" in json.loads(probe_author.stdout)["error"]
                refused = install(launcher, port, cache, "--key", str(public1),
                                  "--catalog", str(revoked_author),
                                  "--catalog-key", str(root_public), "--json")
                assert refused.returncode == 1 and "revoked this author" in json.loads(refused.stdout)["error"]
                assert active(cache, port) is None
                assert not profile_path(cache, port).exists() or not any(
                    profile_path(cache, port).iterdir())
                assert not (profile_path(cache, port) / ".plusmc-policy.json").exists()
                # Installing with a valid catalog records and reports the verified signer.
                installed = install(launcher, port, cache, *cat_args, "--json")
                assert installed.returncode == 0, (installed.stdout, installed.stderr)
                report = json.loads(installed.stdout)
                assert report["signer"] == v1["author"]
                assert active(cache, port) == v1["sha"]
                # Prompt install also passes catalog configuration.
                prompt_cache = root / "cache-prompt"
                prompt = launch(launcher, port, prompt_cache, "--prompt", *cat_args,
                                input_text="i\n")
                assert prompt.returncode == 0, (prompt.stdout, prompt.stderr)
                assert active(prompt_cache, port) == v1["sha"]
                prompt_expired = launch(launcher, port, root / "cache-prompt-bad", "--prompt",
                                        "--key", str(public1), "--catalog", str(expired_catalog),
                                        "--catalog-key", str(root_public), input_text="i\n")
                assert prompt_expired.returncode == 1 and "expired" in prompt_expired.stderr
            with ServerRun(binary, root, "cat-v2", mods["v2"], public1, urls["v2"], port):
                installed = install(launcher, port, cache, *cat_args, "--json")
                assert installed.returncode == 0, (installed.stdout, installed.stderr)
                assert active(cache, port) == v2["sha"]
                revoked_archive = root / "revoked-archive-catalog.json"
                sign_catalog(cli, root_key, revoked_archive, entries,
                             revoked_archives=[v1["sha"]])
                refused = launch(launcher, port, cache, "--rollback", "--key", str(public1),
                                 "--catalog", str(revoked_archive),
                                 "--catalog-key", str(root_public))
                assert refused.returncode == 1 and "revoked this archive" in refused.stderr
                assert active(cache, port) == v2["sha"]
                rollback = launch(launcher, port, cache, "--rollback", *cat_args, "--json")
                assert rollback.returncode == 0, (rollback.stdout, rollback.stderr)
                report = json.loads(rollback.stdout)
                assert report["to"] == v1["sha"] and report["signer"] == v1["author"]
                assert active(cache, port) == v1["sha"]
                # Play with the active revision re-checks the catalog and reports the signer.
                revoked = root / "revoked-play-catalog.json"
                sign_catalog(cli, root_key, revoked, entries,
                             revoked_authors=[v1["author"]])
                record = root / "play-revoked.json"
                play_refused = launch(
                    launcher, port, cache, "--accept", "--key", str(public1),
                    "--catalog", str(revoked), "--catalog-key", str(root_public),
                    *fake_args(fake), "--json", env=fake_env(record))
                assert play_refused.returncode == 1 and "revoked this author" in play_refused.stdout
                assert not record.exists() and active(cache, port) == v1["sha"]
                record = root / "play-valid.json"
                play = launch(
                    launcher, port, cache, "--accept", *cat_args, *fake_args(fake),
                    "--json", env=fake_env(record))
                assert play.returncode == 0, (play.stdout, play.stderr)
                report = json.loads(play.stdout)
                assert report["launched"] is True and report["signer"] == v1["author"]
                assert record.exists() and active(cache, port) == v2["sha"], (
                    record.exists(), active(cache, port), v2["sha"], play.stdout, play.stderr)
            print("  OK catalog signatures, expiry, allowlist, revocation, config fail-closed and signer display are enforced")
        finally:
            for server in http_servers:
                server.shutdown()
                server.server_close()
    print("launcher security: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
