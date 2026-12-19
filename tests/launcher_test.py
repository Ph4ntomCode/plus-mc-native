#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 13B: the launcher core against a real server and a real archive
(docs/PHASE13.md §2).

The launcher is driven the way a script or a future UI would drive it:

  * it probes a real server over the login-plugin channel, parses the manifest
    the server built from a package it verified, and installs nothing without
    --accept;
  * with --accept it downloads the archive from a real HTTP server, checks the
    size and SHA-256 the manifest declared, verifies the package signature with
    the 13A preflight, extracts atomically into a per-`host:port` profile, and
    removes the archive;
  * a second run is a cache hit and makes no HTTP request;
  * a server serving different bytes than its manifest is refused and writes
    nothing — no profile directory, no partial directory, no archive;
  * a required pack the probe declines is a server-side disconnect with a
    readable reason;
  * a probe to a server without --mods-url installs nothing and says so.

Usage: launcher_test.py <plusmc-mod> <greeter-module> <plusmc> <plusmc-launch>
"""
from __future__ import annotations

import http.server
import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mod_package_test import host_target, make_key, make_package, manifest_for, run, verify  # noqa: E402
import wire_client as wire  # noqa: E402

HOST = "127.0.0.1"
DATA = Path(__file__).resolve().parent.parent / "data" / "vanilla"


class CountingHandler(http.server.SimpleHTTPRequestHandler):
    requests: list[str] = []

    def do_GET(self):  # noqa: N802 (http.server's spelling)
        CountingHandler.requests.append(self.path)
        super().do_GET()

    def log_message(self, *args):  # keep the test output readable
        pass


def serve(directory: Path) -> tuple[http.server.ThreadingHTTPServer, int]:
    handler = lambda *args, **kwargs: CountingHandler(*args, directory=str(directory), **kwargs)
    server = http.server.ThreadingHTTPServer((HOST, 0), handler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, server.server_address[1]


def start_server(binary: Path, config: Path, mods: Path | None, public_key: Path | None,
                 *extra: str, port: int = 0, data: Path | None = None) -> tuple[subprocess.Popen, Path]:
    config.mkdir(parents=True, exist_ok=True)
    log = config / "server.log"
    handle = log.open("w")
    command = [str(binary), "--host", HOST, "--port", str(port), "--protocol", "777",
               "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
               "--view-distance", "1", "--data", str(data if data is not None else DATA),
               "--config-dir", str(config), "--accept-eula"]
    if mods is not None:
        command += ["--mods", str(mods)]
    if public_key is not None:
        command += ["--mod-key", str(public_key)]
    command += list(extra)
    proc = wire.start_process(command, stdout=handle, stderr=subprocess.STDOUT, text=True,
                              cwd=config)
    return proc, log


def wait_listening(proc: subprocess.Popen, log: Path) -> int:
    deadline = time.time() + 60
    while time.time() < deadline:
        text = log.read_text(errors="replace")
        match = re.search(r"listening on [\d.]+:(\d+)", text)
        if match:
            return int(match.group(1))
        if proc.poll() is not None:
            raise AssertionError(f"plusmc exited {proc.returncode}:\n{text[-3000:]}")
        time.sleep(0.05)
    raise AssertionError("plusmc did not report a listening port")


def stop_server(proc: subprocess.Popen) -> int:
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise AssertionError("plusmc did not exit after SIGTERM")
    return proc.returncode


def launch(launcher: Path, port: int, cache: Path, *extra: str, input_text: str | None = None,
           env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(launcher), "--host", HOST, "--port", str(port), "--cache", str(cache), *extra],
        text=True, capture_output=True, timeout=180, input=input_text, env=env)


def client_pack(cli: Path, package: Path, public: Path) -> Path:
    output = package.with_suffix(".pmcpack")
    run([cli, "client-pack", package, "--key", public, "--out", output])
    verify(cli, output, "--client", "--key", public, "--host", "foreign-client")
    with zipfile.ZipFile(package) as source, zipfile.ZipFile(output) as export:
        client = json.loads(source.read("mod.json")).get("client", {})
        expected = {"mod.json", "mod.sig", *(a["path"] for a in client.get("assets", []))}
        if "module" in client:
            expected.add(client["module"]["path"])
        assert sorted(expected) == export.namelist(), export.namelist()
        for name in expected:
            assert source.read(name) == export.read(name), name
    return output


def main() -> int:
    if len(sys.argv) not in (5, 6):
        print("usage: launcher_test.py <plusmc-mod> <greeter-module> <plusmc> <plusmc-launch> "
              "[plusmc-client]",
              file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    greeter = Path(sys.argv[2]).resolve()
    binary = Path(sys.argv[3]).resolve()
    launcher = Path(sys.argv[4]).resolve()
    client = Path(sys.argv[5]).resolve() if len(sys.argv) == 6 else None

    host = host_target(cli)
    if not host or host == "unsupported":
        raise AssertionError(f"no supported host target: {host!r}")

    with tempfile.TemporaryDirectory(prefix="plusmc-launcher-") as temporary:
        root = Path(temporary)
        private, public = make_key(cli, root, "author")
        module_bytes = greeter.read_bytes()
        module_path = f"server/{host}/{greeter.name}"
        asset = b"frost colours"
        asset_path = "assets/frost/palette.txt"
        descriptor = {"assets": [{"path": asset_path, "size": len(asset),
                                   "sha256": hashlib.sha256(asset).hexdigest()}]}
        package = make_package(cli, root, manifest=manifest_for(host, module_path, module_bytes,
                                                                client=descriptor),
                               extra_entries={asset_path: asset, "assets/private": b"server only"},
                               module_path=module_path, module_bytes=module_bytes,
                               private_key=private)
        served = root / "served"
        served.mkdir()
        exported = client_pack(cli, package, public)
        served_pack = served / "addon.pmcmod"
        run([cli, "client-pack", package, "--key", public, "--out", served_pack])
        assert exported.read_bytes() == served_pack.read_bytes()
        run([cli, "client-pack", package, "--key", public, "--out", exported], expect=2)
        verify(cli, package, "--client", "--key", public, expect=1)
        verify(cli, exported, "--key", public, expect=1)
        _, wrong = make_key(cli, root, "wrong-client")
        verify(cli, exported, "--client", "--key", wrong, expect=1)
        damaged = root / "bad.pmcpack"
        for case in ("extra", "missing", "altered", "unsigned", "repacked"):
            with zipfile.ZipFile(exported) as source, zipfile.ZipFile(damaged, "w") as out:
                for name in source.namelist():
                    if ((case == "missing" and name == asset_path) or
                            (case == "unsigned" and name == "mod.sig")):
                        continue
                    data = source.read(name)
                    out.writestr(name, b"X" * len(data) if case == "altered" and name == asset_path else data)
                if case == "extra":
                    out.writestr(module_path, module_bytes)
                if case == "repacked":
                    out.comment = b"unexpected bytes"
            verify(cli, damaged, "--client", "--key", public, "--allow-unsigned", expect=1)
        disguised = dict(path=asset_path, size=len(module_bytes), sha256=hashlib.sha256(module_bytes).hexdigest())
        unsafe = make_package(cli, root, manifest=manifest_for(host, module_path, module_bytes,
                              client={"assets": [disguised]}), module_path=module_path,
                              module_bytes=module_bytes, private_key=private, package_name="unsafe.pmcmod",
                              extra_entries={asset_path: module_bytes})
        run([cli, "client-pack", unsafe, "--key", public, "--out", root / "unsafe.pmcpack"], expect=1)
        assert not (root / "unsafe.pmcpack").exists()
        print("  OK deterministic client-only exports preserve signed assets and reject server payloads")
        httpd, http_port = serve(served)
        url = f"http://{HOST}:{http_port}/addon.pmcmod"
        archive_sha = __import__("hashlib").sha256((served / "addon.pmcmod").read_bytes()).hexdigest()

        mods = root / "mods"
        mods.mkdir()
        shutil.copyfile(package, mods / "addon.pmcmod")

        try:
            # --- listing only ------------------------------------------------
            config = root / "cfg"
            proc, log = start_server(binary, config, mods, public, "--mods-url", url)
            try:
                port = wait_listening(proc, log)
                cache = root / "cache"
                listed = launch(launcher, port, cache, "--json", "--key", str(public))
                assert listed.returncode == 0, listed.stderr
                report = json.loads(listed.stdout)
                assert report["offered"] is True and report["required"] is False, report
                pack = report["packs"][0]
                assert pack["id"] == "com.example.modtest" and pack["version"] == "1.0.0", pack
                assert pack["sha256"] == report["revision"] == archive_sha, (pack, archive_sha)
                CountingHandler.requests.clear()
                changed = launch(launcher, port, cache, "--accept", "--key", str(public),
                                 "--expect-revision", "0" * 64, "--json")
                assert changed.returncode == 1 and "offer changed" in json.loads(changed.stdout)["error"]
                assert not CountingHandler.requests
                assert not cache.exists() or not any(cache.iterdir()), "listed run installed something"
                print("  OK probe lists the pack and installs nothing without --accept")

                # --- install -------------------------------------------------
                CountingHandler.requests.clear()
                installed = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert installed.returncode == 0, installed.stderr
                assert "Installed 1 pack(s) for " in installed.stdout, installed.stdout
                profile = cache / f"{HOST}_{port}" / archive_sha
                assert not (profile / "+mc-plugin.toml").exists() and not (profile / "server").exists()
                assert not (profile / "assets/private").exists()
                assert (profile / "mod.json").is_file(), profile
                assert (profile / ".plusmc-installed").read_text().strip() == archive_sha
                assert (cache / f"{HOST}_{port}" / "active").read_text().strip() == archive_sha
                leftovers = [p.name for p in (cache / f"{HOST}_{port}").iterdir()
                             if p.name not in (archive_sha, "active", ".plusmc-policy.json")]
                assert not leftovers, leftovers
                assert CountingHandler.requests == ["/addon.pmcmod"], CountingHandler.requests
                print("  OK --accept downloads, verifies and installs into the per-server profile")

                # --- cache hit -------------------------------------------------
                CountingHandler.requests.clear()
                again = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert again.returncode == 0, again.stderr
                assert "Already installed" in again.stdout, again.stdout
                assert CountingHandler.requests == [], CountingHandler.requests
                print("  OK a second run is a cache hit and downloads nothing")

                # A marker is only a cache hint. If it no longer records the
                # advertised archive digest, verify and extract the package
                # again instead of trusting the damaged installed tree.
                (profile / ".plusmc-installed").write_text("stale\n", encoding="ascii")
                CountingHandler.requests.clear()
                repaired = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert repaired.returncode == 0, repaired.stderr
                assert CountingHandler.requests == ["/addon.pmcmod"], CountingHandler.requests
                assert (profile / ".plusmc-installed").read_text().strip() == archive_sha
                print("  OK a cache revision with a stale digest marker is reverified")

                # A valid marker must not hide corruption or files injected
                # into the extracted tree. Each case fetches the signed
                # archive again and replaces the whole damaged revision.
                cached_asset = profile / asset_path
                original_asset = cached_asset.read_bytes()
                corruptions = (
                    ("modified asset", lambda: cached_asset.write_bytes(original_asset + b"bad")),
                    ("missing asset", lambda: cached_asset.unlink()),
                    ("unexpected file", lambda: (profile / "unexpected.txt").write_text(
                        "contamination", encoding="utf-8")),
                )
                for label, corrupt in corruptions:
                    corrupt()
                    CountingHandler.requests.clear()
                    repaired = launch(launcher, port, cache, "--accept", "--key", str(public))
                    assert repaired.returncode == 0, (label, repaired.stdout, repaired.stderr)
                    assert CountingHandler.requests == ["/addon.pmcmod"], (
                        label, CountingHandler.requests)
                    assert cached_asset.read_bytes() == original_asset, label
                    assert not (profile / "unexpected.txt").exists(), label
                    print(f"  OK cache integrity repairs {label}")
            finally:
                assert stop_server(proc) == 0

            # --- multiple packages via a hash URL template --------------------
            second_root = root / "second-package"
            second_root.mkdir()
            second_package = make_package(
                cli, second_root,
                manifest=manifest_for(host, module_path, module_bytes,
                                      id="com.example.modtest.extra", version="2.0.0"),
                module_path=module_path, module_bytes=module_bytes, private_key=private,
                package_name="extra.pmcmod")
            second_client = client_pack(cli, second_package, public)
            second_sha = hashlib.sha256(second_client.read_bytes()).hexdigest()
            template_served = root / "template-served"
            template_served.mkdir()
            shutil.copyfile(served / "addon.pmcmod", template_served / f"{archive_sha}.pmcmod")
            shutil.copyfile(second_client, template_served / f"{second_sha}.pmcmod")
            template_httpd, template_port = serve(template_served)
            template_mods = root / "template-mods"
            template_mods.mkdir()
            shutil.copyfile(package, template_mods / "first.pmcmod")
            shutil.copyfile(second_package, template_mods / "second.pmcmod")
            config = root / "cfg-multiple"
            proc, log = start_server(
                binary, config, template_mods, public, "--mods-url",
                f"http://{HOST}:{template_port}/{{sha256}}.pmcmod")
            try:
                port = wait_listening(proc, log)
                multi_cache = root / "cache-multiple"
                CountingHandler.requests.clear()
                offer = launch(launcher, port, multi_cache, "--inspect", "--json")
                assert offer.returncode == 0 and not CountingHandler.requests, offer
                offered = json.loads(offer.stdout)
                revision = hashlib.sha256("".join(pack["sha256"] + "\n" for pack in offered["packs"]).encode()).hexdigest()
                assert offered["revision"] == revision
                member = template_served / (offered["packs"][1]["sha256"] + ".pmcmod")
                original = member.read_bytes()
                member.write_bytes(b"incomplete")
                failed = launch(launcher, port, multi_cache, "--accept", "--key", str(public), "--json")
                assert failed.returncode == 1 and len(CountingHandler.requests) == 2, failed
                assert not any((multi_cache / f"{HOST}_{port}").iterdir())
                member.write_bytes(original)
                print("  OK failure on the second archive leaves no selection or staged files")
                CountingHandler.requests.clear()
                installed = launch(launcher, port, multi_cache, "--accept", "--key", str(public),
                                   "--expect-revision", revision, "--json")
                assert installed.returncode == 0, installed.stderr
                report = json.loads(installed.stdout)
                assert report["packs"] == 2 and report["active"] == revision, report
                assert set(CountingHandler.requests) == {f"/{archive_sha}.pmcmod", f"/{second_sha}.pmcmod"}, CountingHandler.requests
                assert len(CountingHandler.requests) == 2, CountingHandler.requests
                profile = multi_cache / f"{HOST}_{port}"
                active = profile / report["active"]
                assert (active / ".plusmc-installed").is_file(), active
                assert sorted(p.name for p in (active / "packages").iterdir()) == sorted([archive_sha, second_sha])
                assert (active / "manifest.json").is_file()
                assert sorted(p.name for p in profile.iterdir()) == sorted(
                    [report["active"], "active", ".plusmc-policy.json"])
                CountingHandler.requests.clear()
                cached = launch(launcher, port, multi_cache, "--accept", "--key", str(public), "--json")
                assert cached.returncode == 0, cached.stderr
                assert json.loads(cached.stdout)["already"] is True, cached.stdout
                assert CountingHandler.requests == [], CountingHandler.requests
                print("  OK --accept downloads and activates every package from a {sha256} URL template")
                root_key, root_public = make_key(cli, root, "set-root")
                author = verify(cli, package, "--key", public).stdout.split("author sha256: ")[1].splitlines()[0]
                catalog = root / "set-catalog.json"
                policy = ("--accept", "--key", str(public), "--catalog", str(catalog),
                          "--catalog-key", str(root_public))
                listings = [dict(id="com.example.modtest", version="1.0.0", author=author, sha256=archive_sha),
                            dict(id="com.example.modtest.extra", version="2.0.0", author=author, sha256=second_sha)]
                for revoked in ([], [second_sha]):
                    catalog.write_text(json.dumps(dict(schema=1, expires=4102444800, packages=listings,
                                                       revoked_authors=[], revoked_archives=revoked)))
                    run([cli, "sign", "--key", root_key, "--in", catalog, "--out", str(catalog) + ".sig"])
                    result = launch(launcher, port, multi_cache, *policy)
                    if revoked:
                        assert result.returncode != 0 and "revoked this archive" in result.stderr, result
                    else:
                        assert result.returncode == 0 and "Already installed" in result.stdout, result
                        assert not CountingHandler.requests, CountingHandler.requests
                    assert (profile / "active").read_text().strip() == report["active"]
                    assert sorted(p.name for p in profile.iterdir()) == sorted(
                        [report["active"], "active", ".plusmc-policy.json"])
                print("  OK revocation of one cached member refuses the entire set without partial activation")
            finally:
                assert stop_server(proc) == 0
                template_httpd.shutdown()

            # --- a server that serves different bytes --------------------------
            tampered_dir = root / "tampered"
            tampered_dir.mkdir()
            (tampered_dir / "addon.pmcmod").write_bytes(b"not the archive the manifest names")
            tamper_httpd, tamper_port = serve(tampered_dir)
            config = root / "cfg-tampered"
            proc, log = start_server(binary, config, mods, public, "--mods-url",
                                     f"http://{HOST}:{tamper_port}/addon.pmcmod")
            try:
                port = wait_listening(proc, log)
                cache = root / "cache-tampered"
                refused = launch(launcher, port, cache, "--accept", "--key", str(public))
                assert refused.returncode == 1, (refused.returncode, refused.stdout, refused.stderr)
                combined = refused.stdout + refused.stderr
                assert "does not match the manifest's sha256" in combined or "bytes, the manifest" in combined, combined
                assert not cache.exists() or not any(cache.iterdir()), [
                    str(p) for p in cache.rglob("*")] if cache.exists() else []
                print("  OK a server serving different bytes is refused and leaves nothing behind")
            finally:
                assert stop_server(proc) == 0
                tamper_httpd.shutdown()

            # --- required pack, probe declines ---------------------------------
            config = root / "cfg-required"
            proc, log = start_server(binary, config, mods, public, "--mods-url", url,
                                     "--mods-required")
            try:
                port = wait_listening(proc, log)
                CountingHandler.requests.clear()
                inspected = launch(launcher, port, root / "cache-required", "--inspect", "--json")
                assert inspected.returncode == 0 and json.loads(inspected.stdout)["required"], inspected
                assert not CountingHandler.requests and not (root / "cache-required").exists()
                kicked = launch(launcher, port, root / "cache-required")
                assert kicked.returncode == 1, (kicked.returncode, kicked.stdout)
                assert "requires its content pack" in (kicked.stdout + kicked.stderr)
                print("  OK a required pack the probe declines is a readable disconnect")
            finally:
                assert stop_server(proc) == 0

            # --- server with no pack published ---------------------------------
            config = root / "cfg-none"
            proc, log = start_server(binary, config, None, None)
            try:
                port = wait_listening(proc, log)
                nothing = launch(launcher, port, root / "cache-none", "--accept")
                assert nothing.returncode == 0, nothing.stderr
                assert "publishes no content pack" in nothing.stdout, nothing.stdout
                print("  OK a server with no pack is reported, not installed")
            finally:
                assert stop_server(proc) == 0
        finally:
            httpd.shutdown()

    print("launcher: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
