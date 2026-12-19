#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The JVM bridge's plugin plan on the server's own startup path (Phase 10).

Slice 1 proved the loader through `plusmc-bridge-plan`. This test proves the
server itself consumes it: boot discovers the plugins directory, resolves the
enable order and reports every refusal in its own log, so an operator learns
about a broken plugin set from the running server, not from a side tool. There
is no JVM started in this test (no --bridge-jvm flag), so nothing is loaded or
executed — the assertions are about what boot reports and that boot continues.

Cases, each starting the real binary:
  * a good set in the default `<config-dir>/plugins` folder (no flag): the order
    is logged and no plugin is refused;
  * an explicit `--bridge-plugins` directory with a missing hard dependency: the
    refusal names the plugin and the absent dependency, the rest is still
    ordered, and the server still starts and listens;
  * a duplicate plugin name: the later jar is refused and named;
  * a corrupt jar: refused by file name, server still starts;
  * `--bridge-plugins` pointing at a file: the startup typo rule refuses to boot.

Run: bridge_startup_test.py /path/to/plusmc /path/to/data/vanilla
"""
from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path

import wire_client

TIMEOUT = 45


def make_jar(directory: Path, filename: str, manifest: str | None) -> Path:
    path = directory / filename
    with zipfile.ZipFile(path, "w") as archive:
        if manifest is not None:
            archive.writestr("plugin.yml", manifest)
        archive.writestr("com/example/Plugin.class", b"\xca\xfe\xba\xbe")
    return path


def plugin(name: str, extra: str = "") -> str:
    return f"name: {name}\nversion: 1.0\nmain: com.example.{name}\n{extra}"


class Server:
    """A running plusmc whose first log lines are collected as it boots."""

    def __init__(self, binary: Path, data: Path, config: Path, extra: list[str]) -> None:
        self.log = config / "server.log"
        args = [str(binary), "--host", "127.0.0.1", "--port", "0", "--protocol", "777",
                "--version-name", "26.3-test", "--offline-mode", "--worldgen", "42",
                "--data", str(data), "--config-dir", str(config), "--accept-eula", *extra]
        self.handle = self.log.open("w")
        self.proc = wire_client.start_process(args, stdout=self.handle, stderr=subprocess.STDOUT,
                                              text=True, cwd=config)

    def wait_for(self, needle: str, timeout: float = TIMEOUT) -> str:
        deadline = time.time() + timeout
        while time.time() < deadline:
            text = self.text()
            if needle in text:
                return text
            if self.proc.poll() is not None:
                raise AssertionError(f"plusmc exited {self.proc.returncode} before {needle!r}:\n"
                                     f"{text[-4000:]}")
            time.sleep(0.05)
        raise AssertionError(f"plusmc never logged {needle!r}:\n{self.text()[-4000:]}")

    def text(self) -> str:
        self.handle.flush()
        return self.log.read_text(errors="replace")

    def stop(self) -> str:
        text = self.text()
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
                raise AssertionError(f"plusmc did not exit after SIGTERM:\n{text[-3000:]}")
        self.handle.close()
        assert self.proc.returncode == 0, (self.proc.returncode, text[-3000:])
        return text


def boot(binary: Path, data: Path, extra: list[str], config: Path) -> Server:
    server = Server(binary, data, config, extra)
    return server


def case_good_default_directory(binary: Path, data: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp)
        plugins = config / "plugins"
        plugins.mkdir()
        # Deliberately not alphabetical once resolved: aardvark needs zebra.
        make_jar(plugins, "a.jar", plugin("aardvark", "depend: [zebra]\n"))
        make_jar(plugins, "b.jar", plugin("bee", "softdepend: [zebra]\n"))
        make_jar(plugins, "z.jar", plugin("zebra"))
        server = boot(binary, data, [], config)
        try:
            server.wait_for("listening on")
        finally:
            text = server.stop()
        # The default folder is the config directory's `plugins`, so no flag is
        # needed for a host that lays its jars out the way Bukkit does.
        assert "bridge: 3 plugin(s) in load order: zebra, aardvark, bee" in text, text[-4000:]
        assert "refusing" not in text, text[-4000:]
        print("PASS a good set in the default plugins folder is planned and logged")


def case_missing_dependency(binary: Path, data: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp)
        plugins = config / "jvm"
        plugins.mkdir()
        make_jar(plugins, "a.jar", plugin("alpha", "depend: [ghost]\n"))
        make_jar(plugins, "b.jar", plugin("bravo", "depend: [alpha]\n"))
        make_jar(plugins, "c.jar", plugin("charlie"))
        server = boot(binary, data, ["--bridge-plugins", str(plugins)], config)
        try:
            server.wait_for("listening on")
        finally:
            text = server.stop()
        assert "bridge: 1 plugin(s) in load order: charlie" in text, text[-4000:]
        assert ("bridge: refusing alpha (a.jar): requires 'ghost', which is not installed"
                in text), text[-4000:]
        assert "bridge: refusing bravo (b.jar): requires 'alpha', which was refused" in text
        assert "2 refused" in text, text[-4000:]
        print("PASS a missing hard dependency is refused by the running server, which keeps serving")


def case_duplicate_name(binary: Path, data: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp)
        plugins = config / "jvm"
        plugins.mkdir()
        make_jar(plugins, "a.jar", plugin("demo"))
        make_jar(plugins, "b.jar", plugin("DEMO"))
        server = boot(binary, data, ["--bridge-plugins", str(plugins)], config)
        try:
            server.wait_for("listening on")
        finally:
            text = server.stop()
        assert "bridge: 1 plugin(s) in load order: demo" in text, text[-4000:]
        assert "bridge: refusing DEMO (b.jar): duplicate plugin name 'DEMO'" in text, text[-4000:]
        assert "also declared by a.jar" in text, text[-4000:]
        print("PASS a duplicate plugin name is refused by the running server")


def case_corrupt_jar(binary: Path, data: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp)
        plugins = config / "jvm"
        plugins.mkdir()
        make_jar(plugins, "a.jar", plugin("alpha"))
        (plugins / "broken.jar").write_bytes(b"not a zip archive")
        server = boot(binary, data, ["--bridge-plugins", str(plugins)], config)
        try:
            server.wait_for("listening on")
        finally:
            text = server.stop()
        assert "bridge: 1 plugin(s) in load order: alpha" in text, text[-4000:]
        assert re.search(r"bridge: refusing broken\.jar: ", text), text[-4000:]
        print("PASS a corrupt jar is refused by the running server")


def case_typo_rule(binary: Path, data: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp)
        not_a_directory = config / "jvm.txt"
        not_a_directory.write_text("not a directory\n")
        server = boot(binary, data, ["--bridge-plugins", str(not_a_directory)], config)
        try:
            deadline = time.time() + TIMEOUT
            while server.proc.poll() is None and time.time() < deadline:
                time.sleep(0.05)
            assert server.proc.poll() is not None, "plusmc started with a bogus --bridge-plugins"
            text = server.text()
        finally:
            server.handle.close()
        assert server.proc.returncode != 0, server.proc.returncode
        assert "is not a directory" in text, text[-3000:]
        assert "listening on" not in text, text[-3000:]
        print("PASS a bogus --bridge-plugins directory refuses to boot")


def main() -> int:
    if len(sys.argv) < 3:
        print("usage: bridge_startup_test.py /path/to/plusmc /path/to/data/vanilla",
              file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()
    data = Path(sys.argv[2]).resolve()
    case_good_default_directory(binary, data)
    case_missing_dependency(binary, data)
    case_duplicate_name(binary, data)
    case_corrupt_jar(binary, data)
    case_typo_rule(binary, data)
    print("bridge startup plan: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
