#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the Paper event coverage matrix from a pinned paper-api JAR.

docs/PAPER_100_PLAN.md §3.2: the bridge must not hand-list events. The Paper
API publishes hundreds of `Event` subclasses; this tool reads the class files
in the pinned `paper-api` artifact, resolves each event's superclass chain
inside the JAR, and classifies every event as:

  engine-fired  the native engine owns the action and must fire the event
  paper-fired   Paper's own code (commands, plugins, lifecycle) fires it
  packet        a protocol/pipeline event (slice 9)
  unsupported   a named gap with a reason, so the report is honest

The output is deterministic: sorted events, sorted rules, no timestamps and
no absolute paths. `--write` regenerates the pinned evidence file; the gate
`tests/paper_event_matrix_test.py` fails when a fresh run differs from it.

Only the Python standard library is used, and the class reader reads exactly
the fields it needs (constant pool, flags, this/super, interfaces, methods).
It never loads code from the JAR.

Run:
  python3 tools/gen_paper_events.py --jar paper-api-26.3.build.273-stable.jar
  python3 tools/gen_paper_events.py --jar ... --write
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
import zipfile
from pathlib import Path

SCHEMA = "plusmc.paper-event-matrix.v1"
TOOL = "tools/gen_paper_events.py"
EVIDENCE = Path(__file__).resolve().parent.parent / "docs" / "evidence" / "paper" / "paper-26.3-event-matrix.json"

EVENT_ROOTS = (
    "org/bukkit/event/",
    "io/papermc/paper/event/",
    # Paper still ships the older `com.destroystokyo.paper` events; they are
    # part of the same pinned API and must appear in the matrix.
    "com/destroystokyo/paper/event/",
)
# Ancestors are resolved inside these roots; other classes are not needed.
RESOLVE_ROOTS = ("org/bukkit/", "io/papermc/paper/", "com/destroystokyo/paper/")
EVENT_BASE = "org/bukkit/event/Event"
CANCELLABLE = "org/bukkit/event/Cancellable"

CLASSIFICATIONS = ("engine-fired", "paper-fired", "packet", "unsupported")

# family -> (classification, reason or None). Families are the first package
# segment under the event root; `(root)` is a class directly in it.
FAMILY_RULES = {
    "block": ("engine-fired", None),
    "brigadier": ("paper-fired", None),
    "command": ("paper-fired", None),
    "connection": (
        "unsupported",
        "connection events need Paper's network pipeline; slice 9",
    ),
    "enchantment": ("engine-fired", None),
    "entity": ("engine-fired", None),
    "executor": ("paper-fired", None),
    "hanging": ("engine-fired", None),
    "inventory": ("engine-fired", None),
    "packet": ("packet", None),
    "player": ("engine-fired", None),
    "profile": ("paper-fired", None),
    "raid": ("engine-fired", None),
    "server": ("paper-fired", None),
    "vehicle": ("engine-fired", None),
    "weather": ("engine-fired", None),
    "world": ("engine-fired", None),
    "(root)": ("unsupported", "event base classes are not discrete events"),
}

# A class-specific decision wins over its family rule, and its reason is
# recorded next to it.
CLASS_RULES = {
    "org/bukkit/event/server/ServerListPingEvent": (
        "unsupported",
        "server-list ping is not bridged yet; see plan §3.2 and M1",
    ),
    # MiniMOTD registers this legacy subclass, and M1 fires it by hand. The
    # engine does not fire either ping class yet, so both must say unsupported;
    # otherwise the matrix understates the work the ping path still needs.
    "com/destroystokyo/paper/event/server/PaperServerListPingEvent": (
        "unsupported",
        "server-list ping is not bridged yet; see plan §3.2 and M1",
    ),
}

NAME_RE = re.compile(r"paper-api-([0-9][0-9A-Za-z._-]*)\.build\.([0-9]+)(?:-[0-9A-Za-z._-]+)?\.jar$")


class ClassFormatError(RuntimeError):
    pass


class Reader:
    def __init__(self, data):
        self.data = data
        self.offset = 0

    def u1(self):
        if self.offset >= len(self.data):
            raise ClassFormatError("truncated class file")
        value = self.data[self.offset]
        self.offset += 1
        return value

    def u2(self):
        return (self.u1() << 8) | self.u1()

    def u4(self):
        return (self.u2() << 16) | self.u2()

    def take(self, length):
        if length < 0 or self.offset + length > len(self.data):
            raise ClassFormatError("truncated class file")
        value = self.data[self.offset : self.offset + length]
        self.offset += length
        return value


def parse_class(data):
    """Return name, super, interfaces, abstract and (name, descriptor) methods."""
    reader = Reader(data)
    if reader.u4() != 0xCAFEBABE:
        raise ClassFormatError("invalid class magic")
    reader.u2()  # minor version
    major = reader.u2()
    if major < 45 or major > 128:
        raise ClassFormatError("unsupported class file version %d" % major)

    count = reader.u2()
    if count < 1:
        raise ClassFormatError("invalid constant pool count")
    utf8 = {}
    class_index = {}
    index = 1
    while index < count:
        tag = reader.u1()
        if tag == 1:  # Utf8
            length = reader.u2()
            utf8[index] = reader.take(length).decode("utf-8", "replace")
        elif tag in (3, 4):  # Integer, Float
            reader.take(4)
        elif tag in (5, 6):  # Long, Double (two slots)
            reader.take(8)
            index += 1
        elif tag == 7:  # Class
            class_index[index] = reader.u2()
        elif tag == 8:  # String
            reader.take(2)
        elif tag in (9, 10, 11, 12, 17, 18):  # refs, NameAndType, Dynamic
            reader.take(4)
        elif tag == 15:  # MethodHandle
            reader.take(3)
        elif tag in (16, 19, 20):  # MethodType, Module, Package
            reader.take(2)
        else:
            raise ClassFormatError("invalid constant pool tag %d" % tag)
        index += 1

    def class_name(cp_index):
        name_index = class_index.get(cp_index)
        if name_index is None or name_index not in utf8:
            raise ClassFormatError("invalid class reference")
        return utf8[name_index]

    access = reader.u2()
    this_class = reader.u2()
    super_class = reader.u2()
    interfaces = []
    for _ in range(reader.u2()):
        interfaces.append(class_name(reader.u2()))
    name = class_name(this_class)
    super_name = class_name(super_class) if super_class else None

    def skip_attributes(count):
        for _ in range(count):
            reader.u2()
            reader.take(reader.u4())

    for _ in range(reader.u2()):  # fields
        reader.take(6)
        skip_attributes(reader.u2())

    methods = []
    for _ in range(reader.u2()):
        reader.u2()  # access flags
        method_name = utf8[reader.u2()]
        descriptor = utf8[reader.u2()]
        methods.append((method_name, descriptor))
        skip_attributes(reader.u2())

    return {
        "name": name,
        "super": super_name,
        "interfaces": interfaces,
        "abstract": bool(access & 0x0400),
        "methods": methods,
    }


def load_classes(jar):
    """Parse every class under the API roots, plus event classes under theirs."""
    classes = {}
    with zipfile.ZipFile(jar) as archive:
        for entry in archive.infolist():
            name = entry.filename
            if not name.endswith(".class") or name.startswith("META-INF/"):
                continue
            if name == "module-info.class":
                continue
            if not name.startswith(RESOLVE_ROOTS + EVENT_ROOTS):
                continue
            info = parse_class(archive.read(entry))
            classes[info["name"]] = info
    return classes


def ancestry(name, classes):
    """The class, its supers and interfaces, and any parent missing from the JAR."""
    chain = []
    unresolved = []
    seen = set()
    queue = [name]
    while queue:
        current = queue.pop()
        if current in seen:
            continue
        seen.add(current)
        chain.append(current)
        info = classes.get(current)
        if info is None:
            if current != "java/lang/Object" and not current.startswith(("java/", "javax/")):
                unresolved.append(current)
            continue
        if info["super"]:
            queue.append(info["super"])
        queue.extend(info["interfaces"])
    return chain, unresolved


def family_of(name):
    for root in EVENT_ROOTS:
        if name.startswith(root):
            rest = name[len(root) :]
            return rest.split("/")[0] if "/" in rest else "(root)"
    raise ValueError("not an event class: " + name)


def classify(name, family):
    if name in CLASS_RULES:
        return CLASS_RULES[name]
    if family in FAMILY_RULES:
        return FAMILY_RULES[family]
    return ("unsupported", "unclassified event package: " + family)


def scan(jar):
    classes = load_classes(jar)
    events = []
    unresolved = set()
    for name, info in sorted(classes.items()):
        if not name.startswith(EVENT_ROOTS):
            continue
        chain, missing = ancestry(name, classes)
        if EVENT_BASE not in chain or name == EVENT_BASE:
            continue
        unresolved.update(missing)
        family = family_of(name)
        classification, reason = classify(name, family)
        declared_cancel = any(
            method == "isCancelled" and descriptor == "()Z"
            for method, descriptor in info["methods"]
        )
        cancellable = CANCELLABLE in chain or declared_cancel or any(
            method == "isCancelled" and descriptor == "()Z"
            for ancestor in chain
            for method, descriptor in classes.get(ancestor, {}).get("methods", [])
        )
        row = {
            "name": name.replace("/", "."),
            "family": family,
            "classification": classification,
            "cancellable": cancellable,
            "abstract": info["abstract"],
            "super": info["super"].replace("/", ".") if info["super"] else None,
        }
        if reason:
            row["reason"] = reason
        events.append(row)

    events.sort(key=lambda row: row["name"])
    families = {}
    for row in events:
        cell = families.setdefault(
            row["family"],
            {"events": 0, "cancellable": 0, "abstract": 0, "classification": row["classification"]},
        )
        cell["events"] += 1
        cell["cancellable"] += int(row["cancellable"])
        cell["abstract"] += int(row["abstract"])

    rules = []
    for family in sorted(FAMILY_RULES):
        classification, reason = FAMILY_RULES[family]
        rule = {"family": family, "classification": classification}
        if reason:
            rule["reason"] = reason
        rules.append(rule)

    return {
        "schema": SCHEMA,
        "tool": TOOL,
        "artifact": artifact_of(jar),
        "rules": {
            "event_roots": list(EVENT_ROOTS),
            "families": rules,
            "class_overrides": [
                {
                    "name": name.replace("/", "."),
                    "classification": value[0],
                    "reason": value[1],
                }
                for name, value in sorted(CLASS_RULES.items())
            ],
        },
        "totals": {
            "classes_scanned": len(classes),
            "events": len(events),
            "concrete_events": sum(1 for row in events if not row["abstract"]),
            "cancellable": sum(1 for row in events if row["cancellable"]),
            "abstract": sum(1 for row in events if row["abstract"]),
            "unresolved_parents": sorted(unresolved),
        },
        "families": families,
        "events": events,
    }


def artifact_of(jar):
    data = Path(jar).read_bytes()
    match = NAME_RE.search(Path(jar).name)
    artifact = {
        "file": Path(jar).name,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    if match:
        artifact["version"] = match.group(1)
        artifact["build"] = int(match.group(2))
    return artifact


def encode(report):
    return json.dumps(report, indent=2, sort_keys=True) + "\n"


def discover_jar():
    import os

    candidates = []
    configured = os.environ.get("PLUSMC_PAPER_API_JAR")
    if configured:
        candidates.append(Path(configured))
    candidates.extend(
        sorted(
            Path("/tmp/plusmc-paper-runtime/libraries/io/papermc/paper/paper-api").glob(
                "*/*.jar"
            ),
            reverse=True,
        )
    )
    candidates.extend(
        sorted(
            (Path.home() / ".plusmc" / "paper-runtime" / "libraries" / "io" / "papermc" / "paper" / "paper-api").glob(
                "*/*.jar"
            ),
            reverse=True,
        )
    )
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise SystemExit(
        "gen_paper_events: no paper-api JAR found; pass --jar or set PLUSMC_PAPER_API_JAR"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--jar", type=Path, default=None, help="paper-api JAR to scan")
    parser.add_argument("--out", type=Path, default=None, help="write JSON here instead of stdout")
    parser.add_argument("--write", action="store_true", help="regenerate the pinned evidence file")
    args = parser.parse_args()
    jar = args.jar or discover_jar()
    if not jar.is_file():
        print("gen_paper_events: no such JAR: %s" % jar, file=sys.stderr)
        return 2
    report = scan(jar)
    text = encode(report)
    if args.write:
        target = EVIDENCE
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")
        print(
            "gen_paper_events: wrote %s (%d events, %d cancellable)"
            % (target, report["totals"]["events"], report["totals"]["cancellable"])
        )
    elif args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding="utf-8")
        print(
            "gen_paper_events: wrote %s (%d events)"
            % (args.out, report["totals"]["events"])
        )
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
