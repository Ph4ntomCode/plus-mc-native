#!/usr/bin/env python3
"""Compile and run two independent native plugins in one live server process.

The repository fixtures register separate chat listeners and commands, and
multi-b depends on multi-a. This acceptance test checks dependency lifecycle
ordering against reversed directory order, dependency unload/reload refusal,
dispatch of a real chat event to both listeners, and both commands through a
real Minecraft client connection. Source, staged manifest and binary hashes
are written as reproducible evidence. These are not third-party artifacts.
"""
import hashlib
import json
import os
import platform
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import plugin_test  # noqa: E402
import native_toolchain  # noqa: E402


HERE = Path(__file__).resolve().parent
FIXTURES = HERE / "fixtures"
PLUGIN_NAMES = ("a", "b")


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for part in iter(lambda: stream.read(65536), b""):
            digest.update(part)
    return digest.hexdigest()


def write_evidence(path, value):
    if path is not None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n",
                        encoding="utf-8")


def compile_module(compiler, source, output):
    return native_toolchain.compile_module(compiler, source, HERE.parent / 'src', output)


def wait_for_lines(bot, required, timeout=plugin_test.STEP_TIMEOUT):
    remaining = set(required)
    seen = []
    deadline = plugin_test.time.time() + timeout
    while remaining and plugin_test.time.time() < deadline:
        lines = plugin_test.chats(plugin_test.drain(bot, timeout=0.75))
        seen.extend(lines)
        remaining = {needle for needle in remaining
                     if not any(needle in line for line in seen)}
    if remaining:
        raise AssertionError(f"missing client chat replies {sorted(remaining)}; saw {seen[-20:]}")
    return seen


def main():
    if len(sys.argv) != 5:
        print("usage: native_multi_plugin_test.py <server> <vanilla-data> <cxx-compiler> <evidence-json>",
              file=sys.stderr)
        return 2
    server = Path(sys.argv[1]).resolve()
    data_root = Path(sys.argv[2]).resolve()
    compiler = Path(sys.argv[3]).resolve()
    evidence_path = Path(sys.argv[4]).resolve()
    evidence = {
        "acceptance": "two native plugins loaded together in a live server",
        "status": "running",
        "server": str(server),
        "server_sha256": sha256(server),
        "test_script": str(Path(__file__).resolve()),
        "test_script_sha256": sha256(Path(__file__).resolve()),
        "vanilla_data": str(data_root),
        "platform": platform.platform(),
        "compiler": str(compiler),
        "limitations": [
            "repository-authored fixtures, not independently maintained third-party plugins",
            "dependency state is observed through a fixture-owned file, not a public plugin service API",
        ],
        "plugins": {},
        "assertions": [],
    }
    evidence["compiler_version"] = native_toolchain.compiler_version(compiler)
    log_path = None
    process = None
    bot = None
    try:
        with tempfile.TemporaryDirectory(prefix="plusmc-native-multi-") as temporary:
            root = Path(temporary)
            plugins_root = root / "plugins"
            plugins_root.mkdir()
            for name in PLUGIN_NAMES:
                stem = f"native-multi-{name}"
                suffix = native_toolchain.module_suffix()
                source = FIXTURES / f"multi_plugin_{name}.cpp"
                manifest = FIXTURES / f"multi_plugin_{name}.toml"
                module = root / f"{stem}{suffix}"
                command = compile_module(compiler, source, module)
                # Discover the dependent before its dependency. A loader that
                # simply uses directory order must fail the enable probe.
                plugin_dir = plugins_root / ("99-core" if name == "a" else "00-dependent")
                plugin_dir.mkdir()
                staged_manifest = plugin_dir / "+mc-plugin.toml"
                manifest_text = manifest.read_text(encoding="utf-8")
                if name == "b":
                    manifest_text += '\ndepends = ["multi-a >=1.0 <2.0"]\n'
                staged_manifest.write_text(manifest_text, encoding="utf-8")
                shutil.copy2(module, plugin_dir / module.name)
                evidence["plugins"][f"multi-{name}"] = {
                    "source": str(source),
                    "source_sha256": sha256(source),
                    "manifest_source_sha256": sha256(manifest),
                    "manifest_sha256": sha256(staged_manifest),
                    "manifest_content": manifest_text,
                    "module_sha256": sha256(module),
                    "compile_command": command,
                }

            log_path = root / "server.log"
            env = dict(os.environ)
            env["PLUSMC_KEEPALIVE_MS"] = "1200"
            env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "4000"
            env["PLUSMC_DAY_CYCLE"] = "0"
            env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
            env["PLUSMC_AUTOSAVE_SECS"] = "0"
            env["PLUSMC_NATIVE_MULTI_ENABLE_MARKER"] = str(root / "dependency-enabled")
            process, port = plugin_test.start(
                str(server), str(data_root), ["--plugins", str(plugins_root)],
                str(log_path), env)
            plugin_test.wait_for_log(log_path, "plugins: enabled multi-a")
            plugin_test.wait_for_log(log_path, "plugins: enabled multi-b")
            startup_log = log_path.read_text(encoding="utf-8", errors="replace")
            assert "multi-b confirmed dependency already enabled" in startup_log, startup_log[-3000:]
            for phase in ("on_load", "on_enable"):
                assert startup_log.index(f"[multi-a] multi-a {phase}") < \
                    startup_log.index(f"[multi-b] multi-b {phase}"), \
                    f"dependency {phase} ordering was not preserved: {startup_log[-3000:]}"
            evidence["assertions"].append("both plugins loaded and enabled in one server process")
            evidence["assertions"].append("dependency loaded and enabled before its dependent despite reversed directory order")
            evidence["assertions"].append("dependent observed dependency's completed enable side effect from its own on_enable")

            bot = plugin_test.Bot("MultiPluginBot", port)
            bot.join()

            bot.send_chat("/multi-a")
            wait_for_lines(bot, ["multi-a command dispatched"])
            bot.send_chat("/multi-b")
            wait_for_lines(bot, ["multi-b command dispatched"])
            evidence["assertions"].append("each plugin's distinct command reached its own handler")

            bot.send_chat("multi-plugin-probe")
            event_lines = wait_for_lines(
                bot, ["multi-a event dispatched", "multi-b event dispatched"])
            ordered_replies = [line for line in event_lines
                               if "multi-a event dispatched" in line or
                               "multi-b event dispatched" in line]
            assert len(ordered_replies) == 2 and \
                "multi-a event dispatched" in ordered_replies[0] and \
                "multi-b event dispatched" in ordered_replies[1], \
                f"listener registration order changed: {ordered_replies}"
            log_text = plugin_test.wait_for_log(log_path, "multi-a saw chat: multi-plugin-probe")
            log_text = plugin_test.wait_for_log(log_path, "multi-b saw chat: multi-plugin-probe")
            assert any("<MultiPluginBot> multi-plugin-probe" in line for line in event_lines), \
                f"normal chat relay was not preserved alongside both plugin replies: {event_lines}"
            evidence["assertions"].append("one real chat event dispatched to both plugin listeners")
            evidence["assertions"].append("normal chat relay continued after both listeners ran")

            for action in ("unload", "reload"):
                bot.send_chat(f"/plugins {action} multi-a")
                wait_for_lines(bot, [f"Cannot {action} plugin 'multi-a': multi-b depends on it"])
                # A refusal must preserve both live instances, not merely log
                # the right words while still queueing an unload or reload.
                for name in PLUGIN_NAMES:
                    bot.send_chat(f"/multi-{name}")
                    wait_for_lines(bot, [f"multi-{name} command dispatched"])
                active_log = log_path.read_text(encoding="utf-8", errors="replace")
                for name in PLUGIN_NAMES:
                    assert active_log.count(f"[multi-{name}] multi-{name} on_load") == 1, \
                        f"refused {action} recreated multi-{name}: {active_log[-3000:]}"
                    assert f"plugins: disabled multi-{name}" not in active_log, \
                        f"refused {action} disabled multi-{name}: {active_log[-3000:]}"
                evidence["assertions"].append(f"live {action} of dependency refused and both original command handlers remained usable")

            bot.close()
            bot = None
            code, final_log = plugin_test.stop(process, str(log_path))
            process = None
            assert code == 0, f"clean shutdown failed ({code}): {final_log[-2000:]}"
            assert "multi-b confirmed dependency still enabled during disable" in final_log, final_log[-3000:]
            for phase in ("on_disable", "on_unload"):
                assert final_log.index(f"[multi-b] multi-b {phase}") < \
                    final_log.index(f"[multi-a] multi-a {phase}"), \
                    f"reverse dependency {phase} ordering was not preserved: {final_log[-3000:]}"
            evidence["assertions"].append("dependent disabled and unloaded before its dependency and observed dependency still enabled")
            for name in PLUGIN_NAMES:
                key = f"multi-{name}"
                for phase in ("on_load", "on_enable", "on_disable", "on_unload"):
                    marker = f"[{key}] {key} {phase}"
                    # The host prefixes plugin log messages with the plugin name.
                    assert marker in final_log, f"missing {phase} callback marker for {key}"
                    if phase == "on_disable":
                        assert f"plugins: disabled {key}" in final_log, final_log[-2000:]
                    elif phase == "on_unload":
                        assert f"plugins: unloaded {key}" in final_log, final_log[-2000:]
                evidence["assertions"].append(f"{key} completed shutdown lifecycle")
            evidence["server_exit_code"] = code
            evidence["server_log_sha256"] = sha256(log_path)
            evidence["server_log_tail"] = final_log[-6000:]
            evidence["status"] = "passed"
            write_evidence(evidence_path, evidence)
            print("PASS: native dependency ordering, live unload/reload refusal, commands, chat and reverse shutdown verified")
            return 0
    except BaseException as error:
        if bot is not None:
            bot.close()
        if process is not None and process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        evidence["status"] = "failed"
        evidence["failure"] = repr(error)
        if log_path is not None and log_path.exists():
            evidence["server_log_tail"] = log_path.read_text(encoding="utf-8", errors="replace")[-6000:]
            evidence["server_log_sha256"] = sha256(log_path)
        write_evidence(evidence_path, evidence)
        raise


if __name__ == "__main__":
    raise SystemExit(main())
