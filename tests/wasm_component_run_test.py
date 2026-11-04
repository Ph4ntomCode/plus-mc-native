#!/usr/bin/env python3
"""Phase 8 slice 3: link and execute a component's canon-lifted lifecycle.

Every fixture is a spec-shaped component assembled in Python: component types,
instance imports, member aliases, `canon lower`, a nested core module, a core
instantiation, core-export aliases and `canon lift`. The linker must bind the
four tracked Pumpkin v0.2 members the host can actually carry
(`server.get-player-count`, `world.get-time-of-day`, `world.is-raining`,
`world.is-thundering`), run the module against those bindings, and refuse the
wider shapes by name.

usage: wasm_component_run_test.py <plusmc-wasm>
"""

import json
import subprocess
import sys
import tempfile
from pathlib import Path

TIMEOUT = 60

MAGIC = b"\x00asm"
CORE_VERSION = b"\x01\x00\x00\x00"
COMPONENT_VERSION = b"\x0d\x00\x01\x00"

I32 = 0x7F
I64 = 0x7E

SERVER = "pumpkin:plugin/server@0.2.0"
WORLD = "pumpkin:plugin/world@0.2.0"

PLAYER_COUNT = "[method]server.get-player-count"
TIME_OF_DAY = "[method]world.get-time-of-day"
IS_RAINING = "[method]world.is-raining"
IS_THUNDERING = "[method]world.is-thundering"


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


def sleb(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if (value == 0 and not byte & 0x40) or (value == -1 and byte & 0x40):
            out.append(byte)
            return bytes(out)
        out.append(byte | 0x80)


def name(text):
    encoded = text.encode("utf-8") if isinstance(text, str) else text
    return uleb(len(encoded)) + encoded


def vec(items):
    return uleb(len(items)) + b"".join(items)


def section(section_id, payload):
    return bytes([section_id]) + uleb(len(payload)) + payload


def module(sections):
    return MAGIC + CORE_VERSION + b"".join(sections)


def component(*sections):
    return MAGIC + COMPONENT_VERSION + b"".join(sections)


def core_functype(params=(), results=()):
    return b"\x60" + vec([bytes([p]) for p in params]) + vec([bytes([r]) for r in results])


def body(code):
    payload = b"\x00" + code  # no locals
    return uleb(len(payload)) + payload


def core_module(imports=(), on_load_params=(), on_load_code=None, memory=False, extra_funcs=False):
    """A nested core module.

    `imports` is [(module, field, results)]. The on-load body calls each import
    in order and drops its result, which is enough to prove every lower reached
    the host. `extra_funcs` appends a realloc and a post-return function so the
    canonical options can name real indices.
    """
    types = []
    import_entries = []
    for module_name, field, results in imports:
        types.append(core_functype((), results))
        import_entries.append(name(module_name) + name(field) + b"\x00" + uleb(len(types) - 1))
    life_type = len(types)
    types.append(core_functype(on_load_params, ()))
    imported = len(imports)
    funcs = [life_type, life_type, life_type]
    if on_load_code is None:
        on_load_code = b""
        for index, (_, _, results) in enumerate(imports):
            on_load_code += b"\x10" + uleb(index)  # call
            if results:
                on_load_code += b"\x1a"  # drop
    on_load_code += b"\x0b"
    code = [body(on_load_code), body(b"\x0b"), body(b"\x0b")]
    if extra_funcs:
        realloc_type = len(types)
        types.append(core_functype((I32, I32, I32, I32), (I32,)))
        post_type = len(types)
        types.append(core_functype((), ()))
        funcs += [realloc_type, post_type]
        code += [body(b"\x41" + sleb(0) + b"\x0b"), body(b"\x0b")]
    sections = [section(1, vec(types))]
    if import_entries:
        sections.append(section(2, vec(import_entries)))
    sections.append(section(3, vec([uleb(t) for t in funcs])))
    if memory:
        sections.append(section(5, vec([b"\x00\x01"])))  # one memory, min 1 page
    exports = [
        name("on-load") + b"\x00" + uleb(imported),
        name("on-enable") + b"\x00" + uleb(imported + 1),
        name("on-disable") + b"\x00" + uleb(imported + 2),
    ]
    sections.append(section(7, vec(exports)))
    sections.append(section(10, vec(code)))
    return module(sections)


# --- component layer -------------------------------------------------------


def comp_func(results=()):
    if not results:
        return b"\x40\x00\x01\x00"  # no params, no results
    return b"\x40\x00\x00" + bytes([results[0]])  # no params, one unnamed result


def instance_type(members):
    """members: [(export name, component function type index)]."""
    declarations = []
    for member, type_index in members:
        declarations.append(b"\x04\x00" + name(member) + b"\x01" + uleb(type_index))
    return b"\x42" + vec(declarations)


def type_section(entries):
    return section(7, vec(entries))


def instance_import(text, type_index):
    return b"\x00" + name(text) + b"\x05" + uleb(type_index)


def func_alias(instance, member):
    return b"\x01\x00" + uleb(instance) + name(member)


def canon_options(items=()):
    return vec(list(items))


def canon_lift(core_function, type_index=0, options=()):
    return b"\x00\x00" + uleb(core_function) + canon_options(options) + uleb(type_index)


def canon_lower(function, options=()):
    return b"\x01\x00" + uleb(function) + canon_options(options)


def core_inline(exports):
    return b"\x01" + vec([name(text) + b"\x00" + uleb(index) for text, index in exports])


def core_instantiate(module_index, args):
    return b"\x00" + uleb(module_index) + vec(
        [name(text) + b"\x12" + uleb(instance) for text, instance in args]
    )


def core_instance_section(defs):
    return section(2, vec(defs))


def core_alias(instance, export_name):
    return b"\x00\x00\x01" + uleb(instance) + name(export_name)


def component_export(text, sort=0x01, index=0):
    return b"\x00" + name(text) + bytes([sort]) + uleb(index) + b"\x00"


def expect_error(proc, *fragments):
    for fragment in fragments:
        if fragment not in proc.stderr:
            raise AssertionError(
                f"stderr does not contain {fragment!r}:\n{proc.stderr}\nstdout:\n{proc.stdout}"
            )


def hosted_component(core=None, lift_options=(), export_names=("on-load", "on-enable", "on-disable")):
    """The linked shape with no component imports: instantiate, alias, lift."""
    core = core if core is not None else core_module()
    parts = [
        type_section([comp_func()]),
        section(1, core),
        core_instance_section([core_instantiate(0, [])]),
        section(
            6,
            vec(
                [
                    core_alias(0, "on-load"),
                    core_alias(0, "on-enable"),
                    core_alias(0, "on-disable"),
                ]
            ),
        ),
        section(
            8,
            vec(
                [
                    canon_lift(0, 0, lift_options),
                    canon_lift(1),
                    canon_lift(2),
                ]
            ),
        ),
    ]
    exports = [component_export(text, index=index) for index, text in enumerate(export_names)]
    parts.append(section(11, vec(exports)))
    return component(*parts)


def member_component(interface, member, results=(I32,)):
    """One imported member, lowered and called by on-load."""
    core = core_module(imports=[(interface, member, results)])
    component_result = (0x79,) if results else ()
    return component(
        type_section([comp_func(component_result), instance_type([(member, 0)])]),
        section(10, vec([instance_import(interface, 1)])),
        section(6, vec([func_alias(0, member)])),
        section(8, vec([canon_lower(0)])),
        section(1, core),
        core_instance_section(
            [core_inline([(member, 0)]), core_instantiate(0, [(interface, 0)])]
        ),
    )


def four_member_component(player_result=I32, lift_options=(), memory=False):
    """The four tracked members the host can back, each called by on-load."""
    types = [
        comp_func(),
        comp_func((0x79,)),  # u32
        comp_func((0x77,)),  # u64 (component primitive encoding)
        comp_func((0x7F,)),  # bool
        instance_type([(PLAYER_COUNT, 1)]),
        instance_type([(TIME_OF_DAY, 2), (IS_RAINING, 3), (IS_THUNDERING, 3)]),
    ]
    core = core_module(
        imports=[
            (SERVER, PLAYER_COUNT, (player_result,)),
            (WORLD, TIME_OF_DAY, (I64,)),
            (WORLD, IS_RAINING, (I32,)),
            (WORLD, IS_THUNDERING, (I32,)),
        ],
        memory=memory,
    )
    return component(
        type_section(types),
        section(10, vec([instance_import(SERVER, 4), instance_import(WORLD, 5)])),
        section(
            6,
            vec(
                [
                    func_alias(0, PLAYER_COUNT),
                    func_alias(1, TIME_OF_DAY),
                    func_alias(1, IS_RAINING),
                    func_alias(1, IS_THUNDERING),
                ]
            ),
        ),
        section(8, vec([canon_lower(0), canon_lower(1), canon_lower(2), canon_lower(3)])),
        section(1, core),
        core_instance_section(
            [
                core_inline([(PLAYER_COUNT, 0)]),
                core_inline([(TIME_OF_DAY, 1), (IS_RAINING, 2), (IS_THUNDERING, 3)]),
                core_instantiate(0, [(SERVER, 0), (WORLD, 1)]),
            ]
        ),
        section(
            6,
            vec(
                [
                    core_alias(2, "on-load"),
                    core_alias(2, "on-enable"),
                    core_alias(2, "on-disable"),
                ]
            ),
        ),
        section(
            8,
            vec(
                [
                    canon_lift(4, 0, lift_options),
                    canon_lift(5),
                    canon_lift(6),
                ]
            ),
        ),
        section(
            11,
            vec(
                [
                    component_export("on-load", index=4),
                    component_export("on-enable", index=5),
                    component_export("on-disable", index=6),
                ]
            ),
        ),
    )


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: wasm_component_run_test.py <plusmc-wasm>")
    cli = Path(sys.argv[1]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-wasm-component-run-") as temporary:
        root = Path(temporary)

        def fixture(label, data):
            path = root / f"{label}.wasm"
            path.write_bytes(data)
            return path

        hosted = fixture("hosted", hosted_component())

        # 1. The linked no-import shape runs: instantiate, core alias, lift.
        proc = run(cli, ["run", hosted])
        for fragment in (
            "component: ",
            "status: completed",
            "lifecycle: load=0 enable=0 disable=0",
        ):
            if fragment not in proc.stdout:
                raise AssertionError(f"run output misses {fragment!r}:\n{proc.stdout}")
        print("ok 1 linked lifecycle runs")

        # 2. JSON is deterministic, names its kind, and has no host calls.
        first = run(cli, ["run", hosted, "--json"])
        second = run(cli, ["run", hosted, "--json"])
        if first.stdout != second.stdout:
            raise AssertionError("two identical JSON runs differ")
        document = json.loads(first.stdout)
        if document["kind"] != "component" or document["status"] != "completed":
            raise AssertionError(f"unexpected JSON verdict: {document}")
        if document["host_calls"] != []:
            raise AssertionError(f"unexpected host calls: {document['host_calls']}")
        if document["lifecycle"] != {
            "load": {"ran": True, "result": 0},
            "enable": {"ran": True, "result": 0},
            "disable": {"ran": True, "result": 0},
        }:
            raise AssertionError(f"unexpected lifecycle: {document['lifecycle']}")
        print("ok 2 JSON report is kind=component and deterministic")

        # 3. All four backed Pumpkin members are lowered, imported and called.
        four = fixture("four-members", four_member_component())
        proc = run(cli, ["run", four, "--json"])
        report = json.loads(proc.stdout)
        expected_calls = [
            "player_count=0",
            "world_time=0",
            "world_is_raining=0",
            "world_is_thundering=0",
        ]
        if report["host_calls"] != expected_calls:
            raise AssertionError(f"unexpected host calls: {report['host_calls']}")
        if report["status"] != "completed":
            raise AssertionError(f"four-member run did not complete: {report}")
        text = run(cli, ["run", four]).stdout
        for call in expected_calls:
            if call not in text:
                raise AssertionError(f"text report misses {call!r}:\n{text}")
        print("ok 3 the four backed members reach plusmc:host")

        # 4. A component without on-load is refused.
        missing = fixture(
            "missing-load",
            hosted_component(export_names=("on-enable", "on-disable")),
        )
        expect_error(run(cli, ["run", missing], expect=1), "does not export on-load")
        print("ok 4 a component without on-load is refused")

        # 5. An untracked interface has no host mapping.
        gui = fixture("untracked", member_component("pumpkin:plugin/gui@0.2.0", "show"))
        expect_error(run(cli, ["run", gui], expect=1), "tracked pumpkin:plugin@0.2.0")
        print("ok 5 an untracked interface is refused")

        # 6. An async member is recorded as unbacked, not lowered.
        broadcast = fixture(
            "broadcast",
            member_component(SERVER, "[method]server.broadcast", results=()),
        )
        expect_error(run(cli, ["run", broadcast], expect=1), "async ABI is not hosted")
        print("ok 6 an async member is refused")

        # 7. A record-shaped member is refused for the record, not the ABI.
        block = fixture("get-block", member_component(WORLD, "[method]world.get-block"))
        expect_error(run(cli, ["run", block], expect=1), "record arguments are not hosted")
        print("ok 7 a record member is refused")

        # 8. A core import whose flattened signature disagrees is refused.
        mismatch = fixture("signature-mismatch", four_member_component(player_result=I64))
        expect_error(run(cli, ["run", mismatch], expect=1), "flattens to", "imported as")
        print("ok 8 a signature mismatch is refused")

        # 9. Memory, realloc and post-return options are parsed and validated.
        optioned = fixture(
            "options",
            hosted_component(
                core=core_module(memory=True, extra_funcs=True),
                lift_options=[b"\x03" + uleb(0), b"\x04" + uleb(3), b"\x05" + uleb(4)],
            ),
        )
        proc = run(cli, ["run", optioned])
        if "status: completed" not in proc.stdout:
            raise AssertionError(f"canonical options were not accepted:\n{proc.stdout}")
        print("ok 9 memory/realloc/post-return options are accepted")

        # 10. A memory option that names another memory is refused.
        bad_memory = fixture(
            "bad-memory",
            hosted_component(
                core=core_module(memory=True, extra_funcs=True),
                lift_options=[b"\x03" + uleb(3)],
            ),
        )
        expect_error(run(cli, ["run", bad_memory], expect=1), "names memory 3")
        print("ok 10 a bad memory option is refused")

        # 11. The async canonical option is refused by name.
        async_option = fixture(
            "async-option",
            hosted_component(core=core_module(), lift_options=[b"\x06"]),
        )
        expect_error(run(cli, ["run", async_option], expect=1), "async canonical option")
        print("ok 11 the async canonical option is refused")

        # 12. Two core modules are more than the linker hosts.
        two = fixture(
            "two-modules",
            component(
                type_section([comp_func()]),
                section(1, core_module()),
                section(1, core_module()),
            ),
        )
        expect_error(run(cli, ["run", two], expect=1), "holds 2 core module(s)")
        print("ok 12 two core modules are refused")

        # 13. A lifecycle entry with parameters is not the hosted ABI.
        parameterized = fixture(
            "parameterized",
            hosted_component(core=core_module(on_load_params=(I32,))),
        )
        expect_error(run(cli, ["run", parameterized], expect=1), "takes parameters")
        print("ok 13 a parameterised entry point is refused")

        # 14. A lift that names no core alias is caught before execution.
        bad_lift = fixture("bad-lift", hosted_component())
        bad_lift.write_bytes(
            hosted_component().replace(
                canon_lift(0, 0, ()), canon_lift(99, 0, ()), 1
            )
        )
        expect_error(run(cli, ["run", bad_lift], expect=1), "core function 99")
        print("ok 14 an out-of-range lift is refused")

        # 15. A budget stop in the linked module is reported as a budget.
        looping = fixture(
            "looping",
            hosted_component(core=core_module(on_load_code=b"\x03\x40\x0c\x00\x0b")),
        )
        proc = run(cli, ["run", looping, "--max-steps", "200"], expect=1)
        if "status: budget" not in proc.stdout:
            raise AssertionError(f"expected a budget status:\n{proc.stdout}")
        print("ok 15 a budget stop is reported as a budget")

        # 16. inspect still classifies the same file as a component.
        proc = run(cli, ["inspect", hosted, "--json"])
        if json.loads(proc.stdout)["status"] != "component":
            raise AssertionError("inspect no longer reports the component status")
        print("ok 16 inspect still reports component")

    print("all 16 component-run check groups passed")


if __name__ == "__main__":
    main()
