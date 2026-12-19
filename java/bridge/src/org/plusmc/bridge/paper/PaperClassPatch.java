package org.plusmc.bridge.paper;

import java.io.IOException;
import java.io.InputStream;
import java.lang.classfile.ClassFile;
import java.lang.classfile.ClassModel;
import java.lang.classfile.CodeElement;
import java.lang.classfile.MethodModel;
import java.lang.classfile.Opcode;
import java.lang.classfile.instruction.InvokeInstruction;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;

/**
 * Rewrites two Paper classes for an embedded, headless host.
 *
 * <p>Paper is built to own the process. Two behaviours stop that from working
 * inside +MC's server process, and neither has a configuration switch:
 *
 * <ul>
 *   <li>{@code ServerConnectionListener.startTcpServerListener(SocketAddress)}
 *       binds the network port. A bridge that is not the network authority must
 *       not open a listener. The method body is replaced with a plain return.
 *   <li>{@code DedicatedServer.onServerExit()} calls {@code System.exit(0)}
 *       after saving. Embedded, that would end +MC with Paper. The call is
 *       replaced by a {@code pop} of its status argument, so the rest of the
 *       shutdown (chunk save, pool drain) still runs and the host decides when
 *       the process ends.
 * </ul>
 *
 * <p>The rewrite is fail-closed: a missing class or method aborts with an
 * error, so a Paper update breaks the gate instead of silently opening a
 * socket or exiting the process. It uses the JDK 25 class-file API and runs
 * before the classes are loaded, producing a small patch directory that is
 * placed first on the bridge class path.
 *
 * <p>`--keep-listener` skips the listener rewrite and patches only the exit.
 * The M1 login/join gate uses it to let a real client log in to Paper on
 * loopback, which is the only supported way to obtain a genuine Paper
 * `Player` today. The production bridge never sets it and still owns the
 * network port itself.
 */
public final class PaperClassPatch {
    private static final String LISTENER =
            "net/minecraft/server/network/ServerConnectionListener.class";
    private static final String SERVER = "net/minecraft/server/dedicated/DedicatedServer.class";

    private PaperClassPatch() {}

    public static void main(String[] args) throws Exception {
        boolean keepListener = false;
        java.util.List<String> positional = new java.util.ArrayList<>();
        for (String argument : args) {
            if (argument.equals("--keep-listener")) {
                keepListener = true;
            } else {
                positional.add(argument);
            }
        }
        if (positional.size() != 2) {
            System.err.println(
                    "usage: PaperClassPatch <paper-server.jar> <patch-dir> [--keep-listener]");
            System.exit(2);
        }
        Path jar = Path.of(positional.get(0));
        Path output = Path.of(positional.get(1));
        if (!Files.isRegularFile(jar)) {
            throw new IOException("Paper server jar is not a regular file: " + jar);
        }
        int listenerPatched;
        int exitPatched;
        try (JarFile archive = new JarFile(jar.toFile(), false)) {
            listenerPatched = keepListener ? 0 : patchListener(archive, output);
            exitPatched = patchServerExit(archive, output);
        }
        // A marker makes the listener mode one checked fact: EmbeddedPaper
        // accepts `plusmc.bridge.test-paper-listener` only when this file says
        // the listener class was left unpatched. A normal patch plus the
        // property fails closed instead of claiming a listener it does not
        // have.
        Path marker = output.resolve("plusmc-listener-kept");
        if (keepListener) {
            Files.writeString(marker, "keep-listener\n");
        } else {
            // A reused patch directory must not keep an old marker beside the
            // freshly patched listener class.
            Files.deleteIfExists(marker);
        }
        System.out.println("paper-class-patch: listener_patches=" + listenerPatched
                + " exit_patches=" + exitPatched + " output=" + output);
    }

    private static int patchListener(JarFile archive, Path output) throws IOException {
        ClassModel model = read(archive, LISTENER);
        boolean[] found = {false};
        byte[] patched = ClassFile.of().transformClass(model, (classBuilder, element) -> {
            if (element instanceof MethodModel method
                    && method.methodName().equalsString("startTcpServerListener")
                    && method.methodType().stringValue().equals("(Ljava/net/SocketAddress;)V")) {
                found[0] = true;
                classBuilder.withMethodBody(method.methodName().stringValue(),
                        method.methodTypeSymbol(), method.flags().flagsMask(),
                        code -> code.return_());
            } else {
                classBuilder.with(element);
            }
        });
        if (!found[0]) throw new IOException("startTcpServerListener(SocketAddress) not found");
        write(output, LISTENER, patched);
        return 1;
    }

    private static int patchServerExit(JarFile archive, Path output) throws IOException {
        ClassModel model = read(archive, SERVER);
        boolean[] found = {false};
        byte[] patched = ClassFile.of().transformClass(model, (classBuilder, element) -> {
            if (element instanceof MethodModel method
                    && method.methodName().equalsString("onServerExit")
                    && method.methodType().stringValue().equals("()V")) {
                found[0] = true;
                classBuilder.withMethodBody(method.methodName().stringValue(),
                        method.methodTypeSymbol(), method.flags().flagsMask(),
                        code -> {
                            for (CodeElement instruction : method.code().orElseThrow()) {
                                if (isSystemExit(instruction)) {
                                    // The preceding branch pushed the exit code.
                                    code.pop();
                                } else {
                                    code.with(instruction);
                                }
                            }
                        });
            } else {
                classBuilder.with(element);
            }
        });
        if (!found[0]) throw new IOException("DedicatedServer.onServerExit() not found");
        if (!containsSystemExit(model)) {
            throw new IOException("DedicatedServer.onServerExit() no longer calls System.exit; "
                    + "re-check the embedded shutdown contract");
        }
        write(output, SERVER, patched);
        return 1;
    }

    private static boolean isSystemExit(CodeElement element) {
        return element instanceof InvokeInstruction invoke
                && invoke.opcode() == Opcode.INVOKESTATIC
                && invoke.owner().asInternalName().equals("java/lang/System")
                && invoke.name().equalsString("exit");
    }

    private static boolean containsSystemExit(ClassModel model) {
        for (MethodModel method : model.methods()) {
            if (!method.methodName().equalsString("onServerExit")) continue;
            for (CodeElement element : method.code().orElseThrow()) {
                if (isSystemExit(element)) return true;
            }
        }
        return false;
    }

    private static ClassModel read(JarFile archive, String entryName) throws IOException {
        JarEntry entry = archive.getJarEntry(entryName);
        if (entry == null) throw new IOException("class not in Paper jar: " + entryName);
        try (InputStream input = archive.getInputStream(entry)) {
            return ClassFile.of().parse(input.readAllBytes());
        }
    }

    private static void write(Path output, String entryName, byte[] bytes) throws IOException {
        Path target = output.resolve(entryName);
        Files.createDirectories(target.getParent());
        Files.write(target, bytes);
    }
}
