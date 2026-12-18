#!/usr/bin/env python3
"""Exercise signed server-mod gameplay and private data across a real restart."""
from __future__ import annotations

import hashlib
import json
import os
import platform
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import mod_package_test as package_test  # noqa: E402
import plugin_test  # noqa: E402
from native_toolchain import compile_module, compiler_version, module_suffix  # noqa: E402

SOURCE = HERE / "fixtures" / "data_persistence_plugin.cpp"


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> int:
    if len(sys.argv) != 6:
        raise SystemExit("usage: signed_mod_persistence_test.py <plusmc-mod> <plusmc> "
                         "<vanilla-data> <cxx-compiler> <evidence-json>")
    cli, server, data_root, compiler, evidence_path = map(Path, sys.argv[1:])
    cli, server, data_root, compiler = (p.resolve() for p in (cli, server, data_root, compiler))
    evidence_path = evidence_path.resolve()
    evidence = {
        "acceptance": "signed .pmcmod executes live gameplay and preserves plugin data across restart",
        "status": "running",
        "server_sha256": sha256(server),
        "fixture_sha256": sha256(SOURCE),
        "platform": platform.platform(),
        "compiler": compiler_version(compiler),
        "runs": [],
    }
    with tempfile.TemporaryDirectory(prefix="plusmc-signed-mod-persist-") as temporary:
        root = Path(temporary)
        suffix = module_suffix()
        host = package_test.host_target(cli)
        module_path = f"server/{host}/data-persistence{suffix}"
        module = root / ("data-persistence" + suffix)
        evidence["compile_command"] = compile_module(
            compiler, SOURCE, HERE.parent / "src", module)
        private, public = package_test.make_key(cli, root, "publisher")
        plugin_manifest = (
            'name = "data-persistence"\nversion = "1.0.0"\napi = 1\n'
            f'library = "{module_path[:-len(suffix)]}"\nentry = "pmc_plugin_entry"\n'
        ).encode()
        manifest = package_test.manifest_for(
            host, module_path, module.read_bytes(), id="org.plusmc.test.persistence",
            name="Signed persistence fixture", version="1.0.0",
        )
        package = package_test.make_package(
            cli, root, manifest=manifest, module_path=module_path,
            module_bytes=module.read_bytes(), private_key=private,
            extra_entries={"+mc-plugin.toml": plugin_manifest},
            package_name="signed-persistence.pmcmod",
        )
        verification = package_test.verify(cli, package, "--key", public).stdout
        assert "status: ready" in verification and "signature: signed" in verification, verification

        mods = root / "mods"
        mods.mkdir()
        installed_package = mods / package.name
        installed_package.write_bytes(package.read_bytes())
        cache = root / "mod-cache"
        config = root / "config"
        config.mkdir()
        state_file = cache / hashlib.sha256(package.read_bytes()).hexdigest() / "data" / "state.bin"
        env = dict(os.environ)
        env["PLUSMC_AUTOSAVE_SECS"] = "0"

        for phase in ("write", "restart"):
            log_path = root / f"{phase}.log"
            process = bot = None
            try:
                process, port = plugin_test.start(
                    str(server), str(data_root),
                    ["--mods", str(mods), "--mod-key", str(public),
                     "--mods-cache", str(cache), "--config-dir", str(config)],
                    str(log_path), env)
                plugin_test.wait_for_log(log_path, "mods: verified org.plusmc.test.persistence 1.0.0")
                plugin_test.wait_for_log(log_path, "plugins: enabled data-persistence")
                bot = plugin_test.Bot("SignedPersistBot", port)
                bot.join()
                if phase == "write":
                    plugin_test.wait_for_chat(
                        bot, lambda line: "persist: write ok" in line,
                        command="/persist write signed-v1", what="signed plugin write reply")
                    assert state_file.read_bytes() == b"signed-v1", "signed plugin data was not written"
                    evidence["runs"].append({"phase": phase, "assertion": "signed package loaded and wrote private data"})
                else:
                    assert state_file.read_bytes() == b"signed-v1", (
                        "verified package refresh erased plugin-private data across restart")
                    plugin_test.wait_for_chat(
                        bot, lambda line: "persist: value=signed-v1" in line,
                        command="/persist read", what="signed plugin persisted read reply")
                    evidence["runs"].append({"phase": phase, "assertion": "same signed package retained and read data after restart"})
                bot.close()
                bot = None
                code, log = plugin_test.stop(process, str(log_path))
                process = None
                assert code == 0, f"{phase} server exited {code}: {log[-2000:]}"
            except BaseException as error:
                if bot is not None:
                    bot.close()
                if process is not None and process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
                evidence.update(status="failed", failure=repr(error))
                evidence_path.parent.mkdir(parents=True, exist_ok=True)
                evidence_path.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
                raise

        evidence.update(status="passed", package_sha256=sha256(installed_package),
                        persisted_data_sha256=sha256(state_file),
                        known_limits=["One signed package and one local host are exercised.",
                                      "This does not establish independent publisher or cross-platform acceptance."])
        evidence_path.parent.mkdir(parents=True, exist_ok=True)
        evidence_path.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
        print("PASS: signed .pmcmod gameplay and plugin-private data persistence")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
