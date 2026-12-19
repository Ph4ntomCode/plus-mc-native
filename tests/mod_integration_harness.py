#!/usr/bin/env python3
"""Simulated-player integration harness for the native mod SDK.

Builds the sample pure-Rust server mod (`examples/rust-greeter`) and the
sample pure-C++ server mod (`sdk/template`) through `plusmc-mod build`, loads
both into one real server, and proves their callbacks work:

  A. One probe player joins: both mods' join events run, the Rust macro
     tick/command and the C++ template command and scheduled task run.
  B. `bench/botnet.py --stationary` joins a simulated-player population: every
     bot reaches play, both mods log the simulated players' join events, and
     the Rust repeating tick heartbeat keeps advancing during the load.
  C. After the load a fresh player still gets both mods' command replies, and
     the server shuts down cleanly with every mod disabled/unloaded.

Skips (exit 77) when `data/vanilla` or the build tools are absent.

Run: mod_integration_harness.py <plusmc-mod> <plusmc> <repo> [--bots N] [--seconds S]
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import plugin_test  # noqa: E402


def host_os():
    if sys.platform.startswith("win"):
        return "windows"
    if sys.platform == "darwin":
        return "macos"
    return "linux"


def module_extension():
    return {"windows": ".dll", "macos": ".dylib", "linux": ".so"}[host_os()]


def run(arguments, timeout=300, expect=0):
    result = subprocess.run([str(argument) for argument in arguments],
                            capture_output=True, text=True, timeout=timeout)
    if expect is not None and result.returncode != expect:
        raise AssertionError(
            f"command exited {result.returncode}, expected {expect}: {result.args}\n"
            f"stdout:\n{result.stdout[-3000:]}\nstderr:\n{result.stderr[-3000:]}")
    return result


def count_in_log(path, needle):
    return plugin_test.read_log(str(path)).count(needle)


def wait_for_log_count(path, needle, minimum, timeout=plugin_test.STEP_TIMEOUT):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if count_in_log(path, needle) >= minimum:
            return count_in_log(path, needle)
        time.sleep(0.1)
    raise AssertionError(
        f"'{needle}' count never reached {minimum} in {timeout:.1f}s: "
        f"{plugin_test.read_log(str(path))[-1200:]}")


def build_sample_mods(cli, repo, root):
    """Build both sample mods with the CLI and install them in one plugin dir."""
    rust_out = root / "rust-out"
    run([cli, "build", repo / "examples" / "rust-greeter",
         "--targets", "host", "--out", rust_out])
    cpp_source = root / "cpp-template"
    shutil.copytree(repo / "sdk" / "template", cpp_source)
    cpp_out = root / "cpp-out"
    run([cli, "build", cpp_source, "--targets", "host", "--out", cpp_out])

    platform_name = host_os()
    rust_mod = rust_out / platform_name / "rust-greeter"
    cpp_mod = cpp_out / platform_name / "native-hello"
    assert (rust_mod / "+mc-plugin.toml").is_file(), list(rust_mod.iterdir())
    assert (cpu_manifest := cpp_mod / "+mc-plugin.toml").is_file(), list(cpp_mod.iterdir())
    assert (rust_mod / ("rust-greeter" + module_extension())).is_file(), \
        list(rust_mod.iterdir())
    assert any(path.suffix in (".so", ".dylib", ".dll") for path in cpp_mod.iterdir()), \
        list(cpp_mod.iterdir())
    assert "native-hello" in cpu_manifest.read_text(encoding="utf-8")

    plugins = root / "plugins"
    plugins.mkdir()
    shutil.copytree(rust_mod, plugins / "rust-greeter")
    shutil.copytree(cpp_mod, plugins / "native-hello")
    return plugins


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("cli", type=Path)
    parser.add_argument("server", type=Path)
    parser.add_argument("repo", type=Path)
    parser.add_argument("--bots", type=int, default=12)
    parser.add_argument("--seconds", type=float, default=3.0)
    args = parser.parse_args()
    cli = args.cli.resolve()
    server = args.server.resolve()
    repo = args.repo.resolve()

    data_root = repo / "data" / "vanilla"
    if not data_root.is_dir():
        print(f"SKIP: Minecraft data root is missing: {data_root}", flush=True)
        return 77
    for tool in ("cargo", "rustc", "cmake"):
        if shutil.which(tool) is None:
            print(f"SKIP: {tool} is not installed", flush=True)
            return 77
    if not any(shutil.which(compiler) for compiler in ("c++", "g++", "clang++")):
        print("SKIP: no C++ compiler is installed", flush=True)
        return 77

    botnet_script = repo / "bench" / "botnet.py"
    with tempfile.TemporaryDirectory(prefix="plusmc-mod-harness-") as temporary:
        root = Path(temporary)
        plugins = build_sample_mods(cli, repo, root)
        print("[build] built and staged rust-greeter + native-hello", flush=True)

        config = root / "config"
        config.mkdir()
        (config / "eula.txt").write_text("eula=true\n", encoding="utf-8")
        log = root / "server.log"
        env = dict(os.environ)
        env.update(PLUSMC_DAY_CYCLE="0", PLUSMC_AUTOSAVE_SECS="0",
                   PLUSMC_SURVIVAL_CLOCK="packet", PLUSMC_MOB_SPAWNING="0",
                   PLUSMC_KEEPALIVE_MS="1200", PLUSMC_KEEPALIVE_TIMEOUT_MS="4000")
        process = bot = None
        try:
            process, port = plugin_test.start(
                str(server), str(data_root),
                ["--plugins", str(plugins), "--config-dir", str(config), "--accept-eula"],
                str(log), env)
            for marker in ("plugins: enabled rust-greeter", "plugins: enabled native-hello",
                           "rust-greeter loaded", "native SDK template loaded",
                           "rust-greeter enabled"):
                plugin_test.wait_for_log(str(log), marker)
            print("[boot] server loaded and enabled the built Rust and C++ mods", flush=True)

            # A. One probe player exercises both mods' commands, events and ticks.
            bot = plugin_test.Bot("HarnessBot", port)
            bot.join()
            plugin_test.wait_for_log(str(log), "rust-greeter join: HarnessBot")
            plugin_test.wait_for_log(str(log), "native SDK join: HarnessBot")
            plugin_test.wait_for_log(str(log), "rust-greeter first tick")
            plugin_test.wait_for_log(str(log), "native SDK scheduled tick")
            plugin_test.wait_for_chat(bot, lambda line: "Hello from Rust, HarnessBot!" in line,
                                      command="/rustgreet", what="rust-greeter command reply")
            plugin_test.wait_for_chat(bot, lambda line: "Hello from a native mod" in line,
                                      command="/nativehello", what="C++ template command reply")
            plugin_test.wait_for_log(str(log), "rust-greeter command from HarnessBot")
            plugin_test.wait_for_log(str(log), "rust-greeter heartbeat at tick")
            bot.close()
            bot = None
            print("[A] probe player crossed both mods' commands, join events and tick callbacks",
                  flush=True)

            # B. Simulated-player load through the cheap bot driver.
            heartbeats_before = count_in_log(log, "rust-greeter heartbeat at tick")
            record_path = root / "botnet.json"
            run([sys.executable, botnet_script, str(port), "--bots", str(args.bots),
                 "--seconds", str(args.seconds), "--stationary",
                 "--json", str(record_path), "--quiet"], timeout=180)
            record = json.loads(record_path.read_text(encoding="utf-8"))
            assert record["joined"] == args.bots, record
            assert not record["failures"], record["failures"]
            window = record["windows"][0]
            served = window["after"]["packets_received"] - window["before"]["packets_received"]
            assert served > 0, window
            for index in (0, args.bots - 1):
                plugin_test.wait_for_log(str(log), f"rust-greeter join: B{index}")
                plugin_test.wait_for_log(str(log), f"native SDK join: B{index}")
            heartbeats_after = wait_for_log_count(
                log, "rust-greeter heartbeat at tick", heartbeats_before + 1)
            print(f"[B] {args.bots} simulated players joined; both mods logged their join events; "
                  f"Rust tick heartbeat advanced {heartbeats_before} -> {heartbeats_after}; "
                  f"{served} clientbound packets served", flush=True)

            # C. The server and both mods still answer after the load.
            bot = plugin_test.Bot("AfterLoad", port)
            bot.join()
            plugin_test.wait_for_log(str(log), "rust-greeter join: AfterLoad")
            plugin_test.wait_for_log(str(log), "native SDK join: AfterLoad")
            plugin_test.wait_for_chat(bot, lambda line: "Hello from Rust, AfterLoad!" in line,
                                      command="/rustgreet", what="post-load rust-greeter reply")
            plugin_test.wait_for_chat(bot, lambda line: "Hello from a native mod" in line,
                                      command="/nativehello", what="post-load C++ reply")
            bot.close()
            bot = None
            code, content = plugin_test.stop(process, str(log))
            process = None
            assert code == 0, content[-3000:]
            for marker in ("rust-greeter disabled", "rust-greeter unloaded",
                           "native SDK template disabled"):
                assert marker in content, f"missing shutdown log {marker!r}: {content[-2000:]}"
            assert "plugins: failed" not in content, content[-2000:]
            print("[C] mods answered after the load and shut down cleanly", flush=True)
        finally:
            if bot is not None:
                bot.close()
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)

    print(f"PASS mod integration harness: built Rust and C++ mods, 1 probe + {args.bots} "
          "simulated players, clean shutdown")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
