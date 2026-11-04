#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The +MC WASM component adapter (Phase 8, slice 3).

`plusmc-wasm-adapt` reads a component's import and export sections and maps
every imported interface onto the tracked `pumpkin:plugin@0.2.0` table. The
table's signatures are the real `pumpkin-plugin-wit` v0.2 declarations, so this
test pins the shapes that matter: `log(level, message)`, resource methods with
an implicit `self`, `text-component` and `async` members. It assembles real
component bytes in Python — no toolchain, no checked-in binaries — and pins:

  * a mapped component: the pinned interfaces, their backed and unbacked
    members, the lifecycle exports, the JSON and its determinism;
  * that component sections may repeat and appear in any order (two core
    modules, two import sections), which a core-module reader must not refuse;
  * blocked verdicts: WASI, a real-but-unpinned Pumpkin interface, a plain
    function import and a component without `on-load`;
  * the name forms: the legacy 0x01 lead, `implements`, and a version suffix;
  * structural refusals: an unknown name/external/attribute kind, a section
    past the end, a duplicate import/export, an unknown section id and a bad
    optional export type;
  * a package directory and its manifest fields;
  * the CLI's exit codes and usage.

Run: wasm_component_test.py <plusmc-wasm> <plusmc-wasm-adapt>
"""
from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

TIMEOUT = 60
MAGIC = b"\x00asm"
CORE_VERSION = b"\x01\x00\x00\x00"
COMPONENT_VERSION = b"\x0d\x00\x01\x00"


def run(cli, args, expect=0):
    proc = subprocess.run(
        [str(cli), *[str(arg) for arg in args]],
        text=True,
        capture_output=True,
        timeout=TIMEOUT,
    )
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"{Path(cli).name} exited {proc.returncode}, expected {expect}: {proc.args}\n"
            f"stdout:\n{proc.stdout[-6000:]}\nstderr:\n{proc.stderr[-6000:]}"
        )
    return proc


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


def name(text):
    encoded = text.encode("utf-8") if isinstance(text, str) else text
    return uleb(len(encoded)) + encoded


def section(section_id, payload):
    return bytes([section_id]) + uleb(len(payload)) + payload


def component(*sections):
    return MAGIC + COMPONENT_VERSION + b"".join(sections)


def core_module():
    return MAGIC + CORE_VERSION


def extern(text, lead=0x00):
    return bytes([lead]) + name(text)


def instance_import(text, lead=0x00, type_index=0):
    return extern(text, lead) + b"\x05" + uleb(type_index)


def func_import(text, lead=0x00, type_index=0):
    return extern(text, lead) + b"\x01" + uleb(type_index)


def func_export(text, index=0, ascribed=False):
    tail = b"\x01\x01" + uleb(0) if ascribed else b"\x00"
    return extern(text) + b"\x01" + uleb(index) + tail


def import_section(entries):
    return section(10, uleb(len(entries)) + b"".join(entries))


def export_section(entries):
    return section(11, uleb(len(entries)) + b"".join(entries))


def mapped_component():
    return component(
        # Component sections are definitions: two core modules and two import
        # sections are legal, and in this order.
        section(1, core_module()),
        section(1, core_module()),
        import_section(
            [
                instance_import("pumpkin:plugin/logging@0.2.0"),
                instance_import("pumpkin:plugin/server@0.2.0"),
            ]
        ),
        import_section(
            [
                instance_import("pumpkin:plugin/world@0.2.0"),
                instance_import("pumpkin:plugin/player@0.2.0"),
            ]
        ),
        export_section(
            [
                func_export("on-load", 0, ascribed=True),
                func_export("init-plugin", 1),
                func_export("handle-event", 2),
            ]
        ),
    )


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: wasm_component_test.py <plusmc-wasm> <plusmc-wasm-adapt>")
    inspect_cli = Path(sys.argv[1]).resolve()
    adapt_cli = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-wasm-component-") as temporary:
        root = Path(temporary)
        good_bytes = mapped_component()
        good = root / "claims.wasm"
        good.write_bytes(good_bytes)

        # The gate still inspects the same file, and now accepts the repeated
        # component sections a component is allowed to have.
        gate = json.loads(run(inspect_cli, ["inspect", good, "--json"]).stdout)
        assert gate["ok"] is True, gate
        assert gate["status"] == "component", gate
        assert gate["module"]["kind"] == "component", gate
        print("PASS gate accepts repeated component sections")

        text = run(adapt_cli, [good]).stdout
        assert "+MC wasm component adapter" in text, text
        assert "kind: component" in text, text
        assert "status: mapped" in text, text
        assert "coverage: partial" in text, text
        assert "imports: 4" in text, text
        assert "pumpkin:plugin/logging@0.2.0  instance  pinned" in text, text
        assert (
            "backed: log  func(level: level, message: string) -> plusmc:host/log_level"
            in text
        ), text
        assert "unbacked: log-tracing  func(event: list<u8>)" in text, text
        assert "pumpkin:plugin/server@0.2.0  instance  pinned" in text, text
        assert (
            "backed: [method]server.get-player-count  func() -> u32 -> "
            "plusmc:host/player_count" in text
        ), text
        assert (
            "unbacked: [method]server.broadcast  async func(message: string)" in text
        ), text
        assert "pumpkin:plugin/world@0.2.0  instance  pinned" in text, text
        assert (
            "backed: [method]world.get-time-of-day  func() -> u64 -> plusmc:host/world_time"
            in text
        ), text
        assert "unbacked: [method]world.get-block  func(pos: block-pos) -> block" in text, text
        assert "pumpkin:plugin/player@0.2.0  instance  pinned" in text, text
        assert (
            "unbacked: [method]player.send-system-message  "
            "func(text: text-component, overlay: bool)" in text
        ), text
        assert "async func(context: context) -> result<_, string>" in text, text
        assert "on-enable" not in text, text
        assert "exports: 3" in text, text
        assert "on-load  func #0" in text, text
        assert "init-plugin  func #1" in text, text
        assert "lifecycle: on-load exported" in text, text
        assert "init-plugin (Pumpkin's constructor hook)" in " ".join(text.split()), text
        print("PASS mapped component")

        report = json.loads(run(adapt_cli, [good, "--json"]).stdout)
        assert report["tool"] == "plusmc-wasm", report
        assert report["schema"] == 1 and report["mode"] == "adapt", report
        assert report["ok"] is True and report["status"] == "mapped", report
        assert report["coverage"] == "partial", report
        assert report["package"]["name"] == "", report
        assert report["module"]["kind"] == "component", report
        assert report["module"]["sha256"] == hashlib.sha256(good_bytes).hexdigest(), report
        assert report["module"]["size"] == len(good_bytes), report
        names = [entry["name"] for entry in report["imports"]]
        assert names == [
            "pumpkin:plugin/logging@0.2.0",
            "pumpkin:plugin/server@0.2.0",
            "pumpkin:plugin/world@0.2.0",
            "pumpkin:plugin/player@0.2.0",
        ], report
        logging_import = report["imports"][0]
        assert logging_import["kind"] == "instance", report
        assert logging_import["pinned"] is True, report
        assert logging_import["backed"] == [
            "log  func(level: level, message: string) -> plusmc:host/log_level"
        ], report
        assert logging_import["unbacked"] == [
            "log-tracing  func(event: list<u8>)",
        ], report
        server_import = report["imports"][1]
        assert server_import["backed"] == [
            "[method]server.get-player-count  func() -> u32 -> plusmc:host/player_count"
        ], report
        assert server_import["unbacked"] == [
            "[method]server.broadcast  async func(message: string)"
        ], report
        world_import = report["imports"][2]
        assert len(world_import["backed"]) == 3, report
        assert world_import["unbacked"] == [
            "[method]world.get-block  func(pos: block-pos) -> block",
            "[method]world.set-block  async func(pos: block-pos, block: block, "
            "update-flags: block-flags)",
        ], report
        player_import = report["imports"][3]
        assert player_import["backed"] == [], report
        assert player_import["unbacked"] == [
            "[method]player.send-system-message  func(text: text-component, overlay: bool)",
            "[method]player.chat  async func(message: string)",
        ], report
        assert report["exports"] == [
            {"name": "on-load", "kind": "func", "index": 0},
            {"name": "init-plugin", "kind": "func", "index": 1},
            {"name": "handle-event", "kind": "func", "index": 2},
        ], report
        assert report["reasons"] == [], report
        assert run(adapt_cli, [good, "--json"]).stdout == run(
            adapt_cli, [good, "--json"]
        ).stdout, "the report is not deterministic"
        print("PASS mapped JSON")

        # No tracked interface is fully backed: server.broadcast is async,
        # world.get-block returns a record, and the setters carry records and
        # flags. Coverage is partial and the gate says so.
        partial = root / "partial.wasm"
        partial.write_bytes(
            component(
                import_section(
                    [
                        instance_import("pumpkin:plugin/server@0.2.0"),
                        instance_import("pumpkin:plugin/world@0.2.0"),
                    ]
                ),
                export_section([func_export("on-load", 0)]),
            )
        )
        partial_report = json.loads(run(adapt_cli, [partial, "--json"]).stdout)
        assert partial_report["status"] == "mapped", partial_report
        assert partial_report["coverage"] == "partial", partial_report
        proc = run(adapt_cli, [partial, "--require-full"], expect=1)
        assert "partial coverage, not full" in proc.stderr, proc.stderr
        print("PASS partial coverage gate")

        def blocked(path, needle):
            proc = run(adapt_cli, [path])
            assert needle in proc.stdout or needle in proc.stderr, (
                f"expected {needle!r}:\n{proc.stdout}\n{proc.stderr}"
            )
            # A verdict is a result; the CI gate is what turns it into exit 1.
            run(adapt_cli, [path, "--require-mapped"], expect=1)
            return proc

        wasi = root / "wasi.wasm"
        wasi.write_bytes(
            component(
                import_section([instance_import("wasi:filesystem/preopens@0.2.0")]),
                export_section([func_export("on-load", 0)]),
            )
        )
        proc = blocked(wasi, "not in the pinned pumpkin:plugin@0.2.0 interface table")
        assert "status: blocked" in proc.stdout, proc.stdout
        print("PASS WASI is blocked")

        gui = root / "gui.wasm"
        gui.write_bytes(
            component(
                import_section([instance_import("pumpkin:plugin/gui@0.2.0")]),
                export_section([func_export("on-load", 0)]),
            )
        )
        blocked(gui, "pumpkin:plugin/gui@0.2.0")
        print("PASS unpinned Pumpkin interface is blocked")

        plain = root / "plain.wasm"
        plain.write_bytes(
            component(
                import_section([func_import("clock")]),
                export_section([func_export("on-load", 0)]),
            )
        )
        proc = blocked(plain, "as a func; the adapter hosts interface instances only")
        assert "unpinned" in proc.stdout, proc.stdout
        print("PASS component function import is blocked")

        no_lifecycle = root / "no-lifecycle.wasm"
        no_lifecycle.write_bytes(
            component(
                import_section([instance_import("pumpkin:plugin/logging@0.2.0")]),
                export_section([func_export("handle-event", 0)]),
            )
        )
        proc = blocked(no_lifecycle, "does not export on-load")
        assert "lifecycle: on-load missing" in proc.stdout, proc.stdout
        print("PASS missing lifecycle is blocked")

        # The name forms. The legacy 0x01 lead is still a plain name; an
        # `implements` name is the interface actually imported.
        legacy = root / "legacy.wasm"
        legacy.write_bytes(
            component(
                import_section(
                    [instance_import("pumpkin:plugin/logging@0.2.0", lead=0x01)]
                ),
                export_section([func_export("on-load", 0)]),
            )
        )
        assert json.loads(run(adapt_cli, [legacy, "--json"]).stdout)["status"] == "mapped"

        implements = root / "implements.wasm"
        implements.write_bytes(
            component(
                import_section(
                    [
                        b"\x02"
                        + name("local-logging")
                        + uleb(1)
                        + b"\x00"
                        + name("pumpkin:plugin/logging@0.2.0")
                        + b"\x05"
                        + uleb(0)
                    ]
                ),
                export_section([func_export("on-load", 0)]),
            )
        )
        implements_report = json.loads(run(adapt_cli, [implements, "--json"]).stdout)
        assert implements_report["status"] == "mapped", implements_report
        assert implements_report["imports"][0]["name"] == "pumpkin:plugin/logging@0.2.0", (
            implements_report
        )

        suffix = root / "suffix.wasm"
        suffix.write_bytes(
            component(
                import_section(
                    [
                        b"\x02"
                        + name("pumpkin:plugin/logging@0.2.0")
                        + uleb(1)
                        + b"\x01"
                        + name(".1")
                        + b"\x05"
                        + uleb(0)
                    ]
                ),
                export_section([func_export("on-load", 0)]),
            )
        )
        blocked(suffix, "pumpkin:plugin/logging@0.2.0.1")
        print("PASS name forms")

        def unreadable(path, needle):
            proc = run(adapt_cli, [path], expect=1)
            assert needle in proc.stdout or needle in proc.stderr, (
                f"expected {needle!r}:\n{proc.stdout}\n{proc.stderr}"
            )
            return proc

        bad_name = root / "bad-name.wasm"
        bad_name.write_bytes(
            component(
                import_section([b"\x03" + name("x") + b"\x05\x00"]),
                export_section([func_export("on-load", 0)]),
            )
        )
        unreadable(bad_name, "name uses unknown kind 3")

        bad_kind = root / "bad-kind.wasm"
        bad_kind.write_bytes(
            component(
                import_section([extern("x") + b"\x06\x00"]),
                export_section([func_export("on-load", 0)]),
            )
        )
        unreadable(bad_kind, "unknown component external kind 6")

        bad_attribute = root / "bad-attribute.wasm"
        bad_attribute.write_bytes(
            component(
                import_section(
                    [b"\x02" + name("x") + uleb(1) + b"\x03" + name("y") + b"\x05\x00"]
                ),
                export_section([func_export("on-load", 0)]),
            )
        )
        unreadable(bad_attribute, "name attribute uses unknown kind 3")

        duplicate = root / "duplicate.wasm"
        duplicate.write_bytes(
            component(
                import_section(
                    [
                        instance_import("pumpkin:plugin/logging@0.2.0"),
                        instance_import("pumpkin:plugin/logging@0.2.0"),
                    ]
                ),
                export_section([func_export("on-load", 0)]),
            )
        )
        unreadable(duplicate, "declared twice")

        duplicate_export = root / "duplicate-export.wasm"
        duplicate_export.write_bytes(
            component(
                import_section([instance_import("pumpkin:plugin/logging@0.2.0")]),
                export_section([func_export("on-load", 0), func_export("on-load", 1)]),
            )
        )
        unreadable(duplicate_export, "declared twice")

        unknown_section = root / "unknown-section.wasm"
        unknown_section.write_bytes(
            component(section(13, b""), export_section([func_export("on-load", 0)]))
        )
        unreadable(unknown_section, "unknown component section id 13")

        past_end = root / "past-end.wasm"
        past_end.write_bytes(component(b"\x0a" + uleb(20) + b"\x00"))
        unreadable(past_end, "runs past the file")

        truncated = root / "truncated.wasm"
        truncated.write_bytes(component(section(10, b"\x01\x00\x05ab")))
        unreadable(truncated, "runs past the section")

        bad_optional = root / "bad-optional.wasm"
        bad_optional.write_bytes(
            component(
                import_section([instance_import("pumpkin:plugin/logging@0.2.0")]),
                section(11, uleb(1) + extern("on-load") + b"\x01\x00\x02"),
            )
        )
        unreadable(bad_optional, "unknown optional-type kind 2")

        bad_magic = root / "bad-magic.wasm"
        bad_magic.write_bytes(b"\x00asx" + COMPONENT_VERSION)
        unreadable(bad_magic, "bad magic")
        print("PASS structural refusals")

        # A package is resolved by the gate, so the manifest fields appear in
        # the adapter report without a second parser.
        package = root / "package"
        package.mkdir()
        (package / "+mc-wasm.toml").write_text(
            'name = "Claims"\nversion = "0.1.0"\napi = 1\nmodule = "claims.wasm"\n',
            encoding="utf-8",
        )
        (package / "claims.wasm").write_bytes(good_bytes)
        packaged = json.loads(run(adapt_cli, [package, "--json"]).stdout)
        assert packaged["ok"] is True and packaged["status"] == "mapped", packaged
        assert packaged["package"] == {"name": "Claims", "version": "0.1.0", "api": 1}, packaged
        assert Path(packaged["module"]["file"]).resolve() == (package / "claims.wasm").resolve()
        assert "package: Claims 0.1.0, api 1" in run(adapt_cli, [package]).stdout
        print("PASS package directory")

        core = root / "core.wasm"
        core.write_bytes(core_module())
        core_report = json.loads(run(adapt_cli, [core, "--json"]).stdout)
        assert core_report["ok"] is True, core_report
        assert core_report["status"] == "not-component", core_report
        assert core_report["module"]["kind"] == "core", core_report
        run(adapt_cli, [core, "--require-mapped"], expect=1)
        print("PASS core module is not a component")

        empty = run(adapt_cli, [], expect=2)
        assert "usage:" in empty.stdout, empty.stdout
        assert "unknown option" in run(adapt_cli, [good, "--nope"], expect=2).stderr
        assert "one module or package" in run(adapt_cli, [good, good], expect=2).stderr
        assert run(adapt_cli, [root / "absent.wasm"], expect=1).returncode == 1
        print("PASS usage refusals")

    print("wasm-component: all checks passed")


if __name__ == "__main__":
    main()
