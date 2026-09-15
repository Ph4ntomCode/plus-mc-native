#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Network-NBT text components, shared by the integration tests.

Almost every Component field in the play/configuration states is encoded with
``NbtIo.writeAnyTag``: a tag-id byte followed by the payload, with the root
name omitted. The client decodes it through ``ComponentSerialization.CODEC`` on
``NbtOps`` (``FriendlyByteBuf.writeNbt`` -> ``NbtIo.writeAnyTag``); a bare
``TAG_String`` is the literal component and colouring uses the compound
``{text, color}`` form.

Writing something else — most temptingly a length-prefixed JSON string, which
is what the login-state disconnect actually wants — makes the client read a
*length* as a tag id, fail ``TagTypes.getType``, and drop the player with

    DecoderException: Failed to decode packet
    'clientbound/minecraft:system_chat'

Decoding here rather than eyeballing the bytes is what keeps that from
regressing: every SystemChat in the suite goes through ``chat_text``.
"""

import struct


def rd_nbt_component(body, pos=0):
    """Decodes a network-NBT text component; returns (text, new_pos).

    Only the two shapes this server emits are accepted (a literal string and
    ``{text, color}``), so an unexpected tag is a hard failure rather than a
    silent misparse.
    """
    tag = body[pos]
    pos += 1
    if tag == 0x08:  # TAG_String -> Component.literal(text)
        n = struct.unpack(">H", body[pos:pos + 2])[0]
        pos += 2
        return body[pos:pos + n].decode(), pos + n
    if tag == 0x0A:  # TAG_Compound {text, color?, ...}
        fields = {}
        while True:
            t = body[pos]
            pos += 1
            if t == 0x00:  # TAG_End
                break
            assert t == 0x08, f"component: nested tag {t} is not a string"
            nl = struct.unpack(">H", body[pos:pos + 2])[0]
            pos += 2
            name = body[pos:pos + nl].decode()
            pos += nl
            vl = struct.unpack(">H", body[pos:pos + 2])[0]
            pos += 2
            fields[name] = body[pos:pos + vl].decode()
            pos += vl
        assert "text" in fields, f"component compound has no text: {fields}"
        return fields["text"], pos
    raise AssertionError(f"text component: tag {tag} is not a component "
                         f"(a length byte? that is the length-prefixed-string bug)")


def rd_nbt_translate(body, pos=0):
    """Decodes a network-NBT `{translate, with?}` component.

    Returns ``(key, [args], new_pos)``. Death messages are
    ``Component.translatable(key, args)``: the server sends the lang key and the
    arguments and the *client* resolves the wording from its own language file,
    so an assertion has to look at the key, not at rendered text.
    """
    assert body[pos] == 0x0A, f"translate component: tag {body[pos]} is not a compound"
    pos += 1
    fields = {}
    while True:
        t = body[pos]
        pos += 1
        if t == 0x00:  # TAG_End
            break
        nl = struct.unpack(">H", body[pos:pos + 2])[0]
        pos += 2
        name = body[pos:pos + nl].decode()
        pos += nl
        if t == 0x08:  # TAG_String
            vl = struct.unpack(">H", body[pos:pos + 2])[0]
            pos += 2
            fields[name] = body[pos:pos + vl].decode()
            pos += vl
        elif t == 0x09:  # TAG_List of {text} compounds
            assert name == "with", f"component list {name!r} is not `with`"
            elem = body[pos]
            pos += 1
            assert elem == 0x0A, f"`with` element type {elem} is not a compound"
            count = struct.unpack(">i", body[pos:pos + 4])[0]
            pos += 4
            args = []
            for _ in range(count):
                assert body[pos] == 0x0A, f"`with` element: tag {body[pos]} is not a compound"
                pos += 1
                text = None
                while True:
                    t2 = body[pos]
                    pos += 1
                    if t2 == 0x00:
                        break
                    assert t2 == 0x08, f"`with` element field: tag {t2} is not a string"
                    nl2 = struct.unpack(">H", body[pos:pos + 2])[0]
                    pos += 2
                    name2 = body[pos:pos + nl2].decode()
                    pos += nl2
                    vl2 = struct.unpack(">H", body[pos:pos + 2])[0]
                    pos += 2
                    value = body[pos:pos + vl2].decode()
                    pos += vl2
                    if name2 == "text":
                        text = value
                args.append(text)
            fields[name] = args
        else:
            raise AssertionError(f"translate component: unexpected tag {t}")
    assert "translate" in fields, f"component compound has no translate: {fields}"
    return fields["translate"], fields.get("with", []), pos


def chat_translate(body):
    """SystemChat (0x79) body -> (key, args), with the trailing overlay byte
    checked, so a field-order slip cannot hide."""
    key, args, pos = rd_nbt_translate(body, 0)
    assert pos == len(body) - 1, (
        f"system_chat translate left {len(body) - 1 - pos} byte(s) before the overlay")
    return key, args


def chat_text(body):
    """SystemChat (0x79) body -> text.

    The component must decode as NBT and leave exactly the trailing overlay
    byte, so a field-order or length slip cannot hide.
    """
    text, pos = rd_nbt_component(body, 0)
    assert pos == len(body) - 1, (
        f"system_chat component left {len(body) - 1 - pos} byte(s) before the "
        f"overlay (body={len(body)}, consumed={pos})")
    return text
