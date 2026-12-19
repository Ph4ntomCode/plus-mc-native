#!/usr/bin/env python3
"""Observe a real golden-apple use through a native plugin on a live server.

The plugin equips one apple using the native inventory API and subscribes to
PMC_EVENT_ITEM_USE. A real protocol client uses the item, advances its consume
clock, and verifies both the event payload and the resulting effects and empty
inventory slot. An optional final argument writes reproducible JSON evidence.
"""
import hashlib
import json
import os
import platform
import shutil
import struct
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import plugin_test  # noqa: E402
import native_toolchain  # noqa: E402


HERE = Path(__file__).resolve().parent
FIXTURE = HERE / "fixtures" / "consumable_item_use_event_plugin.cpp"
PLUGIN_NAME = "consumable-event-probe"
SB_FLYING = 0x21
SB_SET_CARRIED_ITEM = 0x36
SB_USE_ITEM = 0x43
CB_UPDATE_MOB_EFFECT = 0x87
ITEM_GOLDEN_APPLE = "minecraft:golden_apple"
EXPECTED_EFFECTS = {
    9: (1, 100),   # Regeneration II, 100 ticks.
    21: (0, 2400),  # Absorption I, 2400 ticks.
}


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for part in iter(lambda: stream.read(65536), b""):
            digest.update(part)
    return digest.hexdigest()


def write_evidence(path, value):
    encoded = json.dumps(value, indent=2, sort_keys=True) + "\n"
    if path is not None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(encoded, encoding="utf-8")
    else:
        print(encoded, end="", flush=True)


def compile_fixture(compiler, output):
    return native_toolchain.compile_module(compiler, FIXTURE, HERE.parent / 'src', output)


def read_varint(body, pos=0):
    value = shift = 0
    while pos < len(body):
        byte = body[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            return value, pos
    raise AssertionError("truncated VarInt in update_mob_effect")


def decode_effect(body):
    entity, pos = read_varint(body)
    effect, pos = read_varint(body, pos)
    amplifier, pos = read_varint(body, pos)
    duration, pos = read_varint(body, pos)
    if pos >= len(body):
        raise AssertionError("update_mob_effect omitted flags")
    flags = body[pos]
    pos += 1
    if pos != len(body):
        raise AssertionError(f"update_mob_effect has {len(body) - pos} trailing bytes")
    return entity, effect, amplifier, duration, flags


def wait_for_chat(bot, needle, timeout=plugin_test.STEP_TIMEOUT):
    seen = []
    deadline = plugin_test.time.time() + timeout
    while plugin_test.time.time() < deadline:
        seen.extend(plugin_test.chats(plugin_test.drain(bot, timeout=0.5)))
        matches = [line for line in seen if needle in line]
        if matches:
            return matches[-1]
    raise AssertionError(f"chat reply {needle!r} was not received; saw {seen[-20:]}")


def run(server, data_root, compiler, evidence_path):
    evidence = {
        "acceptance": "native PMC_EVENT_ITEM_USE from real golden-apple gameplay",
        "status": "running",
        "server": str(server),
        "server_sha256": sha256(server),
        "data_root": str(data_root),
        "platform": platform.platform(),
        "compiler": str(compiler),
        "fixture": str(FIXTURE),
        "fixture_sha256": sha256(FIXTURE),
        "test_script": str(Path(__file__).resolve()),
        "test_script_sha256": sha256(Path(__file__).resolve()),
        "assertions": [],
    }
    evidence["compiler_version"] = native_toolchain.compiler_version(compiler)
    process = None
    bot = None
    log_path = None
    try:
        with tempfile.TemporaryDirectory(prefix="plusmc-consumable-event-") as temporary:
            root = Path(temporary)
            plugins_root = root / "plugins"
            plugin_dir = plugins_root / PLUGIN_NAME
            config_dir = root / "config"
            plugin_dir.mkdir(parents=True)
            config_dir.mkdir()
            (config_dir / "eula.txt").write_text("eula=true\n", encoding="utf-8")

            suffix = native_toolchain.module_suffix()
            module = root / f"consumable-event-probe{suffix}"
            compile_command = compile_fixture(compiler, module)
            evidence["compile_command"] = compile_command
            evidence["module_sha256"] = sha256(module)
            shutil.copy2(module, plugin_dir / module.name)
            manifest = plugin_dir / "+mc-plugin.toml"
            manifest.write_text(
                'name = "consumable-event-probe"\n'
                'version = "1.0.0"\n'
                'api = 1\n'
                'library = "consumable-event-probe"\n'
                'entry = "pmc_plugin_entry"\n'
                'author = "+MC"\n'
                'description = "Live golden-apple item-use event regression."\n',
                encoding="utf-8")
            evidence["manifest_sha256"] = sha256(manifest)

            log_path = root / "server.log"
            env = dict(os.environ)
            env["PLUSMC_KEEPALIVE_MS"] = "1200"
            env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "4000"
            env["PLUSMC_DAY_CYCLE"] = "0"
            env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
            env["PLUSMC_AUTOSAVE_SECS"] = "0"
            process, port = plugin_test.start(
                str(server), str(data_root),
                ["--plugins", str(plugins_root), "--config-dir", str(config_dir)],
                str(log_path), env)
            plugin_test.wait_for_log(log_path, f"plugins: enabled {PLUGIN_NAME}")
            evidence["assertions"].append("native fixture loaded and enabled")

            bot = plugin_test.Bot("AppleBot", port)
            bot.join()
            bot.send_chat("/consumable-probe-arm")
            arm_reply = wait_for_chat(bot, "(consumable-event-probe) arm rc=0")
            evidence["arm_reply"] = arm_reply
            bot.send_chat("/consumable-probe-status")
            armed_reply = wait_for_chat(bot, "(consumable-event-probe) slot rc=0")
            if f"item={ITEM_GOLDEN_APPLE} count=1" not in armed_reply:
                raise AssertionError(f"fixture did not equip one golden apple: {armed_reply}")
            evidence["armed_inventory_reply"] = armed_reply
            evidence["assertions"].append(
                "native inventory API equipped one golden apple in hotbar slot 0")

            bot.send(SB_SET_CARRIED_ITEM, struct.pack(">h", 0))
            plugin_test.drain(bot, timeout=0.2)
            bot.send(SB_USE_ITEM,
                     plugin_test.varint(0) + plugin_test.varint(23) +
                     struct.pack(">ff", 0.0, 0.0))
            expected_event = (
                "consumable-event-probe event player=AppleBot "
                "item=minecraft:golden_apple cancelable=0 block=<null>")
            plugin_test.wait_for_log(log_path, expected_event)
            event_lines = [line for line in plugin_test.read_log(str(log_path)).splitlines()
                           if expected_event in line]
            evidence["event_log_line"] = event_lines[-1]
            evidence["assertions"].append(
                "PMC_EVENT_ITEM_USE dispatched the golden-apple payload to the native callback")

            # The packet-driven survival clock makes these 32 client ticks the
            # apple's full 1.6-second consume interval, independent of host speed.
            for _ in range(32):
                bot.send(SB_FLYING, bytes([1]))
            packets = plugin_test.drain(bot, timeout=1.5)
            effects = [decode_effect(body) for packet_id, body in packets
                       if packet_id == CB_UPDATE_MOB_EFFECT]
            observed = {effect: (amp, duration) for _, effect, amp, duration, _ in effects}
            if {effect: observed.get(effect) for effect in EXPECTED_EFFECTS} != EXPECTED_EFFECTS:
                raise AssertionError(
                    f"golden-apple effects differ: expected {EXPECTED_EFFECTS}, got {effects}")
            if any(entity != bot.entity_id or flags != 14
                   for entity, _, _, _, flags in effects):
                raise AssertionError(f"unexpected effect recipient or flags: {effects}")
            evidence["golden_apple_effects"] = effects
            evidence["assertions"].append(
                "real gameplay applied golden-apple Regeneration II and Absorption I")

            bot.send_chat("/consumable-probe-status")
            consumed_reply = wait_for_chat(bot, "(consumable-event-probe) slot rc=0")
            if "count=0" not in consumed_reply:
                raise AssertionError(f"completed use did not consume the apple: {consumed_reply}")
            evidence["consumed_inventory_reply"] = consumed_reply
            evidence["assertions"].append("completed survival use emptied the one-item stack")

            bot.close()
            bot = None
            code, final_log = plugin_test.stop(process, str(log_path))
            process = None
            if code != 0:
                raise AssertionError(f"server did not stop cleanly (exit {code}): {final_log[-2000:]}")
            event_count = sum(expected_event in line for line in final_log.splitlines())
            if event_count != 1:
                raise AssertionError(f"one golden-apple use emitted {event_count} events")
            evidence["event_count"] = event_count
            evidence["server_exit_code"] = code
            evidence["server_log_sha256"] = sha256(log_path)
            evidence["server_log_tail"] = final_log[-5000:]
            evidence["status"] = "passed"
    except BaseException as exc:
        evidence["status"] = "failed"
        evidence["error"] = f"{type(exc).__name__}: {exc}"
        if log_path is not None and log_path.exists():
            evidence["server_log_tail"] = plugin_test.read_log(str(log_path))[-8000:]
            evidence["server_log_sha256"] = sha256(log_path)
        raise
    finally:
        if bot is not None:
            bot.close()
        if process is not None:
            try:
                plugin_test.stop(process, str(log_path))
            except Exception:
                process.kill()
                process.wait(timeout=5)
        if evidence.get("status") != "running":
            write_evidence(evidence_path, evidence)
    return 0


def main():
    if len(sys.argv) not in (4, 5):
        print("usage: native_consumable_item_use_event_test.py "
              "<plusmc-binary> <data-root> <cxx> [evidence-json]",
              file=sys.stderr)
        return 2
    server = Path(sys.argv[1]).resolve()
    data_root = Path(sys.argv[2]).resolve()
    compiler = Path(sys.argv[3]).resolve()
    evidence_path = Path(sys.argv[4]).resolve() if len(sys.argv) == 5 else None
    return run(server, data_root, compiler, evidence_path)


if __name__ == "__main__":
    raise SystemExit(main())
