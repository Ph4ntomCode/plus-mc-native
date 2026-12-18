#!/usr/bin/env python3
"""Real-session pre-damage cancellation, listener failure and projectile source IDs."""
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
import time

import native_toolchain
import plugin_test as p
import projectile_wire_test as projectile

HERE = Path(__file__).resolve().parent
FIXTURE = HERE / "fixtures/player_damage_event_plugin.cpp"

def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def run(server, data, compiler, output):
    evidence = {"status": "running", "server_sha256": digest(server),
                "fixture_sha256": digest(FIXTURE), "script_sha256": digest(__file__),
                "compiler": native_toolchain.compiler_version(compiler), "assertions": []}
    proc = None
    bots = []
    with tempfile.TemporaryDirectory(prefix="plusmc-player-damage-") as temporary:
        root = Path(temporary)
        directory = root / "plugins/damage-probe"
        directory.mkdir(parents=True)
        module = directory / ("damage-probe" + native_toolchain.module_suffix())
        evidence["compile_command"] = native_toolchain.compile_module(
            compiler, FIXTURE, HERE.parent / "src", module)
        (directory / "+mc-plugin.toml").write_text(
            'name="damage-probe"\nversion="1.0"\napi=1\nlibrary="damage-probe"\n')
        config = root / "config"
        config.mkdir()
        (config / "eula.txt").write_text("eula=true\n")
        log = root / "server.log"
        env = dict(os.environ, PLUSMC_SURVIVAL_CLOCK="packet", PLUSMC_DAY_CYCLE="0",
                   PLUSMC_AUTOSAVE_SECS="0", PLUSMC_MOB_SPAWNING="0",
                   PLUSMC_KEEPALIVE_MS="1200", PLUSMC_KEEPALIVE_TIMEOUT_MS="10000")
        try:
            proc, port = p.start(str(server), str(data),
                ["--plugins", str(root / "plugins"), "--config-dir", str(config)], str(log), env)
            victim = p.Bot("DamageVictim", port); bots.append(victim); victim.join()
            p.drain(victim, .4)

            def command(bot, text):
                bot.send_chat("/" + text)
                return p.drain(bot, .4)

            def policy(mode):
                lines = p.chats(command(victim, "damage-probe " + mode))
                assert any("damage-probe policy=" in line for line in lines), lines

            def status_details():
                lines = p.chats(command(victim, "damage-probe status"))
                found = [line for line in lines if "damage-probe rc=0 health=" in line]
                assert found, lines
                return (float(re.search(r"health=([0-9.]+)", found[-1])[1]),
                        int(re.search(r"armor_damage=([0-9]+)", found[-1])[1]))

            def status():
                return status_details()[0]

            def events():
                return [line.split("damage-probe event ", 1)[1] for line in
                        log.read_text().splitlines() if "damage-probe event " in line]

            def hit(text, expected, mode):
                policy(mode)
                before_count = len(events())
                packets = command(victim, text)
                deadline = time.monotonic() + 5
                while len(events()) == before_count and time.monotonic() < deadline:
                    victim.send(0x21, b"\x01")
                    packets += p.drain(victim, .15)
                fresh = events()[before_count:]
                assert len(fresh) == 1, fresh
                assert "type=minecraft:generic amount=4.000 attacker=-1 direct=-1" in fresh[0], fresh
                assert "cancelable=1 cancel=0" in fresh[0], fresh
                actual = status()
                assert actual == expected, (text, mode, expected, actual)
                damage_packets = [pid for pid, _ in packets if pid in (0x19, 0x2B, 0x45)]
                if mode in ("cancel", "cancel-throw"):
                    assert not damage_packets, damage_packets
                else:
                    assert 0x19 in damage_packets and 0x2B in damage_packets, damage_packets
                evidence["assertions"].append(text + " / " + mode)

            command(victim, "damage-probe food")
            victim.send(0x21, b"\x01")
            assert status() == 20
            hit("damage @s 4 generic", 20, "cancel")
            hit("damage-probe hit", 20, "cancel-throw")
            hit("damage @s 4 generic", 16, "throw")
            # The listener overwrote amount/type, but the engine used original 4.
            evidence["assertions"].append("throwing mutator preserves payload and applies original amount")
            for _ in range(12): victim.send(0x21, b"\x01")
            p.drain(victim, .3)
            hit("damage-probe hit", 12, "allow")
            policy("cancel")
            count = len(events())
            packets = command(victim, "kill @s")
            assert status() == 12 and len(events()) == count + 1
            assert any("Could not kill DamageVictim" in line for line in p.chats(packets))
            assert "type=minecraft:generic_kill" in events()[-1]
            assert not any(pid == 0x45 for pid, _ in packets)
            evidence["assertions"].append("lethal generic_kill veto leaves player alive")

            # Actual movement/landing reaches the environmental fall path.
            command(victim, "tp -22 110 -8")
            count = len(events())
            victim.send(0x1E, struct.pack(">dddB", -22, 105, -8, 0))
            victim.send(0x1E, struct.pack(">dddB", -22, 100, -8, 1))
            packets = p.drain(victim, .4)
            assert len(events()) == count + 1 and "type=minecraft:fall" in events()[-1], events()[count:]
            assert status() == 12
            assert not any(pid in (0x19, 0x2B, 0x45) for pid, _ in packets)
            evidence["assertions"].append("actual fall landing veto preserves health and suppresses hurt")

            # A real full-draw arrow from a second session validates PvP source
            # attribution; cancellation happens at the victim, after launch.
            command(victim, "damage-probe armor")
            victim.send(0x21, b"\x01")
            p.drain(victim, .2)
            shooter = p.Bot("DamageShooter", port); bots.append(shooter); shooter.join()
            command(victim, "tp -22 100 -8")
            command(shooter, "tp -24 100 -8")
            command(shooter, "give DamageShooter minecraft:bow 1")
            command(shooter, "give DamageShooter minecraft:arrow 8")
            shooter.send(0x36, struct.pack(">h", 0))
            for mode in ("cancel", "allow"):
                policy(mode)
                for _ in range(12): victim.send(0x21, b"\x01")
                p.drain(victim, .2); p.drain(shooter, .2)
                before, before_wear = status_details(); count = len(events())
                projectile.use_item(shooter, yaw=-90, pitch=math.degrees(math.atan(.52 / 2)))
                projectile.advance(shooter, 19)
                projectile.release_use_item(shooter)
                packets = []
                deadline = time.monotonic() + 8
                while len(events()) == count and time.monotonic() < deadline:
                    victim.send(0x21, b"\x01")
                    packets += p.drain(shooter, .1)
                    packets += p.drain(victim, .1)
                fresh = events()[count:]
                assert len(fresh) == 1, fresh
                assert "type=minecraft:arrow" in fresh[0], fresh
                assert f"victim={victim.entity_id}" in fresh[0], fresh
                assert f"attacker={shooter.entity_id}" in fresh[0], fresh
                direct = int(re.search(r"direct=(-?[0-9]+)", fresh[0])[1])
                arrows = projectile.arrow_spawns(packets)
                assert any(a["entity"] == direct for a in arrows), (fresh, arrows)
                after, after_wear = status_details()
                assert after == before if mode == "cancel" else after < before, (before, after)
                assert after_wear == before_wear if mode == "cancel" else after_wear > before_wear, (before_wear, after_wear)
                if mode == "cancel":
                    assert not any(pid in (0x19, 0x2B, 0x45) for pid, _ in packets)
                evidence["assertions"].append("player-fired arrow " + mode + " with attacker/direct IDs")

            for _ in range(12): victim.send(0x21, b"\x01")
            p.drain(victim, .2)
            packets = command(victim, "kill @s")
            assert any(pid == 0x45 for pid, _ in packets), [hex(pid) for pid, _ in packets]
            evidence["assertions"].append("allowed lethal damage emits combat death")
            evidence["event_payloads"] = events()
        finally:
            for bot in bots: bot.close()
            if proc is not None:
                code, final_log = p.stop(proc, str(log))
                evidence["server_exit"] = code
                if code: raise AssertionError(final_log[-3000:])
        evidence["status"] = "passed"
    encoded = json.dumps(evidence, indent=2) + "\n"
    if output:
        Path(output).parent.mkdir(parents=True, exist_ok=True)
        Path(output).write_text(encoded)
    print(encoded)

if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), sys.argv[3],
        sys.argv[4] if len(sys.argv) > 4 else None)
