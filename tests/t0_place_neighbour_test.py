#!/usr/bin/env python3
"""Integration test: a T0 translated placement wakes a neighbouring fluid.

The translated place path writes the block and must run the same post-write
neighbour fan-out as canonical placement. This test builds a flowing channel
with the canonical fixture, then has a 26.1/26.2 (T0) client place stone into
the source cell. The canonical observer must see the source become stone and the
downstream cells retract to air.

The placement is a real T0 `PLAY_USE_ITEM_ON` click on the floor below the
source, with the starter hotbar's stone selected. Removing the source's supply
is what starts the retraction; the translated write is the only thing that
happens between the control and the drain.

Run: t0_place_neighbour_test.py /path/to/plusmc 775
     t0_place_neighbour_test.py /path/to/plusmc 776
"""
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fluid_retract_test as fixture  # noqa: E402
import t0_config_test as t0  # noqa: E402
import t0_neighbour_test as t0_client  # noqa: E402
import wire_client  # noqa: E402

HOST = "127.0.0.1"
OBSERVE_SECONDS = 25.0
DISTANT_POSITION = (64.5, 101.0, 1.5)


def use_item_on(sock, threshold, x, y, z, face, sequence):
    """A real translated Use Item On with the starter hotbar's stone selected."""
    t0.send(sock, threshold, t0.SB_SET_CARRIED, struct.pack(">h", 0))
    t0.send_use_item_on(sock, threshold, x, y, z, face, sequence)


def wait_for_move(sock, threshold, protocol, pack):
    """Use the translated /time reply as a barrier after PLAY_MOVE_POS."""
    reply = t0.send_translated_command(
        sock, threshold, "time query daytime",
        f"{protocol}/{pack} placement move barrier")
    assert reply.startswith("daytime is "), reply


def main():
    if len(sys.argv) != 3 or int(sys.argv[2]) not in t0_client.CASE_BY_PROTOCOL:
        print(f"usage: {sys.argv[0]} /path/to/plusmc {{775|776}}", file=sys.stderr)
        return 1
    protocol = int(sys.argv[2])
    case = t0_client.CASE_BY_PROTOCOL[protocol]
    binary = os.path.realpath(sys.argv[1])
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix=f"plusmc-t0-place-neighbour-{protocol}-")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_TICK_SCALE"] = "20"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"

    proc = setup = observer = sock = peer_sock = distant_sock = None
    try:
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--protocol", "777",
             "--version-name", "26.3-test",
             "--motd", f"T0 {protocol} place neighbour test",
             "--offline-mode", "--gamemode", "1", "--data", data_root,
             "--world", world, "--view-distance", "2"],
            fixture.wait_listening, env=env)

        setup = fixture.Bot(f"T0PlaceCup{protocol}", port)
        setup.join()
        setup.move_to(*fixture.BOT_POSITION)
        fixture.drain(setup, 1.0)

        stone_id, _ = fixture.setblock(setup, fixture.SCRATCH, "minecraft:stone")
        for cell in fixture.FLOOR + fixture.SIDE_WALLS + [fixture.END_WALL]:
            got, _ = fixture.setblock(setup, cell, "minecraft:stone")
            assert got == stone_id, "every wall should share the stone state"
        source_id, _ = fixture.setblock(setup, fixture.SOURCE, "minecraft:water")
        assert source_id not in (fixture.AIR_STATE, stone_id)

        # With the west side open, nothing schedules the source. Sealing it
        # builds the stream, which is the state the translated placement cuts.
        mark = len(setup.seen)
        fixture.drain(setup, 1.5)
        idle = [u for u in fixture.block_updates(setup.seen[mark:])
                if u[0] in (fixture.DOWN1, fixture.DOWN2, fixture.SOURCE)]
        assert not idle, f"the unscheduled source moved: {idle}"

        seal_mark = len(setup.seen)
        fixture.setblock(setup, fixture.WEST_WALL, "minecraft:stone")
        built, _ = fixture.observe_until(
            setup,
            lambda ups: (fixture.cell_states(ups, fixture.DOWN1) and
                         fixture.cell_states(ups, fixture.DOWN2)),
            seal_mark,
            seconds=OBSERVE_SECONDS)
        down1_states = fixture.cell_states(
            fixture.block_updates(setup.seen[seal_mark:]), fixture.DOWN1)
        down2_states = fixture.cell_states(
            fixture.block_updates(setup.seen[seal_mark:]), fixture.DOWN2)
        assert built and down1_states and down2_states, (
            f"the channel never built: {down1_states}, {down2_states}")
        assert all(state not in (fixture.AIR_STATE, stone_id)
                   for state in (down1_states[0], down2_states[0])), (
            f"the channel did not hold water: {down1_states}, {down2_states}")
        print(f"channel built for {protocol}/{case['pack']}: "
              "flowing source at (1,100,0)")

        observer = fixture.Bot(f"T0PlaceObs{protocol}", port)
        observer.join()
        observer.move_to(*fixture.BOT_POSITION)
        fixture.drain(observer, 1.0)

        peer_sock, peer_threshold = t0_client.join_t0(
            port, case, f"T0PlacePeer{protocol}")
        peer_sock.settimeout(1.0)

        distant_sock, distant_threshold = t0_client.join_t0(
            port, case, f"T0Dist{protocol}")
        t0.send(distant_sock, distant_threshold, t0.PLAY_MOVE_POS,
                struct.pack(">ddd", *DISTANT_POSITION) + b"\x01")
        wait_for_move(distant_sock, distant_threshold, protocol, case["pack"])
        distant_sock.settimeout(1.0)

        sock, threshold = t0_client.join_t0(
            port, case, f"T0Place{protocol}")
        wait_for_move(sock, threshold, protocol, case["pack"])
        mark = len(observer.seen)
        use_item_on(sock, threshold, *fixture.FLOOR[0], 1, 1)

        source_states = []
        down1_after = []
        down2_after = []
        found = False
        deadline = time.time() + OBSERVE_SECONDS
        while time.time() < deadline:
            fixture.drain(observer, 0.4)
            updates = fixture.block_updates(observer.seen[mark:])
            source_states = [state for at, state in updates if at == fixture.SOURCE]
            down1_after = [state for at, state in updates if at == fixture.DOWN1]
            down2_after = [state for at, state in updates if at == fixture.DOWN2]
            if (source_states and source_states[0] not in (fixture.AIR_STATE, source_id) and
                    fixture.AIR_STATE in down1_after and
                    fixture.AIR_STATE in down2_after):
                found = True
                break
        assert found, (
            f"translated {protocol} placement did not cut the stream: "
            f"source={source_states}, down1={down1_after}, down2={down2_after}")
        assert source_states and source_states[0] not in (fixture.AIR_STATE, source_id), (
            f"the translated {protocol} placement did not replace the source: "
            f"{source_states}")
        assert fixture.AIR_STATE in down1_after and fixture.AIR_STATE in down2_after, (
            f"the stream did not retract: down1={down1_after}, down2={down2_after}")

        peer_source = []
        peer_down1 = []
        peer_down2 = []
        peer_deadline = time.time() + OBSERVE_SECONDS
        while time.time() < peer_deadline:
            try:
                pid, body = t0.read_packet(peer_sock, peer_threshold)
            except (socket.timeout, TimeoutError):
                continue
            if pid == t0.PLAY_DISCONNECT:
                raise AssertionError(f"translated {protocol} peer disconnected")
            if pid != t0.PLAY_BLOCK_UPDATE:
                continue
            at, state = fixture.read_block_update(body)
            if at == fixture.SOURCE:
                peer_source.append(state)
            elif at == fixture.DOWN1:
                peer_down1.append(state)
            elif at == fixture.DOWN2:
                peer_down2.append(state)
            if (peer_source and peer_source[0] not in (fixture.AIR_STATE, source_id) and
                    fixture.AIR_STATE in peer_down1 and
                    fixture.AIR_STATE in peer_down2):
                break
        assert peer_source and peer_source[0] not in (fixture.AIR_STATE, source_id), (
            f"the translated {protocol} peer did not see the source change: "
            f"{peer_source}")
        assert fixture.AIR_STATE in peer_down1 and fixture.AIR_STATE in peer_down2, (
            f"the translated {protocol} peer did not see the retraction: "
            f"down1={peer_down1}, down2={peer_down2}")
        distant_updates = []
        distant_deadline = time.time() + 2.0
        while time.time() < distant_deadline:
            try:
                pid, body = t0.read_packet(distant_sock, distant_threshold)
            except (socket.timeout, TimeoutError):
                continue
            if pid == t0.PLAY_DISCONNECT:
                raise AssertionError(f"distant translated {protocol} peer disconnected")
            if pid != t0.PLAY_BLOCK_UPDATE:
                continue
            at, state = fixture.read_block_update(body)
            if at in (fixture.SOURCE, fixture.DOWN1, fixture.DOWN2):
                distant_updates.append((at, state))
        assert not distant_updates, (
            f"the distant translated {protocol} peer received chunk-local updates: "
            f"{distant_updates}")
        print(f"{protocol}/{case['pack']}: translated placement -> "
              "source stone, downstream water retracted to air; "
              "near peer received all three updates, distant peer received none")
        return 0
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        if peer_sock is not None:
            try:
                peer_sock.close()
            except OSError:
                pass
        if distant_sock is not None:
            try:
                distant_sock.close()
            except OSError:
                pass
        if observer is not None:
            try:
                observer.close()
            except Exception:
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
