#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""WASM plugins in a live server (Phase 8, slice 4).

The runtime's CLI host lives for one report. This test boots a real server with
`--wasm-plugins <dir>` and checks the other half:

  * discovery: a `+mc-wasm.toml` package beside its core module is loaded and
    its `pmc_wasm_load`/`pmc_wasm_enable` run before the listener opens;
  * the live host: `log` reaches the server log, `config_set` writes
    `<config-dir>/wasm/<name>.toml`, `config_get` reads the value back into the
    module, and `broadcast` goes through the player registry (zero recipients
    is still a successful call);
  * shutdown: `pmc_wasm_disable` runs and the package is reported unloaded;
  * a linked v0.2 component package runs `init-plugin`, async `on-load` and
    async `on-unload` without stopping the server;
  * the checked-in compiled component's registered command is dispatched by
    the live session and its feedback reaches the invoking player, and its
    suggestion handler answers a live tab-completion request;
  * a `--wasm-plugins` path that is not a directory fails configuration.

The modules are assembled in Python — no toolchain and no checked-in binaries.

Run: wasm_server_test.py /path/to/plusmc
"""
from __future__ import annotations

import json
import os
import re
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parent / "fixtures" / "wasm"))
from wasm_component_run_test import pumpkin_v02_component  # noqa: E402
import nbt_component  # noqa: E402
import sync_command_error  # noqa: E402
import wire_client as wire  # noqa: E402

TIMEOUT = 40
MAGIC = b"\x00asm"
VERSION = b"\x01\x00\x00\x00"
COMPONENT_VERSION = b"\x0d\x00\x01\x00"

I32 = b"\x7f"
T_LOAD = None
T_VOID = None
T_LOG = None
T_CFG = None


def uleb(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def sleb(value):
    out = bytearray()
    more = True
    while more:
        byte = value & 0x7F
        value >>= 7
        if (value == 0 and not byte & 0x40) or (value == -1 and byte & 0x40):
            more = False
        else:
            byte |= 0x80
        out.append(byte)
    return bytes(out)


def vec(items):
    return uleb(len(items)) + b"".join(items)


def name(text):
    encoded = text.encode("utf-8") if isinstance(text, str) else text
    return uleb(len(encoded)) + encoded


def section(section_id, payload):
    return bytes([section_id]) + uleb(len(payload)) + payload


def ftype(params, results):
    return b"\x60" + vec(list(params)) + vec(list(results))


def module(sections):
    return MAGIC + VERSION + b"".join(sections)


def component(*sections):
    return MAGIC + COMPONENT_VERSION + b"".join(sections)


def i32(value):
    return b"\x41" + sleb(value)


def call(index):
    return b"\x10" + uleb(index)


def data_payload(blob, offsets):
    return vec(
        [uleb(0) + b"\x41" + sleb(offset) + b"\x0b" + uleb(len(text)) + text
         for offset, text in zip(offsets, blob)]
    )


def lifecycle(data, load_body, enable_body, disable_body, memory_pages=1):
    types = [
        ftype([I32], [I32]),      # load(i32) -> i32
        ftype([], [I32]),         # enable/disable() -> i32
        ftype([I32, I32], []),    # log / broadcast(ptr, len)
        ftype([I32, I32, I32, I32], [I32]),  # config_get / config_set
    ]
    imports = [name("plusmc:host") + name("log") + b"\x00" + uleb(2),
               name("plusmc:host") + name("broadcast") + b"\x00" + uleb(2),
               name("plusmc:host") + name("config_set") + b"\x00" + uleb(3),
               name("plusmc:host") + name("config_get") + b"\x00" + uleb(3)]
    funcs = [(0, load_body), (1, enable_body), (1, disable_body)]
    bodies = []
    for type_index, body in funcs:
        inner = b"\x00" + body + b"\x0b"
        bodies.append(uleb(len(inner)) + inner)
    exports = [name("pmc_wasm_load") + b"\x00" + uleb(4),
               name("pmc_wasm_enable") + b"\x00" + uleb(5),
               name("pmc_wasm_disable") + b"\x00" + uleb(6)]
    # funcs is (type, body); keep the function section type indices aligned.
    function_types = [type_index for type_index, _ in funcs]
    return b"".join([
        MAGIC,
        VERSION,
        section(1, vec(types)),
        section(2, vec(imports)),
        section(3, vec([uleb(t) for t in function_types])),
        section(5, b"\x01\x00" + uleb(memory_pages)),
        section(7, vec(exports)),
        section(10, vec(bodies)),
        section(11, data_payload(*data)),
    ])


def module_bytes():
    strings = [b"wasm load", b"wasm enabled", b"wasm stopped", b"greeting", b"hello"]
    offsets = []
    cursor = 0
    for text in strings:
        offsets.append(cursor)
        cursor += len(text)
    load_text, enabled_text, stopped_text, key_text, value_text = offsets
    load_body = (
        i32(load_text) + i32(len(strings[0])) + call(0)
        + i32(key_text) + i32(len(strings[3])) + i32(value_text) + i32(len(strings[4])) + call(2)
        + b"\x1a"  # drop the config_set result
        + i32(0)
    )
    enable_body = (
        i32(enabled_text) + i32(len(strings[1])) + call(0)
        + i32(128) + i32(key_text) + i32(len(strings[3])) + i32(128) + i32(16) + call(3)
        + call(0)
        + i32(enabled_text) + i32(len(strings[1])) + call(1)
        + i32(0)
    )
    disable_body = i32(stopped_text) + i32(len(strings[2])) + call(0) + i32(0)
    return lifecycle((strings, offsets), load_body, enable_body, disable_body)


def rd_string(buf, pos):
    length, pos = wire.rd_varint(buf, pos)
    return buf[pos:pos + length].decode("utf-8"), pos + length


# Property payload sizes by `minecraft:command_argument_type` id, so the test can
# walk the whole node list instead of scanning the body for strings. Numeric
# arguments carry a presence-flags byte and one bound behind each set bit.
_FIXED_COMMAND_PROPERTIES = {
    0: 0, 7: 0, 8: 0, 9: 0, 10: 0, 11: 0, 12: 0, 13: 0, 14: 0, 15: 0, 16: 0,
    17: 0, 18: 0, 19: 0, 20: 0, 21: 0, 22: 0, 23: 0, 24: 0, 25: 0, 26: 0,
    27: 0, 28: 0, 29: 0, 30: 0, 32: 0, 33: 0, 34: 0, 35: 0, 36: 0, 37: 0,
    38: 0, 39: 0, 40: 0, 41: 0, 42: 0, 49: 0, 50: 0, 51: 0, 52: 0, 53: 0,
    54: 0, 55: 0, 56: 0,
}
_BOUNDED_COMMAND_PROPERTIES = {1: 4, 2: 8, 3: 4, 4: 8}  # one bound's width
_REGISTRY_COMMAND_PROPERTIES = {44, 45, 46, 47, 48}


def skip_command_properties(buf, pos, parser):
    if parser in _FIXED_COMMAND_PROPERTIES:
        return pos + _FIXED_COMMAND_PROPERTIES[parser]
    if parser in _BOUNDED_COMMAND_PROPERTIES:
        flags = buf[pos]
        return pos + 1 + _BOUNDED_COMMAND_PROPERTIES[parser] * bin(flags).count("1")
    if parser == 5:  # string: the string-type enum
        _, pos = wire.rd_varint(buf, pos)
        return pos
    if parser in (6, 31):  # entity / score holder: one flags byte
        return pos + 1
    if parser == 43:  # time: one u32 minimum
        return pos + 4
    if parser in _REGISTRY_COMMAND_PROPERTIES:
        length, pos = wire.rd_varint(buf, pos)
        return pos + length
    raise AssertionError(f"the test does not know the properties of parser {parser}")


def async_command_component():
    """A compiled-shape component whose command export is async.

    `prepare_compiled_core` links a component's nested core module by core
    signature, so the module imports the `pumpkin:plugin` interfaces directly
    and exports the four names the host looks for. `on-load` registers
    /asyncprobe (one literal and the eight argument types this test asserts),
    a `gamemode` that collides with the built-in command, and enough `zzz`
    commands to exceed the packet's node budget. `handle-command` completes
    through `task.return`, the stackful async ABI.
    """
    base = 1024
    blob = bytearray()

    def put(data, align=8):
        while len(blob) % align:
            blob.append(0)
        offset = base + len(blob)
        blob.extend(data)
        return offset

    def text(data):
        encoded = data.encode()
        return put(encoded, 2), len(encoded)

    def pairs(entries):
        return put(b"".join(struct.pack("<II", offset, length)
                             for offset, length in entries), 8)

    probe = text("asyncprobe")
    probe_description = text("async probe")
    probe_array = pairs([probe])
    sub = text("sub")
    message = text("async command served")
    gamemode = text("gamemode")
    gamemode_description = text("shadowed")
    gamemode_array = pairs([gamemode])
    flood_description = text("capped")
    flood_node = text("x")
    flood_array = pairs([text(f"zzz{index:04d}") for index in range(1330)])
    fail = text("asyncfail")
    fail_description = text("async failure")
    fail_array = pairs([fail])
    arguments = [text(name) for name in
                 ("count", "label", "difficulty", "targets", "holder", "effect", "delay",
                  "registry", "tag")]
    effect = text("minecraft:mob_effect")
    registry = text("minecraft:item")
    block_tag = text("minecraft:block")

    # Import indices: the module imports only what on-load and handle-command use.
    (TASK_RETURN, COMMAND_NEW, EXECUTE, THEN, LITERAL, ARGUMENT, NODE_THEN,
     REGISTER, BROADCAST) = range(9)
    INIT, LOAD, UNLOAD, HANDLE = 9, 10, 11, 12

    def local_get(index):
        return b"\x20" + uleb(index)

    def local_set(index):
        return b"\x21" + uleb(index)

    def i64(value):
        return b"\x42" + sleb(value)

    def with_locals(code, count):
        payload = uleb(1) + uleb(count) + I32 + bytes(code) + b"\x0b"
        return uleb(len(payload)) + payload

    # locals: 1 = command, 2 = sub, 3 = scratch node, 4 = loop index.
    code = bytearray()
    code += i32(probe_array) + i32(1) + i32(probe_description[0]) + i32(probe_description[1])
    code += call(COMMAND_NEW) + local_set(1)
    code += local_get(1) + i32(35) + call(EXECUTE)
    code += i32(sub[0]) + i32(sub[1]) + call(LITERAL) + local_set(2)
    code += local_get(1) + local_get(2) + call(THEN)
    # count: integer with both bounds; label/difficulty: string types; targets:
    # entity; holder: score holder; effect: resource with its registry; delay:
    # time with a minimum; tag: resource-or-tag with a block registry.
    for index, case, first, value, second, limit in [
            (0, 3, 1, 1, 1, 16),
            (1, 5, 2, 0, 0, 0),
            (2, 5, 0, 0, 0, 0),
            (3, 7, 0, 0, 0, 0),
            (4, 32, 1, 0, 0, 0),
            (5, 46, effect[0], effect[1], 0, 0),
            (6, 45, 1, 20, 0, 0),
            (7, 46, registry[0], registry[1], 0, 0),
            (8, 47, block_tag[0], block_tag[1], 0, 0)]:
        node = arguments[index]
        code += local_get(2)
        code += i32(node[0]) + i32(node[1]) + i32(case) + i32(first) + i64(value)
        code += i32(second) + i64(limit) + call(ARGUMENT) + call(NODE_THEN)
    # The tree is complete; only now does registering snapshot it.
    code += local_get(0) + local_get(1) + i32(0) + i32(0) + call(REGISTER)
    # A second command whose async handler reports a structured command-error
    # through task.return instead of a success count.
    code += i32(fail_array) + i32(1) + i32(fail_description[0])
    code += i32(fail_description[1]) + call(COMMAND_NEW) + local_set(1)
    code += local_get(1) + i32(41) + call(EXECUTE)
    code += local_get(0) + local_get(1) + i32(0) + i32(0) + call(REGISTER)
    # A name the built-in tree already owns must not be advertised twice.
    code += i32(gamemode_array) + i32(1) + i32(gamemode_description[0])
    code += i32(gamemode_description[1]) + call(COMMAND_NEW) + local_set(1)
    code += local_get(1) + i32(36) + call(EXECUTE)
    code += local_get(0) + local_get(1) + i32(0) + i32(0) + call(REGISTER)
    # 1330 commands of three nodes each: enough to overflow the packet budget
    # while staying under the runtime's own per-plugin node cap.
    code += i32(0) + local_set(4) + b"\x02\x40" + b"\x03\x40"
    code += local_get(4) + i32(1330) + b"\x4e" + b"\x0d\x01"
    code += local_get(4) + i32(8) + b"\x6c" + i32(flood_array) + b"\x6a"
    code += i32(1) + i32(flood_description[0]) + i32(flood_description[1])
    code += call(COMMAND_NEW) + local_set(1)
    code += local_get(1) + i32(60) + call(EXECUTE)
    for _ in range(2):
        code += i32(flood_node[0]) + i32(flood_node[1]) + call(LITERAL) + local_set(3)
        code += local_get(1) + local_get(3) + call(THEN)
    code += local_get(0) + local_get(1) + i32(0) + i32(0) + call(REGISTER)
    code += local_get(4) + i32(1) + b"\x6a" + local_set(4) + b"\x0c\x00"
    code += b"\x0b" + b"\x0b"

    # handle-command(command id, sender, server, args): handler 41 reports a
    # `command-error` (case 2, permission-denied) and returns; every other
    # handler broadcasts and reports a success count of 7. Both complete the
    # stackful async task exactly once.
    handler = (local_get(0) + i32(41) + b"\x46" + b"\x04\x40"
               + i32(1) + i32(2) + i32(0) + i32(0) + call(TASK_RETURN)
               + b"\x0f" + b"\x0b"
               + local_get(2) + i32(message[0]) + i32(message[1]) + call(BROADCAST)
               + i32(0) + i32(7) + i32(0) + i32(0) + call(TASK_RETURN))

    def body_bytes(payload):
        return uleb(len(payload)) + payload

    types = [
        ftype([], []),                                       # 0 init
        ftype([I32], []),                                    # 1 load/unload
        ftype([I32, I32, I32, I32], []),                     # 2 handle/task.return
        ftype([I32, I32, I32, I32], [I32]),                   # 3 command constructor
        ftype([I32, I32], []),                               # 4 execute/then
        ftype([I32, I32], [I32]),                            # 5 command-node.literal
        ftype([I32, I32, I32, I32], []),                     # 6 register-command
        ftype([I32, I32, I32], []),                          # 7 broadcast
        ftype([I32, I32, I32, I32, b"\x7e", I32, b"\x7e"], [I32]),  # 8 argument
    ]
    imports = [
        ("$root", "[task-return]handle-command", 2),
        ("pumpkin:plugin/command", "[constructor]command", 3),
        ("pumpkin:plugin/command", "[method]command.execute-with-handler-id", 4),
        ("pumpkin:plugin/command", "[method]command.then", 4),
        ("pumpkin:plugin/command", "[static]command-node.literal", 5),
        ("pumpkin:plugin/command", "[static]command-node.argument", 8),
        ("pumpkin:plugin/command", "[method]command-node.then", 4),
        ("pumpkin:plugin/context", "[method]context.register-command", 6),
        ("pumpkin:plugin/server", "[method]server.broadcast", 7),
    ]
    sections = [
        section(1, vec([bytes(kind) for kind in types])),
        section(2, vec([name(module_name) + name(field) + b"\x00" + uleb(kind)
                        for module_name, field, kind in imports])),
        section(3, vec([uleb(0), uleb(1), uleb(1), uleb(2)])),
        section(5, vec([b"\x00\x01"])),
        section(7, vec([name("init-plugin") + b"\x00" + uleb(INIT),
                        name("on-load") + b"\x00" + uleb(LOAD),
                        name("on-unload") + b"\x00" + uleb(UNLOAD),
                        name("handle-command") + b"\x00" + uleb(HANDLE)])),
        section(10, vec([body_bytes(b"\x00\x0b"),
                         with_locals(code, 4),
                         body_bytes(b"\x00\x0b"),
                         body_bytes(b"\x00" + handler + b"\x0b")])),
        section(11, data_payload([bytes(blob)], [base])),
    ]
    core = module(sections)
    # The compiled-core linker is chosen for a component that defines component
    # instances; it then links the nested module by import name and signature,
    # so the wrapper's instantiation and instance need no arguments of their
    # own.
    return component(
        section(1, core),
        section(2, vec([b"\x00" + uleb(0) + vec([])])),
        section(5, vec([b"\x01" + vec([])])),
    )


def command_tree(body):
    """Decode a clientbound `commands` body into (nodes, root index)."""
    count, pos = wire.rd_varint(body, 0)
    nodes = []
    for _ in range(count):
        flags = body[pos]
        pos += 1
        child_count, pos = wire.rd_varint(body, pos)
        children = []
        for _ in range(child_count):
            child, pos = wire.rd_varint(body, pos)
            children.append(child)
        if flags & 0x08:  # a redirect index follows the children
            _, pos = wire.rd_varint(body, pos)
        kind = flags & 0x03
        name = None
        parser = None
        if kind in (1, 2):
            name, pos = rd_string(body, pos)
        properties = b""
        if kind == 2:
            parser, pos = wire.rd_varint(body, pos)
            start = pos
            pos = skip_command_properties(body, pos, parser)
            properties = body[start:pos]
        nodes.append({"flags": flags, "kind": kind, "name": name,
                      "parser": parser, "properties": properties, "children": children})
    root, pos = wire.rd_varint(body, pos)
    assert pos == len(body), (pos, len(body))
    return nodes, root


def command_child(nodes, index, name):
    for child in nodes[index]["children"]:
        if nodes[child]["name"] == name:
            return child
    return None


def read(path):
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def wait_for(log_path, proc, needle, timeout=TIMEOUT):
    deadline = time.time() + timeout
    while time.time() < deadline:
        text = read(log_path)
        if needle in text:
            return text
        if proc.poll() is not None:
            raise AssertionError(f"server exited before {needle!r}: {text[-1500:]}")
        time.sleep(0.05)
    raise AssertionError(f"{needle!r} never reached the log: {read(log_path)[-1500:]}")


def wait_for_tick(log_path, proc, timeout=TIMEOUT):
    """Wait for any server-tick-start report from the compiled component.

    The component logs every 20th tick. On a slow runner the first one can be
    tick 40 rather than tick 20, while on-load is still finishing; the dispatch
    is what this test proves, not which multiple happened to be first.
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        text = read(log_path)
        if re.search(r"wasm: \[compiled\] tick \d+", text):
            return text
        if proc.poll() is not None:
            raise AssertionError(f"server exited before a compiled tick: {text[-1500:]}")
        time.sleep(0.05)
    raise AssertionError(f"no compiled tick reached the log: {read(log_path)[-1500:]}")


class LiveBot:
    """The smallest offline client that reaches play with a locale.

    The fixture's live tick reads are about the session's published state, so
    this join has to reach the same place a real client does: login, a
    client-information packet in configuration, the known-pack echo, and the
    play burst through the chunk batch. From there `Reader` owns the socket and
    answers keep-alives, which lets the session measure a round trip.
    """

    def __init__(self, name, port, locale="en_gb"):
        self.name = name
        self.locale = locale
        self.sock = wire.transport("127.0.0.1", port, timeout=10)
        self.sock.settimeout(10)
        self.threshold = -1
        self.reader = wire.Reader(self.sock, self)
        # Everything the join read before the reader thread owned the socket:
        # the command tree and the spawn burst live here.
        self.seen = []

    def send(self, pid, body=b""):
        self.reader.send(pid, body)

    def recv(self):
        return wire.read_packet(self.sock, self.threshold)

    def close(self):
        self.reader.stop()
        try:
            self.sock.close()
        except OSError:
            pass

    def join(self):
        host = b"127.0.0.1"
        handshake = (wire.varint(0) + wire.varint(777) + wire.varint(len(host)) + host
                     + struct.pack(">H", 0) + wire.varint(2))
        self.sock.sendall(wire.make_frame(handshake, -1))
        name = self.name.encode()
        self.send(0x00, wire.varint(len(name)) + name + b"\x00" * 16)
        while True:
            pid, body = self.recv()
            if pid == 0x03:
                self.threshold, _ = wire.rd_varint(body)
            elif pid == 0x02:
                self.send(0x03)
                break
            else:
                raise AssertionError(f"unexpected login packet 0x{pid:02x}")
        # Configuration client information (0x00), beginning with the locale.
        # The server reads the string; the remaining fields are the neutral
        # view distance/chat/colour/skin values a headless client would send.
        locale = self.locale.encode()
        self.send(0x00, wire.varint(len(locale)) + locale + b"\x00" * 4)
        while True:
            pid, body = self.recv()
            if pid == 0x0F:  # known packs -> echo the same list
                count, pos = wire.rd_varint(body)
                packs = []
                for _ in range(count):
                    namespace, pos = rd_string(body, pos)
                    pack, pos = rd_string(body, pos)
                    version, pos = rd_string(body, pos)
                    packs.append((namespace, pack, version))
                out = wire.varint(len(packs))
                for namespace, pack, version in packs:
                    out += (wire.varint(len(namespace)) + namespace.encode()
                            + wire.varint(len(pack)) + pack.encode()
                            + wire.varint(len(version)) + version.encode())
                self.send(0x07, out)
            elif pid == 0x03:
                self.send(0x03)
                break
        while True:
            pid, body = self.recv()
            self.seen.append((pid, body))
            if pid == 0x32:
                break
        self.reader.start()
        for _ in range(400):
            pid, body = self.reader.pop(5)
            self.seen.append((pid, body))
            if pid == 0x0B:
                break
        return self


def start(binary, plugins, config, log_path):
    log = open(log_path, "wb")
    env = dict(os.environ)
    env["PLUSMC_SURVIVAL_CLOCK"] = "packet"
    env["PLUSMC_KEEPALIVE_MS"] = "500"
    # The vanilla extract is resolved from this file, not the working directory.
    # ctest runs the test from the build tree, where the server's default
    # relative `data/vanilla` does not exist; configuration then has no registry
    # data and the login is reset before it finishes.
    data_root = Path(__file__).resolve().parent.parent / "data" / "vanilla"
    proc = wire.start_process(
        [str(binary), "--host", "127.0.0.1", "--port", "0", "--offline-mode",
         "--motd", "wasm server test", "--wasm-plugins", str(plugins),
         "--config-dir", str(config), "--data", str(data_root)],
        stdout=log, stderr=subprocess.STDOUT, env=env,
    )
    return proc, log


def stop(proc, log):
    proc.send_signal(signal.SIGTERM)
    try:
        code = proc.wait(timeout=25)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)
        raise AssertionError("the server did not exit on SIGTERM")
    log.close()
    return code


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: wasm_server_test.py <plusmc>")
    binary = Path(sys.argv[1]).resolve()
    data_root = Path(__file__).resolve().parent.parent / "data" / "vanilla"
    if not wire.require_vanilla_data(data_root):
        return 77

    with tempfile.TemporaryDirectory(prefix="plusmc-wasm-server-") as temporary:
        root = Path(temporary)
        plugins = root / "plugins"
        package = plugins / "serverprobe"
        package.mkdir(parents=True)
        (package / "probe.wasm").write_bytes(module_bytes())
        (package / "+mc-wasm.toml").write_text(
            'name = "serverprobe"\nversion = "1.0.0"\napi = 1\nmodule = "probe.wasm"\n',
            encoding="utf-8",
        )
        config = root / "config"
        config.mkdir()
        log_path = root / "server.log"

        proc, log = start(binary, plugins, config, log_path)
        try:
            text = wait_for(log_path, proc, "listening on")
            assert "wasm: loaded serverprobe 1.0.0" in text, text[-2000:]
            assert "wasm: [serverprobe] wasm load" in text, text[-2000:]
            assert "wasm: [serverprobe] wasm enabled" in text, text[-2000:]
            config_text = read(config / "wasm" / "serverprobe.toml")
            assert 'greeting = "hello"' in config_text, config_text
        finally:
            code = stop(proc, log)
        assert code == 0, (code, read(log_path)[-2000:])
        final = read(log_path)
        assert "wasm: [serverprobe] wasm stopped" in final, final[-2000:]
        assert "wasm: unloaded serverprobe" in final, final[-2000:]
        print("PASS load, live host and shutdown")

        # Distinct package names can still map to the same persisted config/data
        # path after sanitization. Refuse the later package before running its
        # lifecycle, while allowing an unrelated package to keep loading.
        storage_plugins = root / "storage_plugins"
        for folder, manifest_name in (
            ("a_first", "storage/probe"),
            ("b_collision", "storage?probe"),
            ("c_independent", "independent"),
        ):
            package_dir = storage_plugins / folder
            package_dir.mkdir(parents=True)
            package_dir.joinpath("probe.wasm").write_bytes(module_bytes())
            package_dir.joinpath("+mc-wasm.toml").write_text(
                f'name = "{manifest_name}"\nversion = "1.0.0"\napi = 1\nmodule = "probe.wasm"\n',
                encoding="utf-8",
            )
        storage_log = root / "storage_server.log"
        storage_proc, storage_handle = start(binary, storage_plugins, config, storage_log)
        try:
            storage_text = wait_for(storage_log, storage_proc, "listening on")
            assert "wasm: loaded storage/probe 1.0.0" in storage_text, storage_text[-2500:]
            assert (
                "wasm: storage?probe refused: sanitized config/data name conflicts "
                "with plugin 'storage/probe'" in storage_text
            ), storage_text[-2500:]
            assert "wasm: [storage?probe] wasm load" not in storage_text, storage_text[-2500:]
            assert "wasm: loaded independent 1.0.0" in storage_text, storage_text[-2500:]
            storage_files = {path.name for path in (config / "wasm").glob("*.toml")}
            assert storage_files == {
                "serverprobe.toml", "storage-probe.toml", "independent.toml"
            }, storage_files
        finally:
            assert stop(storage_proc, storage_handle) == 0
        print("PASS colliding sanitized names are isolated before lifecycle")

        # A v0.2 component is linked and run through the same persistent host:
        # init-plugin and async on-load at startup, async on-unload at shutdown.
        component_dir = plugins / "pumpkin"
        component_dir.mkdir()
        component_dir.joinpath("pumpkin.wasm").write_bytes(pumpkin_v02_component())
        component_dir.joinpath("+mc-wasm.toml").write_text(
            'name = "pumpkin"\nversion = "0.2.0"\napi = 1\nmodule = "pumpkin.wasm"\n',
            encoding="utf-8",
        )
        log2 = root / "server2.log"
        proc2, log_handle = start(binary, plugins, config, log2)
        try:
            text2 = wait_for(log2, proc2, "listening on")
            assert "wasm: loaded pumpkin 0.2.0 (component)" in text2, text2[-2000:]
            assert "wasm: [pumpkin] init" in text2, text2[-2000:]
            assert "wasm: [pumpkin] loaded" in text2, text2[-2000:]
            assert "wasm: loaded serverprobe" in text2, text2[-2000:]
        finally:
            assert stop(proc2, log_handle) == 0
        final2 = read(log2)
        assert "wasm: [pumpkin] unload" in final2, final2[-2000:]
        assert "wasm: unloaded pumpkin" in final2, final2[-2000:]
        print("PASS a v0.2 component loads and unloads")

        # The checked-in cargo-component artifact registers a tick handler and
        # a command in on-load. The live server must dispatch server-tick-start
        # to handle-event and route a typed command callback back to the player.
        compiled_plugins = root / "compiled_plugins"
        compiled_dir = compiled_plugins / "compiled"
        compiled_dir.mkdir(parents=True)
        compiled_dir.joinpath("pumpkin.wasm").write_bytes(
            (Path(__file__).resolve().parent / "fixtures" / "wasm" / "pumpkin_plugin.wasm").read_bytes()
        )
        compiled_dir.joinpath("+mc-wasm.toml").write_text(
            'name = "compiled"\nversion = "0.2.0"\napi = 1\nmodule = "pumpkin.wasm"\n',
            encoding="utf-8",
        )
        duplicate_dir = compiled_plugins / "compiled_duplicate"
        duplicate_dir.mkdir()
        duplicate_dir.joinpath("pumpkin.wasm").write_bytes(
            compiled_dir.joinpath("pumpkin.wasm").read_bytes()
        )
        duplicate_dir.joinpath("+mc-wasm.toml").write_text(
            'name = "COMPILED"\nversion = "0.2.0"\napi = 1\nmodule = "pumpkin.wasm"\n',
            encoding="utf-8",
        )
        config.joinpath("ops.json").write_text(
            json.dumps([
                {"uuid": "00112233-4455-6677-8899-aabbccddeeff",
                 "name": "Buffy", "level": 4, "bypassesPlayerLimit": False},
                {"uuid": "10112233-4455-6677-8899-aabbccddeeff",
                 "name": "Guest", "level": 3, "bypassesPlayerLimit": False},
            ], indent=2),
            encoding="utf-8",
        )
        log3 = root / "server3.log"
        proc3, log_handle3 = start(binary, compiled_plugins, config, log3)
        try:
            text3 = wait_for(log3, proc3, "listening on")
            assert text3.count("wasm: loaded compiled 0.2.0 (component)") == 1, text3[-3000:]
            assert (
                "wasm: COMPILED refused: duplicate plugin name 'COMPILED' "
                "conflicts with earlier plugin 'compiled'" in text3
            ), text3[-3000:]
            assert text3.count("wasm: [compiled] compiled on-load") == 1, text3[-3000:]
            assert "wasm: [COMPILED] compiled on-load" not in text3, text3[-3000:]
            text3 = wait_for(log3, proc3, "wasm: [compiled] scheduled delayed=")
            assert "wasm: [compiled] task 12" in text3 or "task 12" in wait_for(
                log3, proc3, "wasm: [compiled] task 12"
            ), text3[-2000:]
            text3 = wait_for(log3, proc3, "wasm: [compiled] task 11")
            assert "wasm: [compiled] task 12" in text3, text3[-2000:]
            assert "wasm: [compiled] task 13" not in text3, text3[-2000:]
            text3 = wait_for_tick(log3, proc3)
            assert "wasm: [compiled] players=0" in text3, text3[-2000:]

            # Now join the same live host. The plugin's tick line reads the
            # session's published permission (ops.json), hotbar slot, creative
            # flight and menu state, plus the keep-alive RTT and the locale
            # from the configuration packet.
            port3 = int(re.search(r"listening on [\d.]+:(\d+)", text3).group(1))
            bot = LiveBot("Buffy", port3)
            wire.record(bot, note="wasm-server: live player reads")
            try:
                bot.join()
                # The command tree the client colours its input from must carry
                # the plugin's registered command with the node tree it built in
                # on-load: /compiled -> sub -> {leaf, count, label}.
                commands_packet = next(
                    (body for pid, body in bot.seen if pid == 0x10), None
                )
                assert commands_packet is not None, (
                    "the join burst carried no command tree: "
                    f"{[pid for pid, _ in bot.seen]}"
                )
                nodes, tree_root = command_tree(commands_packet)
                plugin_root = command_child(nodes, tree_root, "compiled")
                assert plugin_root is not None, (
                    "the plugin command is not advertised: "
                    f"{[nodes[c]['name'] for c in nodes[tree_root]['children']]}"
                )
                assert nodes[plugin_root]["flags"] & 0x04, (
                    "the advertised plugin command is not executable"
                )
                sub = command_child(nodes, plugin_root, "sub")
                assert sub is not None, (
                    "the plugin's literal node is missing: "
                    f"{[nodes[c]['name'] for c in nodes[plugin_root]['children']]}"
                )
                for leaf in ("leaf", "count", "label"):
                    assert command_child(nodes, sub, leaf) is not None, (
                        f"the plugin's {leaf} node is missing: "
                        f"{[nodes[c]['name'] for c in nodes[sub]['children']]}"
                    )
                print("PASS the command tree advertises the plugin's command")
                # Drop the join burst before looking for the command's feedback.
                wire.drain(bot, 1.0)
                command = "compiled sub hello"
                bot.send(0x07, wire.varint(len(command)) + command.encode())
                try:
                    text3 = wait_for(
                        log3, proc3,
                        "wasm: [compiled] command id=26 sender=Buffy player=true permission=4 locale=21 label=hello",
                    )
                except AssertionError:
                    print(read(log3)[-6000:])
                    raise
                feedback = bot.reader.collect(deadline=time.time() + 2.0, quiet=0.2)
                assert any(pid == 0x7C for pid, _ in feedback), (
                    "the plugin command's feedback never reached the sender: "
                    f"{[pid for pid, _ in feedback]}"
                )
                print("PASS a cargo-component plugin executes a live command")

                # Permission nodes are declared by the plugin and use the
                # registered default for the sender's operator level.
                bot.send(0x07, wire.varint(len("compiled sub leaf"))
                         + b"compiled sub leaf")
                requirement_packets = bot.reader.collect(
                    deadline=time.time() + 2.0, quiet=0.2
                )
                requirement_text = [
                    nbt_component.chat_text(body)
                    for pid, body in requirement_packets if pid == 0x7C
                ]
                assert any("requirement handlers are not supported" in message
                           for message in requirement_text), requirement_text
                text3 = wait_for(
                    log3, proc3,
                    "plugin command '/compiled sub leaf' failed: "
                    "Command requirement handlers are not supported",
                )
                print("PASS unsupported command requirements fail closed")

                # The client advertises the integer argument's 1..10 bounds.
                # The sibling greedy string remains a valid fallback, but an
                # invalid integer must select that handler instead of the
                # constrained integer handler. The integer parser is signed
                # 32-bit, so overflow and non-integers take the same fallback.
                bot.send(0x07, wire.varint(len("compiled sub 4"))
                         + b"compiled sub 4")
                text3 = wait_for(
                    log3, proc3,
                    "plugin command '/compiled sub 4' -> 1",
                )
                assert "wasm: [compiled] command id=25 sender=Buffy" in text3, text3[-3000:]
                for invalid_count in ("0", "11", "2147483648", "not-an-int"):
                    command = f"compiled sub {invalid_count}"
                    bot.send(0x07, wire.varint(len(command)) + command.encode())
                    text3 = wait_for(
                        log3, proc3,
                        f"plugin command '/compiled sub {invalid_count}' -> 1",
                    )
                    assert (
                        f"wasm: [compiled] command id=26 sender=Buffy player=true "
                        f"permission=4 locale=21 label={invalid_count}" in text3
                    ), text3[-3000:]
                assert "command id=25 sender=Buffy" in text3, text3[-3000:]
                print("PASS live plugin command dispatch respects bounded argument alternatives")

                guest = LiveBot("Guest", port3)
                wire.record(guest, note="wasm-server: permission denial")
                try:
                    guest.join()
                    wire.drain(guest, 0.5)
                    guest.send(0x07, wire.varint(len("compiled sub hello"))
                               + b"compiled sub hello")
                    denied_packets = guest.reader.collect(
                        deadline=time.time() + 2.0, quiet=0.2
                    )
                    denied_text = [
                        nbt_component.chat_text(body)
                        for pid, body in denied_packets if pid == 0x7C
                    ]
                    assert any("permission" in message.lower()
                               and "compiled" in message.lower()
                               for message in denied_text), denied_text
                    text3 = wait_for(
                        log3, proc3,
                        "plugin command '/compiled sub hello' failed: "
                        "You do not have permission to use /compiled",
                    )
                    completion = "compiled sub h"
                    guest.send(
                        0x0F,
                        wire.varint(41) + wire.varint(len(completion))
                        + completion.encode(),
                    )
                    denied_suggestions = guest.reader.collect(
                        deadline=time.time() + 2.0, quiet=0.2
                    )
                    empty_suggestion = (wire.varint(41) + wire.varint(0)
                                        + wire.varint(0) + wire.varint(0))
                    assert any(pid == 0x0F and body == empty_suggestion
                               for pid, body in denied_suggestions), (
                        "denied plugin completion must return an empty response",
                        denied_suggestions,
                    )
                    assert "suggestion handler=22 sender=Guest" not in read(log3), (
                        "an unauthorized sender reached the plugin suggestion handler"
                    )
                finally:
                    guest.close()
                print("PASS operator level 3 is denied execution and suggestions "
                      "by the declared level 4 command permission")

                # Tab completion goes through the same command tree. The
                # fixture's `sub` node owns suggestion handler 22; the request
                # is the text up to the cursor, with `h` as the partial word.
                completion = "compiled sub h"
                bot.send(
                    0x0F,
                    wire.varint(42) + wire.varint(len(completion)) + completion.encode(),
                )
                try:
                    text3 = wait_for(
                        log3, proc3,
                        "wasm: [compiled] suggestion handler=22 sender=Buffy "
                        "input=compiled sub h cursor=14 start=13 remaining=h",
                    )
                except AssertionError:
                    print(read(log3)[-6000:])
                    raise
                packets = bot.reader.collect(deadline=time.time() + 2.0, quiet=0.2)
                suggestion_packet = next(
                    (body for pid, body in packets if pid == 0x0F), None
                )
                assert suggestion_packet is not None, (
                    "the plugin suggestion response never reached the sender: "
                    f"{[pid for pid, _ in packets]}"
                )

                def read_varint(data, pos):
                    value = 0
                    shift = 0
                    while True:
                        byte = data[pos]
                        pos += 1
                        value |= (byte & 0x7F) << shift
                        if not byte & 0x80:
                            return value, pos
                        shift += 7

                def read_string(data, pos):
                    length, pos = read_varint(data, pos)
                    return data[pos:pos + length].decode(), pos + length

                def read_nbt_string(data, pos):
                    length = struct.unpack_from(">H", data, pos)[0]
                    pos += 2
                    return data[pos:pos + length].decode(), pos + length

                pos = 0
                got_transaction, pos = read_varint(suggestion_packet, pos)
                got_start, pos = read_varint(suggestion_packet, pos)
                got_length, pos = read_varint(suggestion_packet, pos)
                count, pos = read_varint(suggestion_packet, pos)
                values = []
                tooltips = []
                for _ in range(count):
                    value, pos = read_string(suggestion_packet, pos)
                    has_tooltip = suggestion_packet[pos]
                    pos += 1
                    if has_tooltip:
                        # Network NBT strings are unsigned shorts, not the varint
                        # lengths a protocol string uses, so the shared decoder is
                        # the one that can read a component correctly.
                        tooltip, pos = nbt_component.rd_nbt_component(suggestion_packet, pos)
                        tooltips.append(tooltip)
                    else:
                        tooltips.append(None)
                    values.append(value)
                assert pos == len(suggestion_packet), (
                    f"suggestion packet has {len(suggestion_packet) - pos} trailing bytes"
                )
                assert (got_transaction, got_start, got_length) == (42, 13, 1), (
                    got_transaction, got_start, got_length
                )
                assert values == ["hello", "help"], values
                assert tooltips == ["hello tooltip", None], tooltips
                print("PASS a cargo-component plugin serves live command suggestions with a tooltip")

                command = "gamemode creative"
                bot.send(0x07, wire.varint(len(command)) + command.encode())
                time.sleep(0.5)
                bot.send(0x36, struct.pack(">H", 3))  # set carried item
                bot.send(0x28, b"\x02")  # abilities: flying
                deadline = time.time() + TIMEOUT
                while time.time() < deadline:
                    live = read(log3)
                    if re.search(
                        r"wasm: \[compiled\] live player state permission=4 slot=3 "
                        r"flying=true open-inventory=false ping=\d+ locale=21", live):
                        break
                    if proc3.poll() is not None:
                        raise AssertionError(f"server exited before live state: {live[-2000:]}")
                    time.sleep(0.1)
                else:
                    raise AssertionError(f"live player state never reached the log: {read(log3)[-2000:]}")
            finally:
                bot.close()
        finally:
            assert stop(proc3, log_handle3) == 0
        final3 = read(log3)
        assert "wasm: [compiled] compiled on-unload" in final3, final3[-2000:]
        assert "wasm: unloaded compiled" in final3, final3[-2000:]
        print("PASS a cargo-component plugin receives server-tick-start")

        # A v0.2 component whose command export is async. The guest returns no
        # core value and reports its result through task.return, so the host must
        # host the stackful form. Its tree also carries every argument type this
        # host can express, a name the built-in tree already owns, and a flood
        # past the packet's node budget.
        async_plugins = root / "async_plugins"
        async_dir = async_plugins / "asyncprobe"
        async_dir.mkdir(parents=True)
        async_dir.joinpath("async.wasm").write_bytes(async_command_component())
        async_dir.joinpath("+mc-wasm.toml").write_text(
            'name = "asyncprobe"\nversion = "0.2.0"\napi = 1\nmodule = "async.wasm"\n',
            encoding="utf-8",
        )
        log4 = root / "server4.log"
        proc4, handle4 = start(binary, async_plugins, config, log4)
        try:
            text4 = wait_for(log4, proc4, "listening on")
            assert "wasm: loaded asyncprobe 0.2.0 (component)" in text4, text4[-3000:]
            port4 = int(re.search(r"listening on [\d.]+:(\d+)", text4).group(1))
            bot4 = LiveBot("Buffy", port4)
            wire.record(bot4, note="wasm-server: async command")
            try:
                bot4.join()
                packet = next((body for pid, body in bot4.seen if pid == 0x10), None)
                assert packet is not None, (
                    "the join burst carried no command tree: "
                    f"{[pid for pid, _ in bot4.seen]}"
                )
                nodes, tree_root = command_tree(packet)
                probe = command_child(nodes, tree_root, "asyncprobe")
                assert probe is not None, (
                    "the async plugin's command is not advertised: "
                    f"{[nodes[c]['name'] for c in nodes[tree_root]['children']]}"
                )
                assert nodes[probe]["flags"] & 0x04, "the async command is not executable"
                sub = command_child(nodes, probe, "sub")
                assert sub is not None, (
                    "the async command's literal is missing: "
                    f"{[nodes[c]['name'] for c in nodes[probe]['children']]}"
                )
                # The parser id and the property payload of every argument type
                # the plugin registered. A wrong id would desync the client, so
                # both halves are asserted.
                expected = {
                    "count": (3, 9),          # integer, both bounds
                    "label": (5, 1),          # string, greedy
                    "difficulty": (5, 1),     # string, single word
                    "targets": (6, 1),        # entity, flags
                    "holder": (31, 1),        # score holder, flags
                    "effect": (46, 21),       # resource, registry name
                    "delay": (43, 4),         # time, minimum
                    "registry": (46, 15),     # bare resource, registry name
                    "tag": (44, 16),          # resource-or-tag, block registry
                }
                for argument_name, (parser, length) in expected.items():
                    node = command_child(nodes, sub, argument_name)
                    assert node is not None, (
                        f"the plugin's {argument_name} argument is missing: "
                        f"{[nodes[c]['name'] for c in nodes[sub]['children']]}"
                    )
                    assert nodes[node]["parser"] == parser, (
                        f"{argument_name} advertised parser {nodes[node]['parser']}, "
                        f"expected {parser}"
                    )
                    assert len(nodes[node]["properties"]) == length, (
                        f"{argument_name} advertised {len(nodes[node]['properties'])} "
                        f"property bytes, expected {length}"
                    )
                gamemodes = [c for c in nodes[tree_root]["children"]
                             if nodes[c]["name"] == "gamemode"]
                assert len(gamemodes) == 1, (
                    "a plugin command shadowed a built-in name: "
                    f"{len(gamemodes)} gamemode nodes"
                )
                assert len(nodes) <= 4096, (
                    f"the command tree exceeded its node budget: {len(nodes)} nodes"
                )
                assert command_child(nodes, tree_root, "zzz1329") is None, (
                    "the budget admitted the whole oversized plugin tree"
                )
                print("PASS the async plugin's command tree is advertised and capped")
                wire.drain(bot4, 1.0)

                # The async probe has no suggestion handler, so this request
                # falls through to the built-in walker over the plugin-augmented
                # tree. Its `tag` argument is a resource-or-tag over blocks;
                # the `#` half must offer real block tags.
                completion = "asyncprobe sub #minecraft:st"
                bot4.send(
                    0x0F,
                    wire.varint(43) + wire.varint(len(completion)) + completion.encode(),
                )
                packets = bot4.reader.collect(deadline=time.time() + 2.0, quiet=0.2)
                suggestion_packet = next(
                    (body for pid, body in packets if pid == 0x0F), None
                )
                assert suggestion_packet is not None, (
                    "the resource-or-tag completion never reached the sender: "
                    f"{[pid for pid, _ in packets]}"
                )
                pos = 0
                _, pos = read_varint(suggestion_packet, pos)
                got_start, pos = read_varint(suggestion_packet, pos)
                got_length, pos = read_varint(suggestion_packet, pos)
                count, pos = read_varint(suggestion_packet, pos)
                tag_values = []
                for _ in range(count):
                    value, pos = read_string(suggestion_packet, pos)
                    assert suggestion_packet[pos] == 0, "built-in tag suggestions carry no tooltip"
                    pos += 1
                    tag_values.append(value)
                assert pos == len(suggestion_packet), (
                    f"tag suggestion packet has {len(suggestion_packet) - pos} trailing bytes"
                )
                assert (got_start, got_length) == (15, 13), (got_start, got_length)
                assert "#minecraft:stairs" in tag_values, tag_values
                assert all(value.startswith("#") for value in tag_values), tag_values
                print("PASS a plugin resource-or-tag argument completes block tags")

                command = "asyncprobe"
                bot4.send(0x07, wire.varint(len(command)) + command.encode())
                feedback = bot4.reader.collect(deadline=time.time() + 2.0, quiet=0.2)
                assert any(pid == 0x7C for pid, _ in feedback), (
                    "the async command's feedback never reached the sender: "
                    f"{[pid for pid, _ in feedback]}"
                )
                text4 = read(log4)
                assert "without calling task.return" not in text4, text4[-3000:]
                # A void export read through the callback path would fail this
                # way instead, so the two together pin the branch that ran.
                assert "handle-command returned no result" not in text4, text4[-3000:]
                # The awaited task's success count is the host-side half of the
                # reply, recorded against the command that ran.
                assert "'/asyncprobe' -> 7" in text4, text4[-3000:]
                print("PASS an async command executes and reports through task.return")

                # The error branch: the same export reports a structured
                # `command-error` through task.return. Its first word is the
                # variant case, not a string pointer, so a host that read it as
                # (pointer, length) would answer with garbage or with nothing.
                wire.drain(bot4, 0.5)
                failure = "asyncfail"
                bot4.send(0x07, wire.varint(len(failure)) + failure.encode())
                error_packets = bot4.reader.collect(deadline=time.time() + 2.0, quiet=0.2)
                error_texts = [nbt_component.chat_text(body)
                               for pid, body in error_packets if pid == 0x7C]
                assert any("permission-denied" in text for text in error_texts), (
                    "the async command-error never reached the sender as a named "
                    f"error: {error_texts}"
                )
                print("PASS an async command-error reaches the sender by name")
            finally:
                bot4.close()
        finally:
            assert stop(proc4, handle4) == 0
        assert "wasm: unloaded asyncprobe" in read(log4), read(log4)[-2000:]

        # The callback form's error branch. This component's `handle-command` is
        # the sync shape: it writes a `result<s32, command-error>` area and
        # returns its pointer. The host must read the discriminant and the
        # variant case out of that area; a payload read as a string would show
        # up as unrelated text, and an unresolved reply would reach nobody.
        sync_plugins = root / "sync_plugins"
        sync_dir = sync_plugins / "syncerror"
        sync_dir.mkdir(parents=True)
        sync_dir.joinpath("sync.wasm").write_bytes(sync_command_error.component_bytes())
        sync_dir.joinpath("+mc-wasm.toml").write_text(
            'name = "syncerror"\nversion = "0.2.0"\napi = 1\nmodule = "sync.wasm"\n',
            encoding="utf-8",
        )
        log5 = root / "server5.log"
        proc5, handle5 = start(binary, sync_plugins, config, log5)
        try:
            text5 = wait_for(log5, proc5, "listening on")
            assert "wasm: loaded syncerror 0.2.0 (component)" in text5, text5[-3000:]
            port5 = int(re.search(r"listening on [\d.]+:(\d+)", text5).group(1))
            bot5 = LiveBot("Buffy", port5)
            wire.record(bot5, note="wasm-server: sync command error")
            try:
                bot5.join()
                wire.drain(bot5, 1.0)
                command = sync_command_error.COMMAND
                bot5.send(0x07, wire.varint(len(command)) + command.encode())
                reply = bot5.reader.collect(deadline=time.time() + 2.0, quiet=0.2)
                reply_texts = [nbt_component.chat_text(body)
                               for pid, body in reply if pid == 0x7C]
                assert any(sync_command_error.ERROR_NAME in text for text in reply_texts), (
                    "the sync command-error never reached the sender as a named "
                    f"error: {reply_texts}"
                )
                log5_text = read(log5)
                # The resolution the sender saw is also the one the server
                # recorded; a payload misread as text would not name the case.
                assert (f"plugin command '/{command}' failed: Command failed: "
                        f"{sync_command_error.ERROR_NAME}") in log5_text, log5_text[-3000:]
                assert "non-text error payload" not in log5_text, log5_text[-3000:]
                assert "returned no result" not in log5_text, log5_text[-3000:]
                print("PASS a sync callback command-error reaches the sender by name")
            finally:
                bot5.close()
        finally:
            assert stop(proc5, handle5) == 0
        assert "wasm: unloaded syncerror" in read(log5), read(log5)[-2000:]

        # A typo must not silently run with none of the packages.
        missing = root / "missing"
        result = subprocess.run(
            [str(binary), "--validate-config", "--offline-mode", "--wasm-plugins", str(missing)],
            capture_output=True, text=True, timeout=TIMEOUT,
        )
        output = result.stdout + result.stderr
        assert result.returncode == 1, (result.returncode, output[-1200:])
        assert "--wasm-plugins" in output and "not a directory" in output, output[-1200:]
        print("PASS a bad --wasm-plugins path fails configuration")

    print("wasm-server: all checks passed")


if __name__ == "__main__":
    sys.exit(main())
