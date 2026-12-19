#!/usr/bin/env python3
"""Native client mod loader integration test.

Builds the real C++ client mod sample against the public SDK headers, stages it
with its manifest, and runs `plusmc-client --mod-smoke` to exercise the real
loader, host callbacks, scheduler, opaque frame drawing and PPM output. Also
checks that invalid or incompatible mod directories are refused.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from client_ppm import BACKGROUND, CPP_MARKER, OVERLAY, RUST_MARKER, pixel, read_ppm  # noqa: E402


def compile_sample(compiler, root, module, source=None):
    include = root / "sdk" / "include"
    source = source or (root / "examples" / "client-cpp" / "cpp_hud.cpp")
    module.parent.mkdir(parents=True, exist_ok=True)
    compiler_name = Path(compiler).name.lower()
    if compiler_name in ("cl", "cl.exe", "clang-cl", "clang-cl.exe"):
        command = [compiler, "/nologo", "/std:c++20", "/EHsc", "/LD", f"/I{include}",
                   str(source), f"/Fe{module}"]
    else:
        command = [compiler, "-std=c++20", "-Wall", "-Wextra", "-I", str(include), str(source)]
        command += ["-dynamiclib"] if sys.platform == "darwin" else ["-shared", "-fPIC"]
        command += ["-o", str(module)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise AssertionError(f"sample compile failed:\n{result.stdout}{result.stderr}")


def module_name():
    return "cpp-hud.dll" if sys.platform == "win32" else (
        "cpp-hud.dylib" if sys.platform == "darwin" else "cpp-hud.so")


def stage_rust_sample(root, workspace, mods_dir):
    """Build the Rust client sample with Cargo and stage it beside cpp-hud."""
    if shutil.which("cargo") is None:
        print("NOTE: cargo is not installed; combined Rust+C++ client mod check skipped",
              flush=True)
        return False
    target_dir = workspace / "rust-target"
    command = ["cargo", "build", "--release",
               "--manifest-path", str(root / "examples" / "client-rust" / "Cargo.toml"),
               "--target-dir", str(target_dir)]
    result = subprocess.run(command + ["--offline"], capture_output=True, text=True,
                            timeout=300)
    if result.returncode:
        # The first attempt uses only the local Cargo cache, like the rest of
        # the suite. A fresh CI runner has no cached crates, so let Cargo fetch
        # the locked dependencies instead.
        result = subprocess.run(command, capture_output=True, text=True, timeout=300)
    if result.returncode:
        raise AssertionError(f"rust client sample build failed:\n{result.stdout}{result.stderr}")
    release = target_dir / "release"
    if sys.platform == "win32":
        library = release / "rust_hud.dll"
    elif sys.platform == "darwin":
        library = release / "librust_hud.dylib"
    else:
        library = release / "librust_hud.so"
    assert library.is_file(), f"missing Rust cdylib {library}"
    staged = mods_dir / "rust-hud"
    staged.mkdir(parents=True)
    shutil.copy2(library, staged / ("rust-hud" + Path(module_name()).suffix))
    shutil.copy2(root / "examples" / "client-rust" / "+mc-client.toml",
                 staged / "+mc-client.toml")
    return True


def expect_refusal(client, mods_dir, needle):
    env = dict(os.environ)
    env.setdefault("SDL_VIDEODRIVER", "dummy")
    result = subprocess.run([str(client), "--mod-smoke", os.devnull, "--mods", str(mods_dir)],
                            capture_output=True, text=True, timeout=60, env=env)
    assert result.returncode != 0, f"invalid mods were accepted: {mods_dir}: {result.stdout}"
    output = result.stdout + result.stderr
    assert needle in output, f"refusal did not name {needle!r}: {output[-1200:]}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("client", type=Path)
    parser.add_argument("compiler")
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    client = args.client.resolve()
    root = args.root.resolve()
    with tempfile.TemporaryDirectory(prefix="plusmc-client-mods-") as temporary:
        workspace = Path(temporary)
        staged = workspace / "mods" / "cpp-hud"
        staged.mkdir(parents=True)
        module = staged / module_name()
        compile_sample(args.compiler, root, module)
        assert module.is_file() and module.stat().st_size > 0, "sample module missing"
        manifest = (root / "examples" / "client-cpp" / "+mc-client.toml").read_text(encoding="utf-8")
        (staged / "+mc-client.toml").write_text(manifest, encoding="utf-8")

        image = workspace / "mod-smoke.ppm"
        env = dict(os.environ)
        env.setdefault("SDL_VIDEODRIVER", "dummy")
        result = subprocess.run(
            [str(client), "--mod-smoke", str(image), "--mods", str(workspace / "mods"),
             "--name", "ModBot", "--json"],
            capture_output=True, text=True, timeout=60, env=env)
        assert result.returncode == 0, f"client mod smoke failed ({result.returncode}):\n{result.stdout}{result.stderr}"
        summary = json.loads(result.stdout.strip().splitlines()[-1])
        assert summary.get("ok") is True, summary
        assert summary.get("mods_loaded") == 1, summary
        assert summary.get("mod_ticks") == 1, summary
        assert summary.get("mod_frames") == 1, summary
        assert summary.get("width") == 320 and summary.get("height") == 180, summary

        for expected in ("client-mods: [cpp-hud] info: cpp-hud load",
                         "client-mods: [cpp-hud] info: cpp-hud enable",
                         "client-mods: [cpp-hud] info: cpp-hud tick 1",
                         "client-mods: [cpp-hud] info: cpp-hud task",
                         "client-mods: [cpp-hud] info: cpp-hud frame 1",
                         "client-mods: [cpp-hud] info: cpp-hud disable"):
            assert expected in result.stderr, f"missing log {expected!r}:\n{result.stderr}"

        width, height, pixels = read_ppm(image)
        assert (width, height) == (320, 180), (width, height)
        assert pixel(pixels, width, 12, 12) == OVERLAY, pixel(pixels, width, 12, 12)
        assert pixel(pixels, width, 35, 35) == OVERLAY, pixel(pixels, width, 35, 35)
        assert pixel(pixels, width, 11, 11) == BACKGROUND, pixel(pixels, width, 11, 11)
        assert pixel(pixels, width, 36, 36) == BACKGROUND, pixel(pixels, width, 36, 36)
        # The sample writes white text right of the panel; at least one glyph
        # pixel must be white in that region.
        white = any(pixel(pixels, width, x, y) == (255, 255, 255)
                    for y in range(16, 34) for x in range(42, 150))
        assert white, "mod text overlay missing from frame"
        assert pixel(pixels, width, 27, 47) == CPP_MARKER, pixel(pixels, width, 27, 47)
        assert pixel(pixels, width, 15, 47) == BACKGROUND, pixel(pixels, width, 15, 47)

        # Both native SDK samples load together in one client process. The Rust
        # sample has its own manifest, descriptor and macro-driven callbacks;
        # the C++ sample is the one already staged above.
        both_mods = workspace / "mods-both"
        (both_mods / "cpp-hud").mkdir(parents=True)
        shutil.copy2(module, both_mods / "cpp-hud" / module.name)
        shutil.copy2(root / "examples" / "client-cpp" / "+mc-client.toml",
                     both_mods / "cpp-hud" / "+mc-client.toml")
        if stage_rust_sample(root, workspace, both_mods):
            image_both = workspace / "mod-smoke-both.ppm"
            result = subprocess.run(
                [str(client), "--mod-smoke", str(image_both), "--mods", str(both_mods),
                 "--name", "ModBot", "--json"],
                capture_output=True, text=True, timeout=60, env=env)
            assert result.returncode == 0, (
                f"combined client mod smoke failed ({result.returncode}):\n"
                f"{result.stdout}{result.stderr}")
            combined = json.loads(result.stdout.strip().splitlines()[-1])
            assert combined.get("ok") is True, combined
            assert combined.get("mods_loaded") == 2, combined
            assert combined.get("mod_ticks") == 1, combined
            assert combined.get("mod_frames") == 1, combined
            for expected in ("client-mods: [cpp-hud] info: cpp-hud load",
                             "client-mods: [cpp-hud] info: cpp-hud frame 1",
                             "client-mods: [cpp-hud] info: cpp-hud disable",
                             "client-mods: [rust-hud] info: rust-hud loaded",
                             "client-mods: [rust-hud] info: rust-hud enabled",
                             "client-mods: [rust-hud] info: rust-hud tick 1",
                             "client-mods: [rust-hud] info: rust-hud first world frame",
                             "client-mods: [rust-hud] info: rust-hud disabled"):
                assert expected in result.stderr, f"missing combined log {expected!r}:\n{result.stderr}"
            width, height, pixels = read_ppm(image_both)
            assert (width, height) == (320, 180), (width, height)
            assert pixel(pixels, width, 12, 12) == OVERLAY, pixel(pixels, width, 12, 12)
            assert pixel(pixels, width, 35, 35) == OVERLAY, pixel(pixels, width, 35, 35)
            white = any(pixel(pixels, width, x, y) == (255, 255, 255)
                        for y in range(16, 34) for x in range(40, 150))
            assert white, "combined Rust+C++ mod text overlay missing from frame"
            assert pixel(pixels, width, 15, 47) == RUST_MARKER, pixel(pixels, width, 15, 47)
            assert pixel(pixels, width, 27, 47) == CPP_MARKER, pixel(pixels, width, 27, 47)
            print("[ok] Rust and C++ client mods loaded together through the native loader")

        # A manifest using TOML literal (single-quoted) strings is accepted the
        # same way the build CLI accepts it.
        single = workspace / "single-quoted"
        target = single / "cpp-hud"
        target.mkdir(parents=True)
        shutil.copy2(module, target / module.name)
        (target / "+mc-client.toml").write_text(manifest.replace('"', "'"), encoding="utf-8")
        image_single = workspace / "mod-smoke-single.ppm"
        result = subprocess.run(
            [str(client), "--mod-smoke", str(image_single), "--mods", str(single),
             "--name", "ModBot", "--json"],
            capture_output=True, text=True, timeout=60, env=env)
        assert result.returncode == 0, f"single-quoted manifest refused:\n{result.stdout}{result.stderr}"
        assert json.loads(result.stdout.strip().splitlines()[-1]).get("mods_loaded") == 1

        # Invalid manifests and missing modules must be refused.
        missing_manifest = workspace / "bad-missing"
        (missing_manifest / "empty-mod").mkdir(parents=True)
        expect_refusal(client, missing_manifest, "missing +mc-client.toml")

        wrong_api = workspace / "bad-api"
        target = wrong_api / "cpp-hud"
        target.mkdir(parents=True)
        shutil.copy2(module, target / module.name)
        (target / "+mc-client.toml").write_text(
            manifest.replace("api = 1", "api = 2"), encoding="utf-8")
        expect_refusal(client, wrong_api, "api 2 is not supported")

        wrong_kind = workspace / "bad-kind"
        target = wrong_kind / "cpp-hud"
        target.mkdir(parents=True)
        shutil.copy2(module, target / module.name)
        (target / "+mc-client.toml").write_text(
            manifest.replace('kind = "client"', 'kind = "server"'), encoding="utf-8")
        expect_refusal(client, wrong_kind, 'kind must be "client"')

        missing_library = workspace / "bad-library"
        target = missing_library / "cpp-hud"
        target.mkdir(parents=True)
        (target / "+mc-client.toml").write_text(manifest, encoding="utf-8")
        expect_refusal(client, missing_library, "module library 'cpp-hud' is missing")

        extension_library = workspace / "bad-library-extension"
        target = extension_library / "cpp-hud"
        target.mkdir(parents=True)
        shutil.copy2(module, target / module.name)
        (target / "+mc-client.toml").write_text(
            manifest.replace('library = "cpp-hud"', 'library = "cpp-hud.dylib"'),
            encoding="utf-8")
        expect_refusal(client, extension_library, "plain file stem")

        wrong_abi = workspace / "bad-abi"
        target = wrong_abi / "wrong-abi"
        target.mkdir(parents=True)
        abi_source = workspace / "wrong_abi.cpp"
        abi_source.write_text(
            "#include <plusmc/generated/client_abi.h>\n"
            "static int load(const pmc_client_api*, void**) { return 0; }\n"
            "static void life(void*) {}\n"
            "extern \"C\" PMC_CLIENT_EXPORT const pmc_client_module* pmc_client_mod_entry(void) {\n"
            "  static pmc_client_module m{};\n"
            "  m.struct_size = sizeof(m); m.abi_version = 2;\n"
            "  m.name = \"wrong-abi\"; m.version = \"1.0.0\";\n"
            "  m.on_load = &load; m.on_enable = &life; m.on_disable = &life; m.on_unload = &life;\n"
            "  return &m;\n"
            "}\n", encoding="utf-8")
        compile_sample(args.compiler, root,
                       target / ("wrong-abi" + Path(module_name()).suffix), source=abi_source)
        (target / "+mc-client.toml").write_text(
            manifest.replace("name = \"cpp-hud\"", "name = \"wrong-abi\"")
            .replace("library = \"cpp-hud\"", "library = \"wrong-abi\""),
            encoding="utf-8")
        expect_refusal(client, wrong_abi, "module ABI 2 does not match client ABI 1")

        print("PASS client mod loader: ABI validation, lifecycle, scheduler, logs, opaque frame overlay, refusals")


if __name__ == "__main__":
    main()
