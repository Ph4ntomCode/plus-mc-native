#!/usr/bin/env python3
"""Validate native typed command trees through the real command protocol."""
import hashlib
import json
import os
import platform
import shutil
import struct
import sys
import tempfile
from pathlib import Path

import plugin_test


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def decode_tree(body):
    count, pos = plugin_test.rd_varint(body)
    nodes = []
    for _ in range(count):
        flags = body[pos]
        pos += 1
        size, pos = plugin_test.rd_varint(body, pos)
        children = []
        for _ in range(size):
            child, pos = plugin_test.rd_varint(body, pos)
            children.append(child)
        if flags & 8:
            _, pos = plugin_test.rd_varint(body, pos)
        node = {"flags": flags, "children": children}
        if flags & 3 in (1, 2):
            node["name"], pos = plugin_test.rd_string(body, pos)
        if flags & 3 == 2:
            parser, pos = plugin_test.rd_varint(body, pos)
            node["parser"] = parser
            if parser in (1, 2, 3, 4):
                bounds = body[pos]
                pos += 1
                fmt = {1: ">f", 2: ">d", 3: ">i", 4: ">q"}[parser]
                size = struct.calcsize(fmt)
                for flag, name in ((1, "min"), (2, "max")):
                    if bounds & flag:
                        node[name] = struct.unpack(fmt, body[pos:pos + size])[0]
                        pos += size
            elif parser == 5:
                node["string_type"], pos = plugin_test.rd_varint(body, pos)
            else:
                pos = plugin_test._skip_command_properties(body, pos, parser)
        if flags & 16:
            node["suggestions"], pos = plugin_test.rd_string(body, pos)
        nodes.append(node)
    root, pos = plugin_test.rd_varint(body, pos)
    assert pos == len(body), (pos, len(body))
    return nodes, root


def verify_tree(body):
    nodes, root = decode_tree(body)
    roots = {nodes[index].get("name"): nodes[index] for index in nodes[root]["children"]}
    assert "ntsecret" not in roots and "ntop" not in roots, roots.keys()
    assert roots["ntroot"]["flags"] & 4 and not roots["ntroot"]["children"]
    result = {}
    for name in ("ntree", "nt"):
        command = roots[name]
        assert not command["flags"] & 4, command
        literals = {nodes[index]["name"]: nodes[index] for index in command["children"]}
        for branch, parser in (("bool", 0), ("int", 3), ("long", 4),
                               ("float", 1), ("double", 2),
                               ("word", 5), ("quote", 5), ("greedy", 5)):
            literal = literals[branch]
            assert not literal["flags"] & 4, literal
            assert len(literal["children"]) == 1, literal
            value = nodes[literal["children"][0]]
            assert value["parser"] == parser and value["flags"] & 4, value
            assert value.get("suggestions") == "minecraft:ask_server", value
            if branch == "int":
                assert (value["min"], value["max"]) == (-2, 5), value
            elif branch in ("float", "double"):
                assert (value["min"], value["max"]) == (-1.5, 2.5), value
            elif parser == 5:
                assert value["string_type"] == ("word", "quote", "greedy").index(branch), value
        nested = literals["nested"]
        assert nested["flags"] & 4, nested
        message = nodes[nested["children"][0]]
        enabled = nodes[message["children"][0]]
        assert message["parser"] == 5 and message["string_type"] == 1, message
        assert not message["flags"] & 4 and enabled["parser"] == 0 and enabled["flags"] & 4
        result[name] = {"typed_branches": 8, "nested_executable": True,
                        "bounded_int_float_double": True, "alias_same_grammar": True}
    return result


def command(bot, text, expected):
    bot.send_chat(text)
    lines = plugin_test.chats(plugin_test.drain(bot, timeout=5))
    assert any(expected in line for line in lines), (text, expected, lines)
    if expected.startswith("Invalid"):
        assert not any("tree:" in line for line in lines), (text, lines)
    return {"input": text, "expected": expected, "chat": lines}


def main():
    if len(sys.argv) != 5:
        raise SystemExit("usage: native_command_tree_test.py server data module evidence.json")
    server, data, module, output = map(lambda value: Path(value).resolve(), sys.argv[1:])
    evidence = {"acceptance": "native typed command grammar matches advertised protocol",
                "status": "running", "platform": platform.platform(), "cases": [],
                "artifacts": {name: {"path": str(path), "sha256": digest(path)} for name, path in (
                    ("server", server), ("module", module), ("test", Path(__file__).resolve()),
                    ("fixture", Path(__file__).parent / "fixtures/command_tree_plugin.cpp"))}}
    proc = bot = None
    log = None
    temp = tempfile.TemporaryDirectory(prefix="plusmc-native-command-tree-")
    try:
        root = Path(temp.name)
        config = root / "config"
        config.mkdir()
        (config / "eula.txt").write_text("eula=true\n", encoding="utf-8")
        plugins = root / "plugins"
        directory = plugins / "command-tree"
        directory.mkdir(parents=True)
        shutil.copy2(module, directory / module.name)
        (directory / "+mc-plugin.toml").write_text(
            'name="command-tree"\nversion="1"\napi=1\nlibrary="command-tree"\n', encoding="utf-8")
        log = root / "server.log"
        env = dict(os.environ, PLUSMC_KEEPALIVE_MS="1200", PLUSMC_KEEPALIVE_TIMEOUT_MS="4000",
                   PLUSMC_DAY_CYCLE="0", PLUSMC_AUTOSAVE_SECS="0")
        proc, port = plugin_test.start(str(server), str(data),
            ["--plugins", str(plugins), "--config-dir", str(config)], str(log), env)
        plugin_test.wait_for_log(str(log), "plugins: enabled command-tree")
        bot = plugin_test.Bot("TreeBot", port)
        bot.join()
        evidence["wire_grammar"] = verify_tree(bot.command_tree)
        valid = [
            ("/ntree bool true", "tree:ntree|bool|true"),
            ('/ntree bool "true"', "tree:ntree|bool|true"),
            ("/ntree bool 'false'", "tree:ntree|bool|false"),
            ("/ntree ordinary", "tree:ntree|ordinary"),
            ("/nt int -2", "tree:nt|int|-2"),
            ("/ntree long -9223372036854775808", "tree:ntree|long|-9223372036854775808"),
            ("/ntree float 2.5", "tree:ntree|float|2.5"),
            ("/ntree double -1.5", "tree:ntree|double|-1.5"),
            ("/ntree word alpha_1-2.3", "tree:ntree|word|alpha_1-2.3"),
            ('/ntree quote "hello world"', "tree:ntree|quote|hello world"),
            (r'/ntree quote "say \"hello\""', 'tree:ntree|quote|say "hello"'),
            ("/ntree greedy hello   world", "tree:ntree|greedy|hello   world"),
            ("/ntree greedy  hello ", "tree:ntree|greedy| hello "),
            ("/ntroot", "tree:ntroot"),
            ("/ntree nested", "tree:ntree|nested"),
            ('/ntree nested "hello world" false', "tree:ntree|nested|hello world|false")]
        for text, expected in valid:
            evidence["cases"].append(command(bot, text, expected))
        for text in ("/ntree", "/ntree bool True", "/ntree int 6", "/ntree int 1.2",
                     "/ntree long 9223372036854775808", "/ntree float nan", "/ntree double 3",
                     '/ntree quote "unfinished', "/ntree bool true extra", "/ntree word a:b",
                     '/ntree nested "hello world"', "/ntree double 1e0", "/ntree reserved",
                     "/ntree  word value", "/ntree word  value", "/ntree word value ",
                     "/ntree nested ", "/ntree greedy ", '/ntree quote "hello world" '):
            evidence["cases"].append(command(bot, text, "Invalid arguments for /ntree."))
        evidence["cases"].append(command(bot, "/ntroot ", "Invalid arguments for /ntroot."))
        evidence["cases"].append(command(bot, "/ntsecret int 1", "requires tree.secret"))
        evidence["cases"].append(command(bot, "/ntop bool true", "requires operator level 3"))
        for tx, text, expected in ((9100, "nt bool t", ["true"]),
                                   (9101, "ntree n", ["nested"]),
                                   (9102, 'ntree nested "hello world" f', ["false"]),
                                   (9104, 'nt nested "hello world" dyn', ["dyn_quoted"])):
            answer = plugin_test.suggest(bot, text, tx)
            assert answer[3] == expected, (text, answer)
            evidence.setdefault("suggestions", []).append({"input": text, "reply": answer})
        evidence["cases"].append(command(bot, "/plugins reload command-tree", "Reloading plugin 'command-tree'"))
        plugin_test.wait_for_log(str(log), "plugins: reloaded command-tree")
        evidence["cases"].append(command(bot, '/nt quote "after reload"', "tree:nt|quote|after reload"))
        bot.close()
        bot = plugin_test.Bot("TreeReloadBot", port)
        bot.join()
        evidence["wire_grammar_after_reload"] = verify_tree(bot.command_tree)
        evidence["cases"].append(command(bot, "/plugins unload command-tree", "Unloading plugin 'command-tree'"))
        plugin_test.wait_for_log(str(log), "plugins: unloaded command-tree")
        evidence["cases"].append(command(bot, "/nt bool true", "Unknown command"))
        answer = plugin_test.suggest(bot, "nt bool t", 9103)
        assert answer[3] == [], answer
        bot.close()
        bot = plugin_test.Bot("TreeUnloadBot", port)
        bot.join()
        nodes, wire_root = decode_tree(bot.command_tree)
        roots = [nodes[index].get("name") for index in nodes[wire_root]["children"]]
        assert not set(("ntree", "nt", "ntsecret", "ntop", "ntroot")).intersection(roots), roots
        evidence["unload_removes_execution_suggestions_wire"] = True
        bot.close()
        bot = None
        code, server_log = plugin_test.stop(proc, str(log))
        proc = None
        assert code == 0, (code, server_log)
        evidence.update(status="passed", server_exit_code=code, server_log=server_log)
    except BaseException as error:
        evidence.update(status="failed", failure=repr(error))
        if bot is not None:
            bot.close()
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        if log is not None and log.exists():
            evidence["server_log"] = log.read_text(encoding="utf-8", errors="replace")
        raise
    finally:
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(evidence, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        temp.cleanup()
    print("PASS: native typed command wire, parsing, bounds, quotes, aliases, access, reload and unload")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
