#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Real server lifecycle gate for Phase 10's opt-in embedded JVM host.

Run: bridge_jvm_startup_test.py <plusmc> <vanilla-data> <jdk-home> <bridge.jar>
This proves the JVM bootstrap, not Bukkit/Paper plugin execution.
"""
from __future__ import annotations

import subprocess
import shutil
import sys
import tempfile
import zipfile
from pathlib import Path

from bridge_startup_test import Server, TIMEOUT, make_jar, plugin
from bridge_jvm_test import fixture

READY = "bridge: JVM ready (plusmc-bridge:server-start)"
STOPPED = "bridge: JVM stopped"


def running(binary: Path, data: Path, jdk: Path, bridge: Path, *, default: bool) -> None:
    with tempfile.TemporaryDirectory(prefix="plusmc-jvm-boot-") as temporary:
        extra = ["--bridge-jvm", str(jdk)]
        if not default:
            extra += ["--bridge-classpath", str(bridge)]
        server = Server(binary, data, Path(temporary), extra)
        try:
            server.wait_for("listening on")
            assert READY in server.text(), server.text()[-4000:]
        finally:
            server.stop()
        # Server.stop() returns the pre-SIGTERM log; read again after it joins
        # to observe the actual JVM destruction during server shutdown.
        text = server.log.read_text(errors="replace")
        assert STOPPED in text, text[-4000:]
        assert text.index(READY) < text.index("listening on") < text.index(STOPPED), text[-4000:]
        print(f"PASS server JVM starts before listener and stops cleanly (default={default})")


def plan_handoff(binary: Path, data: Path, jdk: Path, bridge: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="plusmc-jvm-plan-") as temporary:
        root = Path(temporary)
        config = root / "config"
        config.mkdir()
        plugins = root / "plugins"
        plugins.mkdir()
        # The Paper manifest is first by filename but its hard dependency puts
        # it before the Bukkit-format plugin in the resolved enable plan.
        with zipfile.ZipFile(plugins / "a-paper.jar", "w") as archive:
            archive.writestr("paper-plugin.yml", "name: paper-entry\nversion: 2.0\n"
                             "main: example.PaperEntry\napi-version: '1.21'\n")
        make_jar(plugins, "z-bukkit.jar", plugin("bukkit-entry", "depend: [paper-entry]\n"))
        server = Server(binary, data, config,
                        ["--bridge-jvm", str(jdk), "--bridge-classpath", str(bridge),
                         "--bridge-plugins", str(plugins)])
        try:
            server.wait_for("listening on")
        finally:
            text = server.stop()
        assert "bridge: 2 plugin(s) in load order: paper-entry, bukkit-entry" in text, text[-4000:]
        assert ("bridge: paper-entry NOT_ENABLED: paper-plugin.yml detected; Paper plugin "
                "bootstrap and Bukkit/Paper APIs are not implemented" in text), text[-4000:]
        assert ("bridge: bukkit-entry FAILED: ClassNotFoundException: com.example.bukkit-entry"
                in text), text[-4000:]
        assert text.index("bridge: paper-entry NOT_ENABLED") < text.index("bridge: bukkit-entry FAILED"), text[-4000:]
        assert "bridge-only lifecycle may run for PluginEntrypoint classes" in text
        assert "ordinary Paper plugin compatibility are not implemented" in text
        print("PASS server hands the dependency-ordered Paper/Bukkit plan to Java and reports invalid JARs")


def refused(binary: Path, data: Path, config: Path, extra: list[str], needle: str) -> None:
    server = Server(binary, data, config, extra)
    try:
        try:
            server.proc.wait(timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            server.proc.kill()
            server.proc.wait()
            raise AssertionError(f"invalid JVM configuration did not exit:\n{server.text()[-4000:]}")
        text = server.text()
        assert server.proc.returncode != 0, text[-4000:]
        assert needle in text, text[-4000:]
        assert "listening on" not in text, text[-4000:]
    finally:
        server.handle.close()


def shutdown_failure(binary: Path, data: Path, jdk: Path, root: Path) -> None:
    archive = fixture(root, "shutdown-throws", jdk / "bin" / "javac", jdk / "bin" / "jar",
                      shutdown='throw new IllegalStateException("fixture-shutdown-failure");')
    config = root / "shutdown-config"
    config.mkdir()
    server = Server(binary, data, config, ["--bridge-jvm", str(jdk),
                                          "--bridge-classpath", str(archive)])
    try:
        server.wait_for("listening on")
        server.proc.terminate()
        try:
            server.proc.wait(timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            server.proc.kill()
            server.proc.wait()
            raise AssertionError("Java shutdown exception prevented server termination")
        text = server.text()
        assert server.proc.returncode != 0, text[-4000:]
        assert "bridge: JVM shutdown failed:" in text, text[-4000:]
        assert "fixture-shutdown-failure" in text, text[-4000:]
        assert STOPPED not in text, text[-4000:]
    finally:
        if server.proc.poll() is None:
            server.proc.kill()
            server.proc.wait()
        server.handle.close()
    print("PASS server reports Java shutdown failure and exits with failure")


def main() -> None:
    if len(sys.argv) != 5:
        raise SystemExit(__doc__)
    binary, data, jdk, bridge = (Path(arg).resolve() for arg in sys.argv[1:])
    running(binary, data, jdk, bridge, default=False)
    plan_handoff(binary, data, jdk, bridge)
    with tempfile.TemporaryDirectory(prefix="plusmc-jvm-relocated-") as temporary:
        destination = Path(temporary)
        moved_binary = destination / binary.name
        moved_bridge = destination / "plusmc-bridge.jar"
        shutil.copy2(binary, moved_binary)
        shutil.copy2(bridge, moved_bridge)
        # running() launches from its distinct config directory. Both the
        # executable's original build directory and cwd differ from this jar.
        running(moved_binary, data, jdk, moved_bridge, default=True)
        # The original build jar still exists, so a successful copied launch
        # alone could accidentally use the compile-time fallback. Replacing
        # only the sibling must fail, proving that relocation takes priority.
        with zipfile.ZipFile(moved_bridge, "w") as archive:
            archive.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\n")
        relocated_config = destination / "missing-bootstrap-config"
        relocated_config.mkdir()
        refused(moved_binary, data, relocated_config,
                ["--bridge-jvm", str(jdk)], "Bootstrap")
        print("PASS relocated sibling jar takes priority over original build fallback")
    with tempfile.TemporaryDirectory(prefix="plusmc-jvm-refuse-") as temporary:
        root = Path(temporary)
        config = root / "config"
        config.mkdir()
        refused(binary, data, config,
                ["--bridge-jvm", str(root / "missing-jdk"), "--bridge-classpath", str(bridge)],
                "is not a directory")
        print("PASS invalid JDK refuses startup before listener")
        empty = root / "missing-bootstrap.jar"
        with zipfile.ZipFile(empty, "w") as archive:
            archive.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\n")
        refused(binary, data, config,
                ["--bridge-jvm", str(jdk), "--bridge-classpath", str(empty)], "Bootstrap")
        print("PASS absent Java bootstrap refuses startup before listener")
        # Validate the shared flag contract without creating a world or a JVM.
        (config / "eula.txt").write_text("eula=true\n")
        before = sorted(path.name for path in config.iterdir())
        proc = subprocess.run(
            [str(binary), "--validate-config", "--config-dir", str(config), "--data", str(data),
             "--bridge-classpath", str(bridge)], text=True, capture_output=True, timeout=TIMEOUT)
        text = proc.stdout + proc.stderr
        assert proc.returncode != 0, text
        assert "--bridge-classpath requires --bridge-jvm" in text, text[-4000:]
        assert READY not in text, text[-4000:]
        assert sorted(path.name for path in config.iterdir()) == before
        print("PASS validator refuses classpath without JVM and has no startup effects")
        proc = subprocess.run(
            [str(binary), "--validate-config", "--config-dir", str(config), "--data", str(data),
             "--bridge-jvm", str(jdk), "--bridge-classpath", str(bridge)],
            text=True, capture_output=True, timeout=TIMEOUT)
        text = proc.stdout + proc.stderr
        assert proc.returncode == 0, text[-4000:]
        assert "config: ok" in text, text[-4000:]
        assert READY not in text and STOPPED not in text, text[-4000:]
        assert sorted(path.name for path in config.iterdir()) == before
        print("PASS validator accepts JVM paths without creating JVM or files")
        shutdown_failure(binary, data, jdk, root)


if __name__ == "__main__":
    main()
