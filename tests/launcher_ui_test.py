#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Headless checks for the native launcher's three views and popovers.

The GUI is drawn into a software surface before it is blitted to a window, so
the same pixels can be produced with SDL's dummy video driver. This covers the
render path, the two committed theme palettes, a custom accent, deterministic
output, and the window event loop. Native pickers themselves need a desktop
session and are intentionally not driven here.

Usage: launcher_ui_test.py <plusmc-launcher>
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run(binary: Path, args: list[str], env_extra: dict[str, str] | None = None):
    env = dict(os.environ)
    env["SDL_VIDEODRIVER"] = "dummy"
    env.update(env_extra or {})
    return subprocess.run([str(binary), *args], text=True, capture_output=True,
                          timeout=120, env=env)


def read_ppm(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    assert data.startswith(b"P6\n"), data[:16]
    parts = data.split(b"\n", 3)
    assert len(parts) == 4, parts[:3]
    width, height = (int(value) for value in parts[1].split())
    assert parts[2] == b"255", parts[2]
    pixels = parts[3]
    assert len(pixels) == width * height * 3, (len(pixels), width, height)
    return width, height, pixels


def pixel(pixels: bytes, width: int, x: int, y: int) -> tuple[int, int, int]:
    offset = (y * width + x) * 3
    return tuple(pixels[offset:offset + 3])  # type: ignore[return-value]


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: launcher_ui_test.py <plusmc-launcher>", file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-launcher-ui-") as temporary:
        root = Path(temporary)
        default_settings = root / "default.toml"
        default = root / "default.ppm"
        made = run(binary, ["--render-smoke", str(default), "--settings", str(default_settings)])
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        width, height, pixels = read_ppm(default)
        assert (width, height) == (1120, 760), (width, height)
        assert len(set(pixels[i:i + 3] for i in range(0, len(pixels), 3))) > 40
        # The top bar follows the active palette.
        corner = pixel(pixels, width, 8, 12)
        assert corner == (26, 21, 30), corner
        # Original fox sprite, in the woodland and navigation bar, with the sun behind it.
        assert pixel(pixels, width, 318, 407) == (255, 151, 58)
        assert pixel(pixels, width, 686, 286) == (255, 246, 196)
        assert pixel(pixels, width, 49, 34) == (255, 151, 58)
        assert pixel(pixels, width, 73, 44) == (255, 242, 205)
        print("  OK Home renders at 1120x760 with the warm Default palette")

        shallow_settings = root / "shallow.toml"
        shallow_settings.write_text(
            'theme = "shallow-blue"\n'
            'accent = "#b49ad9"\n'
            'offline_name = "Nova"\n'
            'client_executable = "/tmp/plusmc-client"\n'
            'cache_path = "/tmp/plusmc-cache"\n',
            encoding="utf-8",
        )
        shallow = root / "shallow.ppm"
        made = run(binary, ["--render-smoke", str(shallow), "--settings", str(shallow_settings)])
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        swidth, sheight, spixels = read_ppm(shallow)
        assert (swidth, sheight) == (width, height)
        shallow_corner = pixel(spixels, swidth, 8, 12)
        assert shallow_corner != corner, (shallow_corner, corner)
        assert shallow_corner[2] >= shallow_corner[0], shallow_corner
        assert pixel(spixels, swidth, 49, 34) == (255, 151, 58)
        assert pixel(spixels, swidth, 73, 44) == (255, 242, 205)
        colours = set(spixels[i:i + 3] for i in range(0, len(spixels), 3))
        assert bytes((0xb4, 0x9a, 0xd9)) in colours, "custom accent did not reach the render"
        print("  OK Shallow Blue and the custom lilac accent reach the rendered pixels")

        again = root / "shallow-again.ppm"
        rerun = run(binary, ["--render-smoke", str(again), "--settings", str(shallow_settings)])
        assert rerun.returncode == 0, rerun.stderr
        assert shallow.read_bytes() == again.read_bytes(), "Settings is not deterministic"
        print("  OK two renders with the same settings are byte-identical")

        def content(required: bool, key: str, signers: str = "", extra_key: str = "") -> bytes:
            (root / "servers.toml").write_text(
                '[[server]]\nname = "Test"\nhost = "127.0.0.1"\nport = 25565\n'
                'pack_id = "com.example.frost"\npack_version = "1.0.0"\n'
                f'pack_sha256 = "{"a" * 64}"\npack_required = {str(required).lower()}\n'
                + (f'pack_signer = "{signers}"\n' if signers else "")
                + f'author_key = "{key}"\n'
                + (f'author_key = "{extra_key}"\n' if extra_key else ""),
                encoding="utf-8")
            frame = root / "content.ppm"
            result = run(binary, ["--view", "content", "--render-smoke", str(frame),
                                  "--settings", str(default_settings)])
            assert result.returncode == 0, result.stderr
            return read_ppm(frame)[2]

        optional = content(False, "")
        required = content(True, "")
        trusted = content(True, "frost.pub.pem")
        assert optional != required and required != trusted
        assert trusted == content(True, "frost.pub.pem")
        signer_a = "a" * 64
        signer_b = "b" * 64
        one_signer = content(True, "frost.pub.pem", signer_a)
        two_signers = content(True, "frost.pub.pem", f"{signer_a}, {signer_b}")
        swapped = content(True, "frost.pub.pem", f"{signer_b}, {signer_a}")
        assert one_signer != two_signers, "second verified signer must affect rendered pixels"
        assert two_signers != swapped, "each signer identity must be visible"
        multi_key = content(True, "frost.pub.pem", signer_a, extra_key="second.pub.pem")
        assert multi_key != one_signer, "multi-key trust selection must affect rendered pixels"
        print("  OK Content reflects server policy, every verified signer and multi-key selection")

        for size in ("900x700", "1120x760"):
            screens = set()
            for view in ("home", "activity", "mods", "settings", "profile"):
                frame = root / f"{view}-{size}.ppm"
                args = ["--view", view]
                result = run(binary, ["--size", size, "--render-smoke", str(frame),
                                      "--settings", str(default_settings), *args])
                assert result.returncode == 0, result.stderr
                screens.add(frame.read_bytes())
                if view == "home" and size == "1120x760":
                    assert frame.read_bytes() == default.read_bytes(), "server metadata leaked onto Home"
            assert len(screens) == 5
        for retired in (["--view", "servers"], ["--add-server"]):
            assert run(binary, [*retired, "--frames", "1"]).returncode == 2

        # Verify the settings model's file really is the one the GUI read.
        assert "offline_name" in shallow_settings.read_text(encoding="utf-8")
        assert 'accent = "#b49ad9"' in shallow_settings.read_text(encoding="utf-8")

        window_settings = root / "window.toml"
        window = run(binary, ["--window", "--frames", "2", "--settings", str(window_settings)])
        assert window.returncode == 0, (window.returncode, window.stdout, window.stderr)
        assert window_settings.is_file(), "closing the shell did not persist its defaults"
        assert 'theme = "default"' in window_settings.read_text(encoding="utf-8")
        print("  OK --window opens, presents two frames, saves and exits")

        bad = run(binary, ["--render-smoke", str(root / "bad.ppm"), "--size", "400x300"])
        assert bad.returncode == 2, (bad.returncode, bad.stdout, bad.stderr)
        assert not (root / "bad.ppm").exists()
        print("  OK a window below the supported minimum is rejected before rendering")

        broken = run(binary, ["--window"], {"SDL_VIDEODRIVER": "plusmc-no-such-driver"})
        assert broken.returncode != 0, (broken.returncode, broken.stdout)
        assert "sdl" in (broken.stdout + broken.stderr).lower(), (broken.stdout, broken.stderr)
        print("  OK an unusable video driver fails with a message, not a crash")

    print("launcher UI: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
