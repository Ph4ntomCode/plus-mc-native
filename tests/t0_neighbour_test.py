#!/usr/bin/env python3
"""Integration test: a T0 translated break wakes a neighbouring fluid.

The canonical fluid-resume fixture builds a sealed source beside a wall. A T0
client (26.1 or 26.2, selected by the second argument) removes the wall through
the translated `STOP_DESTROY_BLOCK` path. The canonical observer must see the
dig's air update first, then the same `water[level=1]` state the setup resolved
from a scratch cell.

Run: t0_neighbour_test.py /path/to/plusmc 775
     t0_neighbour_test.py /path/to/plusmc 776
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fluid_resume_test as canonical  # noqa: E402
import t0_config_test as t0  # noqa: E402
import wire_client  # noqa: E402

HOST = "127.0.0.1"
OBSERVE_SECONDS = 25.0
CASE_BY_PROTOCOL = {
    775: next(case for case in t0.CASES if case["pack"] == "26.1"),
    776: next(case for case in t0.CASES if case["pack"] == "26.2"),
}


def join_t0(port, case, name):
    sock = wire_client.transport(HOST, port, timeout=30)
    sock.settimeout(30)
    threshold = -1
    handshake = (t0.varint(0) + t0.varint(case["protocol"]) +
                 t0.varint(len(HOST)) + HOST.encode() +
                 struct.pack(">H", port) + t0.varint(2))
    sock.sendall(t0.frame(handshake, -1))
    t0.send(sock, -1, 0x00, t0.varint(len(name)) + name.encode() + b"\x00" * 16)

    while True:
        pid, body = t0.read_packet(sock, threshold)
        if pid == t0.SET_COMPRESSION:
            threshold, _ = t0.rd_varint(body)
            assert threshold >= 0
        elif pid == t0.LOGIN_SUCCESS:
            break
        else:
            raise AssertionError(f"unexpected T0 login packet 0x{pid:02x}")
    t0.send(sock, threshold, 0x03)  # Login Acknowledged

    while True:
        pid, body = t0.read_packet(sock, threshold)
        if pid == t0.CONFIG_KNOWN_PACKS:
            count, i = t0.rd_varint(body)
            out = t0.varint(count)
            for _ in range(count):
                ns, i = t0.rd_string(body, i)
                pack, i = t0.rd_string(body, i)
                version, i = t0.rd_string(body, i)
                for text in (ns, pack, version):
                    out += t0.varint(len(text)) + text.encode()
            t0.send(sock, threshold, 0x07, out)
        elif pid == t0.CONFIG_FINISH:
            t0.send(sock, threshold, 0x03)  # Finish Configuration
            break
        elif pid == t0.PLAY_DISCONNECT:
            raise AssertionError("T0 disconnected during configuration")
        # Brand, feature flags, registries and tags need no client reply.

    while True:
        pid, body = t0.read_packet(sock, threshold)
        if pid == t0.PLAY_BATCH_FINISHED:
            break
        if pid == t0.PLAY_DISCONNECT:
            raise AssertionError("T0 disconnected before play entry")

    t0.send(sock, threshold, t0.PLAY_MOVE_POS,
            struct.pack(">ddd", *canonical.BOT_POSITION) + b"\x01")
    return sock, threshold


def main():
    if len(sys.argv) != 3 or int(sys.argv[2]) not in CASE_BY_PROTOCOL:
        print(f"usage: {sys.argv[0]} /path/to/plusmc {{775|776}}", file=sys.stderr)
        return 1
    protocol = int(sys.argv[2])
    case = CASE_BY_PROTOCOL[protocol]
    binary = os.path.realpath(sys.argv[1])
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix=f"plusmc-t0-neighbour-{protocol}-")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_TICK_SCALE"] = "20"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"

    proc = setup = sock = None
    try:
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--protocol", "777",
             "--version-name", "26.3-test", "--motd", f"T0 {protocol} neighbour test",
             "--offline-mode", "--gamemode", "1", "--data", data_root,
             "--world", world],
            canonical.wait_listening, env=env)

        setup = canonical.Bot(f"T0Cup{protocol}", port)
        setup.join()
        setup.move_to(*canonical.BOT_POSITION)
        canonical.drain(setup, 1.0)
        canonical.setblock(setup, canonical.FLOOR, "minecraft:stone")
        for cell in canonical.SEALED + [canonical.WALL]:
            canonical.setblock(setup, cell, "minecraft:stone")
        level1_id, _ = canonical.setblock(setup, canonical.SCRATCH,
                                          "minecraft:water[level=1]")
        source_id, _ = canonical.setblock(setup, canonical.SOURCE, "minecraft:water")
        assert source_id != level1_id, "source and flowing states must differ"

        mark = len(setup.seen)
        canonical.drain(setup, 2.0)
        sealed_in = canonical.updates_at(setup.seen[mark:], canonical.WALL)
        assert level1_id not in sealed_in, (
            f"water entered the sealed cell while the wall stood: {sealed_in}")
        print(f"cup built for {protocol}/{case['pack']}: sealed source")

        sock, threshold = join_t0(port, case, f"T0Flow{protocol}")
        mark = len(setup.seen)
        t0.send(sock, threshold, t0.PLAY_PLAYER_ACTION,
                t0.varint(2) + struct.pack(">q", t0.pack_block_pos(*canonical.WALL)) +
                t0.varint(0) + t0.varint(1))

        found, updates = canonical.observe_until(
            setup,
            lambda ups: any(at == canonical.WALL and st == level1_id for at, st in ups),
            mark,
            seconds=OBSERVE_SECONDS)
        wall_states = canonical.updates_at(setup.seen[mark:], canonical.WALL)
        assert found, (
            f"the translated {protocol} break never let water into "
            f"{canonical.WALL}: {wall_states}")
        assert canonical.AIR_STATE in wall_states, (
            f"the translated {protocol} break must broadcast air first: {wall_states}")
        assert (wall_states.index(canonical.AIR_STATE) <
                wall_states.index(level1_id)), (
            f"flow must follow the translated {protocol} break: {wall_states}")
        print(f"{protocol}/{case['pack']}: translated break -> air then flowing water")
        return 0
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        if setup is not None:
            try:
                setup.close()
            except Exception:
                pass
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(world, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
