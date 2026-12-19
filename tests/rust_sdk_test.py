#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify the Rust native mod SDK, ABI layouts, samples and live server load.

Run: tests/rust_sdk_test.py <plusmc-server> <repo-root>
"""
import argparse
import ctypes
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import plugin_test  # noqa: E402

ORACLE_SOURCE = r'''
#include "pluginapi/plugin.h"
#include "plusmc/generated/client_abi.h"
#include <cstddef>
#include <cstdio>
#define S(T) std::printf("sizeof %s %zu\n", #T, sizeof(T))
#define O(T,F) std::printf("offsetof %s %s %zu\n", #T, #F, offsetof(T,F))
int main(){
  S(pmc_command_suggestion_request); S(pmc_command_suggestion_list); S(pmc_event); S(pmc_command); S(pmc_command_node); S(pmc_command_tree); S(pmc_player); S(pmc_entity); S(pmc_item); S(pmc_item_enchantment); S(pmc_item_stack); S(pmc_host_api); S(pmc_plugin);
  O(pmc_event, block_x); O(pmc_event, block); O(pmc_event, block_id); O(pmc_event, item); O(pmc_event, entity_id); O(pmc_event, entity_type); O(pmc_event, entity_x); O(pmc_event, killer_name); O(pmc_event, damage_type); O(pmc_event, damage_amount); O(pmc_event, damage_direct_entity_id);
  O(pmc_player, name); O(pmc_player, x); O(pmc_player, gamemode); O(pmc_player, entity_id); O(pmc_player, vx);
  O(pmc_entity, type_id); O(pmc_entity, type); O(pmc_entity, name); O(pmc_entity, x); O(pmc_entity, health); O(pmc_entity, age); O(pmc_entity, vx); O(pmc_entity, yaw); O(pmc_entity, pitch);
  O(pmc_host_api, log); O(pmc_host_api, on); O(pmc_host_api, server_version); O(pmc_host_api, player_get); O(pmc_host_api, entities); O(pmc_host_api, data_dir); O(pmc_host_api, schedule_async); O(pmc_host_api, command_level); O(pmc_host_api, world_time); O(pmc_host_api, player_count); O(pmc_host_api, permission_register); O(pmc_host_api, command_tree); O(pmc_host_api, inventory_stack_get); O(pmc_host_api, inventory_stack_status);
  O(pmc_plugin, name); O(pmc_plugin, on_load); O(pmc_plugin, on_unload);
  S(pmc_client_event); S(pmc_client_api); S(pmc_client_module);
  O(pmc_client_event, player); O(pmc_client_event, frame); O(pmc_client_api, log); O(pmc_client_api, frame_rect); O(pmc_client_api, frame_text); O(pmc_client_module, on_load); O(pmc_client_module, on_unload);
  std::printf("const PMC_PLUGIN_ABI_VERSION %u\n", PMC_PLUGIN_ABI_VERSION);
  std::printf("const PMC_CLIENT_ABI_VERSION %u\n", PMC_CLIENT_ABI_VERSION);
  return 0;
}
'''


def checked(arguments, cwd=None, env=None, timeout=240):
    result = subprocess.run(
        [str(a) for a in arguments],
        cwd=None if cwd is None else str(cwd),
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if result.returncode:
        raise AssertionError(
            f"{arguments!r} failed ({result.returncode}):\n{result.stdout}{result.stderr}"
        )
    return result


def check_layout_against_c_header(repo, root):
    oracle = root / "layout_oracle.cpp"
    oracle.write_text(ORACLE_SOURCE, encoding="utf-8")
    binary = root / "layout_oracle"
    compiler = os.environ.get("CXX", "c++")
    checked([
        compiler, "-std=c++20", "-I", repo / "src", "-I", repo / "sdk/include",
        oracle, "-o", binary,
    ])
    cpp = checked([binary]).stdout
    rust = checked(
        ["cargo", "test", "--offline", "--manifest-path", repo / "sdk/rust/Cargo.toml",
         "--target-dir", root / "layout-target", "--test", "layout", "--", "--nocapture"],
        cwd=repo,
    ).stdout
    cpp_lines = [
        line for line in cpp.splitlines() if line.startswith(("sizeof ", "offsetof ", "const "))
    ]
    rust_lines = []
    for line in rust.splitlines():
        line = line.strip()
        if line.startswith(("sizeof ", "offsetof ", "const ")):
            line = line.replace("sizeof sa::", "sizeof ").replace("sizeof ca::", "sizeof ")
            line = line.replace("offsetof sa::", "offsetof ").replace("offsetof ca::", "offsetof ")
            rust_lines.append(line)
    assert cpp_lines == rust_lines, (
        "Rust ABI layout differs from the C headers:\n"
        f"C++:\n{chr(10).join(cpp_lines)}\nRust:\n{chr(10).join(rust_lines)}"
    )
    assert len(rust_lines) >= 60, f"layout oracle produced too few rows: {len(rust_lines)}"
    print(f"[ok] Rust ABI 1 layout matches C/C++ headers ({len(rust_lines)} size/offset rows)")


def run_cargo_checks(repo, target_dir):
    result = checked(
        ["cargo", "test", "--offline", "--manifest-path", repo / "sdk/rust/Cargo.toml",
         "--target-dir", target_dir, "--workspace"],
        cwd=repo,
    )
    if "test result: FAILED" in result.stdout:
        raise AssertionError(result.stdout + result.stderr)
    print("[ok] Rust SDK and macro crate tests pass offline")


def check_no_platform_imports(repo):
    forbidden = re.compile(
        r"(std::os::|windows::|winapi::|libc::|dlopen|dlsym|LoadLibrary|GetProcAddress|#include\s*[<\"](windows\.h|dlfcn\.h))"
    )
    roots = [
        repo / "sdk/rust/plusmc/src",
        repo / "sdk/rust/plusmc-macros/src",
        repo / "examples/client-rust/src",
        repo / "examples/rust-greeter/src",
    ]
    for directory in roots:
        for path in directory.rglob("*.rs"):
            text = path.read_text(encoding="utf-8")
            match = forbidden.search(text)
            assert match is None, f"{path}: forbidden platform import/call {match.group(0)!r}"
    print("[ok] mod-facing Rust SDK and samples contain no OS loader/header dependencies")


def cdylib_path(target_dir, crate_name):
    if sys.platform == "win32":
        candidates = [target_dir / "release" / f"{crate_name}.dll"]
    elif sys.platform == "darwin":
        candidates = [target_dir / "release" / f"lib{crate_name}.dylib"]
    else:
        candidates = [target_dir / "release" / f"lib{crate_name}.so"]
    for path in candidates:
        if path.is_file():
            return path
    raise AssertionError(f"built cdylib missing: {candidates}")


def host_suffix():
    return ".dll" if sys.platform == "win32" else ".dylib" if sys.platform == "darwin" else ".so"


def _check_client_library(lib):
    class ClientModule(ctypes.Structure):
        _fields_ = [
            ("struct_size", ctypes.c_uint32),
            ("abi_version", ctypes.c_uint32),
            ("name", ctypes.c_char_p),
            ("version", ctypes.c_char_p),
            ("on_load", ctypes.c_void_p),
            ("on_enable", ctypes.c_void_p),
            ("on_disable", ctypes.c_void_p),
            ("on_unload", ctypes.c_void_p),
        ]

    entry = lib.pmc_client_mod_entry
    entry.restype = ctypes.c_void_p
    address = entry()
    assert address, "pmc_client_mod_entry returned null"
    module = ctypes.cast(address, ctypes.POINTER(ClientModule)).contents
    assert ctypes.sizeof(ClientModule) == 56
    assert module.struct_size == 56 and module.abi_version == 1
    assert module.name == b"rust-hud" and module.version == b"1.0.0"
    assert module.on_load and module.on_enable and module.on_disable and module.on_unload
    load = ctypes.CFUNCTYPE(
        ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)
    )(module.on_load)
    data = ctypes.c_void_p(1)
    rc = load(None, ctypes.byref(data))
    assert rc == -1, f"null host table should be refused, got {rc}"
    print("[ok] Rust client mod exports the ABI 1 descriptor and refuses a null host")


def inspect_client_library(library):
    lib = ctypes.CDLL(str(library))
    try:
        _check_client_library(lib)
    finally:
        if sys.platform == "win32":
            # ctypes does not unload Windows DLLs on destruction; release the
            # handle so TemporaryDirectory can remove rust_hud.dll.
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel32.FreeLibrary.argtypes = [ctypes.c_void_p]
            kernel32.FreeLibrary.restype = ctypes.c_int
            if not kernel32.FreeLibrary(ctypes.c_void_p(lib._handle)):
                raise ctypes.WinError(ctypes.get_last_error())


def verify_live_server(server, repo, server_library, root):
    data_root = repo / "data/vanilla"
    if not data_root.is_dir():
        print(f"SKIP: Minecraft data root is missing: {data_root}", flush=True)
        return 77
    plugins = root / "plugins"
    mod = plugins / "rust-greeter"
    mod.mkdir(parents=True)
    shutil.copyfile(repo / "examples/rust-greeter/+mc-plugin.toml", mod / "+mc-plugin.toml")
    shutil.copyfile(server_library, mod / f"rust-greeter{host_suffix()}")
    config = root / "config"
    config.mkdir()
    (config / "eula.txt").write_text("eula=true\n", encoding="utf-8")
    log = root / "server.log"
    process = bot = None
    try:
        process, port = plugin_test.start(
            str(server), str(data_root),
            ["--plugins", str(plugins), "--config-dir", str(config), "--accept-eula"],
            str(log),
            {"PLUSMC_DAY_CYCLE": "0", "PLUSMC_AUTOSAVE_SECS": "0"},
        )
        plugin_test.wait_for_log(str(log), "rust-greeter loaded")
        plugin_test.wait_for_log(str(log), "rust-greeter enabled")
        bot = plugin_test.Bot("RustBot", port)
        bot.join()
        plugin_test.wait_for_log(str(log), "rust-greeter join: RustBot")
        plugin_test.wait_for_log(str(log), "rust-greeter first tick")
        reply = plugin_test.wait_for_chat(
            bot,
            lambda line: "Hello from Rust, RustBot!" in line,
            command="/rustgreet",
            what="rust-greeter command reply",
        )
        plugin_test.wait_for_log(str(log), "rust-greeter command from RustBot")
        plugin_test.wait_for_log(str(log), "rust-greeter heartbeat at tick")
        bot.close()
        bot = None
        code, content = plugin_test.stop(process, str(log))
        process = None
        assert code == 0, content[-3000:]
        for marker in ("rust-greeter disabled", "rust-greeter unloaded"):
            assert marker in content, f"missing shutdown log {marker!r}: {content[-2000:]}"
        print(
            "[ok] live server loaded Rust plugin, ran on_tick/join/schedule, "
            "answered /rustgreet and shut down cleanly"
        )
        print(f"     reply lines: {reply[-3:]}")
        return 0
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server", type=Path)
    parser.add_argument("repo", type=Path, nargs="?", default=HERE.parent)
    args = parser.parse_args()
    repo = args.repo.resolve()
    server = args.server.resolve()
    if not server.is_file():
        raise SystemExit(f"server binary not found: {server}")

    with tempfile.TemporaryDirectory(prefix="plusmc-rust-sdk-") as temporary:
        root = Path(temporary)
        check_layout_against_c_header(repo, root)
        run_cargo_checks(repo, root / "workspace-target")
        check_no_platform_imports(repo)

        client_target = root / "client-target"
        server_target = root / "server-target"
        checked(
            ["cargo", "build", "--offline", "--release", "--manifest-path",
             repo / "examples/client-rust/Cargo.toml", "--target-dir", client_target],
            cwd=repo,
        )
        client_library = cdylib_path(client_target, "rust_hud")
        inspect_client_library(client_library)
        print(f"[ok] Rust client sample built: {client_library}")

        checked(
            ["cargo", "build", "--offline", "--release", "--manifest-path",
             repo / "examples/rust-greeter/Cargo.toml", "--target-dir", server_target],
            cwd=repo,
        )
        server_library = cdylib_path(server_target, "rust_greeter")
        print(f"[ok] Rust server sample built: {server_library}")
        result = verify_live_server(server, repo, server_library, root)
        if result != 0:
            return result
    print("PASS: Rust native mod SDK, ABI layout, macros and live plugin verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
