#!/usr/bin/env python3
"""Exercise the bridge's actual class-loader/thread/lifecycle contract.

Usage: bridge_java_test.py <javac> <java> <bridge.jar>
No server, game data, network, or third-party Java dependencies are needed.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile


HARNESS = r"""
import java.net.URLClassLoader;
import java.util.concurrent.atomic.AtomicReference;
import org.plusmc.bridge.Bootstrap;

public final class BridgeJavaTest {
    @FunctionalInterface
    interface Action { void run() throws Exception; }

    static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    static void rejects(Class<? extends Throwable> expected, Action action) throws Exception {
        try {
            action.run();
        } catch (Throwable failure) {
            if (expected.isInstance(failure)) return;
            throw new AssertionError("Expected " + expected + ", got " + failure, failure);
        }
        throw new AssertionError("Expected " + expected.getName());
    }

    static void wrongThread(Action action) throws Exception {
        var result = new AtomicReference<Throwable>();
        Thread worker = new Thread(() -> {
            try {
                rejects(IllegalStateException.class, action);
            } catch (Throwable failure) {
                result.set(failure);
            }
        });
        worker.setDaemon(true);
        worker.start();
        worker.join(5000);
        check(!worker.isAlive(), "Wrong-thread call hung");
        if (result.get() != null) throw new AssertionError(result.get());
    }

    static Object recordValue(Object record, String accessor) throws Exception {
        var method = record.getClass().getDeclaredMethod(accessor);
        method.setAccessible(true);
        return method.invoke(record);
    }

    public static void main(String[] args) throws Exception {
        ClassLoader original = Thread.currentThread().getContextClassLoader();
        rejects(IllegalStateException.class, () -> Bootstrap.ping("before"));
        rejects(IllegalStateException.class, () -> Bootstrap.planPlugins(
                new String[0], new String[0], new String[0], new String[0], new boolean[0]));
        Bootstrap.shutdown();

        if (args[0].equals("missing")) {
            for (int attempt = 0; attempt < 2; attempt++) {
                rejects(ClassNotFoundException.class, Bootstrap::start);
                check(Thread.currentThread().getContextClassLoader() == original,
                        "Failed start did not restore context class loader");
                rejects(IllegalStateException.class, () -> Bootstrap.ping("failed"));
                Bootstrap.shutdown();
            }
            return;
        }

        Bootstrap.start();
        if (args[0].equals("descriptor")) {
            String[] descriptor = Bootstrap.planPlugins(new String[] {"Descriptor"},
                    new String[] {"1"}, new String[] {"fixture.DescriptorPlugin"},
                    new String[] {args[1]}, new boolean[] {false});
            check(descriptor[1].equals("NOT_ENABLED")
                    && descriptor[2].contains("org/bukkit/Player"),
                    "Bukkit API types in array/generic descriptors were not detected: "
                            + descriptor[2]);
            Bootstrap.shutdown();
            return;
        }
        if (args[0].equals("manifest") || args[0].equals("index")
                || args[0].equals("oversize-manifest") || args[0].equals("truncated-class")
                || args[0].equals("unsupported-version") || args[0].equals("malformed-mutf8")) {
            String mainClass = args[0].equals("malformed-mutf8")
                    ? "fixture.BridgePlugin" : "fixture.NonInitializingPlugin";
            String[] manifestResult = Bootstrap.planPlugins(
                    new String[] {"Manifest"}, new String[] {"1"},
                    new String[] {mainClass}, new String[] {args[1]},
                    new boolean[] {false});
            String expected = args[0].equals("manifest")
                    ? "manifest Class-Path is not supported"
                    : args[0].equals("index") ? "indexes are not supported"
                    : args[0].equals("oversize-manifest") ? "manifest exceeds 1 MiB"
                    : args[0].equals("truncated-class") ? "truncated plugin main class"
                    : args[0].equals("unsupported-version") ? "unsupported plugin main class version"
                    : "invalid modified UTF-8";
            check(manifestResult[0].equals("Manifest") && manifestResult[1].equals("FAILED")
                    && manifestResult[2].contains(expected),
                    "Unsafe plugin archive metadata was not refused");
            Bootstrap.shutdown();
            return;
        }
        ClassLoader isolated = Thread.currentThread().getContextClassLoader();
        check(isolated instanceof URLClassLoader, "Missing bridge URLClassLoader");
        check(isolated != original, "Runtime reused system class loader");
        check(isolated.getParent() == ClassLoader.getPlatformClassLoader(),
                "Bridge loader can see application classes through its parent");
        Class<?> runtime = Class.forName("org.plusmc.bridge.BridgeRuntime", false, isolated);
        check(runtime.getClassLoader() == isolated, "Runtime escaped isolated loader");
        check(runtime != Class.forName("org.plusmc.bridge.BridgeRuntime"),
                "Runtime resolved to system-loader class");
        rejects(ClassNotFoundException.class, () -> isolated.loadClass("BridgeJavaTest"));
        for (String input : new String[] {"", "ready", "snowman \u2603", "nul\u0000value"}) {
            check(Bootstrap.ping(input).equals("plusmc-bridge:" + input), "Wrong Java reply");
        }
        rejects(NullPointerException.class, () -> Bootstrap.ping(null));
        check(Bootstrap.ping("after-exception").equals("plusmc-bridge:after-exception"),
                "Java exception poisoned later calls");
        rejects(IllegalArgumentException.class, () -> Bootstrap.planPlugins(
                new String[] {"Beta"}, new String[0], new String[] {"example.Beta"},
                new String[] {"/plugins/beta.jar"}, new boolean[] {true}));
        wrongThread(() -> Bootstrap.planPlugins(new String[0], new String[0],
                new String[0], new String[0], new boolean[0]));
        String[] handoff = Bootstrap.planPlugins(
                new String[] {"BridgeAlpha", "BridgeBeta", "NonBridge", "FailLoad",
                        "FailEnable", "Alpha", "Gamma", "MissingMain", "MissingJar",
                        "BridgeAlpha", "PaperFormat", "BukkitApi"},
                new String[] {"1", "1", "1", "1", "1", "1", "", "1", "1", "duplicate",
                        "1", "1"},
                new String[] {"fixture.BridgePlugin", "fixture.BridgePlugin$SecondPlugin",
                        "fixture.BridgePlugin$NonInitializingPlugin",
                        "fixture.BridgePlugin$FailingLoadPlugin",
                        "fixture.BridgePlugin$FailingEnablePlugin", "", "missing.Gamma",
                        "missing.Plugin", "fixture.BridgePlugin", "duplicate.Beta",
                        "fixture.BridgePlugin", "fixture.BukkitPlugin"},
                new String[] {args[1], args[1], args[1], args[1], args[1], "/plugins/alpha.jar",
                        "", args[1], "/plugins/absent.jar", "/plugins/beta2.jar",
                        args[1], args[1]},
                new boolean[] {false, false, false, false, false, false, true, false, false,
                        false, true, false});
        check(handoff.length == 36, "Plan handoff did not return one result triple per plugin");
        check(handoff[0].equals("BridgeAlpha") && handoff[1].equals("ENABLED")
                && handoff[2].contains("bridge-only lifecycle completed"),
                "Bridge-only entrypoint did not complete its lifecycle");
        check(handoff[3].equals("BridgeBeta") && handoff[4].equals("ENABLED"),
                "Second bridge-only entrypoint did not complete its lifecycle");
        check(handoff[6].equals("NonBridge") && handoff[7].equals("NOT_ENABLED")
                && handoff[8].contains("Bukkit/Paper API is not implemented"),
                "Ordinary Paper-style main class was incorrectly enabled");
        check(handoff[9].equals("FailLoad") && handoff[10].equals("FAILED")
                && handoff[11].contains("onLoad failed"),
                "onLoad failure was not reported per plugin");
        check(handoff[12].equals("FailEnable") && handoff[13].equals("FAILED")
                && handoff[14].contains("onEnable failed"),
                "onEnable failure was not reported per plugin");
        check(handoff[15].equals("Alpha") && handoff[16].equals("FAILED")
                && handoff[17].equals("plugin main class is empty"),
                "Malformed descriptor failure missing or out of order");
        check(handoff[18].equals("Gamma") && handoff[19].equals("FAILED")
                && handoff[20].equals("plugin JAR path is empty"),
                "Missing JAR path failure missing or out of order");
        check(handoff[21].equals("MissingMain") && handoff[22].equals("FAILED")
                && handoff[23].contains("ClassNotFoundException"),
                "Missing plugin main class was not reported in its plan position");
        check(handoff[24].equals("MissingJar") && handoff[25].equals("FAILED")
                && handoff[26].contains("plugin JAR is not a readable regular file"),
                "Missing plugin JAR was not reported in its plan position");
        check(handoff[27].equals("BridgeAlpha") && handoff[28].equals("FAILED")
                && handoff[29].equals("duplicate plugin name in handed-off plan"),
                "Duplicate plan entry failure missing or out of order");
        check(handoff[30].equals("PaperFormat") && handoff[31].equals("NOT_ENABLED")
                && handoff[32].contains("paper-plugin.yml detected")
                && handoff[32].contains("Paper plugin bootstrap"),
                "Paper-format plugin was not explicitly skipped as unsupported");
        check(handoff[33].equals("BukkitApi") && handoff[34].equals("NOT_ENABLED")
                && handoff[35].contains("requires unavailable Bukkit/Paper API")
                && handoff[35].contains("org/bukkit/plugin/java/JavaPlugin"),
                "Bukkit plugin requiring the absent server API was not classified clearly: "
                        + handoff[33] + "/" + handoff[34] + "/" + handoff[35]);
        var submittedField = runtime.getDeclaredField("submittedPlan");
        submittedField.setAccessible(true);
        var submitted = (java.util.List<?>) submittedField.get(null);
        check(submitted.size() == 12, "Java did not retain the full ordered plugin plan");
        check(recordValue(submitted.get(0), "name").equals("BridgeAlpha")
                && recordValue(submitted.get(0), "version").equals("1")
                && recordValue(submitted.get(0), "mainClass").equals("fixture.BridgePlugin")
                && recordValue(submitted.get(0), "jarPath").equals(args[1])
                && recordValue(submitted.get(0), "paper").equals(false),
                "Java did not retain the plugin's ordered manifest properties");
        check(recordValue(submitted.get(1), "name").equals("BridgeBeta")
                && recordValue(submitted.get(2), "name").equals("NonBridge")
                && recordValue(submitted.get(3), "name").equals("FailLoad")
                && recordValue(submitted.get(4), "name").equals("FailEnable")
                && recordValue(submitted.get(5), "name").equals("Alpha")
                && recordValue(submitted.get(6), "name").equals("Gamma")
                && recordValue(submitted.get(7), "name").equals("MissingMain")
                && recordValue(submitted.get(8), "name").equals("MissingJar")
                && recordValue(submitted.get(9), "name").equals("BridgeAlpha")
                && recordValue(submitted.get(10), "name").equals("PaperFormat")
                && recordValue(submitted.get(10), "paper").equals(true)
                && recordValue(submitted.get(11), "name").equals("BukkitApi"),
                "Java changed the dependency planner's order");
        check("alpha-load|beta-load|fail-load-load|fail-enable-load|"
                        .concat("alpha-enable|beta-enable|fail-enable-enable")
                        .equals(System.getProperty("plusmc.fixture.events")),
                "Lifecycle callbacks did not follow dependency order and load-before-enable phases");
        check(System.getProperty("plusmc.fixture.initialized") == null
                && System.getProperty("plusmc.fixture.constructed") == null
                && System.getProperty("plusmc.fixture.bukkitConstructed") == null,
                "An unsupported plugin was initialized or instantiated");
        var pluginLoadersField = runtime.getDeclaredField("pluginLoaders");
        pluginLoadersField.setAccessible(true);
        var pluginLoaders = (java.util.List<?>) pluginLoadersField.get(null);
        check(pluginLoaders.size() == 3, "Active plugin class loaders were not retained");
        ClassLoader pluginLoader = (ClassLoader) pluginLoaders.get(0);
        check(pluginLoader.getParent().getParent() == ClassLoader.getPlatformClassLoader(),
                "Plugin API loader has an unexpected parent");
        check(Class.forName("fixture.BridgePlugin", false, pluginLoader).getClassLoader()
                == pluginLoader, "Plugin main class was not defined by its own loader");
        check(Class.forName("org.plusmc.bridge.api.PluginEntrypoint", false, pluginLoader)
                        .getClassLoader() == pluginLoader.getParent(),
                "Plugin did not inherit the dedicated bridge API class");
        rejects(ClassNotFoundException.class,
                () -> pluginLoader.loadClass("org.plusmc.bridge.BridgeRuntime"));
        rejects(ClassNotFoundException.class,
                () -> Class.forName("fixture.BridgePlugin", false,
                        ClassLoader.getSystemClassLoader()));
        rejects(IllegalStateException.class, () -> Bootstrap.planPlugins(
                new String[0], new String[0], new String[0], new String[0], new boolean[0]));
        wrongThread(Bootstrap::start);
        wrongThread(() -> Bootstrap.ping("wrong-thread"));
        wrongThread(Bootstrap::shutdown);
        rejects(IllegalStateException.class, Bootstrap::start);

        if (args[0].equals("corrupt-context")) {
            Thread.currentThread().setContextClassLoader(original);
            rejects(IllegalStateException.class, () -> Bootstrap.ping("wrong-context"));
            rejects(IllegalStateException.class, Bootstrap::shutdown);
        } else {
            Bootstrap.shutdown();
        }
        check(Thread.currentThread().getContextClassLoader() == original,
                "Shutdown did not restore context class loader");
        rejects(ClassNotFoundException.class,
                () -> Class.forName("fixture.DeferredPluginClass", false, pluginLoader));
        check("fail-enable-disable|beta-disable|alpha-disable"
                        .equals(System.getProperty("plusmc.fixture.shutdown")),
                "Shutdown did not disable active plugins in reverse order");
        rejects(IllegalStateException.class, () -> Bootstrap.ping("after"));
        Bootstrap.shutdown();
        rejects(IllegalStateException.class, Bootstrap::start);
        wrongThread(Bootstrap::shutdown);
    }
}
"""


PLUGIN_FIXTURE = r"""
package fixture;

import org.plusmc.bridge.api.PluginEntrypoint;

final class Lifecycle {
    static void append(String key, String value) {
        String old = System.getProperty(key, "");
        System.setProperty(key, old.isEmpty() ? value : old + "|" + value);
    }
}

public final class BridgePlugin implements PluginEntrypoint {
    private static final String UTF8_FIXTURE = "snowman ☃ emoji 😀";
    public void onLoad() {
        Lifecycle.append("plusmc.fixture.events", "alpha-load");
        if (UTF8_FIXTURE.isEmpty()) throw new AssertionError("unreachable");
    }
    public void onEnable() { Lifecycle.append("plusmc.fixture.events", "alpha-enable"); }
    public void onDisable() { Lifecycle.append("plusmc.fixture.shutdown", "alpha-disable"); }
    public static final class SecondPlugin implements PluginEntrypoint {
        public void onLoad() { Lifecycle.append("plusmc.fixture.events", "beta-load"); }
        public void onEnable() { Lifecycle.append("plusmc.fixture.events", "beta-enable"); }
        public void onDisable() { Lifecycle.append("plusmc.fixture.shutdown", "beta-disable"); }
    }

    public static final class FailingLoadPlugin implements PluginEntrypoint {
        public void onLoad() throws Exception {
            Lifecycle.append("plusmc.fixture.events", "fail-load-load");
            throw new Exception("fixture load failure");
        }
        public void onEnable() { throw new AssertionError("onEnable ran after onLoad failure"); }
    }

    public static final class FailingEnablePlugin implements PluginEntrypoint {
        public void onLoad() { Lifecycle.append("plusmc.fixture.events", "fail-enable-load"); }
        public void onEnable() throws Exception {
            Lifecycle.append("plusmc.fixture.events", "fail-enable-enable");
            throw new Exception("fixture enable failure");
        }
        public void onDisable() { Lifecycle.append("plusmc.fixture.shutdown", "fail-enable-disable"); }
    }

    public static final class NonInitializingPlugin {
        static { System.setProperty("plusmc.fixture.initialized", "yes"); }
        public NonInitializingPlugin() { System.setProperty("plusmc.fixture.constructed", "yes"); }
    }
}
"""


DEFERRED_FIXTURE = r"""
package fixture;

public final class DeferredPluginClass {}
"""


DESCRIPTOR_FIXTURE = r"""
package fixture;

public final class DescriptorPlugin {
    public org.bukkit.Player[] players;
    public java.util.List<org.bukkit.Player> genericPlayers;
}
"""


def run(command):
    result = subprocess.run(command, text=True, capture_output=True, timeout=30)
    if result.returncode:
        raise AssertionError(
            f"Command failed ({result.returncode}): {command!r}\n"
            f"{result.stdout}{result.stderr}"
        )


def main():
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    javac, java, jar_arg = sys.argv[1:]
    bridge_jar = Path(jar_arg).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="plusmc-bridge-java-") as temporary:
        work = Path(temporary)
        source = work / "BridgeJavaTest.java"
        plugin_source = work / "fixture" / "BridgePlugin.java"
        descriptor_source = work / "fixture" / "DescriptorPlugin.java"
        bukkit_plugin_source = work / "fixture" / "BukkitPlugin.java"
        bukkit_api_source = work / "org" / "bukkit" / "plugin" / "java" / "JavaPlugin.java"
        bukkit_player_source = work / "org" / "bukkit" / "Player.java"
        deferred_source = work / "fixture" / "DeferredPluginClass.java"
        plugin_source.parent.mkdir()
        bukkit_plugin_source.write_text(
            "package fixture;\n"
            "public final class BukkitPlugin extends org.bukkit.plugin.java.JavaPlugin {\n"
            "  public BukkitPlugin() { System.setProperty(\"plusmc.fixture.bukkitConstructed\", \"yes\"); }\n"
            "}\n", encoding="utf-8")
        bukkit_api_source.parent.mkdir(parents=True)
        bukkit_api_source.write_text(
            "package org.bukkit.plugin.java;\n"
            "public class JavaPlugin {}\n", encoding="utf-8")
        source.write_text(HARNESS, encoding="utf-8")
        plugin_source.write_text(PLUGIN_FIXTURE, encoding="utf-8")
        descriptor_source.write_text(DESCRIPTOR_FIXTURE, encoding="utf-8")
        deferred_source.write_text(DEFERRED_FIXTURE, encoding="utf-8")
        bukkit_player_source.parent.mkdir(parents=True, exist_ok=True)
        bukkit_player_source.write_text("package org.bukkit; public interface Player {}\n",
                                       encoding="utf-8")
        classes = work / "classes"
        plugin_classes = work / "plugin-classes"
        classes.mkdir()
        plugin_classes.mkdir()
        run([javac, "--release", "21", "-Xlint:all", "-Werror", "-cp", str(bridge_jar),
             "-d", str(classes), str(source)])
        run([javac, "--release", "21", "-Xlint:all", "-Werror", "-cp", str(bridge_jar),
             "-d", str(plugin_classes), str(plugin_source), str(descriptor_source),
             str(bukkit_plugin_source), str(bukkit_api_source), str(bukkit_player_source),
             str(deferred_source)])
        plugin_jar = work / "plugin.jar"
        with zipfile.ZipFile(plugin_jar, "w") as archive:
            for compiled in (plugin_classes / "fixture").glob("*.class"):
                archive.write(compiled, "fixture/" + compiled.name)
        manifest_jar = work / "manifest-class-path.jar"
        with zipfile.ZipFile(manifest_jar, "w") as archive:
            archive.writestr("META-INF/MANIFEST.MF",
                             "Manifest-Version: 1.0\r\nClass-Path: file:///tmp/external.jar\r\n\r\n")
            for compiled in (plugin_classes / "fixture").glob("*.class"):
                archive.write(compiled, "fixture/" + compiled.name)
        index_jar = work / "indexed.jar"
        with zipfile.ZipFile(index_jar, "w") as archive:
            archive.writestr("META-INF/INDEX.LIST", "JarIndex-Version: 1.0\n")
            archive.write(plugin_classes / "fixture" / "BridgePlugin.class",
                          "fixture/BridgePlugin.class")
        oversize_manifest_jar = work / "oversize-manifest.jar"
        with zipfile.ZipFile(oversize_manifest_jar, "w") as archive:
            archive.writestr("META-INF/MANIFEST.MF", b"x" * ((1 << 20) + 1))
            archive.write(plugin_classes / "fixture" / "BridgePlugin.class",
                          "fixture/BridgePlugin.class")
        harness_classpath = os.pathsep.join((str(bridge_jar), str(classes)))
        for mode in ("clean", "corrupt-context"):
            run([java, "-cp", harness_classpath, "BridgeJavaTest", mode, str(plugin_jar)])
        run([java, "-cp", harness_classpath, "BridgeJavaTest", "descriptor", str(plugin_jar)])
        run([java, "-cp", harness_classpath, "BridgeJavaTest", "manifest", str(manifest_jar)])
        run([java, "-cp", harness_classpath, "BridgeJavaTest", "index", str(index_jar)])
        run([java, "-cp", harness_classpath, "BridgeJavaTest", "oversize-manifest",
             str(oversize_manifest_jar)])

        original_class = (plugin_classes / "fixture" / "BridgePlugin$NonInitializingPlugin.class").read_bytes()

        def class_archive(name: str, contents: bytes,
                          entry: str = "fixture/NonInitializingPlugin.class") -> Path:
            archive_path = work / f"{name}.jar"
            with zipfile.ZipFile(archive_path, "w") as archive:
                archive.writestr(entry, contents)
            return archive_path

        truncated_class_jar = class_archive("truncated-class", original_class[:6])
        run([java, "-cp", harness_classpath, "BridgeJavaTest", "truncated-class",
             str(truncated_class_jar)])
        unsupported_version = bytearray(original_class)
        unsupported_version[6:8] = b"\xff\xff"
        unsupported_version_jar = class_archive("unsupported-version", unsupported_version)
        run([java, "-cp", harness_classpath, "BridgeJavaTest", "unsupported-version",
             str(unsupported_version_jar)])

        malformed_mutf8 = bytearray(
            (plugin_classes / "fixture" / "BridgePlugin.class").read_bytes())
        constant_count = int.from_bytes(malformed_mutf8[8:10], "big")
        offset = 10
        for _ in range(1, constant_count):
            tag = malformed_mutf8[offset]
            offset += 1
            if tag == 1:
                length = int.from_bytes(malformed_mutf8[offset:offset + 2], "big")
                offset += 2
                if length:
                    malformed_mutf8[offset] = 0xff
                break
            if tag in (3, 4, 9, 10, 11, 12, 17, 18):
                offset += 4
            elif tag in (5, 6):
                offset += 8
            elif tag in (7, 8, 16, 19, 20):
                offset += 2
            elif tag == 15:
                offset += 3
            else:
                raise AssertionError(f"unexpected constant-pool tag {tag}")
        malformed_mutf8_jar = class_archive(
            "malformed-mutf8", malformed_mutf8, "fixture/BridgePlugin.class")
        run([java, "-cp", harness_classpath, "BridgeJavaTest", "malformed-mutf8",
             str(malformed_mutf8_jar)])


        incomplete = work / "missing-runtime.jar"
        with zipfile.ZipFile(bridge_jar) as source_jar:
            with zipfile.ZipFile(incomplete, "w") as incomplete_jar:
                for entry in source_jar.infolist():
                    if entry.filename != "org/plusmc/bridge/BridgeRuntime.class":
                        incomplete_jar.writestr(entry, source_jar.read(entry))
        run([java, "-cp", os.pathsep.join((str(incomplete), str(classes))),
             "BridgeJavaTest", "missing", str(plugin_jar)])
    print("bridge-java: isolated loaders, bridge-only lifecycle ordering, per-plugin failure reporting, reverse shutdown and cleanup passed")


if __name__ == "__main__":
    main()
