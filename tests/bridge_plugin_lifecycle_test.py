#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end bridge-only Java lifecycle check through the server JVM host."""
from __future__ import annotations

import subprocess
import sys
import tempfile
from pathlib import Path

from bridge_startup_test import Server


def run(binary: Path, data: Path, jdk: Path, bridge: Path) -> None:
    javac = jdk / "bin" / "javac"
    jar = jdk / "bin" / "jar"
    with tempfile.TemporaryDirectory(prefix="plusmc-java-plugin-") as temporary:
        root = Path(temporary)
        source = root / "source"
        (source / "example").mkdir(parents=True)
        classes = root / "classes"
        classes.mkdir()
        plugins = root / "plugins"
        plugins.mkdir()
        config = root / "config"
        config.mkdir()

        for name, extra in (
            ("Alpha", ""),
            ("Beta", "depend: [Alpha]\n"),
        ):
            java = source / "example" / f"{name}.java"
            java.write_text(
                "package example;\n"
                "import org.plusmc.bridge.api.PluginEntrypoint;\n"
                "import java.util.ServiceLoader;\n"
                f"public final class {name} implements PluginEntrypoint {{\n"
                f"  public {name}() {{ verify(\"constructor\"); }}\n"
                "  private void verify(String stage) {\n"
                "    ClassLoader context = Thread.currentThread().getContextClassLoader();\n"
                "    if (context != getClass().getClassLoader()\n"
                "        || context.getResource(\"plugin-marker.txt\") == null)\n"
                "      throw new IllegalStateException(\"plugin TCCL/resource unavailable\");\n"
                f'    if (ServiceLoader.load(Runnable.class).stream().noneMatch(p -> p.type().getName().equals("example.{name}Service")))\n'
                "      throw new IllegalStateException(\"plugin ServiceLoader provider unavailable\");\n"
                f'    System.out.println("fixture:{name}:context:" + stage);\n'
                "  }\n"
                '  public void onLoad() { verify("onLoad"); }\n'
                '  public void onEnable() { verify("onEnable"); }\n'
                '  public void onDisable() { verify("onDisable"); }\n'
                "}\n"
            )
            provider = source / "example" / f"{name}Service.java"
            provider.write_text(
                "package example;\n"
                f"public final class {name}Service implements Runnable {{\n"
                "  public void run() {}\n"
                "}\n"
            )
        subprocess.run([str(javac), "--release", "21", "-cp", str(bridge), "-d",
                        str(classes), *map(str, sorted((source / "example").glob("*.java")))],
                       check=True, capture_output=True, text=True)
        for name, extra in (
            ("Alpha", ""),
            ("Beta", "depend: [Alpha]\n"),
        ):
            plugin_root = root / f"jar-{name}"
            plugin_root.mkdir()
            manifest = plugin_root / "plugin.yml"
            manifest.write_text(
                f"name: {name}\nversion: 1.0\nmain: example.{name}\n{extra}"
            )
            (plugin_root / "plugin-marker.txt").write_text(f"{name} private resource\n")
            service = plugin_root / "META-INF" / "services" / "java.lang.Runnable"
            service.parent.mkdir(parents=True)
            service.write_text(f"example.{name}Service\n")
            archive = plugins / f"{name.lower()}.jar"
            subprocess.run([str(jar), "--create", "--file", str(archive),
                            "-C", str(classes), f"example/{name}.class",
                            "-C", str(classes), f"example/{name}Service.class",
                            "-C", str(plugin_root), "plugin.yml",
                            "-C", str(plugin_root), "plugin-marker.txt",
                            "-C", str(plugin_root), "META-INF/services/java.lang.Runnable"],
                           check=True, capture_output=True, text=True)

        server = Server(binary, data, config, [
            "--bridge-jvm", str(jdk),
            "--bridge-classpath", str(bridge),
            "--bridge-plugins", str(plugins),
        ])
        try:
            server.wait_for("listening on")
        finally:
            server.stop()
        # Server.stop() reads just before SIGTERM, so collect the shutdown
        # callbacks after the process has joined.
        text = server.log.read_text(errors="replace")
        markers = [
            "fixture:Alpha:context:constructor",
            "fixture:Beta:context:constructor",
            "fixture:Alpha:context:onLoad",
            "fixture:Beta:context:onLoad",
            "fixture:Alpha:context:onEnable",
            "fixture:Beta:context:onEnable",
            "bridge: Alpha ENABLED:",
            "bridge: Beta ENABLED:",
            "fixture:Beta:context:onDisable",
            "fixture:Alpha:context:onDisable",
            "bridge: JVM stopped",
        ]
        positions = [text.find(marker) for marker in markers]
        assert all(position >= 0 for position in positions), text[-5000:]
        assert positions == sorted(positions), text[-5000:]
        assert "could not hand plugin plan to Java" not in text, text[-5000:]
        print("PASS server accepts ENABLED results and runs ordered lifecycle callbacks")


def main() -> None:
    if len(sys.argv) != 5:
        raise SystemExit("bridge_plugin_lifecycle_test.py <plusmc> <data> <jdk> <bridge.jar>")
    run(*(Path(argument).resolve() for argument in sys.argv[1:]))


if __name__ == "__main__":
    main()
