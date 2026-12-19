#!/usr/bin/env python3
"""Keep a live native plugin usable when reload validation/candidates fail.

Uses the ordinary greeter shared module, a real server and an offline protocol
client. It covers malformed disk inputs and failures opening, validating, loading
or enabling a replacement after preflight.
"""
import hashlib
import contextlib
import json
import os
import platform
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import plugin_test  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "examples/greeter/+mc-plugin.toml"
FIXTURE = ROOT / "examples/greeter/greeter.cpp"


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for part in iter(lambda: stream.read(65536), b""):
            digest.update(part)
    return digest.hexdigest()


def lifecycle_counts(log):
    return {needle: log.count(needle) for needle in (
        "plugins: loaded greeter ", "plugins: enabled greeter",
        "[greeter] enabled", "[greeter] disabled", "plugins: disabled greeter",
        "plugins: unloaded greeter", "plugins: reloaded greeter ")}


def command(bot, text, expected):
    bot.send_chat(text)
    lines = plugin_test.chats(plugin_test.drain(bot, timeout=5.0))
    assert any(expected in line for line in lines), \
        f"{text} did not produce {expected!r}: {lines}"
    return {"command": text, "expected": expected, "observed_chat": lines}


def wait_new_log(log_path, offset, needle, proc):
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        tail = plugin_test.read_log(str(log_path))[offset:]
        if needle in tail:
            return tail
        assert proc.poll() is None, f"server exited waiting for {needle}: {tail}"
        time.sleep(0.05)
    raise AssertionError(f"{needle} absent from new log: {tail}")


def main():
    if len(sys.argv) != 8:
        print("usage: native_reload_preflight_test.py <server> <vanilla-data> "
              "<greeter-module> <bad-descriptor-module> <refusing-load-module> "
              "<throwing-enable-module> <evidence-json>", file=sys.stderr)
        return 2
    server, data, module, bad_descriptor, refusing_load, throwing_enable, evidence_path = \
        map(lambda p: Path(p).resolve(), sys.argv[1:])
    candidates = {
        "bad-descriptor": bad_descriptor,
        "refusing-load": refusing_load,
        "throwing-enable": throwing_enable,
    }
    evidence = {
        "acceptance": "native reload failures preserve a usable original plugin",
        "status": "running", "platform": platform.platform(),
        "invocation": [sys.executable, str(Path(__file__).resolve()),
                       str(server), str(data), str(module), str(bad_descriptor),
                       str(refusing_load), str(throwing_enable), str(evidence_path)],
        "artifacts": {label: {"path": str(path), "sha256": sha256(path)}
                      for label, path in (("server", server), ("module", module),
                                          ("fixture_source", FIXTURE),
                                          ("fixture_manifest", MANIFEST),
                                          ("test_script", Path(__file__).resolve()),
                                          *((label, path) for label, path in candidates.items()))},
        "cases": [],
        "known_limits": [
            "Repository-authored greeter artifact; this is not independent third-party compatibility evidence.",
            "Replacement failure modules are test fixtures, not independently published plugins.",
            "Covers manifest/config/dependency validation, module/descriptor/load/enable failures, an enable barrier, and executable replacement with command/event/task/async callbacks.",
            "Plugin registration and lifecycle publication are staged; arbitrary filesystem or world changes made directly during candidate lifecycle hooks cannot be rolled back.",
            "Executed on the recorded host platform with an offline-mode protocol client.",
        ],
    }
    proc = bot = None
    log_path = None
    tempdir = tempfile.TemporaryDirectory(prefix="plusmc-native-reload-preflight-")
    try:
        # Keep the directory until failure evidence has been saved as well.
        with contextlib.nullcontext(tempdir.name) as temp:
            root = Path(temp)
            config_dir = root / "config"
            config_dir.mkdir()
            (config_dir / "eula.txt").write_text("eula=true\n", encoding="utf-8")
            plugins = root / "plugins"
            plugin = plugins / "greeter"
            plugin.mkdir(parents=True)
            manifest = plugin / "+mc-plugin.toml"
            manifest_text = MANIFEST.read_text(encoding="utf-8")
            manifest.write_text(manifest_text, encoding="utf-8")
            staged_module = plugin / module.name
            shutil.copy2(module, staged_module)
            staged_candidates = {}
            for label, source in candidates.items():
                staged = plugin / source.name
                shutil.copy2(source, staged)
                staged_candidates[label] = staged
            invalid_module = plugin / f"native-reload-invalid{module.suffix}"
            invalid_module.write_bytes(b"not a shared library\n")
            plugin_data = plugin / "data"
            plugin_data.mkdir()
            config = plugin_data / "config.toml"
            config_text = 'greeting = "preflight-original"\nheartbeat_ticks = 20\ndebug = false\n'
            config.write_text(config_text, encoding="utf-8")
            persistent_data = plugin_data / "operator-data.bin"
            persistent_data.write_bytes(b"persistent native plugin data\x00\xff\n")
            persistent_data_hash = sha256(persistent_data)
            log_path = root / "server.log"
            env = dict(os.environ)
            env.update(PLUSMC_KEEPALIVE_MS="1200", PLUSMC_KEEPALIVE_TIMEOUT_MS="4000",
                       PLUSMC_DAY_CYCLE="0", PLUSMC_AUTOSAVE_SECS="0")
            proc, port = plugin_test.start(str(server), str(data),
                ["--plugins", str(plugins), "--config-dir", str(config_dir)], str(log_path), env)
            plugin_test.wait_for_log(str(log_path), "plugins: enabled greeter")
            bot = plugin_test.Bot("ReloadBot", port)
            bot.join()
            evidence["initial_command"] = command(bot, "/greet Before", "Hello, Before!")
            baseline = lifecycle_counts(plugin_test.read_log(str(log_path)))

            def restore():
                manifest.write_text(manifest_text, encoding="utf-8")
                config.write_text(config_text, encoding="utf-8")
                if not staged_module.exists():
                    shutil.copy2(module, staged_module)

            def replace_executable(source):
                # Publish by rename so the currently mapped image is never
                # modified in place. Keep the manifest library path unchanged.
                incoming = staged_module.with_name(staged_module.name + ".incoming")
                shutil.copy2(source, incoming)
                os.replace(incoming, staged_module)

            def with_library(name):
                return re.sub(r"^library\s*=.*$", f"library = \"{name}\"",
                              manifest_text, flags=re.M)

            def refuse(label, mutation, reason):
                restore()
                mutation()
                offset = len(plugin_test.read_log(str(log_path)))
                item = {"case": label, "expected_failure_reason": reason,
                        "manifest_sha256": sha256(manifest),
                        "config_sha256": sha256(config),
                        "module_present": staged_module.exists()}
                item["request"] = command(bot, "/plugins reload greeter", "Reloading plugin 'greeter'")
                tail = wait_new_log(log_path, offset, "plugins: reload greeter failed:", proc)
                assert reason in tail, f"wrong refusal for {label}: {tail}"
                item["failure_log"] = tail
                item["commands_after_refusal"] = [
                    command(bot, "/greet Survived", "Hello, Survived!"),
                    command(bot, "/config greeting", '(config) greeting = "preflight-original"')]
                counts = lifecycle_counts(plugin_test.read_log(str(log_path)))
                assert counts == baseline, f"{label} retired/reloaded the plugin: {counts} != {baseline}"
                item["lifecycle_counts_after_refusal"] = counts
                item["status"] = "passed"
                evidence["cases"].append(item)

            refuse("malformed-manifest", lambda: manifest.write_text("not a manifest\n", encoding="utf-8"),
                   "expected key = value")
            refuse("manifest-abi-mismatch", lambda: manifest.write_text(
                re.sub(r"^api\s*=.*$", "api = 999", manifest_text, flags=re.M), encoding="utf-8"),
                "manifest wants ABI 999")
            refuse("manifest-name-changed", lambda: manifest.write_text(
                re.sub(r"^name\s*=.*$", 'name = "renamed"', manifest_text, flags=re.M), encoding="utf-8"),
                "manifest now names 'renamed'")
            refuse("missing-dependency", lambda: manifest.write_text(
                manifest_text + '\ndepends = ["missing-preflight-dependency"]\n', encoding="utf-8"),
                "which is not loaded")
            refuse("self-dependency", lambda: manifest.write_text(
                manifest_text + '\ndepends = ["greeter"]\n', encoding="utf-8"),
                "cannot depend on itself")
            refuse("malformed-config", lambda: config.write_text("greeting = invalid bare text\n", encoding="utf-8"),
                "value must be a quoted string")
            refuse("missing-module", staged_module.unlink, "module")

            def refuse_candidate(label, staged, reason, expected_log):
                restore()
                manifest.write_text(with_library(Path(staged.name).stem), encoding="utf-8")
                candidate_config_text = config_text.replace("preflight-original",
                                                          "uncommitted-candidate")
                config.write_text(candidate_config_text, encoding="utf-8")
                offset = len(plugin_test.read_log(str(log_path)))
                item = {"case": label, "expected_failure_reason": reason,
                        "candidate_module_sha256": sha256(staged)}
                item["request"] = command(bot, "/plugins reload greeter",
                                             "Reloading plugin 'greeter'")
                tail = wait_new_log(log_path, offset, expected_log, proc)
                item["failure_log"] = tail
                assert config.read_text(encoding="utf-8") == candidate_config_text, \
                    f"{label}: reload changed configuration on disk"
                assert sha256(persistent_data) == persistent_data_hash, \
                    f"{label}: reload changed persistent plugin data"
                if label != "descriptor-name-mismatch":
                    assert (plugin_data / "candidate-config-observed").read_text(
                        encoding="utf-8") == "uncommitted-candidate"
                    item["candidate_read_fresh_config"] = True
                restore()
                counts = lifecycle_counts(plugin_test.read_log(str(log_path)))
                assert counts["[greeter] disabled"] == baseline["[greeter] disabled"], \
                    f"{label} disabled the original greeter: {counts}"
                item["commands_after_refusal"] = [
                    command(bot, "/greet Survived", "Hello, Survived!"),
                    command(bot, "/config greeting",
                            '(config) greeting = \"preflight-original\"')]
                assert not any(plugin_data.glob("candidate-*-ran")), \
                    f"{label}: staged callback ran before commit"
                command(bot, "/reloadcandidate", "Unknown command")
                suggestions = plugin_test.suggest(bot, "setweather dyn", 7000)
                assert suggestions[3] == ["dyn_ReloadBot"], suggestions
                item["original_suggestions_after_refusal"] = suggestions
                item["persistent_data_sha256"] = sha256(persistent_data)
                heartbeat_offset = len(plugin_test.read_log(str(log_path)))
                wait_new_log(log_path, heartbeat_offset, "heartbeat at tick", proc)
                item["candidate_callbacks_blocked"] = True
                item["original_heartbeat_preserved"] = True
                item["status"] = "passed"
                evidence["cases"].append(item)

            invalid_library = invalid_module.stem
            manifest.write_text(with_library(invalid_library), encoding="utf-8")
            offset = len(plugin_test.read_log(str(log_path)))
            invalid_case = {"case": "invalid-module-image",
                            "candidate_module_sha256": sha256(invalid_module),
                            "expected_failure_reason": "module did not load"}
            invalid_case["request"] = command(bot, "/plugins reload greeter",
                                                 "Reloading plugin 'greeter'")
            invalid_case["failure_log"] = wait_new_log(
                log_path, offset, "plugins: reload greeter failed: the module did not load", proc)
            restore()
            counts = lifecycle_counts(plugin_test.read_log(str(log_path)))
            assert counts["[greeter] disabled"] == baseline["[greeter] disabled"], \
                f"invalid module image disabled the original greeter: {counts}"
            invalid_case["commands_after_refusal"] = [
                command(bot, "/greet Survived", "Hello, Survived!"),
                command(bot, "/config greeting",
                        '(config) greeting = \"preflight-original\"')]
            invalid_case["status"] = "passed"
            evidence["cases"].append(invalid_case)

            refuse_candidate("descriptor-name-mismatch", staged_candidates["bad-descriptor"],
                             "descriptor name mismatch",
                             "descriptor name 'not-greeter' does not match the manifest")
            refuse_candidate("on-load-refusal", staged_candidates["refusing-load"],
                             "on_load refuses", "on_load refused the plugin (1)")
            refuse_candidate("on-enable-exception", staged_candidates["throwing-enable"],
                             "on_enable throws",
                             "on_enable failed; rolling back registrations and unloading the plugin")

            # Hold enable open deterministically while a session attempts both
            # old and staged commands. The tick thread is in enable, so this
            # also exercises the independent async worker's staged-work gate.
            restore()
            manifest.write_text(with_library(staged_candidates["throwing-enable"].stem), encoding="utf-8")
            config.write_text(config_text.replace("preflight-original", "gated-candidate"),
                              encoding="utf-8")
            (plugin_data / "gate-enable").touch()
            bot.send_chat("/plugins reload greeter")
            deadline = time.monotonic() + 10
            while not (plugin_data / "candidate-enable-entered").exists():
                assert time.monotonic() < deadline, "candidate never entered enable gate"
                assert proc.poll() is None, "server exited in enable gate"
                time.sleep(0.02)
            plugin_test.drain(bot, timeout=0.2)
            gate = {"case": "candidate-enable-dispatch-gate"}
            try:
                gate["original_command_during_enable"] = command(bot, "/greet DuringEnable", "Hello, DuringEnable!")
                gate["original_config_during_enable"] = command(
                    bot, "/config greeting", '(config) greeting = "preflight-original"')
                assert (plugin_data / "candidate-config-observed").read_text(
                    encoding="utf-8") == "gated-candidate"
                gate["candidate_config_during_enable"] = "gated-candidate"
                gate["candidate_command_during_enable"] = command(bot, "/reloadcandidate", "Unknown command")
                snapshot = command(bot, "/plugins", "greeter 1.13.0 (enabled)")
                assert sum(line.startswith("greeter ") for line in snapshot["observed_chat"]) == 1, snapshot
                gate["visible_plugin_snapshot"] = snapshot
                suggestion = plugin_test.suggest(bot, "reloadcandidate ", 7001)
                assert suggestion[3] == [], f"staged suggestions leaked: {suggestion}"
                gate["staged_command_suggestions"] = suggestion
                collision_suggestions = plugin_test.suggest(bot, "setweather dyn", 7002)
                assert collision_suggestions[3] == ["dyn_ReloadBot"], collision_suggestions
                gate["original_suggestions_during_enable"] = collision_suggestions
                assert not any(plugin_data.glob("candidate-*-ran")), "candidate callback escaped enable gate"
            finally:
                offset = len(plugin_test.read_log(str(log_path)))
                (plugin_data / "release-enable").touch()
            wait_new_log(log_path, offset, "on_enable failed; rolling back registrations", proc)
            gate["original_command_after_rollback"] = command(bot, "/greet RolledBack", "Hello, RolledBack!")
            command(bot, "/reloadcandidate", "Unknown command")
            assert not any(plugin_data.glob("candidate-*-ran")), "candidate callback survived rollback"
            gate["status"] = "passed"
            evidence["cases"].append(gate)

            restore()
            before_success = lifecycle_counts(plugin_test.read_log(str(log_path)))
            config.write_text(config_text.replace("preflight-original", "preflight-restored"), encoding="utf-8")
            offset = len(plugin_test.read_log(str(log_path)))
            evidence["successful_reload_request"] = command(
                bot, "/plugins reload greeter", "Reloading plugin 'greeter'")
            evidence["successful_reload_log"] = wait_new_log(
                log_path, offset, "plugins: reloaded greeter 1.13.0", proc)
            evidence["commands_after_success"] = [
                command(bot, "/config greeting", '(config) greeting = "preflight-restored"'),
                command(bot, "/greet Restored", "Hello, Restored!")]
            final_counts = lifecycle_counts(plugin_test.read_log(str(log_path)))
            expected = dict(before_success)
            for key in expected:
                expected[key] += 1
            assert final_counts == expected, f"successful reload lifecycle: {final_counts} != {expected}"
            evidence["successful_reload_lifecycle_counts"] = final_counts
            # Replace the executable at the same manifest path, proving the
            # loader opens a fresh image even while the old image stays mapped.
            (plugin_data / "gate-enable").unlink()
            (plugin_data / "allow-enable").touch()
            manifest_before_replacement = sha256(manifest)
            replace_executable(staged_candidates["throwing-enable"])
            assert sha256(manifest) == manifest_before_replacement
            replacement_module_sha256 = sha256(staged_module)
            assert replacement_module_sha256 != sha256(module)
            offset = len(plugin_test.read_log(str(log_path)))
            command(bot, "/plugins reload greeter", "Reloading plugin 'greeter'")
            wait_new_log(log_path, offset, "plugins: reloaded greeter", proc)
            code_change = {"case": "same-path-executable-replacement",
                           "manifest_sha256_before": manifest_before_replacement,
                           "manifest_sha256_after": sha256(manifest),
                           "original_module_sha256": sha256(module),
                           "replacement_module_sha256": replacement_module_sha256,
                           "manifest_library_path_unchanged": True,
                           "candidate_command": command(bot, "/reloadcandidate", "replacement code active"),
                           "shared_command_replaced": command(bot, "/greet NewCode", "replacement code active"),
                           "old_command_removed": command(bot, "/config greeting", "Unknown command")}
            collision_suggestions = plugin_test.suggest(bot, "setweather dyn", 7003)
            assert collision_suggestions[3] == ["dyn_candidate"], collision_suggestions
            code_change["shared_suggestions_replaced"] = collision_suggestions
            deadline = time.monotonic() + 5
            expected_markers = ["candidate-event-ran", "candidate-task-ran", "candidate-async-ran",
                                "candidate-command-ran", "candidate-suggestion-ran"]
            while not all((plugin_data / name).exists() for name in expected_markers):
                assert time.monotonic() < deadline, "committed candidate callbacks did not run"
                time.sleep(0.02)
            restore()
            replace_executable(module)
            assert sha256(manifest) == manifest_before_replacement
            assert sha256(staged_module) == sha256(module)
            offset = len(plugin_test.read_log(str(log_path)))
            command(bot, "/plugins reload greeter", "Reloading plugin 'greeter'")
            wait_new_log(log_path, offset, "plugins: reloaded greeter", proc)
            code_change["original_code_restored"] = command(bot, "/greet CodeRestored", "Hello, CodeRestored!")
            command(bot, "/reloadcandidate", "Unknown command")
            restored_suggestions = plugin_test.suggest(bot, "setweather dyn", 7004)
            assert restored_suggestions[3] == ["dyn_ReloadBot"], restored_suggestions
            code_change["original_suggestions_restored"] = restored_suggestions
            assert sha256(persistent_data) == persistent_data_hash
            code_change["persistent_data_sha256"] = sha256(persistent_data)
            code_change.update(callback_markers=expected_markers, status="passed")
            evidence["cases"].append(code_change)
            staged_images = sorted(path.name for path in plugin.glob(".pmc-reload-*"))
            assert len(staged_images) == 1, f"retired reload images accumulated: {staged_images}"
            evidence["active_reload_images_before_shutdown"] = staged_images
            bot.close()
            bot = None
            code, log = plugin_test.stop(proc, str(log_path))
            proc = None
            assert code == 0, f"unclean server exit {code}: {log[-2000:]}"
            assert not list(plugin.glob(".pmc-reload-*")), "reload images survived shutdown"
            evidence["reload_image_cleanup_after_shutdown"] = True
            evidence.update(server_exit_code=code, server_log_sha256=sha256(log_path),
                            server_log=log, status="passed")
    except BaseException as error:
        evidence.update(status="failed", failure=repr(error))
        if bot is not None:
            bot.close()
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        if log_path is not None and log_path.exists():
            evidence["server_log"] = log_path.read_text(encoding="utf-8", errors="replace")
        raise
    finally:
        evidence_path.parent.mkdir(parents=True, exist_ok=True)
        evidence_path.write_text(json.dumps(evidence, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        tempdir.cleanup()
    print("PASS: reload failures preserved the original; staged dispatch stayed gated; executable replacements worked")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
