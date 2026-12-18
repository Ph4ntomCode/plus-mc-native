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
  * `--menu-screen language|options|accessibility` writes the new submenus:
    the language list, the Options column and the Accessibility column;
  * a synthetic install with a second language, an extra bitmap font sheet
    and a GNU Unifont zip proves the language list, the extra font sheet and
    unifont glyphs are read from the installed game at runtime;
  * `--menu-input-smoke` drives every title and settings button through the
    real SDL event queue: disabled Realms/Friends do nothing, the language rows
    switch and restore a language, Options and Accessibility cycle and persist
    every setting, both list screens open and cancel, and Quit closes the run;
    the saved client-options.txt is checked and the installed game tree is left
    untouched (resources are read, never copied);
  * with no prepared cache and no install, a menu run exits non-zero, names
    `--prepare-assets` and writes no image: there is no generated fallback;
  * the window path opens, presents a fixed frame count and exits;
  * a malformed `--size` is rejected before anything is rendered.

Usage: client_window_test.py <plusmc-client>
"""
from __future__ import annotations

import hashlib
import io
import json
import os
import subprocess
import sys
import tempfile
import zipfile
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
        from world_mesh_test import make_install
        from asset_atlas_test import MENU_TEXTURES, make_install as make_pattern_install, png, solid
        # Synthetic frame and badge use high-contrast pixels at known coordinates.
        MENU_TEXTURES["gui/sprites/widget/button.png"] = png(200, 20, b"".join(
            bytes([0 if x in (0, 199) or y in (0, 19) else 111] * 3 + [255])
            for y in range(20) for x in range(200)))
        MENU_TEXTURES["gui/sprites/icon/news.png"] = png(16, 16, bytes([240] * 3 + [255]) * 256)
        # The real 26.3 option-widget sprites at their real sizes, with unique
        # colours so the menu tests can tell them apart from the button/text
        # field fallbacks. The loader reads these at runtime from the cache.
        def bordered(width: int, height: int, body: tuple[int, int, int]) -> bytes:
            return png(width, height, b"".join(
                bytes((0, 0, 0, 255) if x in (0, width - 1) or y in (0, height - 1)
                      else (*body, 255))
                for y in range(height) for x in range(width)))
        MENU_TEXTURES["gui/sprites/widget/slider.png"] = bordered(200, 20, (0x40, 0x40, 0x40))
        MENU_TEXTURES["gui/sprites/widget/slider_highlighted.png"] = bordered(
            200, 20, (0x50, 0x50, 0x50))
        MENU_TEXTURES["gui/sprites/widget/slider_handle.png"] = png(
            8, 20, solid(8, 20, (0x90, 0x90, 0x90, 0xFF)))
        MENU_TEXTURES["gui/sprites/widget/slider_handle_highlighted.png"] = png(
            8, 20, solid(8, 20, (0xA0, 0xA0, 0xA0, 0xFF)))
        MENU_TEXTURES["gui/sprites/widget/text_field_highlighted.png"] = bordered(
            200, 20, (0x20, 0x30, 0x40))
        MENU_TEXTURES["gui/sprites/widget/scroller.png"] = png(
            6, 32, solid(6, 32, (0x80, 0x80, 0x80, 0xFF)))
        MENU_TEXTURES["gui/sprites/widget/scroller_background.png"] = png(
            6, 32, solid(6, 32, (0x15, 0x15, 0x15, 0xFF)))
        make_install(root / "install")
        os.environ["PLUSMC_MINECRAFT_DIR"] = str(root / "install")
        os.environ["PLUSMC_ASSET_CACHE"] = str(root / "index")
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
        # The synthetic faces are one flat colour (0x60, 0x90, 0xC0), so the
        # uncovered top-left corner is the title's own panorama. A swapped red
        # or blue channel shows up here at once.
        assert pixel(tpixels, twidth, 4, 4) == (0x60, 0x90, 0xC0), \
            pixel(tpixels, twidth, 4, 4)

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
        # put a dark edge on the rect's own boundary. Singleplayer and
        # Multiplayer are live (plain grey body); Realms has no service behind
        # it, so it is drawn with the disabled sprite (~0x2C body).
        for row in (108, 132):
            assert dark(pixel(tpixels, twidth, 60, row)), row
            assert grey(pixel(tpixels, twidth, 70, row + 10)), row
        assert dark(pixel(tpixels, twidth, 60, 156))
        realms_body = pixel(tpixels, twidth, 70, 166)
        assert 0x20 <= realms_body[0] <= 0x40 and realms_body[1] == realms_body[2], realms_body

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
        for row in (216, 264):
            assert dark(pixel(bp, bw, 226, row)), row
            assert grey(pixel(bp, bw, 240, row + 10)), row
        # Realms (row 312) is disabled at scale 2 as well.
        assert dark(pixel(bp, bw, 226, 312))
        disabled_body = pixel(bp, bw, 240, 322)
        assert 0x20 <= disabled_body[0] <= 0x40 and disabled_body[1] == disabled_body[2], \
            disabled_body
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
            assert report["ok"] is True and report["distinct_colours"] > 8, report
            swidth, sheight, spixels = read_ppm(shot)
            assert (swidth, sheight) == (854, 480), (swidth, sheight)
            # The submenu backdrop is that same flat panorama, blurred and
            # covered by menu_background.png (black, alpha 64): 0x60, 0x90,
            # 0xC0 becomes 72, 108, 144.
            assert pixel(spixels, swidth, 4, 4) == (72, 108, 144), \
                (screen, pixel(spixels, swidth, 4, 4))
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

        # Language, Options, Accessibility and Video Settings are the real
        # 26.3 submenus on the same blurred backdrop, with the real widget
        # sprites (slider handles, highlighted text fields, scrollbar).
        for screen in ("language", "options", "accessibility", "video"):
            shot = root / f"{screen}.ppm"
            made = run(binary, ["--menu-smoke", str(shot), "--menu-screen", screen,
                                "--size", "320x240", "--json"])
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            report = json.loads(made.stdout)
            assert report["ok"] is True and report["distinct_colours"] > 8, report
            swidth, sheight, spixels = read_ppm(shot)
            assert (swidth, sheight) == (320, 240), (swidth, sheight)
            assert pixel(spixels, swidth, 4, 4) == (72, 108, 144), \
                (screen, pixel(spixels, swidth, 4, 4))
            if screen == "options":
                # 61-high header: FOV slider and Online... at y=29, 2-column
                # grid at y=87..183 (150x20, cx-154 and cx+4), Done at y=213.
                for x, y in ((6, 29), (164, 29), (6, 87), (164, 87),
                             (6, 183), (164, 183), (60, 213)):
                    assert dark(pixel(spixels, swidth, x, y)), (x, y)
                # Real slider and handle sprites at FOV=70 (fraction 0.5).
                assert pixel(spixels, swidth, 20, 39) == (0x40, 0x40, 0x40), \
                    pixel(spixels, swidth, 20, 39)
                assert pixel(spixels, swidth, 82, 32) == (0x90, 0x90, 0x90), \
                    pixel(spixels, swidth, 82, 32)
                # Telemetry Data is disabled (the 5th grid row, left).
                telemetry = pixel(spixels, swidth, 20, 186)
                assert 0x20 <= telemetry[0] <= 0x40 and telemetry[1] == telemetry[2], telemetry
            elif screen == "accessibility":
                # OptionsSubScreen: title at y=12, panel 33..207 with separator,
                # 150-wide columns at x=5/165, first row top y=37, footer y=213.
                assert max(pixel(spixels, swidth, 8, 32)) < 128, "header separator"
                assert dark(pixel(spixels, swidth, 5, 37)), "first row widget"
                assert dark(pixel(spixels, swidth, 165, 37)), "second column widget"
                assert dark(pixel(spixels, swidth, 6, 213)), "footer left button"
                assert dark(pixel(spixels, swidth, 164, 213)), "footer right button"
                # Menu Background Blur has no native effect yet, so its slider is
                # drawn with the disabled sprite instead of a fake live value.
                blur = pixel(spixels, swidth, 20, 104)
                assert 0x20 <= blur[0] <= 0x40 and blur[1] == blur[2], blur
                # Right-edge scrollbar was drawn from the real scroller sprites.
                assert pixel(spixels, swidth, 317, 40) == (0x80, 0x80, 0x80), \
                    pixel(spixels, swidth, 317, 40)
            elif screen == "video":
                # Display header first (18px), then the full-width slider at
                # y=55; the footer is a single 200x20 Done button.
                assert max(pixel(spixels, swidth, 8, 32)) < 128, "header separator"
                assert dark(pixel(spixels, swidth, 5, 55)), "full-width first row"
                assert dark(pixel(spixels, swidth, 60, 213)), "Done button"
                # Resolution/Framerate are not implemented yet: disabled sprite,
                # not a live slider.
                resolution = pixel(spixels, swidth, 20, 60)
                assert 0x20 <= resolution[0] <= 0x40 and resolution[1] == resolution[2], resolution
                assert pixel(spixels, swidth, 317, 40) == (0x80, 0x80, 0x80), \
                    pixel(spixels, swidth, 317, 40)
            else:
                # Language: 36-high header, 200x15 focused search box, 18px
                # rows starting at y=38, warning at y=195, two footer buttons.
                assert pixel(spixels, swidth, 100, 25) == (0x20, 0x30, 0x40), \
                    pixel(spixels, swidth, 100, 25)
                assert dark(pixel(spixels, swidth, 60, 17)), "search field border"
                assert dark(pixel(spixels, swidth, 6, 212)), "Font Settings button"
                assert dark(pixel(spixels, swidth, 164, 212)), "Done button"
                english = [spixels[(y * swidth + x) * 3 + 1] for y in range(38, 56)
                           for x in range(50, 270)]
                assert max(english) > 180, max(english)
            again_shot = root / f"{screen}-again.ppm"
            rerun = run(binary, ["--menu-smoke", str(again_shot), "--menu-screen", screen,
                                 "--size", "320x240"])
            assert rerun.returncode == 0, rerun.stderr
            assert shot.read_bytes() == again_shot.read_bytes(), \
                f"{screen} is not deterministic"
            print(f"  OK {screen} draws its 26.3 screen, byte-identical across runs")

        # Real language files, extra bitmap font sheets and GNU Unifont are read
        # from the installed game at runtime (never copied into the project).
        # A synthetic install with a French name using an extra bitmap sheet
        # ("ç") and a Japanese name using unifont ("日本") proves both paths.
        from asset_cache_test import write_profile
        lang_install = root / "lang-install"
        make_install(lang_install)
        lang_jar = next((lang_install / "versions").glob("*/*.jar"))
        lang_index = next((lang_install / "assets/indexes").glob("*.json"))
        sheet = bytearray(128 * 8 * 4)
        for y in range(8):
            for x in range(8):
                offset = (y * 128 + x) * 4
                sheet[offset:offset + 4] = b"\xff\xff\xff\xff"
        with zipfile.ZipFile(lang_jar, "a") as archive:
            archive.writestr("assets/minecraft/font/include/space.json", json.dumps({
                "providers": [{"type": "space", "advances": {" ": 4, "\u200c": 0}}]}))
            archive.writestr("assets/minecraft/font/include/default.json", json.dumps({
                "providers": [{"type": "bitmap", "file": "minecraft:font/test.png",
                               "height": 8, "ascent": 7, "chars": ["ç"]}]}))
            archive.writestr("assets/minecraft/textures/font/test.png",
                             png(128, 8, bytes(sheet)))

        def hex_glyph(rows):
            assert len(rows) == 16, rows
            return "".join(f"{row:04x}" for row in rows)

        unifont_hex = (
            "65e5:" + hex_glyph([0x7FFE] + [0x6006] * 6 + [0x7FFE] + [0x6006] * 7 + [0x7FFE]) +
            "\n672c:" + hex_glyph([0x1800] * 5 + [0x7FFE] + [0x1800] * 4 +
                                   [0x3C3C, 0x6606, 0x4200, 0, 0, 0]) + "\n")
        buffer = io.BytesIO()
        with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("unifont.hex", unifont_hex)
        objects = json.loads(lang_index.read_text())["objects"]

        def add_object(name, data):
            digest = hashlib.sha1(data).hexdigest()
            obj = lang_install / "assets" / "objects" / digest[:2] / digest
            obj.parent.mkdir(parents=True, exist_ok=True)
            obj.write_bytes(data)
            objects[name] = {"hash": digest, "size": len(data)}

        add_object("minecraft/lang/fr_fr.json", json.dumps({
            "language.name": "ç", "language.region": "é",
            "menu.singleplayer": "ç", "menu.quit": "ç",
            "options.language.title": "ç"}).encode())
        add_object("minecraft/lang/ja_jp.json", json.dumps({
            "language.name": "日本", "language.region": "日本",
            "menu.singleplayer": "日本", "menu.quit": "日本",
            "options.language.title": "日本"}).encode())
        add_object("minecraft/font/unifont.zip", buffer.getvalue())
        lang_index.write_text(json.dumps({"objects": objects}))
        write_profile(lang_jar, lang_index)
        lang_env = {"PLUSMC_MINECRAFT_DIR": str(lang_install),
                    "PLUSMC_ASSET_CACHE": str(root / "lang-index")}
        lang_settings = root / "lang-settings"
        lang_settings.mkdir()
        (lang_settings / "launcher.toml").write_text("")
        (lang_settings / "client-options.txt").write_text("language=fr_fr\n")
        lang_shot = root / "lang-list.ppm"
        made = run(binary, ["--menu-smoke", str(lang_shot), "--menu-screen", "language",
                            "--size", "320x240", "--launcher-settings",
                            str(lang_settings / "launcher.toml")], lang_env)
        assert made.returncode == 0, (made.stdout, made.stderr)
        lw, lh, lp = read_ppm(lang_shot)
        assert (lw, lh) == (320, 240), (lw, lh)

        # Sorted by name: English (en_us), ç (fr_fr), 日本 (ja_jp). The 26.3
        # rows are 18px high, start at y=38 and are centred at x=160.
        def row_bright(y0, y1):
            return max(lp[(y * lw + x) * 3 + 1] for y in range(y0, y1) for x in range(50, 270))

        assert row_bright(42, 50) > 180, "English row missing"
        assert row_bright(60, 68) > 180, "extra bitmap font sheet glyph missing"
        assert row_bright(78, 86) > 180, "unifont glyph missing"
        ja_settings = root / "ja-settings"
        ja_settings.mkdir()
        (ja_settings / "launcher.toml").write_text("")
        (ja_settings / "client-options.txt").write_text("language=ja_jp\n")
        ja_title = root / "title-ja.ppm"
        made = run(binary, ["--menu-smoke", str(ja_title), "--size", "320x240",
                            "--launcher-settings", str(ja_settings / "launcher.toml")], lang_env)
        assert made.returncode == 0, (made.stdout, made.stderr)
        jw, jh, jp = read_ppm(ja_title)
        assert (jw, jh) == (320, 240), (jw, jh)
        label_bright = max(jp[(y * jw + x) * 3 + 1]
                           for y in range(114, 122) for x in range(100, 220))
        assert label_bright > 180, "Japanese title label missing"
        assert ja_title.read_bytes() != title.read_bytes(), \
            "language switch did not change the title"
        print("  OK installed languages, extra font sheets and unifont are read at runtime")

        # Every title and settings button, driven through the real event queue
        # under the dummy driver. The fixture above has a second installed
        # language, so the Language rows can switch away from English and back.
        input_settings = root / "menu-input-settings"
        input_settings.mkdir()
        (input_settings / "launcher.toml").write_text("")

        def snapshot(tree: Path) -> dict[str, str]:
            return {str(path.relative_to(tree)): hashlib.sha1(path.read_bytes()).hexdigest()
                    for path in sorted(tree.rglob("*")) if path.is_file()}

        install_before = snapshot(lang_install)
        scripted = run(binary, ["--window", "--menu-input-smoke", "--frames", "240",
                                "--size", "960x540", "--launcher-settings",
                                str(input_settings / "launcher.toml"), "--json"], lang_env)
        assert scripted.returncode == 0, (scripted.returncode, scripted.stdout, scripted.stderr)
        report = json.loads(scripted.stdout)
        assert report["ok"] is True and report["menu_input_ok"] is True, report
        assert report["menu_error"] == "", report
        assert report["menu_checks"] >= 28, report
        assert report["menu_checks_passed"] == report["menu_checks"], report
        expected_settings = {
            "gui_scale": "2",
            "hide_splash": "1",
            "reduce_motion": "1",
            "panorama_speed": "75",
            "fov": "80",
            "fullscreen": "1",
            "language": "fr_fr",
        }
        saved = (input_settings / "client-options.txt").read_text()
        lines = dict(line.split("=", 1) for line in saved.splitlines() if "=" in line)
        assert lines == expected_settings, (lines, saved)
        assert report["settings_gui_scale"] == 2, report
        assert report["settings_hide_splash"] is True, report
        assert report["settings_reduce_motion"] is True, report
        assert report["settings_panorama_speed"] == 75, report
        assert report["settings_fov"] == 80, report
        assert report["settings_fullscreen"] is True, report
        assert report["settings_language"] == "fr_fr", report
        # The menu reads the installed game and never writes into it, and the
        # settings directory holds only text settings — no copied pictures or
        # game resources.
        assert snapshot(lang_install) == install_before, "the menu wrote into the game install"
        files = sorted(str(path.relative_to(input_settings))
                       for path in input_settings.rglob("*") if path.is_file())
        # A background server probe can persist its result to servers.toml
        # before the run ends; both outcomes are legitimate launcher-owned
        # files beside the settings, while the install snapshot below still
        # proves nothing touched the game tree.
        assert files in (["client-options.txt", "launcher.toml"],
                         ["client-options.txt", "launcher.toml", "servers.toml"]), files
        print("  OK every menu button, language row and saved setting, with inputs scripted")

        # A saved GUI scale is kept when the window size can fit it, and falls
        # back to Auto when it cannot. At 960x540 the automatic choice is 2, so
        # 1 fits and 6 is out of range.
        scale_settings = root / "scale-settings"
        scale_settings.mkdir()
        (scale_settings / "launcher.toml").write_text("")
        options_file = scale_settings / "client-options.txt"

        def smoke(name):
            shot = root / name
            made = run(binary, ["--menu-smoke", str(shot), "--size", "960x540",
                                "--launcher-settings", str(scale_settings / "launcher.toml")])
            assert made.returncode == 0, (made.stdout, made.stderr)
            return shot.read_bytes()

        automatic = smoke("scale-auto.ppm")
        options_file.write_text("gui_scale=1\nlanguage=en_us\n")
        assert smoke("scale-one.ppm") != automatic, "saved GUI scale 1 was not applied"
        options_file.write_text("gui_scale=6\nlanguage=en_us\n")
        assert smoke("scale-six.ppm") == automatic, \
            "out-of-range GUI scale did not fall back to Auto"
        print("  OK a saved GUI scale is kept when it fits and falls back to Auto when it is out of range")

        # A high-frequency patterned panorama proves the title stays sharp and
        # the submenu backdrop is blurred smoothly, including when the 1280x720
        # raster is upscaled to a 1920x1080 window. The corner region sits left
        # of every heading, field and panel.
        pattern_install = root / "pattern-install"
        make_pattern_install(pattern_install)
        light = bytes((230, 225, 210, 255))
        dark = bytes((25, 35, 60, 255))
        even_row = (light * 32 + dark * 32) * 16
        odd_row = (dark * 32 + light * 32) * 16
        pattern_png = png(1024, 1024, (even_row * 32 + odd_row * 32) * 16)
        pattern_index = next((pattern_install / "assets/indexes").glob("*.json"))
        pattern_doc = json.loads(pattern_index.read_text())
        pattern_digest = hashlib.sha1(pattern_png).hexdigest()
        pattern_object = (pattern_install / "assets" / "objects" /
                          pattern_digest[:2] / pattern_digest)
        pattern_object.parent.mkdir(parents=True, exist_ok=True)
        pattern_object.write_bytes(pattern_png)
        for face in range(6):
            pattern_doc["objects"][
                f"minecraft/textures/gui/title/background/panorama_{face}.png"] = {
                    "hash": pattern_digest, "size": len(pattern_png)}
        pattern_index.write_text(json.dumps(pattern_doc))
        pattern_jar = next((pattern_install / "versions").glob("*/*.jar"))
        write_profile(pattern_jar, pattern_index)
        pattern_env = {"PLUSMC_MINECRAFT_DIR": str(pattern_install),
                       "PLUSMC_ASSET_CACHE": str(root / "pattern-cache")}
        screens = ("title", "multiplayer", "options", "accessibility", "video",
                   "language", "select-world")
        for width, height, region_w, region_h in ((320, 240, 56, 20),
                                                  (1920, 1080, 80, 32)):
            for screen in screens:
                pattern_shot = root / f"pattern-{width}-{screen}.ppm"
                args = ["--menu-smoke", str(pattern_shot), "--size", f"{width}x{height}"]
                if screen != "title":
                    args += ["--menu-screen", screen]
                pattern_run = run(binary, args, pattern_env)
                assert pattern_run.returncode == 0, (pattern_run.stdout, pattern_run.stderr)
                pw, ph, pp = read_ppm(pattern_shot)
                assert (pw, ph) == (width, height), (pw, ph)
                corner = [pixel(pp, pw, x, y)
                          for y in range(region_h) for x in range(region_w)]
                assert len(set(corner)) > 16, (screen, width, len(set(corner)))
                largest_step = 0
                for y in range(region_h):
                    for x in range(1, region_w):
                        a = pixel(pp, pw, x, y)
                        b = pixel(pp, pw, x - 1, y)
                        largest_step = max(largest_step,
                                           max(abs(a[i] - b[i]) for i in range(3)))
                if screen == "title":
                    assert largest_step >= 24, (screen, width, largest_step)
                else:
                    assert largest_step <= 16, (screen, width, largest_step)
            print(f"  OK title and all submenu backdrops are filtered cleanly at {width}x{height}")

        # The window path itself runs under the dummy driver (it creates a real
        # window object and blits into it), so the display-free CI can cover it.
        window = run(binary, ["--window", "--frames", "2"])
        assert window.returncode == 0, (window.returncode, window.stdout, window.stderr)
        assert "960x540" in window.stdout and "dummy" in window.stdout, window.stdout
        print("  OK --window opens, presents two frames and exits")

        single = run(binary, ["--window", "--singleplayer-smoke", "--frames", "3000",
                              "--size", "480x270", "--launcher-settings", str(root / "launcher.toml")])
        assert single.returncode == 0, (single.stdout, single.stderr)
        saves = list((root / "saves").glob("*.pmcw"))
        assert len(saves) == 1 and saves[0].read_text().startswith('PlusMC1 "Stream Test" 42 0'), saves
        print("  OK Singleplayer creates, streams, saves and reopens a seeded world")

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
