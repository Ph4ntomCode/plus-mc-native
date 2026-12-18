#!/usr/bin/env python3
"""Run a separately compiled C11 consumer against a real C++ server.

The caller supplies the server's configured C++ compiler and a C compiler
with a different version identity. Only plugin.h is copied into the disposable
SDK. This proves this compiler pair at this revision; it does not establish
historical ABI compatibility or independent publisher compatibility.
"""
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_c_abi_test as c_abi
import plugin_test
import native_toolchain

HERE = Path(__file__).resolve().parent
REPLY = re.compile(r"^c-toolchain wrote (-?\d+) (-?\d+) (-?\d+) (minecraft:[a-z_]+)$")


def compiler_identity(value):
    found = shutil.which(str(value))
    if found is None:
        raise RuntimeError(f"compiler not found: {value}")
    path = Path(found).resolve()
    arguments = [str(path)]
    if path.name.lower() not in ("cl", "cl.exe"):
        arguments.append("--version")
    result = subprocess.run(arguments, capture_output=True, text=True, timeout=60)
    if len(arguments) > 1 and result.returncode != 0:
        raise RuntimeError(f"compiler version command failed ({result.returncode}): {path}")
    lines = (result.stdout + result.stderr).strip().splitlines()
    if not lines:
        raise RuntimeError(f"compiler returned no version: {path}")
    return {"path": str(path), "sha256": c_abi.digest(path), "version": lines[:3]}


def wire_states():
    """Read state IDs from the same compiled-in table the wire encoder uses."""
    path = HERE.parent / "src" / "world" / "block_states.h"
    pattern = re.compile(r'^\s*\{"(minecraft:(?:stone|diamond_block))",\s*"",\s*(\d+)\},')
    states = {}
    for line in path.read_text().splitlines():
        match = pattern.match(line)
        if match:
            states[match.group(1)] = int(match.group(2))
    assert set(states) == {"minecraft:stone", "minecraft:diamond_block"}, states
    return path, states


def receive_mutation(bot, expected_states):
    packets, replies = [], []
    deadline = time.monotonic() + plugin_test.STEP_TIMEOUT
    match = None
    while time.monotonic() < deadline:
        batch = plugin_test.drain(bot, timeout=0.5)
        packets.extend(batch)
        replies.extend(plugin_test.chats(batch))
        for line in replies:
            match = REPLY.fullmatch(line)
            if match:
                break
        if match:
            cell = tuple(int(match.group(index)) for index in (1, 2, 3))
            updates = plugin_test.block_updates(packets)
            if updates.get(cell) == expected_states[match.group(4)]:
                return {"cell": list(cell), "state": match.group(4),
                        "wire_state_id": updates[cell], "reply": match.group(0)}
    raise AssertionError(f"missing command readback or block update: replies={replies}, "
                         f"updates={plugin_test.block_updates(packets)}")


def main():
    if len(sys.argv) != 6:
        print("usage: native_cross_compiler_test.py <server> <data> <host-cxx> <consumer-cc> <evidence-json>",
              file=sys.stderr)
        return 2
    server, data = (Path(value).resolve() for value in sys.argv[1:3])
    evidence_path = Path(sys.argv[5]).resolve()
    source = HERE / "fixtures" / "c_toolchain_plugin.c"
    manifest = HERE / "fixtures" / "c_toolchain_plugin.toml"
    header = HERE.parent / "src" / "pluginapi" / "plugin.h"
    record = {
        "status": "running", "platform": platform.platform(),
        "acceptance": "separate C11 compiler lifecycle and live world mutation",
        "server": str(server), "server_sha256": c_abi.digest(server),
        "source_sha256": c_abi.digest(source), "header_sha256": c_abi.digest(header),
        "manifest_sha256": c_abi.digest(manifest),
        "test_script_sha256": c_abi.digest(Path(__file__)), "assertions": [],
        "limitations": ["repository-authored consumer, not an independent publisher artifact",
                        "only the recorded current compiler pair and current public header are exercised",
                        "the caller must supply the actual compiler used for the server build"],
    }
    try:
        state_table, expected_states = wire_states()
        record["wire_state_table_sha256"] = c_abi.digest(state_table)
        record["expected_wire_states"] = expected_states
        record["support_script_sha256"] = {name: c_abi.digest(HERE / name)
                                           for name in ("native_c_abi_test.py", "native_toolchain.py", "plugin_test.py", "wire_client.py")}
        record["host_compiler"] = compiler_identity(sys.argv[3])
        record["consumer_compiler"] = compiler_identity(sys.argv[4])
        assert record["host_compiler"]["version"][0] != record["consumer_compiler"]["version"][0], \
            "different compiler version identities are required; aliases do not prove a second toolchain"
        with tempfile.TemporaryDirectory(prefix="plusmc-native-toolchain-") as temporary:
            root = Path(temporary)
            config_dir = root / "config"
            config_dir.mkdir()
            (config_dir / "eula.txt").write_text("eula=true\n", encoding="utf-8")
            sdk = root / "sdk" / "pluginapi"
            sdk.mkdir(parents=True)
            shutil.copy2(header, sdk / "plugin.h")
            staged_source = root / source.name
            shutil.copy2(source, staged_source)
            suffix = native_toolchain.module_suffix()
            plugin_dir = root / "plugins" / "c-toolchain"
            plugin_dir.mkdir(parents=True)
            module = plugin_dir / ("c-toolchain" + suffix)
            shutil.copy2(manifest, plugin_dir / "+mc-plugin.toml")
            command = c_abi.compile_command(Path(record["consumer_compiler"]["path"]),
                                            staged_source, sdk.parent, module, sys.platform)
            record["compile_command"] = command
            built = subprocess.run(command, cwd=root, capture_output=True, text=True, timeout=120)
            record["compile_stdout"], record["compile_stderr"] = built.stdout, built.stderr
            assert built.returncode == 0, f"C consumer compile failed: {built.stdout}{built.stderr}"
            record["module_sha256"] = c_abi.digest(module)
            record["assertions"].append("consumer compiled separately using only the copied public header")
            process = bot = None
            log_path = root / "server.log"
            try:
                env = dict(os.environ)
                env.update(PLUSMC_DAY_CYCLE="0", PLUSMC_SURVIVAL_CLOCK="packet", PLUSMC_AUTOSAVE_SECS="0")
                process, port = plugin_test.start(str(server), str(data),
                                                  ["--plugins", str(root / "plugins"), "--config-dir", str(config_dir)], str(log_path), env)
                plugin_test.wait_for_log(str(log_path), "plugins: enabled c-toolchain")
                bot = plugin_test.Bot("ToolchainBot", port)
                bot.join()
                mutations = []
                for _ in range(2):
                    bot.send_chat("/c-toolchain")
                    mutations.append(receive_mutation(bot, expected_states))
                assert mutations[0]["cell"] == mutations[1]["cell"], mutations
                assert {value["state"] for value in mutations} == {"minecraft:stone", "minecraft:diamond_block"}, mutations
                assert mutations[0]["wire_state_id"] != mutations[1]["wire_state_id"], mutations
                record["mutations"] = mutations
                record["assertions"].extend([
                    "real client commands crossed the C ABI and read a live player snapshot",
                    "both world writes were read back through the host API",
                    "client received distinct block state updates for both writes at the same cell",
                ])
                bot.close()
                bot = None
                code, final_log = plugin_test.stop(process, str(log_path))
                process = None
                record["server_exit_code"] = code
                assert code == 0, final_log[-3000:]
                markers = [f"[c-toolchain] c-toolchain {phase}"
                           for phase in ("on_load", "on_enable", "on_disable", "on_unload")]
                positions = [final_log.index(marker) for marker in markers]
                assert positions == sorted(positions), final_log[-3000:]
                assert all(final_log.count(marker) == 1 for marker in markers), final_log[-3000:]
                record["lifecycle_markers"] = markers
                record["assertions"].append("one ordered load, enable, disable and unload lifecycle completed")
                record["status"] = "passed"
            finally:
                if bot is not None:
                    bot.close()
                if process is not None and process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=20)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=5)
                if log_path.exists():
                    record["server_log_sha256"] = c_abi.digest(log_path)
                    record["server_log_tail"] = log_path.read_text(errors="replace")[-8000:]
    except BaseException as error:
        record.update(status="failed", failure=repr(error))
        raise
    finally:
        evidence_path.parent.mkdir(parents=True, exist_ok=True)
        evidence_path.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print("PASS: separate C11 compiler lifecycle, client command, world readback and network updates")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
