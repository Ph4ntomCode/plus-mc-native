#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates 1.21.11's synched-entity-data ids for the T1 mob metadata path.

`docs/PHASE9.md` §5 left T1 mob synched data fail-closed because "the 1.20.5-era
index order has no table here". It is not in a data pack and not in the
`reports/registries.json` the item-component slice used: since 1.20.5 a synched
value has no literal index and no registry, so the wire ids are *code*:

* the serializer id is the position of a serializer in
  `EntityDataSerializers`' static initializer (`EntityDataSerializers.a(...)`
  calls, in the order they are made), and
* the index of a value is its position in the `Builder.define(...)` calls of
  `Entity.defineSynchedData`, then `LivingEntity`'s, then `Mob`'s, then
  `AgeableMob`'s, then `AbstractVillager`'s, then `Villager`'s — one builder is
  threaded down the hierarchy, so the offsets are cumulative. That is why a
  villager's `DATA_VILLAGER_DATA` is readable here at all: it is inherited
  bookkeeping, not a hand-written offset.

Both live in the release's own obfuscated server jar, and both are readable
mechanically: `javap -p -c` on the class named by Mojang's *server mappings*
turns the `getstatic`/`invokevirtual` sequence into exactly the order the
runtime uses. That is what this tool does — it does not carry a hand-written
table. The mappings and the jar are pinned by the release's version manifest
(`downloads.server_mappings` for the mappings; the mappings' class names are
what identify the classes inside the jar).

Usage:
    gen_t1_mob_metadata.py SERVER_JAR SERVER_MAPPINGS OUT_HEADER [--scratch DIR]

SERVER_JAR must be the inner `versions/<id>/server-<id>.jar` of the bundler (a
plain `unzip data/vanilla/_cache/<id>.jar 'META-INF/versions/<id>/server-<id>.jar'`).
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile
import zipfile


# The classes whose definitions matter, by their official (Mojang) names.
ENTITY_CLASSES = (
    "net.minecraft.world.entity.Entity",
    "net.minecraft.world.entity.LivingEntity",
    "net.minecraft.world.entity.Mob",
    "net.minecraft.world.entity.AgeableMob",
    "net.minecraft.world.entity.npc.villager.AbstractVillager",
    "net.minecraft.world.entity.npc.villager.Villager",
)
SERIALIZER_CLASS = "net.minecraft.network.syncher.EntityDataSerializers"
SERIALIZER_TYPE = "net.minecraft.network.syncher.EntityDataSerializer"
BUILDER_CLASS = "net.minecraft.network.syncher.SynchedEntityData$Builder"
PARAMETER_CLASS = "net.minecraft.network.syncher.EntityDataAccessor"

# The synched values the translated mob path sends, by their official field
# names. A name that is not defined by the time AgeableMob's definitions are
# counted is a hard error: the point of the table is to be exhaustive about
# what this slice sends, not to guess.
WANTED_FIELDS = (
    "DATA_SHARED_FLAGS_ID",
    "DATA_MOB_FLAGS_ID",
    "DATA_HEALTH_ID",
    "DATA_BABY_ID",
    "DATA_VILLAGER_DATA",
    "DATA_EFFECT_PARTICLES",
    "DATA_EFFECT_AMBIENCE_ID",
)
# The serializer fields the mob words use, by their official names.
WANTED_SERIALIZERS = ("BYTE", "INT", "FLOAT", "BOOLEAN", "VILLAGER_DATA", "PARTICLES")


def parse_mappings(path):
    """Mojang proguard mappings -> {obf class: (official class, fields, methods)}.

    A field line is `    <type> <NAME> -> <obf>`, a method line
    `    <ret> <name>(<args>) -> <obf>`, and a class line
    `official.Name -> <obf>:`.
    """
    classes = {}
    current = None
    for raw in open(path, encoding="utf-8"):
        line = raw.rstrip("\n")
        if not line or line.startswith("#"):
            continue
        if not line.startswith("    "):
            match = re.match(r"^(\S+) -> (\S+):$", line)
            if match:
                current = {"official": match.group(1), "fields": {}, "methods": {}}
                classes[match.group(2)] = current
            continue
        if current is None:
            continue
        body = line.strip()
        match = re.match(r"^(.*?) -> (\S+)$", body)
        if not match:
            continue
        signature, obf = match.group(1), match.group(2)
        if "(" in signature:
            name = signature.split("(")[0].split()[-1]
            current["methods"].setdefault(obf, []).append(name)
        else:
            name = signature.split()[-1]
            current["fields"][obf] = name
    return classes


def javap(class_dir, class_name):
    out = subprocess.run(["javap", "-p", "-c", "-classpath", class_dir, class_name],
                         capture_output=True, text=True, check=True).stdout
    return out


def method_body(text, obf_method, descriptor=None):
    """The javap body of `obf_method` (with `descriptor` when given), as lines."""
    if descriptor is None:
        header = re.compile(r"^  .*[ .]" + re.escape(obf_method) + r"\(")
    else:
        header = re.compile(r"^  .*[ .]" + re.escape(obf_method) + r"\(" + re.escape(descriptor))
    lines = text.split("\n")
    for start, line in enumerate(lines):
        if header.match(line):
            body = []
            for follower in lines[start + 1:]:
                # A field or method declaration starts at exactly two spaces; a
                # bytecode line is indented further, and `Code:` sits at four.
                if follower.startswith("  ") and not follower.startswith("    "):
                    break
                body.append(follower)
            return body
    raise SystemExit(f"method {obf_method}{descriptor} not found")


FIELD_REF = re.compile(r"// Field (\w+):(L[\w$]+;)")
METHOD_REF = re.compile(r"// (?:Interface)?Method ([\w$.]+):\(([^)]*)\)")


def serializer_ids(text, mappings, obf_class, serializer_obf):
    """{official serializer field name: wire id} from EntityDataSerializers' clinit.

    Ids are the order of the `EntityDataSerializers.a(EntityDataSerializer)`
    registration calls; the argument of each is a `getstatic` of the field.
    """
    value_type = "L" + serializer_obf + ";"
    start = next(i for i, line in enumerate(text.split("\n"))
                 if line.startswith("  static {};"))
    order = []
    pending = None
    for line in text.split("\n")[start:]:
        field = FIELD_REF.search(line)
        if field and field.group(2) == value_type:
            pending = field.group(1)
            continue
        call = METHOD_REF.search(line)
        if call and call.group(2) == value_type and pending:
            order.append(pending)
            pending = None
    official = {}
    for index, obf in enumerate(order):
        name = mappings[obf_class]["fields"].get(obf)
        if name:
            official[name] = index
    return official, order


def define_order(body, mappings, obf_class, parameter_type):
    """The `Builder.define` sequence of one method body, as official field names."""
    order = []
    pending = None
    for line in body:
        field = FIELD_REF.search(line)
        if field and field.group(2) == parameter_type:
            pending = field.group(1)
            continue
        call = METHOD_REF.search(line)
        if call and call.group(2) == parameter_type + "Ljava/lang/Object;" and pending:
            name = mappings[obf_class]["fields"].get(pending)
            order.append(name if name else pending)
            pending = None
    return order


def defined_parameters(text, mappings, obf_class, builder_obf, parameter_obf):
    """The values one class appends to the shared synched-data builder.

    `Entity` defines its own values in its constructor, before it hands the
    builder to `defineSynchedData`; every subclass overrides that method, calls
    `super.defineSynchedData(builder)` and then appends its own.
    """
    # javap prints a method signature by bare type name (`ama$a`), while bytecode
    # refs use the `L...;` descriptor form.
    descriptor = builder_obf
    parameter_type = "L" + parameter_obf + ";"
    candidates = []
    for obf, names in mappings[obf_class]["methods"].items():
        if "defineSynchedData" in names:
            candidates.append((obf, "defineSynchedData"))
    candidates.append((obf_class, "constructor"))
    for obf, kind in candidates:
        try:
            body = method_body(text, obf, descriptor if kind == "defineSynchedData" else None)
        except SystemExit:
            continue
        order = define_order(body, mappings, obf_class, parameter_type)
        if order:
            return order, kind
    raise SystemExit(f"{mappings[obf_class]['official']}: no builder defines found")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("jar")
    parser.add_argument("mappings")
    parser.add_argument("out")
    parser.add_argument("--scratch", default=None)
    args = parser.parse_args()

    # Scratch (the extracted obfuscated classes) belongs outside the tree: the
    # header is the artifact, not a class dump.
    scratch = args.scratch or os.path.join(tempfile.gettempdir(), "gen_t1_mob_metadata")
    os.makedirs(scratch, exist_ok=True)
    mappings = parse_mappings(args.mappings)

    by_official = {entry["official"]: obf for obf, entry in mappings.items()}
    needed = list(ENTITY_CLASSES) + [SERIALIZER_CLASS, SERIALIZER_TYPE, BUILDER_CLASS,
                                     PARAMETER_CLASS]
    obf_names = {}
    for name in needed:
        if name not in by_official:
            raise SystemExit(f"{name} is not in these mappings")
        obf_names[name] = by_official[name]

    with zipfile.ZipFile(args.jar) as jar:
        for obf in obf_names.values():
            for entry in jar.namelist():
                base = entry[:-len(".class")] if entry.endswith(".class") else None
                if base is None:
                    continue
                leaf = base.split("/")[-1]
                if leaf == obf or leaf.startswith(obf + "$"):
                    jar.extract(entry, scratch)

    serializer_class = obf_names[SERIALIZER_CLASS]
    serializers, raw_order = serializer_ids(javap(scratch, serializer_class), mappings,
                                            serializer_class, obf_names[SERIALIZER_TYPE])
    print(f"serializer registration order: {len(raw_order)} serializers")
    print("serializer ids: " + ", ".join(f"{n}={serializers[n]}"
                                         for n in WANTED_SERIALIZERS if n in serializers))

    index = 0
    table = {}
    printed = {}
    for name in ENTITY_CLASSES:
        obf = obf_names[name]
        order, kind = defined_parameters(javap(scratch, obf), mappings, obf,
                                         obf_names[BUILDER_CLASS], obf_names[PARAMETER_CLASS])
        print(f"{name}: {len(order)} values from the {kind}")
        printed[name] = order
        for field in order:
            table.setdefault(field, index)
            index += 1

    for name, order in printed.items():
        print(f"{name.split('.')[-1]}: {order}")

    missing = [field for field in WANTED_FIELDS if field not in table]
    if missing:
        raise SystemExit(f"fields not defined by {ENTITY_CLASSES[-1]}: {missing}")

    lines = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "// clang-format off",
        "//",
        "// 1.21.11 synched-entity-data ids for the translated mob path. Generated",
        "// by tools/gen_t1_mob_metadata.py from the release's own obfuscated server",
        "// jar and Mojang's server mappings for the same release; do not hand-edit.",
        "//",
        "// Since 1.20.5 a synched value has no literal index: the index is its",
        "// position in the Builder.define calls of Entity.defineSynchedData, then",
        "// LivingEntity's, Mob's, AgeableMob's, AbstractVillager's and Villager's",
        "// (one builder is threaded down the hierarchy), and the serializer id",
        "// is the position of the serializer in EntityDataSerializers' static",
        "// initializer. Both are read out of the bytecode, not remembered.",
        "//",
        "#pragma once",
        "",
        "#include <cstdint>",
        "",
        "namespace mc::translation::t1 {",
        "",
    ]
    cumulative = 0
    for name in ENTITY_CLASSES:
        lines.append(f"// {name} appends {len(printed[name])} values:")
        for field in printed[name]:
            lines.append(f"//   {cumulative:2d} {field}")
            cumulative += 1
        lines.append("")
    serializer_identifiers = {"BYTE": "kSerializerByteId", "INT": "kSerializerIntId",
                              "FLOAT": "kSerializerFloatId", "BOOLEAN": "kSerializerBooleanId",
                              "VILLAGER_DATA": "kSerializerVillagerDataId",
                              "PARTICLES": "kSerializerParticlesId"}
    for serializer in WANTED_SERIALIZERS:
        if serializer in serializers:
            lines.append(f"inline constexpr uint32_t {serializer_identifiers[serializer]} = "
                         f"{serializers[serializer]};")
    lines.append("")
    identifier_overrides = {
        "DATA_SHARED_FLAGS_ID": "kSharedFlagsIndex",
        "DATA_MOB_FLAGS_ID": "kMobFlagsIndex",
        "DATA_HEALTH_ID": "kHealthIndex",
        "DATA_BABY_ID": "kBabyIndex",
        "DATA_VILLAGER_DATA": "kVillagerDataIndex",
        "DATA_EFFECT_PARTICLES": "kEffectParticlesIndex",
        "DATA_EFFECT_AMBIENCE_ID": "kEffectAmbienceIndex",
    }
    for field in WANTED_FIELDS:
        lines.append(f"inline constexpr uint8_t {identifier_overrides[field]} = {table[field]};")
    lines += ["", "} // namespace mc::translation::t1", ""]
    open(args.out, "w").write("\n".join(lines))
    print(f"wrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
