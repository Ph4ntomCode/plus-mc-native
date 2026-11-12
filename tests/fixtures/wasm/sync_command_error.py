#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A hand-assembled component whose `handle-command` uses the *callback* form.

The async fixture in `tests/wasm_server_test.py` proves the stackful form, where
the guest returns no core value and reports through `task.return`. This one
covers the other hosted shape: the guest writes a `result<s32, command-error>`
return area and returns its pointer.

The area is a static data-segment region, so the module needs no store
instructions: byte 0 is the result discriminant (1 = error) and the
`command-error` variant begins at offset 4, its case at that offset (1 =
invalid-requirement, a case that carries no payload).

`on-load` registers `/syncfail` with handler 51. Nothing else is registered, so
a live connection can drive the error branch without any other behaviour.

The bytes are assembled here rather than built with `cargo component`: the repo
keeps no checked-in WASM binaries for hand-built shapes, and this needs no
toolchain.
"""
from __future__ import annotations

import struct

MAGIC = b"\x00asm"
VERSION = b"\x01\x00\x00\x00"
COMPONENT_VERSION = b"\x0d\x00\x01\x00"
I32 = b"\x7f"

#: The handler id `on-load` gives `/syncfail`.
HANDLER_ID = 51
#: The `command-error` case the fixture reports (invalid-requirement).
ERROR_CASE = 1
#: The name the host must project for that case.
ERROR_NAME = "invalid-requirement"
#: The command the fixture registers.
COMMAND = "syncfail"

BASE = 1024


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


def local_get(index):
    return b"\x20" + uleb(index)


def local_set(index):
    return b"\x21" + uleb(index)


def component_bytes():
    """The component: a nested core module plus the instance wrapper the
    compiled-core linker selects."""
    blob = bytearray()

    def put(data, align=8):
        while len(blob) % align:
            blob.append(0)
        offset = BASE + len(blob)
        blob.extend(data)
        return offset

    command_ptr = put(COMMAND.encode())
    names = put(struct.pack("<II", command_ptr, len(COMMAND)))
    description_ptr = put(b"sync failure")
    # result<s32, command-error>: discriminant, then the variant (case + its
    # payload join). invalid-requirement carries nothing, so the tail is zero.
    area = put(bytes([1, 0, 0, 0, ERROR_CASE, 0, 0, 0]) + bytes(12))

    # Import indices: only what on-load needs.
    CONSTRUCTOR, EXECUTE, REGISTER = range(3)
    INIT, LOAD, UNLOAD, HANDLE = 3, 4, 5, 6

    types = [
        ftype([], []),                                       # 0 init-plugin
        ftype([I32], []),                                    # 1 on-load / on-unload
        ftype([I32, I32, I32, I32], [I32]),                  # 2 constructor / handle-command
        ftype([I32, I32], []),                               # 3 execute-with-handler-id
        ftype([I32, I32, I32, I32], []),                     # 4 register-command
    ]
    imports = [
        ("pumpkin:plugin/command", "[constructor]command", 2),
        ("pumpkin:plugin/command", "[method]command.execute-with-handler-id", 3),
        ("pumpkin:plugin/context", "[method]context.register-command", 4),
    ]

    # on-load(context): build the command, give it the handler id, register it.
    # Local 1 holds the command resource handle.
    on_load = bytearray()
    on_load += i32(names) + i32(1) + i32(description_ptr) + i32(len(b"sync failure"))
    on_load += call(CONSTRUCTOR) + local_set(1)
    on_load += local_get(1) + i32(HANDLER_ID) + call(EXECUTE)
    on_load += local_get(0) + local_get(1) + i32(0) + i32(0) + call(REGISTER)

    def body(code, locals_count=0):
        payload = uleb(locals_count)
        if locals_count:
            payload += uleb(locals_count) + I32
        payload += bytes(code) + b"\x0b"
        return uleb(len(payload)) + payload

    # handle-command returns the static result area's pointer; the host reads the
    # discriminant and the case out of it.
    handle = i32(area)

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
        section(10, vec([body(b""),
                         body(on_load, 1),
                         body(b""),
                         body(handle)])),
        section(11, vec([uleb(0) + b"\x41" + sleb(BASE) + b"\x0b"
                         + uleb(len(blob)) + bytes(blob)])),
    ]
    core = module(sections)
    # The compiled-core linker is chosen for a component that defines component
    # instances; it then links the nested module by import name and signature.
    return component(
        section(1, core),
        section(2, vec([b"\x00" + uleb(0) + vec([])])),
        section(5, vec([b"\x01" + vec([])])),
    )
