#!/usr/bin/env python3
"""Phase 6 — the native plugin API, end to end.

The ABI (`src/pluginapi/plugin.h`), the loader (`src/pluginapi/plugin_host.*`)
and the example plugin (`examples/greeter`) are one feature, and this test walks
the whole of it against a real server and a real client:

  A. **load and enable.** `--plugins <dir>` discovers the manifest, dlopens the
     module, checks the descriptor's ABI and name against the manifest, calls
     `on_load` and then `on_enable`, and logs each step by name.
  B. **a cancelable chat event.** A normal chat line reaches the plugin, the
     plugin answers the sender through the reply handle, and setting
     `event.cancel` drops the broadcast: the sender sees the plugin's line and
     *not* the `<Name> message` relay it would otherwise get.
  C. **a command.** `/greet Bob` is not a built-in, so it reaches the plugin's
     registered command with the argument tokens and answers `/greet`.
  D. **the scheduler.** The plugin's 20-tick repeating task runs on the tick
     loop and logs a heartbeat carrying `pmc_host_api::tick_count`.
  E. **unload.** SIGTERM fires `PMC_EVENT_SERVER_STOP`, then `on_disable` and
     `on_unload` in reverse load order, before the process exits 0.
  F. **isolation.** A plugin whose manifest asks for a different ABI is refused
     with a line naming both versions, counted as failed, and the server still
     starts and serves — one broken plugin must not take a server down.
  G. **a typo is not silence.** `--plugins` at a path that is not a directory
     fails the start (`config: error` under `--validate-config`, exit 1 at
     boot) rather than running with none of the plugins the operator expected.

Run: plugin_test.py /path/to/plusmc /path/to/greeter.so /path/to/+mc-plugin.toml
"""
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import wire_client  # noqa: E402
from nbt_component import chat_text  # noqa: E402
from wire_client import make_frame, read_packet  # noqa: E402

HOST = "127.0.0.1"
PROTO = 776
STEP_TIMEOUT = 30.0


def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            b |= 0x80
        out.append(b)
        if not n:
            return bytes(out)


def rd_varint(buf, pos=0):
    val, shift = 0, 0
    while pos < len(buf):
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        shift += 7
        if not (b & 0x80):
            return val, pos
    return None, pos


def rd_string(buf, pos=0):
    length, pos = rd_varint(buf, pos)
    return buf[pos:pos + length].decode("utf-8"), pos + length


class Bot:
    """The same raw client the command tests use: join, then a reader thread."""

    def __init__(self, name, port):
        self.name = name
        self.sock = wire_client.transport(HOST, port, timeout=10)
        self.sock.settimeout(2.0)
        self.threshold = -1
        self.reader = wire_client.Reader(self.sock, self)

    def send(self, pkt_id, body=b""):
        self.reader.send(pkt_id, body)

    def recv(self):
        return read_packet(self.sock, self.threshold)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def join(self):
        hs = (varint(0) + varint(PROTO) + varint(len(HOST)) + HOST.encode() +
              struct.pack(">H", 0) + varint(2))
        self.sock.sendall(make_frame(hs, -1))
        self.send(0x00, varint(len(self.name)) + self.name.encode() + b"\x00" * 16)
        while True:
            pid, body = self.recv()
            if pid == 0x03:
                self.threshold, _ = rd_varint(body)
            elif pid == 0x02:
                self.send(0x03)
                break
            else:
                raise AssertionError(f"unexpected login 0x{pid:02x}")
        while True:
            pid, body = self.recv()
            if pid == 0x0E:
                npacks, i = rd_varint(body)
                packs = []
                for _ in range(npacks):
                    ns, i = rd_string(body, i)
                    pk, i = rd_string(body, i)
                    ver, i = rd_string(body, i)
                    packs.append((ns, pk, ver))
                out = varint(len(packs))
                for ns, pk, ver in packs:
                    out += (varint(len(ns)) + ns.encode() + varint(len(pk)) + pk.encode() +
                            varint(len(ver)) + ver.encode())
                self.send(0x07, out)
            elif pid == 0x03:
                self.send(0x03)
                break
        while True:
            pid, _ = self.recv()
            if pid == 0x31:
                break
        for _ in range(400):
            pid, body = self.recv()
            if pid == 0x2C:
                self.send(0x1C, body[:8])
            elif pid == 0x0B:
                batch_size, _ = rd_varint(body)
                self.send(0x0B, varint(batch_size))
                break
        self.reader.start()

    def send_chat(self, text):
        self.send(0x09, varint(len(text)) + text.encode())


def drain(bot, timeout=2.0):
    return wire_client.drain_quiet(bot, quiet=0.3, limit=timeout)


def chats(packets):
    return [chat_text(body) for pid, body in packets if pid == 0x79]


def read_log(path):
    with open(path, "rb") as fh:
        return fh.read().decode("utf-8", "replace")


def wait_listening(log_path, proc, timeout=STEP_TIMEOUT):
    deadline = time.time() + timeout
    while time.time() < deadline:
        match = re.search(r"listening on .*:(\d+)", read_log(log_path))
        if match:
            port = int(match.group(1))
            for _ in range(30):
                try:
                    sock = socket.create_connection((HOST, port), timeout=1)
                    sock.close()
                    return port
                except OSError:
                    time.sleep(0.1)
        if proc.poll() is not None:
            raise AssertionError(f"the server exited before listening: {read_log(log_path)[-800:]}")
        time.sleep(0.05)
    raise AssertionError(f"the server did not listen in {timeout:g} s: {read_log(log_path)[-800:]}")


def server_args(binary, data_root, extra):
    return [binary, "--host", HOST, "--port", "0", "--motd", "plugin test", "--offline-mode",
            "--gamemode", "0", "--data", data_root] + list(extra)


def start(binary, data_root, extra, log_path, env):
    with open(log_path, "wb") as log:
        proc = subprocess.Popen(server_args(binary, data_root, extra), stdout=log,
                                stderr=subprocess.STDOUT, env=wire_client.server_env(env))
    return proc, wait_listening(log_path, proc)


def stop(proc, log_path):
    proc.terminate()
    try:
        code = proc.wait(timeout=20)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)
        raise AssertionError("the server did not exit on SIGTERM")
    return code, read_log(log_path)


def wait_for_log(log_path, needle, timeout=STEP_TIMEOUT):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if needle in read_log(log_path):
            return
        time.sleep(0.1)
    raise AssertionError(f"'{needle}' never reached the log: {read_log(log_path)[-1200:]}")


def write_plugin(root, manifest_path, library, name=None, api=None):
    """One plugin directory: the checked-in manifest (optionally edited) and
    the built module under the file name the host resolves."""
    directory = os.path.join(root, "plugins", name or "greeter")
    os.makedirs(directory, exist_ok=True)
    with open(manifest_path, "r", encoding="utf-8") as fh:
        text = fh.read()
    if name is not None:
        text = re.sub(r'^name\s*=.*$', f'name = "{name}"', text, flags=re.M)
    if api is not None:
        text = re.sub(r'^api\s*=.*$', f"api = {api}", text, flags=re.M)
    with open(os.path.join(directory, "+mc-plugin.toml"), "w", encoding="utf-8") as fh:
        fh.write(text)
    shutil.copyfile(library, os.path.join(directory, os.path.basename(library)))
    return os.path.join(root, "plugins")


def run_validate(binary, plugins_dir, data_root, env):
    proc = subprocess.run([binary, "--validate-config", "--offline-mode", "--accept-eula",
                           "--plugins", plugins_dir, "--data", data_root],
                          capture_output=True, text=True, timeout=STEP_TIMEOUT, env=env)
    return proc.returncode, proc.stdout + proc.stderr


def main():
    if len(sys.argv) < 4:
        print(f"Usage: {sys.argv[0]} /path/to/plusmc /path/to/greeter.so "
              "/path/to/+mc-plugin.toml", file=sys.stderr)
        return 1
    binary = os.path.realpath(sys.argv[1])
    library = os.path.realpath(sys.argv[2])
    manifest = os.path.realpath(sys.argv[3])
    data_root = os.path.join(os.path.dirname(manifest), "..", "..", "data", "vanilla")
    data_root = os.path.realpath(data_root)
    root = tempfile.mkdtemp(prefix="plusmc-plugin-")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "1200"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "4000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    env["PLUSMC_AUTOSAVE_SECS"] = "0"

    plugins_dir = write_plugin(root, manifest, library)
    log_path = os.path.join(root, "plugins.log")
    bot = None
    try:
        # --- A-E. load, chat, command, scheduler, unload ---------------------
        proc, port = start(binary, data_root, ["--plugins", plugins_dir], log_path, env)
        try:
            wait_for_log(log_path, "plugins: loaded greeter 1.0.0 (2 commands, 2 listeners)")
            wait_for_log(log_path, "plugins: enabled greeter")
            wait_for_log(log_path, "[greeter] enabled")
            wait_for_log(log_path, "[greeter] server started on plusmc")
            print("[A] loaded, ABI-checked and enabled the example plugin", flush=True)

            bot = Bot("PluginBot", port)
            bot.join()
            print("[A] joined the server", flush=True)

            bot.send_chat("hello plugin")
            packets = drain(bot)
            lines = chats(packets)
            assert any("(greeter) PluginBot said: hello plugin" in line for line in lines), \
                f"the plugin's reply is missing: {lines}"
            assert not any("<PluginBot> hello plugin" in line for line in lines), \
                f"a cancelled chat line was still broadcast: {lines}"
            print("[B] chat reached the plugin, was answered and cancelled", flush=True)

            bot.send_chat("/greet Bob")
            packets = drain(bot)
            lines = chats(packets)
            assert any("Hello, Bob! (from the greeter example plugin)" in line for line in lines), \
                f"/greet reply missing: {lines}"
            print("[C] /greet reached the plugin's command with its argument", flush=True)

            # D. the read-only accessors: a player snapshot plus the block and
            # biome at the player's feet. The line's shape is the assertion —
            # every field comes back filled, and the coordinates are the ones
            # the server has for the connection (the join spawn, inside the
            # world's own box).
            bot.send_chat("/whereami")
            packets = drain(bot)
            lines = chats(packets)
            where = [line for line in lines if line.startswith("(whereami) PluginBot at ")]
            assert where, f"/whereami reply missing: {lines}"
            match = re.search(
                r"^\(whereami\) PluginBot at (-?\d+\.\d+), (-?\d+\.\d+), (-?\d+\.\d+) "
                r"\(gamemode survival, health \d+\.\d+\), biome minecraft:[a-z_]+,\s*"
                r"feet in minecraft:[a-z_]+(?:\[[^\]]*\])?, "
                r"standing on minecraft:[a-z_]+(?:\[[^\]]*\])?$", where[0])
            assert match, f"/whereami did not fill the snapshot: {where[0]}"
            y = float(match.group(2))
            assert -64 <= y < 320, f"/whereami reported a y outside the world: {y}"
            print("[D] /whereami read the player snapshot and the world", flush=True)

            bot.send_chat("/whereami PluginBot")
            packets = drain(bot)
            lines = chats(packets)
            named = [line for line in lines if line.startswith("(whereami) PluginBot at ")]
            assert named and named[0] == where[0], \
                f"the by-name lookup disagrees with the sender: {named} vs {where[0]}"
            print("[D] the by-name player lookup answers the same snapshot", flush=True)

            bot.send_chat("/whereami NoSuchPlayer")
            packets = drain(bot)
            lines = chats(packets)
            assert any(line == "(whereami) no player named 'NoSuchPlayer'" for line in lines), \
                f"the missing-player answer is wrong: {lines}"
            print("[D] an unknown player answers without inventing a snapshot", flush=True)

            wait_for_log(log_path, "[greeter] heartbeat at tick", timeout=10.0)
            print("[E] the 20-tick scheduler task ran on the tick loop", flush=True)
        finally:
            if bot is not None:
                bot.close()
                bot = None
            code, log = stop(proc, log_path)
        assert code == 0, f"SIGTERM must exit 0, got {code}: {log[-800:]}"
        assert "[greeter] disabled" in log, "on_disable did not run"
        assert "plugins: disabled greeter" in log, "the host did not log the disable"
        assert "plugins: unloaded greeter" in log, "the library was not unloaded"
        print("[F] stop fired the event, disable and unload, and exited 0", flush=True)

        # --- F. one broken plugin is skipped, not fatal ----------------------
        bad_root = tempfile.mkdtemp(prefix="plusmc-plugin-badabi-")
        try:
            bad_dir = write_plugin(bad_root, manifest, library, name="greeter2", api=2)
            bad_log = os.path.join(bad_root, "bad.log")
            proc, port = start(binary, data_root, ["--plugins", bad_dir], bad_log, env)
            try:
                code, log = stop(proc, bad_log)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5)
            assert "wants ABI 2 but this engine is ABI 1" in log, \
                f"the ABI refusal did not name both versions: {log[-900:]}"
            assert "plugins: 0 loaded, 1 failed" in log, f"the failure was not counted: {log[-900:]}"
            assert "listening on" in log and code == 0, \
                "a refused plugin must not stop the server from serving"
            print("[F] a wrong-ABI plugin was refused, counted, and the server still served",
                  flush=True)
        finally:
            shutil.rmtree(bad_root, ignore_errors=True)

        # --- G. a typo is an error, not a silent empty plugin set -----------
        missing = os.path.join(root, "no-such-plugins")
        code, output = run_validate(binary, missing, data_root, env)
        assert code == 1 and "--plugins" in output and "not a directory" in output, \
            f"--validate-config must name the bad --plugins path (rc {code}): {output[-900:]}"
        log_path = os.path.join(root, "missing.log")
        with open(log_path, "wb") as log:
            proc = subprocess.Popen(server_args(binary, data_root, ["--plugins", missing]),
                                    stdout=log, stderr=subprocess.STDOUT,
                                    env=wire_client.server_env(env))
        code = proc.wait(timeout=STEP_TIMEOUT)
        log = read_log(log_path)
        assert code == 1 and "not a directory" in log, \
            f"a bad --plugins path must fail the start (rc {code}): {log[-900:]}"
        print("[G] a --plugins path that is not a directory fails the start", flush=True)

        # --- H. the accessors read a real generated world -------------------
        # The earlier arm's server is the void world, where every block read is
        # air (a truthful answer, but one a broken accessor could also give).
        # This one serves `--worldgen 42`, so the block under the spawn is what
        # the generator put there and the biome is a real one.
        world_root = tempfile.mkdtemp(prefix="plusmc-plugin-world-")
        try:
            world_plugins = write_plugin(world_root, manifest, library)
            world_log = os.path.join(world_root, "plugins.log")
            proc, port = start(binary, data_root,
                               ["--plugins", world_plugins, "--worldgen", "42",
                                "--view-distance", "2"], world_log, env)
            world_bot = None
            try:
                world_bot = Bot("WorldBot", port)
                world_bot.join()
                # A generated world materialises the spawn column through the
                # session's own streaming, which can land a moment after the
                # join; an unloaded chunk reads as air (and the accessor does
                # not force a load). Poll until the column is there, then pin
                # the answer. The deadline is generous because generation is
                # the point of the arm.
                deadline = time.time() + 20.0
                match = None
                while time.time() < deadline:
                    world_bot.send_chat("/whereami")
                    packets = drain(world_bot, timeout=20.0)
                    lines = chats(packets)
                    where = [line for line in lines if line.startswith("(whereami) WorldBot at ")]
                    assert where, f"/whereami in a generated world replied with: {lines}"
                    match = re.search(
                        r"biome (minecraft:[a-z_]+), feet in (minecraft:[a-z_]+), "
                        r"standing on (minecraft:[a-z_]+)", where[0])
                    assert match, f"/whereami did not name the world's content: {where[0]}"
                    if match.group(3) != "minecraft:air":
                        break
                    time.sleep(0.25)
                assert match.group(3) != "minecraft:air", \
                    f"/whereami never saw a generated surface block: {where[0]}"
                assert match.group(1) != "minecraft:the_void", \
                    f"/whereami reported the void biome in a generated world: {where[0]}"
                print(f"[H] /whereami read a generated world: {match.group(1)}, "
                      f"standing on {match.group(3)}", flush=True)
            finally:
                if world_bot is not None:
                    world_bot.close()
                code, log = stop(proc, world_log)
            assert code == 0, f"the generated-world arm must stop cleanly: {log[-800:]}"
        finally:
            shutil.rmtree(world_root, ignore_errors=True)

        print("\nPASS: plugin API (load, chat, command, accessors, scheduler, unload, isolation)",
              flush=True)
        return 0
    finally:
        if bot is not None:
            bot.close()
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
