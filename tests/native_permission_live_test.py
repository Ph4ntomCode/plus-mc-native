#!/usr/bin/env python3
"""Exercise native named permissions through a real server and client.

The test loads the checked-in permission fixture as a native shared module, then
checks registered defaults and per-player overrides with the global ops.json
gate both absent and populated. A JSON evidence record captures inputs, hashes,
server logs, and assertions for each run.
"""
import hashlib
import json
import os
import platform
import shutil
import sys
import tempfile
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import plugin_test  # noqa: E402


HERE = Path(__file__).resolve().parent
FIXTURE = HERE / "fixtures" / "permission_plugin.cpp"
MANIFEST = HERE / "fixtures" / "permission_plugin.toml"


def offline_uuid(name):
    """Independently derive Java's offline player UUID from the exact name."""
    digest = bytearray(hashlib.md5(("OfflinePlayer:" + name).encode("utf-8")).digest())
    digest[6] = (digest[6] & 0x0f) | 0x30
    digest[8] = (digest[8] & 0x3f) | 0x80
    return str(uuid.UUID(bytes=bytes(digest)))


class IdentityBot(plugin_test.Bot):
    """Capture the actual login identity before the shared client enters play."""

    def __init__(self, name, port):
        self.login_uuid = None
        self.login_name = None
        super().__init__(name, port)

    def recv(self):
        packet_id, body = super().recv()
        if packet_id == 0x02 and self.login_uuid is None:
            self.login_uuid = str(uuid.UUID(bytes=body[:16]))
            self.login_name, _ = plugin_test.rd_string(body, 16)
        return packet_id, body


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for part in iter(lambda: stream.read(65536), b""):
            digest.update(part)
    return digest.hexdigest()


def write_evidence(path, evidence):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(evidence, indent=2, sort_keys=True) + "\n",
                    encoding="utf-8")


def check_command(bot, command, expected, evidence, description):
    bot.send_chat("/" + command)
    lines = plugin_test.chats(plugin_test.drain(bot, timeout=5.0))
    matches = [line for line in lines if expected in line]
    if not matches:
        raise AssertionError(
            f"{description}: /{command} did not produce {expected!r}; saw {lines[-12:]}")
    evidence.append({
        "check": description,
        "command": "/" + command,
        "expected_text": expected,
        "observed_text": matches[0],
        "all_chat_lines": lines,
    })
    return lines


def stage_plugin(plugins_root, module):
    plugin_dir = plugins_root / "permission-fixture"
    plugin_dir.mkdir(parents=True)
    shutil.copy2(MANIFEST, plugin_dir / "+mc-plugin.toml")
    shutil.copy2(module, plugin_dir / module.name)


NATIVE_COMMANDS = {
    "permdeny", "permallow", "permop", "permsecret", "opsecret", "permquery",
}


def check_visibility(bot, expected, evidence, *, commands_allowed=True, join_tree=True):
    """Check actual join, help and suggestion packets against execution rights."""
    expected = set(expected)
    if join_tree:
        observed = {name for name in NATIVE_COMMANDS
                    if plugin_test.command_tree_has_executable_root(bot.command_tree, name)}
        assert observed == expected, (bot.name, "join command tree", observed, expected)
        evidence.append({
            "check": "join command tree exposes only permitted native roots",
            "player": bot.name, "expected": sorted(expected), "observed": sorted(observed),
        })
    transaction, _, _, roots = plugin_test.suggest(bot, "/", 950)
    assert transaction == 950, transaction
    observed = set(roots) & NATIVE_COMMANDS
    assert observed == expected, (bot.name, "root completion", roots, expected)
    if not commands_allowed:
        assert roots == [], (bot.name, "global gate leaked roots", roots)
    evidence.append({
        "check": "root completion exposes only permitted native roots",
        "player": bot.name, "expected": sorted(expected), "observed": sorted(observed),
    })
    transaction, _, _, roots = plugin_test.suggest(bot, "/perm", 952)
    expected_partial = {name for name in expected if name.startswith("perm")}
    assert transaction == 952 and set(roots) == expected_partial, \
        (bot.name, "partial root completion", roots, expected_partial)
    evidence.append({
        "check": "partial root completion exposes only permitted native roots",
        "player": bot.name, "expected": sorted(expected_partial), "observed": sorted(roots),
    })
    for command in ("permsecret", "opsecret"):
        transaction, _, _, values = plugin_test.suggest(bot, command + " ", 951)
        expected_values = ["vault"] if command in expected else []
        assert transaction == 951 and values == expected_values, \
            (bot.name, command, values, expected_values)
        evidence.append({
            "check": "argument completion obeys named and operator permission gates",
            "player": bot.name, "command": command, "expected": expected_values,
            "observed": values,
        })
    if commands_allowed:
        lines = check_command(bot, "help", "Commands:", evidence,
                              "help exposes only permitted native roots")
        help_line = next(line for line in lines if "Commands:" in line)
        roots = set(help_line.split("Commands:", 1)[1].strip().split(", "))
        assert roots & NATIVE_COMMANDS == expected, (bot.name, help_line, expected)
    else:
        check_command(bot, "help", "You do not have permission to use this command",
                      evidence, "global operator gate also refuses help")


def run_case(server, data_root, root, module, label, ops, evidence,
             config_key=None, prepare=True, permission_players=None):
    config_key = config_key or label
    config_dir = root / (config_key + "-config")
    plugins_root = root / (config_key + "-plugins")
    if prepare:
        config_dir.mkdir()
        plugins_root.mkdir()
        (config_dir / "eula.txt").write_text("eula=true\n", encoding="utf-8")
        (config_dir / "plugin-permissions.json").write_text(json.dumps({
            "players": permission_players if permission_players is not None else {
                # Deliberately use a different case from the client names below.
                # The live provider contract is case-insensitive by player name.
                "BuIlDeR": {"test.deny": "allow"},
                "bLoCkEd": {"test.allow": "deny"},
                "oPsAdMiN": {"test.deny": "allow", "test.allow": "deny"},
            }
        }, indent=2) + "\n", encoding="utf-8")
        if ops is not None:
            (config_dir / "ops.json").write_text(json.dumps(ops, indent=2) + "\n",
                                                 encoding="utf-8")
        stage_plugin(plugins_root, module)
    else:
        assert config_dir.is_dir() and plugins_root.is_dir()

    log_path = root / (label + "-server.log")
    env = dict(os.environ)
    env["PLUSMC_KEEPALIVE_MS"] = "1200"
    env["PLUSMC_KEEPALIVE_TIMEOUT_MS"] = "4000"
    env["PLUSMC_DAY_CYCLE"] = "0"
    env["PLUSMC_AUTOSAVE_SECS"] = "0"
    proc = None
    bots = []
    run_evidence = {
        "label": label,
        "config_key": config_key,
        "config_reused_without_recreation": not prepare,
        "ops_json": ops,
        "config_files": {
            "plugin_permissions": json.loads(
                (config_dir / "plugin-permissions.json").read_text(encoding="utf-8")),
            "ops": ops,
        },
        "plugin_permissions_sha256_before_start": sha256(
            config_dir / "plugin-permissions.json"),
        "assertions": [],
    }
    try:
        proc, port = plugin_test.start(
            str(server), str(data_root),
            ["--plugins", str(plugins_root), "--config-dir", str(config_dir)],
            str(log_path), env)
        plugin_test.wait_for_log(log_path, "plugins: enabled permission-fixture")
        run_evidence["assertions"].append("native permission fixture loaded and enabled")

        def connect(name):
            bot = IdentityBot(name, port)
            bots.append(bot)
            bot.join()
            expected_uuid = offline_uuid(name)
            assert bot.login_uuid == expected_uuid, (name, bot.login_uuid, expected_uuid)
            assert bot.login_name == name, (name, bot.login_name)
            run_evidence["assertions"].append({
                "check": "actual login UUID matches independent offline identity derivation",
                "player": name, "expected_uuid": expected_uuid,
                "observed_uuid": bot.login_uuid, "observed_name": bot.login_name,
            })
            return bot

        if label in ("bootstrap-no-ops", "permission-restart"):
            guest = connect("Guest")
            check_visibility(guest, {"permallow", "permquery"}, run_evidence["assertions"])
            check_command(
                guest, "permquery test.deny", "permission-query test.deny=0",
                run_evidence["assertions"],
                "direct player_has_permission call returns the deny default")
            check_command(
                guest, "permquery test.allow", "permission-query test.allow=1",
                run_evidence["assertions"],
                "direct player_has_permission call returns the allow default")
            check_command(
                guest, "permquery test.operator", "permission-query test.operator=0",
                run_evidence["assertions"],
                "direct player_has_permission call denies an unlisted player by operator default")
            check_command(
                guest, "permquery test.unknown", "permission-query test.unknown=-1",
                run_evidence["assertions"],
                "direct player_has_permission call identifies an unregistered permission")
            lines = check_command(
                guest, "permdeny", "requires test.deny",
                run_evidence["assertions"], "registered deny default refuses absent grant")
            assert not any("permission-deny ran" in line for line in lines), lines
            check_command(
                guest, "permallow", "permission-allow ran",
                run_evidence["assertions"], "registered allow default permits absent override")
            lines = check_command(
                guest, "permop", "requires test.operator",
                run_evidence["assertions"], "operator default refuses unlisted player")
            assert not any("permission-operator ran" in line for line in lines), lines

            builder = connect("Builder")
            check_visibility(builder, {"permdeny", "permallow", "permquery", "permsecret"},
                             run_evidence["assertions"])
            # Force the fallback cache to change players in both directions.
            check_visibility(guest, {"permallow", "permquery"}, run_evidence["assertions"],
                             join_tree=False)
            check_command(
                builder, "permquery test.deny", "permission-query test.deny=1",
                run_evidence["assertions"],
                "direct player_has_permission call applies a case-insensitive per-player grant")
            check_command(
                builder, "permdeny", "permission-deny ran",
                run_evidence["assertions"], "explicit per-player grant overrides deny default")
            # Offline UUIDs depend on the exact name spelling, while the
            # documented permission provider deliberately normalizes names.
            # Reconnect after closing Builder to avoid a duplicate-name kick.
            builder_uuid = builder.login_uuid
            builder.close()
            bots.remove(builder)
            variant = connect("bUiLdEr")
            assert variant.login_uuid != builder_uuid, (variant.login_uuid, builder_uuid)
            check_visibility(variant, {"permdeny", "permallow", "permquery", "permsecret"},
                             run_evidence["assertions"])
            check_command(
                variant, "permquery test.deny", "permission-query test.deny=1",
                run_evidence["assertions"],
                "case-varied offline identity receives the same normalized name grant")
            run_evidence["assertions"].append({
                "check": "case-insensitive name policy is independent of offline UUID spelling",
                "original_uuid": builder_uuid, "variant_uuid": variant.login_uuid,
                "configuration_name": "BuIlDeR",
                "client_names": ["Builder", "bUiLdEr"],
            })

            blocked = connect("Blocked")
            check_visibility(blocked, {"permquery"}, run_evidence["assertions"])
            check_command(
                blocked, "permquery test.allow", "permission-query test.allow=0",
                run_evidence["assertions"],
                "direct player_has_permission call applies a case-insensitive per-player denial")
            lines = check_command(
                blocked, "permallow", "requires test.allow",
                run_evidence["assertions"], "explicit per-player denial overrides allow default")
            assert not any("permission-allow ran" in line for line in lines), lines
            run_evidence["assertions"].append(
                "empty ops.json leaves the command surface open for bootstrap")
        elif label in ("uuid-overrides", "uuid-restart"):
            observer = connect("Observer")
            check_command(
                observer, "permquery test.deny Builder", "permission-query test.deny=0",
                run_evidence["assertions"],
                "UUID-only overrides are not guessed for an offline target")
            builder = connect("Builder")
            check_visibility(builder, {"permdeny", "permallow", "permquery", "permsecret"},
                             run_evidence["assertions"])
            check_command(
                builder, "permdeny", "permission-deny ran", run_evidence["assertions"],
                "UUID-only grant permits the actual login identity")
            check_command(
                observer, "permquery test.deny bUiLdEr", "permission-query test.deny=1",
                run_evidence["assertions"],
                "cross-session lookup resolves the live UUID by case-insensitive name")
            check_command(
                builder, "permquery test.allow", "permission-query test.allow=1",
                run_evidence["assertions"], "absent UUID and name nodes use registered defaults")
            builder_uuid = builder.login_uuid
            builder.close()
            bots.remove(builder)
            # Keep the observer pumping while the old session is removed.
            check_command(
                observer, "permquery test.allow", "permission-query test.allow=1",
                run_evidence["assertions"], "observer remains usable after target disconnect")
            check_command(
                observer, "permquery test.deny Builder", "permission-query test.deny=0",
                run_evidence["assertions"], "disconnected UUID identity is removed from lookup")
            variant = connect("bUiLdEr")
            assert variant.login_uuid != builder_uuid, (variant.login_uuid, builder_uuid)
            check_visibility(variant, {"permallow", "permquery"}, run_evidence["assertions"])
            lines = check_command(
                variant, "permdeny", "requires test.deny", run_evidence["assertions"],
                "a different offline UUID cannot inherit the original UUID grant")
            assert not any("permission-deny ran" in line for line in lines), lines
            check_command(
                observer, "permquery test.deny Builder", "permission-query test.deny=0",
                run_evidence["assertions"], "cross-session lookup uses the replacement identity")
            conflict = connect("Conflict")
            check_visibility(conflict, {"permop", "permquery"}, run_evidence["assertions"])
            check_command(
                conflict, "permquery test.deny", "permission-query test.deny=0",
                run_evidence["assertions"], "UUID denial takes precedence over a name grant")
            lines = check_command(
                conflict, "permdeny", "requires test.deny", run_evidence["assertions"],
                "UUID precedence is enforced during command dispatch")
            assert not any("permission-deny ran" in line for line in lines), lines
            check_command(
                conflict, "permquery test.allow", "permission-query test.allow=0",
                run_evidence["assertions"], "missing UUID node falls back to the name denial")
            check_command(
                conflict, "permop", "permission-operator ran", run_evidence["assertions"],
                "UUID grant overrides name denial without changing numeric operator level")
        elif label == "malformed-uuid-rejected":
            plugin_test.wait_for_log(
                log_path, "plugins: ignoring plugin-permissions.json: invalid player name")
            builder = connect("Builder")
            check_visibility(builder, {"permallow", "permquery"},
                             run_evidence["assertions"])
            check_command(
                builder, "permquery test.deny", "permission-query test.deny=0",
                run_evidence["assertions"],
                "malformed UUID key rejects the file including a valid named grant")
            lines = check_command(
                builder, "permdeny", "requires test.deny",
                run_evidence["assertions"], "invalid override file cannot grant command access")
            assert not any("permission-deny ran" in line for line in lines), lines
            run_evidence["assertions"].append({
                "check": "malformed UUID configuration is logged and ignored as a whole",
                "rejected_key": next(key for key in permission_players if len(key) == 36),
            })
        else:
            guest = connect("Guest")
            check_visibility(guest, set(), run_evidence["assertions"], commands_allowed=False)
            lines = check_command(
                guest, "permallow", "You do not have permission to use this command",
                run_evidence["assertions"], "non-operator is denied by populated ops.json gate")
            assert not any("permission-allow ran" in line or
                           "requires test.allow" in line for line in lines), lines

            admin = connect("OpsAdmin")
            check_visibility(admin, {"permdeny", "permop", "permsecret", "opsecret", "permquery"},
                             run_evidence["assertions"])
            check_visibility(guest, set(), run_evidence["assertions"],
                             commands_allowed=False, join_tree=False)
            check_command(
                admin, "permquery test.deny", "permission-query test.deny=1",
                run_evidence["assertions"],
                "direct permission query honors an explicit grant for a listed operator")
            check_command(
                admin, "permquery test.allow", "permission-query test.allow=0",
                run_evidence["assertions"],
                "direct permission query honors an explicit denial for a listed operator")
            check_command(
                admin, "permquery test.operator", "permission-query test.operator=1",
                run_evidence["assertions"],
                "direct permission query resolves operator default using ops.json")
            lines = check_command(
                admin, "permallow", "requires test.allow",
                run_evidence["assertions"], "named denial still applies to listed operator")
            assert not any("permission-allow ran" in line for line in lines), lines
            check_command(
                admin, "permdeny", "permission-deny ran",
                run_evidence["assertions"], "named grant allows listed operator")
            check_command(
                admin, "permop", "permission-operator ran",
                run_evidence["assertions"], "positive ops level permits operator-default permission")

            low = connect("OpsNoOp")
            check_visibility(low, {"permallow", "permop", "opsecret", "permquery"},
                             run_evidence["assertions"])
            check_command(
                low, "permquery test.operator", "permission-query test.operator=1",
                run_evidence["assertions"],
                "direct permission query matches the listed level-zero server default")
            check_command(
                low, "permop", "permission-operator ran",
                run_evidence["assertions"],
                "listed level-zero entry inherits the configured server operator default")
            run_evidence["assertions"].append(
                "ops.json membership admits the command to the plugin permission layer")
        for bot in bots:
            bot.close()
        bots.clear()
        code, final_log = plugin_test.stop(proc, str(log_path))
        proc = None
        assert code == 0, f"{label} server did not stop cleanly: {final_log[-2000:]}"
        run_evidence["server_exit_code"] = code
        run_evidence["plugin_permissions_sha256_after_stop"] = sha256(
            config_dir / "plugin-permissions.json")
        assert (run_evidence["plugin_permissions_sha256_after_stop"] ==
                run_evidence["plugin_permissions_sha256_before_start"]), \
            "server changed plugin-permissions.json during the live run"
        run_evidence["assertions"].append(
            "permission configuration was unchanged across the process boundary")
        run_evidence["server_log_sha256"] = sha256(log_path)
        run_evidence["server_log_tail"] = final_log[-6000:]
        run_evidence["status"] = "passed"
        evidence["runs"].append(run_evidence)
    except BaseException:
        for bot in bots:
            bot.close()
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        if log_path.exists():
            run_evidence["server_log_sha256"] = sha256(log_path)
            run_evidence["server_log_tail"] = log_path.read_text(
                encoding="utf-8", errors="replace")[-6000:]
        run_evidence["status"] = "failed"
        evidence["runs"].append(run_evidence)
        raise


def main():
    if len(sys.argv) != 5:
        print("usage: native_permission_live_test.py <server> <vanilla-data> "
              "<permission-module> <evidence-json>", file=sys.stderr)
        return 2
    server = Path(sys.argv[1]).resolve()
    data_root = Path(sys.argv[2]).resolve()
    module = Path(sys.argv[3]).resolve()
    evidence_path = Path(sys.argv[4]).resolve()
    evidence = {
        "acceptance": "native name/UUID permissions and global ops.json gate in a live server",
        "status": "running",
        "invocation": [str(Path(__file__).resolve()), str(server), str(data_root),
                       str(module), str(evidence_path)],
        "server": str(server),
        "server_sha256": sha256(server),
        "test_script": str(Path(__file__).resolve()),
        "test_script_sha256": sha256(Path(__file__).resolve()),
        "vanilla_data": str(data_root),
        "platform": platform.platform(),
        "module": str(module),
        "module_sha256": sha256(module),
        "fixture_source": str(FIXTURE),
        "fixture_source_sha256": sha256(FIXTURE),
        "fixture_manifest": str(MANIFEST),
        "fixture_manifest_sha256": sha256(MANIFEST),
        "runs": [],
        "known_limits": [
            "The permission fixture exposes one command for each default decision.",
            "pmc_command.player and player_has_permission identify players by name; UUID overrides resolve the actual live session identity, with per-node UUID decisions before case-insensitive name decisions.",
            "The clients use offline mode; authenticated online-mode and proxy identity forwarding are not exercised by this test.",
            "The global ops.json gate remains name-based; its UUID fields are not exercised as identity keys.",
        ],
    }
    try:
        with tempfile.TemporaryDirectory(prefix="plusmc-native-permissions-") as temporary:
            root = Path(temporary)
            run_case(server, data_root, root, module, "bootstrap-no-ops", None, evidence)
            # Restart the actual server against the exact same config and plugin
            # directory. This verifies that named overrides are reapplied after
            # a process boundary rather than only surviving in host memory.
            run_case(server, data_root, root, module, "permission-restart", None, evidence,
                     config_key="bootstrap-no-ops", prepare=False)
            run_case(server, data_root, root, module, "ops-json-gate", [
                {"uuid": "11111111-1111-1111-1111-111111111111",
                 "name": "opsadmin", "level": 4, "bypassesPlayerLimit": False},
                {"uuid": "22222222-2222-2222-2222-222222222222",
                 "name": "opsnoop", "level": 0, "bypassesPlayerLimit": False},
            ], evidence)
            run_case(server, data_root, root, module, "uuid-overrides", None, evidence,
                     permission_players={
                         offline_uuid("Builder").upper(): {"test.deny": "allow"},
                         "cOnFlIcT": {"test.deny": "allow", "test.allow": "deny",
                                         "test.operator": "deny"},
                         offline_uuid("Conflict"): {"test.deny": "deny",
                                                    "test.operator": "allow"},
                     })
            run_case(server, data_root, root, module, "uuid-restart", None, evidence,
                     config_key="uuid-overrides", prepare=False)
            run_case(server, data_root, root, module, "malformed-uuid-rejected", None, evidence,
                     permission_players={
                         "Builder": {"test.deny": "allow"},
                         "g" + offline_uuid("Builder")[1:]: {"test.deny": "allow"},
                     })
        evidence["status"] = "passed"
        write_evidence(evidence_path, evidence)
        print("PASS: native defaults, name/UUID overrides, precedence, live identity cleanup, "
              "restart persistence, malformed-file rejection and ops.json command gating")
        return 0
    except BaseException as error:
        evidence["status"] = "failed"
        evidence["failure"] = repr(error)
        write_evidence(evidence_path, evidence)
        raise


if __name__ == "__main__":
    raise SystemExit(main())
