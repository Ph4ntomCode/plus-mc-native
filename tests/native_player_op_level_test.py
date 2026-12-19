#!/usr/bin/env python3
"""Exercise the native player_op_level API through a live plugin command."""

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


HERE = Path(__file__).resolve().parent
MANIFEST = HERE / "fixtures" / "player_op_level_plugin.toml"


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for part in iter(lambda: stream.read(65536), b""):
            digest.update(part)
    return digest.hexdigest()


def check(bot, target, expected, assertions):
    bot.send_chat("/oplookup " + target)
    lines = plugin_test.chats(plugin_test.drain(bot, timeout=5.0))
    needle = f"player-op-level {target}={expected}"
    if not any(needle in line for line in lines):
        raise AssertionError(f"{needle!r} missing; saw {lines[-12:]}")
    assertions.append({"target": target, "expected": expected,
                        "observed": next(line for line in lines if needle in line),
                        "chat_lines": lines})


def run_case(server, data_root, module, root, label, ops, op_level, evidence):
    config = root / f"{label}-config"
    plugins = root / f"{label}-plugins"
    plugin_dir = plugins / "player-op-level-fixture"
    config.mkdir()
    plugin_dir.mkdir(parents=True)
    (config / "eula.txt").write_text("eula=true\n", encoding="utf-8")
    (config / "server.properties").write_text(
        f"op-permission-level={op_level}\n", encoding="utf-8")
    if ops is not None:
        (config / "ops.json").write_text(json.dumps(ops) + "\n", encoding="utf-8")
    shutil.copy2(MANIFEST, plugin_dir / "+mc-plugin.toml")
    shutil.copy2(module, plugin_dir / module.name)
    log_path = root / f"{label}.log"
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "1200"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "4000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_AUTOSAVE_SECS"] = "0"
    proc = None
    bot = None
    run = {"label": label, "ops_json": ops, "configured_op_level": op_level,
           "assertions": []}
    try:
        proc, port = plugin_test.start(
            str(server), str(data_root),
            ["--plugins", str(plugins), "--config-dir", str(config)], str(log_path), env)
        plugin_test.wait_for_log(log_path, "plugins: enabled player-op-level-fixture")
        bot = plugin_test.Bot("OpsAdmin" if ops else "Guest", port)
        bot.join()
        if ops is None:
            check(bot, "Guest", -1, run["assertions"])
            check(bot, "unknown", -1, run["assertions"])
        else:
            check(bot, "opsadmin", 4, run["assertions"])
            check(bot, "OpsNoOp", op_level, run["assertions"])
            check(bot, "Guest", -1, run["assertions"])
        bot.close()
        bot = None
        code, log = plugin_test.stop(proc, str(log_path))
        proc = None
        if code != 0:
            raise AssertionError(f"{label} server exited {code}: {log[-2000:]}")
        run.update(status="passed", server_exit_code=code,
                   server_log_sha256=sha256(log_path), server_log_tail=log[-6000:])
        evidence["runs"].append(run)
    except BaseException:
        if bot is not None:
            bot.close()
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        run["status"] = "failed"
        if log_path.exists():
            run["server_log_sha256"] = sha256(log_path)
            run["server_log_tail"] = log_path.read_text(encoding="utf-8", errors="replace")[-6000:]
        evidence["runs"].append(run)
        raise


def main():
    if len(sys.argv) != 5:
        print("usage: native_player_op_level_test.py <server> <vanilla-data> "
              "<plugin-module> <evidence-json>", file=sys.stderr)
        return 2
    server, data_root, module, output = map(Path, sys.argv[1:])
    evidence = {
        "acceptance": "native player_op_level API through a live plugin command",
        "status": "running", "server": str(server.resolve()),
        "server_sha256": sha256(server), "module": str(module.resolve()),
        "module_sha256": sha256(module), "fixture_manifest": str(MANIFEST),
        "fixture_manifest_sha256": sha256(MANIFEST), "platform": platform.platform(),
        "runs": [], "known_limits": [
            "Offline-mode player names are used; UUID identity is not exercised.",
            "The fixture reads operator levels but does not mutate the ops registry.",
        ],
    }
    try:
        with tempfile.TemporaryDirectory(prefix="plusmc-native-op-level-") as temp:
            root = Path(temp)
            run_case(server, data_root, module, root, "no-ops", None, 2, evidence)
            run_case(server, data_root, module, root, "ops", [
                {"uuid": "11111111-1111-1111-1111-111111111111",
                 "name": "OpsAdmin", "level": 4, "bypassesPlayerLimit": False},
                {"uuid": "22222222-2222-2222-2222-222222222222",
                 "name": "OpsNoOp", "level": 0, "bypassesPlayerLimit": False},
            ], 2, evidence)
        evidence["status"] = "passed"
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(evidence, indent=2, sort_keys=True) + "\n",
                          encoding="utf-8")
        print("PASS: native player_op_level returned unlisted, explicit, and fallback levels")
        return 0
    except BaseException as error:
        evidence["status"] = "failed"
        evidence["failure"] = repr(error)
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(evidence, indent=2, sort_keys=True) + "\n",
                          encoding="utf-8")
        raise


if __name__ == "__main__":
    raise SystemExit(main())
