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
