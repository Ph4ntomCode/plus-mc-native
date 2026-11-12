#!/usr/bin/env python3
"""Integration test: a translated break wakes a neighbouring fluid.

The canonical fluid-resume test proves that `notify_block_neighbours` makes a
sealed pool flow when the wall beside it is removed. This test pins the same
contract on the 1.21.11 (T1) translated dig path, which used to write the block
and broadcast air without running the world's post-write hooks.

A canonical setup client builds the cup with `/setblock` (floor, sealed walls,
wall, source last) and watches the wall. A T1 client then performs the break.
The canonical observer must receive the dig's air update first, followed by the
same flowing-water state the setup client resolved from a scratch cell —
proving the translated break, not the setup, scheduled the source.

Run: t1_neighbour_test.py /path/to/plusmc
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fluid_resume_test as canonical  # noqa: E402
import t1_config_test as t1  # noqa: E402
import wire_client  # noqa: E402

HOST = "127.0.0.1"
NAME = "T1Flow"
OBSERVE_SECONDS = 25.0


class T1Bot:
    """A 1.21.11 client whose read side is owned by a wire_client.Reader."""

    def __init__(self, name, port):
        self.name = name
        self.sock = wire_client.transport(HOST, port, timeout=30)
        self.sock.settimeout(30)
        self.threshold = -1
        self.reader = wire_client.Reader(self.sock, self,
                                         keep_alive=-1)  # no T1 keep-alive polling needed
        self._closed = False

    def send(self, pid, body=b""):
        if self.reader.started:
            self.reader.send(pid, body)
        else:
            self.sock.sendall(t1.frame(t1.varint(pid) + body, self.threshold))

    def recv(self):
        return t1.read_packet(self.sock, self.threshold)

    def start_reader(self):
        self.reader.start()

    def close(self):
        if self._closed:
            return
        self._closed = True
        self.reader.stop()
        try:
            self.sock.close()
        except OSError:
            pass


def join_t1(port, name=NAME):
    bot = T1Bot(name, port)
    handshake = (t1.varint(0) + t1.varint(t1.PROTO) + t1.varint(len(HOST)) +
                 HOST.encode() + struct.pack(">H", port) + t1.varint(2))
    bot.sock.sendall(t1.frame(handshake, -1))
    bot.send(0x00, t1.varint(len(NAME)) + NAME.encode() + b"\x00" * 16)

    while True:
        pid, body = bot.recv()
        if pid == t1.SET_COMPRESSION:
            bot.threshold, _ = t1.rd_varint(body)
            assert bot.threshold >= 0
        elif pid == t1.LOGIN_SUCCESS:
            break
        else:
            raise AssertionError(f"unexpected T1 login packet 0x{pid:02x}")
    bot.send(0x03)  # Login Acknowledged

    while True:
        pid, body = bot.recv()
        if pid == t1.CONFIG_KNOWN_PACKS:
            count, i = t1.rd_varint(body)
            out = t1.varint(count)
            for _ in range(count):
                ns, i = t1.rd_string(body, i)
                pack, i = t1.rd_string(body, i)
                version, i = t1.rd_string(body, i)
                for text in (ns, pack, version):
                    out += t1.varint(len(text)) + text.encode()
            bot.send(0x07, out)
        elif pid == t1.CONFIG_FINISH:
            bot.send(0x03)  # Finish Configuration
            break
        elif pid == t1.PLAY_DISCONNECT:
            raise AssertionError("T1 disconnected during configuration")
    # Brand, feature flags, registries and tags need no client reply.

    while True:
        pid, body = bot.recv()
        if pid == t1.PLAY_BATCH_FINISHED:
            break
        if pid == t1.PLAY_DISCONNECT:
            raise AssertionError("T1 disconnected before play entry")

    bot.start_reader()
    bot.send(t1.PLAY_MOVE_POS, struct.pack(">ddd", *canonical.BOT_POSITION) + b"\x01")
    return bot


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} /path/to/plusmc", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1])
    data_root = os.path.join(os.path.dirname(__file__), "..", "data", "vanilla")
    world = tempfile.mkdtemp(prefix="plusmc-t1-neighbour-")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "60000"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "300000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_TICK_SCALE"] = "20"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"

    proc = setup = bot = None
    try:
        proc, port = wire_client.start_server(
            [binary, "--host", HOST, "--port", "0", "--protocol", "777",
             "--version-name", "26.3-test", "--motd", "t1 neighbour test",
             "--offline-mode", "--gamemode", "1", "--data", data_root,
             "--world", world],
            canonical.wait_listening, env=env)

        setup = canonical.Bot("T1Cup", port)
        setup.join()
        setup.move_to(*canonical.BOT_POSITION)
        canonical.drain(setup, 1.0)
        canonical.setblock(setup, canonical.FLOOR, "minecraft:stone")
        for cell in canonical.SEALED + [canonical.WALL]:
            canonical.setblock(setup, cell, "minecraft:stone")
        level1_id, _ = canonical.setblock(setup, canonical.SCRATCH,
                                          "minecraft:water[level=1]")
        # The sealed source goes in last, exactly as in fluid_resume_test.py.
        source_id, _ = canonical.setblock(setup, canonical.SOURCE, "minecraft:water")
        assert source_id != level1_id, "source and flowing states must differ"

        # Control: the sealed cup is settled before the translated client acts.
        mark = len(setup.seen)
        canonical.drain(setup, 2.0)
        sealed_in = canonical.updates_at(setup.seen[mark:], canonical.WALL)
        assert level1_id not in sealed_in, (
            f"water entered the sealed cell while the wall stood: {sealed_in}")
        print("cup built: sealed source at (1,100,0), wall at (2,100,0)")

        bot = join_t1(port)

        # The T1 client performs the translated dig; the canonical observer
        # watches the same cell's world broadcasts.
        mark = len(setup.seen)
        bot.send(t1.PLAY_PLAYER_ACTION,
                 t1.varint(2) + struct.pack(">q", t1.block_position(*canonical.WALL)) +
                 b"\x00" + t1.varint(1))

        found, updates = canonical.observe_until(
            setup,
            lambda ups: any(at == canonical.WALL and st == level1_id for at, st in ups),
            mark,
            seconds=OBSERVE_SECONDS)
        wall_states = canonical.updates_at(setup.seen[mark:], canonical.WALL)
        assert found, (
            f"the translated break never let water into {canonical.WALL}: {wall_states}")
        assert canonical.AIR_STATE in wall_states, (
            f"the translated break must broadcast air first: {wall_states}")
        assert (wall_states.index(canonical.AIR_STATE) <
                wall_states.index(level1_id)), (
            f"flow must follow the translated break, not precede it: {wall_states}")
        print("translated break: air then flowing water at the opened wall")
        return 0
    finally:
        if bot is not None:
            try:
                bot.close()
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
