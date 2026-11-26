#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 14B: the native client's first frame (docs/NATIVE-CLIENT.md §7).

The client renders into a software surface, so the same code produces the same
pixels with or without a display. This test drives that path headless with
SDL's dummy video driver:

  * `--render-smoke` writes a PPM with the requested size and a frame that is
    not a flat colour (sky gradient, sun, ground, HUD bar);
  * two runs produce byte-identical images — the frame is deterministic, not
    clock-driven;
  * the sky at the top of the frame differs from the ground at the bottom and
    from the HUD bar, so the regions really are drawn;
  * `--menu-smoke` writes the 26.3 title screen: a panorama backdrop, the
    wordmark, three main buttons, the centred icon row and the split
    Options/Quit row, at GUI scale 1 (320x240) and scale 2 (854x480), again
    byte-identical across runs;
  * `--menu-screen select-world|multiplayer` writes the game's own list
    screens: blurred panorama, heading, the dark list panel with its two
    separator strips, Select World's empty search field, and the footer grid
    at H-52 / H-28 with the buttons the game enables when nothing is listed;
  * with no prepared cache and no install, a menu run exits non-zero, names
    `--prepare-assets` and writes no image: there is no generated fallback;
  * the window path opens, presents a fixed frame count and exits;
  * a malformed `--size` is rejected before anything is rendered.

Usage: client_window_test.py <plusmc-client>
"""
from __future__ import annotations

import json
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
    # header: magic, "<w> <h>", "255", then binary RGB
    parts = data.split(b"\n", 3)
    assert len(parts) == 4, parts[:3]
    width, height = (int(v) for v in parts[1].split())
    assert parts[2] == b"255", parts[2]
    pixels = parts[3]
    assert len(pixels) == width * height * 3, (len(pixels), width, height)
    return width, height, pixels


def pixel(pixels: bytes, width: int, x: int, y: int) -> tuple[int, int, int]:
    offset = (y * width + x) * 3
    return tuple(pixels[offset:offset + 3])  # type: ignore[return-value]


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: client_window_test.py <plusmc-client>", file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-window-") as temporary:
        root = Path(temporary)
        first = root / "frame.ppm"
        result = run(binary, ["--render-smoke", str(first), "--size", "320x180", "--json"])
        assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
        report = json.loads(result.stdout)
        assert report["ok"] is True and report["width"] == 320 and report["height"] == 180, report
        assert report["driver"] == "dummy", report
        assert report["frames"] == 1, report
        assert report["distinct_colours"] > 8, report
        assert first.is_file(), "no image was written"
        width, height, pixels = read_ppm(first)
        assert (width, height) == (320, 180), (width, height)

        sky = pixel(pixels, width, width // 2, 2)
        # The HUD bar owns the bottom twelfth; sample the ground just above it.
        ground_y = height - height // 12 - 6
        ground = pixel(pixels, width, width // 2, ground_y)
        hud = pixel(pixels, width, 4, height - 4)
        assert sky != ground, (sky, ground)
        assert hud != ground, (hud, ground)
        assert sky[2] > sky[0], sky  # the sky is bluer than it is red
        print("  OK one deterministic frame: sky gradient, ground and HUD actually drawn")

        second = root / "frame-again.ppm"
        again = run(binary, ["--render-smoke", str(second), "--size", "320x180"])
        assert again.returncode == 0, again.stderr
        assert first.read_bytes() == second.read_bytes(), "the frame is not deterministic"
        print("  OK two runs produce byte-identical images")

        # The title screen is the client's real first frame. At 320x240 the GUI
        # scale is 1, so the 26.3 logical geometry maps to pixels directly:
        # wordmark at y=30, main buttons at y=108/132/156, icon row at 180 and
        # the split Options/Quit row at 204. The checks hold whether the art is
        # player's own vanilla textures.
        title = root / "title.ppm"
        made = run(binary, ["--menu-smoke", str(title), "--size", "320x240", "--json"])
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        title_report = json.loads(made.stdout)
        assert title_report["ok"] is True and title_report["distinct_colours"] > 24, title_report
        assert title_report["assets"] == "vanilla", title_report
        assert title_report["assets_source"], title_report
        assert 0.0 <= title_report["panorama_speed"] <= 1.0, title_report
        twidth, theight, tpixels = read_ppm(title)
        assert (twidth, theight) == (320, 240), (twidth, theight)

        def dark(px):
            return max(px) < 64

        def grey(px):
            return max(px) - min(px) < 12 and 0x30 <= px[0] <= 0xD0

        # The wordmark fills its 256x44 footprint (x 109..211 at scale 1):
        # whichever art is in use, its letters are bright.
        wordmark = [tpixels[(y * twidth + x) * 3 + 1]
                    for y in range(30, 74)
                    for x in range(twidth // 2 - 52, twidth // 2 + 52)]
        assert max(wordmark) > 200, max(wordmark)

        # Three 200x20 main buttons at x=60, y=108/132/156. The widget sprites
        # put a dark edge on the rect's own boundary.
        for row in (108, 132, 156):
            assert dark(pixel(tpixels, twidth, 60, row)), row
            # Body just inside the left bevel. The Realms row's right end holds
            # its gem and news badges, so that end is not plain body.
            assert grey(pixel(tpixels, twidth, 70, row + 10)), row

        # 26.3 keeps the plain button sprite for Realms and puts the gem and the
        # news page against its right edge (x 243..257 at scale 1).
        badges = [pixel(tpixels, twidth, x, 166) for x in range(243, 258)]
        assert any(min(px) > 180 for px in badges), badges

        # Icon row: three 20x20 frames at x=126/150/174, y=180, with a glyph in
        # the first one rather than a blank button.
        for icon_x in (126, 150, 174):
            assert dark(pixel(tpixels, twidth, icon_x, 180)), icon_x
        assert pixel(tpixels, twidth, 136, 190) != pixel(tpixels, twidth, 65, 118)

        # The split bottom row: 98-wide Options and Quit with a gap between.
        assert dark(pixel(tpixels, twidth, 60, 204))
        assert dark(pixel(tpixels, twidth, 162, 204))
        assert pixel(tpixels, twidth, 160, 214) != pixel(tpixels, twidth, 65, 214)
        print(f"  OK the 26.3 title geometry, icon row and split row ({title_report['assets']})")

        # 854x480 is GUI scale 2: 427x240 logical, first button top 216, icon
        # row 360, Options 408 — the acceptance numbers from the reference note.
        big = root / "title-854.ppm"
        scaled = run(binary, ["--menu-smoke", str(big), "--size", "854x480"])
        assert scaled.returncode == 0, scaled.stderr
        bw, bh, bp = read_ppm(big)
        assert (bw, bh) == (854, 480), (bw, bh)
        for row in (216, 264, 312):
            assert dark(pixel(bp, bw, 226, row)), row
        assert grey(pixel(bp, bw, 240, 330))
        assert dark(pixel(bp, bw, 358, 360))
        assert dark(pixel(bp, bw, 226, 408))
        assert dark(pixel(bp, bw, 430, 408))
        print("  OK 854x480 renders at GUI scale 2 with the same geometry")

        title_again = root / "title-again.ppm"
        rerun = run(binary, ["--menu-smoke", str(title_again), "--size", "320x240"])
        assert rerun.returncode == 0, rerun.stderr
        assert title.read_bytes() == title_again.read_bytes(), \
            "the title screen is not deterministic"
        print("  OK the title screen is byte-identical across runs")

        # No generated fallback exists: with no cache and no install, a menu run
        # must refuse rather than draw substitute art, and must not write an image.
        empty_install = root / "no-install"
        empty_install.mkdir()
        refused = root / "refused.ppm"
        denied = run(binary, ["--menu-smoke", str(refused), "--cache",
                              str(root / "empty-cache"), "--size", "320x240", "--json"],
                     {"PLUSMC_MINECRAFT_DIR": str(empty_install)})
        assert denied.returncode != 0, (denied.returncode, denied.stdout)
        denial = json.loads(denied.stdout)
        assert denial["ok"] is False, denial
        assert "prepare-assets" in denial["error"], denial
        assert not refused.exists(), "a refused menu run wrote an image"
        print("  OK no assets: the menu refuses and writes no generated art")

        # Select World and Multiplayer are the game's own HeaderAndFooterLayout
        # screens (docs/VANILLA_CLIENT_UI.md 4.1): the same blurred, dimmed
        # panorama, a heading over the search field, and the footer grid at
        # H-52 / H-28. At 854x480 (scale 2, 427x240 logical, cx=213) the first
        # footer row starts 376 px down. The disabled sprite's body is about 45
        # and the plain one about 112, so a sampled body says which state the
        # game's own enabled rules put each button in.
        for screen, samples in (
            ("select-world", [(128, 386, False), (444, 386, True), (602, 434, True)]),
            ("multiplayer", [(218, 386, False), (426, 386, True), (634, 386, True),
                             (192, 434, False), (348, 434, False), (504, 434, True),
                             (660, 434, True)]),
        ):
            shot = root / f"{screen}.ppm"
            made = run(binary, ["--menu-smoke", str(shot), "--menu-screen", screen,
                                "--size", "854x480", "--json"])
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            report = json.loads(made.stdout)
            assert report["ok"] is True and report["distinct_colours"] > 1000, report
            swidth, sheight, spixels = read_ppm(shot)
            assert (swidth, sheight) == (854, 480), (swidth, sheight)
            for x, y, enabled in samples:
                value = pixel(spixels, swidth, x, y)[0]
                assert (value > 90) == enabled, (screen, x, y, value)
            # The content rect (below the header, above the footer) is covered by
            # 26.3's black alpha-112 list panel, and its top edge carries the
            # white-then-black separator pair.
            assert max(pixel(spixels, swidth, 8, 200)) < 96, \
                (screen, pixel(spixels, swidth, 8, 200))
            light, dark_row = (94, 96) if screen == "select-world" else (62, 64)
            light_value = pixel(spixels, swidth, 8, light)[0]
            dark_value = pixel(spixels, swidth, 8, dark_row)[0]
            assert light_value > dark_value + 12, (screen, light_value, dark_value)
            again_shot = root / f"{screen}-again.ppm"
            rerun = run(binary, ["--menu-smoke", str(again_shot), "--menu-screen", screen,
                                 "--size", "854x480"])
            assert rerun.returncode == 0, rerun.stderr
            assert shot.read_bytes() == again_shot.read_bytes(), \
                f"{screen} is not deterministic"
            print(f"  OK {screen} draws its 26.3 footer grid, byte-identical across runs")

        # The window path itself runs under the dummy driver (it creates a real
        # window object and blits into it), so the display-free CI can cover it.
        window = run(binary, ["--window", "--frames", "2"])
        assert window.returncode == 0, (window.returncode, window.stdout, window.stderr)
        assert "960x540" in window.stdout and "dummy" in window.stdout, window.stdout
        print("  OK --window opens, presents two frames and exits")

        # A video driver that does not exist must fail with a message, not crash.
        broken = run(binary, ["--window", "--frames", "1"],
                     {"SDL_VIDEODRIVER": "plusmc-no-such-driver"})
        assert broken.returncode != 0, (broken.returncode, broken.stdout)
        assert "sdl" in (broken.stdout + broken.stderr).lower(), \
            (broken.stdout, broken.stderr)
        print("  OK an unusable video driver fails with a message, not a crash")

        bad = run(binary, ["--render-smoke", str(root / "bad.ppm"), "--size", "10x10"])
        assert bad.returncode == 2, (bad.returncode, bad.stderr)
        assert not (root / "bad.ppm").exists()
        print("  OK a malformed --size is rejected before rendering")

    print("client window: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
