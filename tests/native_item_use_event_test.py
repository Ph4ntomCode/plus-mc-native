#!/usr/bin/env python3
"""Verify native in-air and block-targeted item-use events on a live server.

The fixture registers tick, PMC_EVENT_ITEM_USE, and PMC_EVENT_ITEM_USE_ON
observers. A real client uses a snowball, then flint and steel on a live TNT
block. The test checks event payloads, projectile/gameplay effects, and that
the block-targeted event cancellation preserves the TNT and tool. An optional
final argument writes the machine-readable run record to a JSON file.
"""
import hashlib
import json
import os
import platform
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import plugin_test  # noqa: E402
import native_toolchain  # noqa: E402


HERE = Path(__file__).resolve().parent
FIXTURE = HERE / "fixtures" / "item_use_event_plugin.cpp"
PLUGIN_NAME = "item-use-probe"
SNOWBALL_ENTITY_TYPE = 123
SB_SET_CARRIED_ITEM = 0x36
SB_USE_ITEM = 0x43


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


def wait_for_chat(bot, needle, timeout=plugin_test.STEP_TIMEOUT):
    seen = []
    deadline = plugin_test.time.time() + timeout
    while plugin_test.time.time() < deadline:
        lines = plugin_test.chats(plugin_test.drain(bot, timeout=0.5))
        seen.extend(lines)
        matches = [line for line in seen if needle in line]
        if matches:
            return matches[-1], seen
    raise AssertionError(f"chat reply {needle!r} was not received; saw {seen[-20:]}")


def send_use_item(bot, sequence=1):
    # ServerboundUseItem: hand, sequence, yaw and pitch.
    bot.send(SB_USE_ITEM, plugin_test.varint(0) + plugin_test.varint(sequence) +
             plugin_test.struct.pack(">ff", 0.0, 0.0))


def run(server, data_root, compiler, evidence_path):
    evidence = {
        "acceptance": "native PMC_EVENT_ITEM_USE from a real in-air snowball use",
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
        with tempfile.TemporaryDirectory(prefix="plusmc-item-use-event-") as temporary:
            root = Path(temporary)
            plugins_root = root / "plugins"
            plugin_dir = plugins_root / PLUGIN_NAME
            config_dir = root / "config"
            plugin_dir.mkdir(parents=True)
            config_dir.mkdir()
            (config_dir / "eula.txt").write_text("eula=true\n", encoding="utf-8")

            suffix = native_toolchain.module_suffix()
            module = root / f"item-use-probe{suffix}"
            compile_command = compile_fixture(compiler, module)
            evidence["compile_command"] = compile_command
            evidence["module_sha256"] = sha256(module)
            shutil.copy2(module, plugin_dir / module.name)
            manifest = plugin_dir / "+mc-plugin.toml"
            manifest.write_text(
                'name = "item-use-probe"\n'
                'version = "1.0.0"\n'
                'api = 1\n'
                'library = "item-use-probe"\n'
                'entry = "pmc_plugin_entry"\n'
                'author = "+MC"\n'
                'description = "Live in-air item-use event acceptance fixture."\n',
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

            bot = plugin_test.Bot("PluginBot", port)
            bot.join()
            plugin_test.wait_for_log(log_path, "item-use-probe tick callback")
            evidence["assertions"].append("registered PMC_EVENT_TICK callback ran")

            bot.send_chat("/probe-arm")
            arm_reply, _ = wait_for_chat(bot, "(item-use-probe) arm rc=0")
            evidence["arm_reply"] = arm_reply
            bot.send_chat("/probe-status")
            armed_reply, _ = wait_for_chat(bot, "(item-use-probe) slot rc=0")
            if "item=minecraft:snowball count=1" not in armed_reply:
                raise AssertionError(f"fixture did not equip exactly one snowball: {armed_reply}")
            evidence["armed_inventory_reply"] = armed_reply
            evidence["assertions"].append("plugin inventory API equipped one snowball in slot 0")

            # Keep the active hotbar slot explicit so the packet addresses the
            # item the fixture just installed.
            bot.send(SB_SET_CARRIED_ITEM, plugin_test.struct.pack(">h", 0))
            plugin_test.drain(bot, timeout=0.2)
            send_use_item(bot, sequence=17)
            expected_event = (
                "item-use-probe event player=PluginBot item=minecraft:snowball "
                "cancelable=0 block=<null>")
            plugin_test.wait_for_log(log_path, expected_event)
            observed_event_lines = [
                line for line in plugin_test.read_log(str(log_path)).splitlines()
                if expected_event in line]
            evidence["event_log_line"] = observed_event_lines[-1]
            evidence["assertions"].append(
                "PMC_EVENT_ITEM_USE delivered player, item, non-cancelable flag, and null block")

            packets = []
            deadline = plugin_test.time.time() + plugin_test.STEP_TIMEOUT
            while plugin_test.time.time() < deadline:
                packets.extend(plugin_test.drain(bot, timeout=0.4))
                snowball_spawns = [
                    plugin_test.decode_spawn_eid(body)
                    for packet_id, body in packets
                    if packet_id == 0x01 and
                    plugin_test.decode_spawn_type(body) == SNOWBALL_ENTITY_TYPE]
                if snowball_spawns:
                    break
            if not snowball_spawns:
                raise AssertionError(
                    f"no real snowball projectile spawn reached the client; "
                    f"packet ids were {[packet_id for packet_id, _ in packets]}")
            evidence["snowball_entity_ids"] = snowball_spawns
            evidence["assertions"].append(
                "the use spawned a minecraft:snowball entity observed by the client")

            bot.send_chat("/probe-status")
            consumed_reply, _ = wait_for_chat(bot, "(item-use-probe) slot rc=0")
            if "count=0" not in consumed_reply:
                raise AssertionError(f"the real use did not consume the snowball: {consumed_reply}")
            evidence["consumed_inventory_reply"] = consumed_reply
            evidence["assertions"].append("survival gameplay consumed the one-item snowball stack")

            # Exercise the full block-targeted event payload through the C ABI.
            # The plugin places TNT just beside the player, arms flint and steel,
            # and vetoes the real interaction before TNT can be primed.
            bot.send_chat("/probe-block-arm")
            arm_reply, _ = wait_for_chat(bot, "(item-use-probe) block arm")
            match = re.search(r"at=(-?\d+),(-?\d+),(-?\d+)$", arm_reply)
            if match is None or "player=0 block=0 item=0" not in arm_reply:
                raise AssertionError(f"native fixture could not arm block-use scenario: {arm_reply}")
            target = tuple(int(value) for value in match.groups())
            evidence["block_use_target"] = target

            armed_status = None
            for _ in range(3):
                bot.send_chat("/probe-block-status")
                armed_status, _ = wait_for_chat(bot, "(item-use-probe) block status")
                if ("block=minecraft:tnt[unstable=false]" in armed_status and
                        "item=minecraft:flint_and_steel count=1 damage=0" in armed_status):
                    break
            if armed_status is None or "block=minecraft:tnt[unstable=false]" not in armed_status or \
                    "item=minecraft:flint_and_steel count=1 damage=0" not in armed_status:
                raise AssertionError(f"block-use fixture was not armed: {armed_status}")
            evidence["block_use_armed_status"] = armed_status

            bot.send(plugin_test.SB_SET_CARRIED_ITEM, plugin_test.struct.pack(">h", 0))
            plugin_test.drain(bot, timeout=0.2)
            plugin_test.use_item_on(bot, *target, 1, 29)
            expected_prefix = (
                "item-use-probe use-on type=30 player=PluginBot cancelable=1 cancel=0 "
                "item=minecraft:flint_and_steel block=minecraft:tnt[unstable=false] "
                f"previous=<null> at={target[0]},{target[1]},{target[2]} face=1 block_id=")
            plugin_test.wait_for_log(log_path, expected_prefix)
            event_lines = [line for line in plugin_test.read_log(str(log_path)).splitlines()
                           if expected_prefix in line]
            event_line = event_lines[-1]
            block_id_match = re.search(r"block_id=(-?\d+)", event_line)
            if block_id_match is None or int(block_id_match.group(1)) < 0:
                raise AssertionError(f"item-use event has no valid block state id: {event_line}")
            evidence["item_use_on_event_log_line"] = event_line
            evidence["item_use_on_block_state_id"] = int(block_id_match.group(1))
            evidence["assertions"].append(
                "PMC_EVENT_ITEM_USE_ON exposed exact player, item, clicked state, previous=null, coordinates, face, and block id")

            denied_reply, _ = wait_for_chat(bot, "(item-use-probe) item use on cancelled")
            evidence["item_use_on_cancel_reply"] = denied_reply
            post_cancel_status = None
            for _ in range(3):
                bot.send_chat("/probe-block-status")
                post_cancel_status, _ = wait_for_chat(bot, "(item-use-probe) block status")
                if ("block=minecraft:tnt[unstable=false]" in post_cancel_status and
                        "item=minecraft:flint_and_steel count=1 damage=0" in post_cancel_status):
                    break
            if post_cancel_status is None or "block=minecraft:tnt[unstable=false]" not in post_cancel_status or \
                    "item=minecraft:flint_and_steel count=1 damage=0" not in post_cancel_status:
                raise AssertionError(f"cancelled item use changed the block or tool: {post_cancel_status}")
            evidence["item_use_on_after_cancel_status"] = post_cancel_status
            evidence["assertions"].append(
                "cancelling native item use left TNT in place and preserved flint-and-steel durability")

            bot.close()
            bot = None
            code, final_log = plugin_test.stop(process, str(log_path))
            process = None
            if code != 0:
                raise AssertionError(f"server did not stop cleanly (exit {code}): {final_log[-2000:]}")
            event_count = sum(expected_event in line for line in final_log.splitlines())
            if event_count != 1:
                raise AssertionError(f"one snowball use emitted {event_count} item-use events")
            evidence["event_count"] = event_count
            block_event_count = sum(expected_prefix in line for line in final_log.splitlines())
            if block_event_count != 1:
                raise AssertionError(f"one TNT interaction emitted {block_event_count} item-use-on events")
            evidence["item_use_on_event_count"] = block_event_count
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
        print("usage: native_item_use_event_test.py <plusmc-binary> <data-root> <cxx> [evidence-json]",
              file=sys.stderr)
        return 2
    server = Path(sys.argv[1]).resolve()
    data_root = Path(sys.argv[2]).resolve()
    compiler = Path(sys.argv[3]).resolve()
    evidence_path = Path(sys.argv[4]).resolve() if len(sys.argv) == 5 else None
    return run(server, data_root, compiler, evidence_path)


if __name__ == "__main__":
    raise SystemExit(main())
