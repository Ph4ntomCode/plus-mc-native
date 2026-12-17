package org.plusmc.bridge;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.ByteArrayOutputStream;
import java.lang.reflect.InvocationTargetException;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Objects;
import java.util.Set;
import java.util.jar.Attributes;
import java.util.jar.JarFile;
import java.util.jar.Manifest;

/** Java-side bridge-only lifecycle; Bukkit/Paper APIs remain unimplemented. */
public final class BridgeRuntime {
    private static final int MAX_PLUGIN_MANIFEST_BYTES = 1 << 20;
    private static final int MAX_PLUGIN_CLASS_BYTES = 8 << 20;
    private static Thread owner;
    private static ClassLoader loader;
    private static boolean planReceived;
    private static List<PluginDescriptor> submittedPlan = List.of();
    private static PluginApiClassLoader apiLoader;
    private static Class<?> entrypointType;
    private static List<PluginClassLoader> pluginLoaders = new ArrayList<>();
    private static List<ActivePlugin> activePlugins = new ArrayList<>();

    private BridgeRuntime() {}

    public static void start() {
        if (owner != null) {
            throw new IllegalStateException("Bridge runtime is already running");
        }
        ClassLoader candidate = BridgeRuntime.class.getClassLoader();
        if (!(candidate instanceof URLClassLoader)
                || candidate.getParent() != ClassLoader.getPlatformClassLoader()
                || Thread.currentThread().getContextClassLoader() != candidate) {
            throw new IllegalStateException("Bridge runtime requires its dedicated class loader");
        }
        owner = Thread.currentThread();
        loader = candidate;
        try {
            URL bridgeJar = BridgeRuntime.class.getProtectionDomain().getCodeSource().getLocation();
            apiLoader = new PluginApiClassLoader(bridgeJar);
            entrypointType = Class.forName(
                    "org.plusmc.bridge.api.PluginEntrypoint", true, apiLoader);
        } catch (Exception failure) {
            if (apiLoader != null) {
                try {
                    apiLoader.close();
                } catch (IOException closeFailure) {
                    failure.addSuppressed(closeFailure);
                }
            }
            apiLoader = null;
            entrypointType = null;
            owner = null;
            loader = null;
            throw new IllegalStateException("Could not initialize bridge-only plugin API", failure);
        }
        planReceived = false;
        submittedPlan = List.of();
        pluginLoaders = new ArrayList<>();
        activePlugins = new ArrayList<>();
    }

    public static String ping(String value) {
        checkContext();
        return "plusmc-bridge:" + Objects.requireNonNull(value, "ping value");
    }

    /**
     * Load bridge-only entrypoints and run lifecycle callbacks in planned order.
     * This is deliberately not Bukkit/Paper plugin execution: a main class must
     * implement {@code org.plusmc.bridge.api.PluginEntrypoint}; Paper API types
     * are not supplied.
     *
     * <p>Results are flattened triples in plan order: name, state, reason.
     * Bridge entrypoints report ENABLED after load/enable; other classes report
     * NOT_ENABLED and retain non-initializing preparation semantics.
     */
    public static String[] planPlugins(String[] names, String[] versions,
            String[] mainClasses, String[] jarPaths, boolean[] paperPlugins) {
        checkContext();
        if (planReceived) {
            throw new IllegalStateException("A plugin plan was already received");
        }
        Objects.requireNonNull(names, "plugin names");
        Objects.requireNonNull(versions, "plugin versions");
        Objects.requireNonNull(mainClasses, "plugin main classes");
        Objects.requireNonNull(jarPaths, "plugin JAR paths");
        Objects.requireNonNull(paperPlugins, "plugin kinds");
        int count = names.length;
        if (versions.length != count || mainClasses.length != count
                || jarPaths.length != count || paperPlugins.length != count) {
            throw new IllegalArgumentException("Plugin plan arrays have different lengths");
        }

        Set<String> seen = new HashSet<>();
        List<PluginDescriptor> descriptors = new ArrayList<>(count);
        List<PendingPlugin> pending = new ArrayList<>(count);
        String[] results = new String[count * 3];
        for (int index = 0; index < count; index++) {
            String name = names[index] == null ? "" : names[index];
            String version = versions[index] == null ? "" : versions[index];
            String main = mainClasses[index] == null ? "" : mainClasses[index];
            String jar = jarPaths[index] == null ? "" : jarPaths[index];

            boolean duplicate = !name.isBlank() && !seen.add(name);
            String reason = null;
            if (name.isBlank()) {
                reason = "plugin name is empty";
            } else if (duplicate) {
                reason = "duplicate plugin name in handed-off plan";
            } else if (main.isBlank()) {
                reason = "plugin main class is empty";
            } else if (jar.isBlank()) {
                reason = "plugin JAR path is empty";
            }
            PluginDescriptor descriptor = new PluginDescriptor(
                    name, version, main, jar, paperPlugins[index]);
            descriptors.add(descriptor);
            if (reason == null && paperPlugins[index]) {
                try {
                    validatePluginArchive(Path.of(jar));
                    results[index * 3] = name;
                    results[index * 3 + 1] = "NOT_ENABLED";
                    results[index * 3 + 2] = "paper-plugin.yml detected; Paper plugin bootstrap and "
                            + "Bukkit/Paper APIs are not implemented";
                    continue;
                } catch (Exception failure) {
                    reason = loadFailure(failure);
                }
            }
            boolean unsupportedServerApi = false;
            if (reason == null) {
                PluginClassLoader pluginLoader = null;
                try {
                    Set<String> serverApiReferences = staticServerApiReferences(
                            Path.of(jar), main);
                    if (!serverApiReferences.isEmpty()) {
                        results[index * 3] = name;
                        results[index * 3 + 1] = "NOT_ENABLED";
                        results[index * 3 + 2] = "requires unavailable Bukkit/Paper API; "
                                + "static preflight only detected references: "
                                + String.join(", ", serverApiReferences);
                        continue;
                    }
                    pluginLoader = loadMainClass(descriptor);
                    Class<?> mainType = Class.forName(main, false, pluginLoader);
                    if (!entrypointType.isAssignableFrom(mainType)) {
                        pluginLoader.close();
                        pluginLoader = null;
                        results[index * 3] = name;
                        results[index * 3 + 1] = "NOT_ENABLED";
                        results[index * 3 + 2] = "main class is not a +MC bridge PluginEntrypoint; "
                                + "Bukkit/Paper API is not implemented";
                        continue;
                    }
                    Object instance = withPluginContext(pluginLoader,
                            () -> mainType.getDeclaredConstructor().newInstance());
                    Object entrypoint = instance;
                    PendingPlugin item = new PendingPlugin(index, name, pluginLoader, entrypoint);
                    pending.add(item);
                    pluginLoaders.add(pluginLoader);
                } catch (Exception | LinkageError failure) {
                    unsupportedServerApi = requiresUnavailableServerApi(failure);
                    reason = unsupportedServerApi
                            ? "requires unavailable Bukkit/Paper API; " + loadFailure(failure)
                            : loadFailure(failure);
                    if (pluginLoader != null) {
                        try {
                            pluginLoader.close();
                        } catch (IOException closeFailure) {
                            failure.addSuppressed(closeFailure);
                        }
                    }
                }
            }
            results[index * 3] = name;
            if (reason != null) {
                results[index * 3 + 1] = unsupportedServerApi ? "NOT_ENABLED" : "FAILED";
                results[index * 3 + 2] = reason;
            }
        }

        // Bukkit-style lifecycle order: all onLoad callbacks precede all enables.
        for (PendingPlugin item : pending) {
            try {
                invokeLifecycle(item.entrypoint(), item.loader(), "onLoad");
            } catch (Exception | LinkageError failure) {
                item.failure = loadFailure(failure);
            }
        }
        for (PendingPlugin item : pending) {
            if (item.failure != null) {
                results[item.index * 3 + 1] = "FAILED";
                results[item.index * 3 + 2] = "onLoad failed: " + item.failure;
                closeFailedPlugin(item);
                continue;
            }
            // Keep a partially enabled plugin for best-effort onDisable cleanup.
            activePlugins.add(new ActivePlugin(item.name, item.entrypoint(), item.loader()));
            try {
                invokeLifecycle(item.entrypoint(), item.loader(), "onEnable");
                results[item.index * 3 + 1] = "ENABLED";
                results[item.index * 3 + 2] = "bridge-only lifecycle completed; "
                        + "Bukkit/Paper API is not implemented";
            } catch (Exception | LinkageError failure) {
                results[item.index * 3 + 1] = "FAILED";
                results[item.index * 3 + 2] = "onEnable failed: " + loadFailure(failure);
            }
        }

        submittedPlan = List.copyOf(descriptors);
        planReceived = true;
        return results;
    }

    public static void shutdown() {
        checkOwner();
        IllegalStateException contextFailure =
                Thread.currentThread().getContextClassLoader() != loader
                ? new IllegalStateException("Bridge context class loader changed") : null;
        RuntimeException lifecycleFailure = null;
        for (int index = activePlugins.size() - 1; index >= 0; index--) {
            ActivePlugin plugin = activePlugins.get(index);
            try {
                invokeLifecycle(plugin.entrypoint(), plugin.loader(), "onDisable");
            } catch (Exception | LinkageError failure) {
                RuntimeException wrapped = new IllegalStateException(
                        "onDisable failed for " + plugin.name() + ": " + loadFailure(failure),
                        failure);
                if (lifecycleFailure == null) {
                    lifecycleFailure = wrapped;
                } else {
                    lifecycleFailure.addSuppressed(wrapped);
                }
            }
        }
        RuntimeException closeFailure = null;
        for (PluginClassLoader pluginLoader : pluginLoaders) {
            try {
                pluginLoader.close();
            } catch (IOException failure) {
                if (closeFailure == null) {
                    closeFailure = new IllegalStateException(
                            "Could not close a plugin class loader", failure);
                } else {
                    closeFailure.addSuppressed(failure);
                }
            }
        }
        try {
            if (apiLoader != null) apiLoader.close();
        } catch (IOException failure) {
            if (closeFailure == null) {
                closeFailure = new IllegalStateException(
                        "Could not close the bridge-only plugin API loader", failure);
            } else {
                closeFailure.addSuppressed(failure);
            }
        }
        apiLoader = null;
        entrypointType = null;
        activePlugins.clear();
        pluginLoaders.clear();
        submittedPlan = List.of();
        planReceived = false;
        owner = null;
        loader = null;
        RuntimeException failure = lifecycleFailure;
        if (closeFailure != null) {
            if (failure == null) failure = closeFailure;
            else failure.addSuppressed(closeFailure);
        }
        if (contextFailure != null) {
            if (failure != null) contextFailure.addSuppressed(failure);
            throw contextFailure;
        }
        if (failure != null) throw failure;
    }

    private static void closeFailedPlugin(PendingPlugin item) {
        pluginLoaders.remove(item.loader());
        try {
            item.loader().close();
        } catch (IOException failure) {
            if (item.failure == null) item.failure = "could not close plugin loader";
            else item.failure += "; could not close plugin loader";
        }
    }

    private static void checkContext() {
        checkOwner();
        if (Thread.currentThread().getContextClassLoader() != loader) {
            throw new IllegalStateException("Bridge context class loader changed");
        }
    }

    private static void invokeLifecycle(Object plugin, ClassLoader pluginLoader,
            String callback) throws Exception {
        withPluginContext(pluginLoader, () -> {
            try {
                entrypointType.getMethod(callback).invoke(plugin);
                return null;
            } catch (InvocationTargetException failure) {
                Throwable cause = failure.getCause();
                if (cause instanceof Exception exception) throw exception;
                if (cause instanceof Error error) throw error;
                throw new IllegalStateException("Plugin lifecycle callback failed", cause);
            }
        });
    }

    private static <T> T withPluginContext(ClassLoader pluginLoader,
            PluginAction<T> action) throws Exception {
        Thread thread = Thread.currentThread();
        ClassLoader previous = thread.getContextClassLoader();
        thread.setContextClassLoader(pluginLoader);
        try {
            return action.run();
        } finally {
            thread.setContextClassLoader(previous);
        }
    }

    private static void checkOwner() {
        if (owner == null || owner != Thread.currentThread()) {
            throw new IllegalStateException("Bridge calls must run on the JVM host thread");
        }
    }

    private static PluginClassLoader loadMainClass(PluginDescriptor plugin) throws Exception {
        Path jar = Path.of(plugin.jarPath());
        validatePluginArchive(jar);

        URL location = jar.toUri().toURL();
        PluginClassLoader candidate = new PluginClassLoader(location, apiLoader);
        try {
            Class<?> mainClass = Class.forName(plugin.mainClass(), false, candidate);
            if (mainClass.getClassLoader() != candidate) {
                throw new ClassNotFoundException("main class resolved outside its plugin JAR");
            }
            return candidate;
        } catch (Exception | LinkageError failure) {
            try {
                candidate.close();
            } catch (IOException closeFailure) {
                failure.addSuppressed(closeFailure);
            }
            throw failure;
        }
    }

    /**
     * Inspect the declared main class without defining it. This is deliberately
     * a fail-closed preflight, not an API implementation: a plugin that refers
     * to Bukkit/Spigot/Paper is reported NOT_ENABLED before class loading. The
     * parser only consumes the constant pool, so static initializers and plugin
     * constructors cannot run as a side effect of this check.
     *
     * <p>A missing class entry returns an empty set so the normal class loader
     * produces its more useful ClassNotFoundException. Malformed or truncated
     * class files are rejected with a diagnostic instead of being guessed at.
     */
    private static Set<String> staticServerApiReferences(Path jar, String main)
            throws IOException {
        // Let archive validation retain its established missing/unreadable-file
        // diagnostic instead of reporting a preflight-specific open failure.
        if (!Files.isRegularFile(jar) || !Files.isReadable(jar)) return Set.of();
        String entryName = main.replace('.', '/') + ".class";
        try (JarFile archive = new JarFile(jar.toFile(), false)) {
            var entry = archive.getJarEntry(entryName);
            if (entry == null) return Set.of();
            long declaredSize = entry.getSize();
            if (declaredSize > MAX_PLUGIN_CLASS_BYTES) {
                throw new IOException("plugin main class exceeds 8 MiB static preflight limit");
            }
            try (InputStream input = archive.getInputStream(entry)) {
                byte[] bytes = input.readNBytes(MAX_PLUGIN_CLASS_BYTES + 1);
                if (bytes.length > MAX_PLUGIN_CLASS_BYTES) {
                    throw new IOException("plugin main class exceeds 8 MiB static preflight limit");
                }
                return parseClassReferences(bytes);
            }
        }
    }

    private static Set<String> parseClassReferences(byte[] bytes) throws IOException {
        if (bytes.length < 10) throw new IOException("truncated plugin main class file");
        Cursor cursor = new Cursor(bytes);
        if (cursor.u4() != 0xCAFEBABEL) throw new IOException("invalid plugin main class magic");
        cursor.u2(); // minor version
        int major = cursor.u2();
        int runtimeMaxMajor = 44 + Runtime.version().feature();
        if (major < 45 || major > runtimeMaxMajor) {
            throw new IOException("unsupported plugin main class version " + major
                    + " (runtime supports through " + runtimeMaxMajor + ")");
        }
        int count = cursor.u2();
        if (count < 1) throw new IOException("invalid plugin main class constant-pool count");
        byte[] tags = new byte[count];
        Object[] values = new Object[count];
        Set<Integer> stringConstants = new HashSet<>();
        for (int index = 1; index < count; index++) {
            int tag = cursor.u1();
            tags[index] = (byte) tag;
            switch (tag) {
            case 1 -> values[index] = cursor.utf8();
            case 3, 4 -> cursor.skip(4);
            case 5, 6 -> { cursor.skip(8); index++; }
            case 7, 16, 19, 20 -> values[index] = cursor.u2();
            case 8 -> {
                int stringIndex = cursor.u2();
                values[index] = stringIndex;
                stringConstants.add(stringIndex);
            }
            case 9, 10, 11, 12, 17, 18 -> cursor.skip(4);
            case 15 -> cursor.skip(3);
            default -> throw new IOException("invalid plugin main class constant-pool tag " + tag);
            }
        }
        Set<String> references = new LinkedHashSet<>();
        for (int index = 1; index < count; index++) {
            if (tags[index] == 7) {
                int nameIndex = (Integer) values[index];
                if (nameIndex <= 0 || nameIndex >= count || tags[nameIndex] != 1) {
                    throw new IOException("invalid plugin main class constant-pool reference");
                }
                String name = (String) values[nameIndex];
                if (isServerApiReference(name)) references.add(name);
            } else if (tags[index] == 1 && !stringConstants.contains(index)) {
                // Descriptors and generic signatures contain type names without a
                // CONSTANT_Class entry. String literals are excluded to avoid
                // refusing a plugin merely because it documents an API name.
                String signature = (String) values[index];
                references.addAll(serverApiReferencesInSignature(signature));
            }
        }
        return references;
    }

    private static Set<String> serverApiReferencesInSignature(String signature) {
        Set<String> references = new LinkedHashSet<>();
        for (String prefix : List.of("Lorg/bukkit/", "Lorg/spigotmc/",
                "Lio/papermc/paper/")) {
            int offset = 0;
            while ((offset = signature.indexOf(prefix, offset)) >= 0) {
                int end = signature.indexOf(';', offset + 1);
                int generic = signature.indexOf('<', offset + 1);
                if (end < 0 || (generic >= 0 && generic < end)) end = generic;
                if (end > offset + 1) {
                    references.add(signature.substring(offset + 1, end));
                }
                offset += prefix.length();
            }
        }
        return references;
    }

    private static boolean isServerApiReference(String name) {
        String normalized = name.replace('.', '/');
        while (normalized.startsWith("[")) normalized = normalized.substring(1);
        if (normalized.startsWith("L") && normalized.endsWith(";")) {
            normalized = normalized.substring(1, normalized.length() - 1);
        }
        return normalized.startsWith("org/bukkit/")
                || normalized.startsWith("org/spigotmc/")
                || normalized.startsWith("io/papermc/paper/");
    }

    private static final class Cursor {
        private final byte[] bytes;
        private int offset;

        Cursor(byte[] bytes) { this.bytes = bytes; }

        int u1() throws IOException {
            if (offset >= bytes.length) throw new IOException("truncated plugin main class file");
            return bytes[offset++] & 0xff;
        }

        int u2() throws IOException {
            return (u1() << 8) | u1();
        }

        long u4() throws IOException {
            return ((long) u2() << 16) | u2();
        }

        void skip(int length) throws IOException {
            if (length < 0 || offset > bytes.length - length) {
                throw new IOException("truncated plugin main class file");
            }
            offset += length;
        }

        String utf8() throws IOException {
            int length = u2();
            if (offset > bytes.length - length) {
                throw new IOException("truncated plugin main class UTF-8 entry");
            }
            byte[] modifiedUtf8 = new byte[length + 2];
            modifiedUtf8[0] = (byte) (length >>> 8);
            modifiedUtf8[1] = (byte) length;
            System.arraycopy(bytes, offset, modifiedUtf8, 2, length);
            try {
                String value = new DataInputStream(new ByteArrayInputStream(modifiedUtf8))
                        .readUTF();
                offset += length;
                return value;
            } catch (IOException failure) {
                throw new IOException("invalid modified UTF-8 in plugin main class constant pool",
                        failure);
            }
        }
    }

    private static void validatePluginArchive(Path jar) throws IOException {
        if (!Files.isRegularFile(jar) || !Files.isReadable(jar)) {
            throw new IOException("plugin JAR is not a readable regular file");
        }

        try (JarFile archive = new JarFile(jar.toFile(), false)) {
            var manifestEntry = archive.getJarEntry(JarFile.MANIFEST_NAME);
            Manifest manifest = null;
            if (manifestEntry != null) {
                try (InputStream input = archive.getInputStream(manifestEntry)) {
                    byte[] bytes = input.readNBytes(MAX_PLUGIN_MANIFEST_BYTES + 1);
                    if (bytes.length > MAX_PLUGIN_MANIFEST_BYTES) {
                        throw new IOException("plugin JAR manifest exceeds 1 MiB");
                    }
                    manifest = new Manifest(new ByteArrayInputStream(bytes));
                }
            }
            if (manifest != null && manifest.getMainAttributes()
                    .getValue(Attributes.Name.CLASS_PATH) != null) {
                throw new IOException("plugin JAR manifest Class-Path is not supported");
            }
            if (archive.getJarEntry("META-INF/INDEX.LIST") != null) {
                throw new IOException("plugin JAR indexes are not supported");
            }
        }
    }

    private static boolean requiresUnavailableServerApi(Throwable failure) {
        for (Throwable current = failure; current != null; current = current.getCause()) {
            if (!(current instanceof NoClassDefFoundError)
                    && !(current instanceof ClassNotFoundException)) {
                continue;
            }
            String missing = current.getMessage();
            if (missing == null) continue;
            missing = missing.replace('/', '.').trim();
            if (missing.startsWith("org.bukkit.") || missing.startsWith("io.papermc.paper.")
                    || missing.startsWith("org.spigotmc.")) {
                return true;
            }
        }
        return false;
    }

    private static String loadFailure(Throwable failure) {
        while (failure instanceof InvocationTargetException invocation
                && invocation.getCause() != null) {
            failure = invocation.getCause();
        }
        String detail = failure.getMessage();
        if (detail == null || detail.isBlank()) {
            detail = failure.getClass().getSimpleName();
        } else {
            detail = failure.getClass().getSimpleName() + ": " + detail;
        }
        detail = detail.replace('\n', ' ').replace('\r', ' ');
        if (detail.length() > 240) {
            detail = detail.substring(0, 237) + "...";
        }
        return detail;
    }

    private static final class PluginClassLoader extends URLClassLoader {
        PluginClassLoader(URL jar, ClassLoader parent) {
            super("plusmc-plugin", new URL[] {jar}, parent);
        }

        @Override
        protected Class<?> loadClass(String name, boolean resolve) throws ClassNotFoundException {
            if (name.startsWith("org.plusmc.bridge.")
                    && !name.equals("org.plusmc.bridge.api.PluginEntrypoint")) {
                throw new ClassNotFoundException("bridge internals are not plugin API: " + name);
            }
            return super.loadClass(name, resolve);
        }
    }

    private static final class PluginApiClassLoader extends URLClassLoader {
        PluginApiClassLoader(URL bridgeJar) {
            super("plusmc-plugin-api", new URL[] {bridgeJar},
                    ClassLoader.getPlatformClassLoader());
        }

        @Override
        protected Class<?> loadClass(String name, boolean resolve) throws ClassNotFoundException {
            if (name.startsWith("org.plusmc.bridge.")
                    && !name.equals("org.plusmc.bridge.api.PluginEntrypoint")) {
                throw new ClassNotFoundException("not part of the bridge plugin API: " + name);
            }
            return super.loadClass(name, resolve);
        }
    }

    private static final class PendingPlugin {
        private final int index;
        private final String name;
        private final PluginClassLoader loader;
        private final Object entrypoint;
        private String failure;

        PendingPlugin(int index, String name, PluginClassLoader loader,
                Object entrypoint) {
            this.index = index;
            this.name = name;
            this.loader = loader;
            this.entrypoint = entrypoint;
        }

        int index() { return index; }
        String name() { return name; }
        PluginClassLoader loader() { return loader; }
        Object entrypoint() { return entrypoint; }
    }

    @FunctionalInterface
    private interface PluginAction<T> {
        T run() throws Exception;
    }

    private record ActivePlugin(String name, Object entrypoint, ClassLoader loader) {}
    private record PluginDescriptor(String name, String version, String mainClass,
            String jarPath, boolean paper) {}
}
