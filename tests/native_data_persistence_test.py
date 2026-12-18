#!/usr/bin/env python3
"""Verify native plugin-owned data survives a real server restart."""

import hashlib
import json
import os
import platform
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import plugin_test  # noqa: E402
import native_toolchain  # noqa: E402

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "fixtures" / "data_persistence_plugin.cpp"
MANIFEST = HERE / "fixtures" / "data_persistence_plugin.toml"


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for part in iter(lambda: stream.read(65536), b""):
            digest.update(part)
    return digest.hexdigest()


def wait_for_reply(bot, expected, command):
    lines = plugin_test.wait_for_chat(
        bot, lambda line: expected in line, command=command,
        what=f"{command} reply")
    assert any(expected in line for line in lines), f"missing {expected!r}: {lines[-12:]}"


def main():
    if len(sys.argv) != 5:
        print("usage: native_data_persistence_test.py <server> <vanilla-data> "
              "<cxx-compiler> <evidence-json>", file=sys.stderr)
        return 2
    server, data_root, compiler, evidence_path = map(Path, sys.argv[1:])
    evidence_path = evidence_path.resolve()
    evidence = {
        "acceptance": "native plugin private data persists across a real server restart",
        "status": "running",
        "server": str(server.resolve()),
        "server_sha256": sha256(server),
        "fixture_source": str(SOURCE.resolve()),
        "fixture_source_sha256": sha256(SOURCE),
        "manifest": str(MANIFEST.resolve()),
        "manifest_sha256": sha256(MANIFEST),
        "compiler": str(compiler.resolve()),
        "platform": platform.platform(),
        "runs": [],
    }

    with tempfile.TemporaryDirectory(prefix="plusmc-native-data-persist-") as temporary:
        root = Path(temporary)
        suffix = native_toolchain.module_suffix()
        module = root / ("data-persistence" + suffix)
        evidence['compile_command'] = native_toolchain.compile_command(
            compiler, SOURCE, HERE.parent / 'src', module)
        try:
            evidence['compiler_version'] = native_toolchain.compiler_version(compiler)
            native_toolchain.compile_module(compiler, SOURCE, HERE.parent / 'src', module)
        except (OSError, RuntimeError) as error:
            evidence.update(status='failed', compile_error=str(error))
            evidence_path.parent.mkdir(parents=True, exist_ok=True)
            evidence_path.write_text(json.dumps(evidence, indent=2) + '\n', encoding='utf-8')
            raise
        evidence['module_sha256'] = sha256(module)

        plugin_dir = root / "plugins" / "data-persistence"
        plugin_dir.mkdir(parents=True)
        shutil.copy2(MANIFEST, plugin_dir / "+mc-plugin.toml")
        shutil.copy2(module, plugin_dir / module.name)
        data_file = plugin_dir / "data" / "state.bin"
        env = dict(os.environ)
        env["PLUSMC_AUTOSAVE_SECS"] = "0"

        for label in ("write", "restart"):
            log_path = root / f"{label}.log"
            process = bot = None
            run = {"label": label, "assertions": []}
            try:
                process, port = plugin_test.start(
                    str(server.resolve()), str(data_root.resolve()),
                    ["--plugins", str(root / "plugins")], str(log_path), env)
                plugin_test.wait_for_log(log_path, "plugins: enabled data-persistence")
                bot = plugin_test.Bot("DataPersistBot", port)
                bot.join()
                if label == "write":
                    wait_for_reply(bot, "persist: write ok", "/persist write durable-v1")
                    assert data_file.read_bytes() == b"durable-v1", \
                        "plugin did not write exact bytes below its private data directory"
                    run["assertions"].append("live command wrote exact bytes below api->data_dir")
                else:
                    assert data_file.read_bytes() == b"durable-v1", \
                        "private data file changed or disappeared between processes"
                    wait_for_reply(bot, "persist: value=durable-v1", "/persist read")
                    run["assertions"].append("fresh plugin instance read prior process data")
                bot.close()
                bot = None
                code, log = plugin_test.stop(process, str(log_path))
                process = None
                assert code == 0, f"{label} server exited {code}: {log[-1500:]}"
                run.update(status="passed", server_exit_code=code,
                           server_log_sha256=sha256(log_path), server_log_tail=log[-3000:])
                evidence["runs"].append(run)
            except BaseException as error:
                if bot is not None:
                    bot.close()
                if process is not None and process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
                run.update(status="failed", failure=repr(error))
                if log_path.exists():
                    run["server_log_sha256"] = sha256(log_path)
                    run["server_log_tail"] = log_path.read_text(
                        encoding="utf-8", errors="replace")[-3000:]
                evidence["runs"].append(run)
                evidence["status"] = "failed"
                evidence_path.parent.mkdir(parents=True, exist_ok=True)
                evidence_path.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
                raise

        evidence.update(
            status="passed",
            plugin_data_file="data-persistence/data/state.bin",
            persisted_sha256=hashlib.sha256(data_file.read_bytes()).hexdigest(),
            known_limits=[
                "One plugin-owned file is tested on the local filesystem.",
                "Concurrent writers, crash consistency, backup/restore, and independent publishers are not tested.",
            ],
        )
        evidence_path.parent.mkdir(parents=True, exist_ok=True)
        evidence_path.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
        print("PASS: plugin-private data was written live and read after server restart")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
