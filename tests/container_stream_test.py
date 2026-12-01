#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The container screens off the wire (14C, the container-screen slice).

14C-3 decoded a chest's window and dropped it. This slice keeps it:

  * the client places a chest through the real click path (break the block under
    its feet, place the chest stack into the hole) and right-clicks it;
  * the server answers with open_screen (container id first, then the menu id and
    the title) and container_set_content for that window — 27 chest slots then
    the player's 36, which is 63;
  * the client keeps the window, and the one frame the run draws is that screen:
    a titled panel, the chest's own grid and the player's inventory below it.

Run: container_stream_test.py <plusmc-client> <plusmc>
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
from asset_atlas_test import read_ppm  # noqa: E402
from world_mesh_test import (HOST, make_install, run_client, wait_listening)  # noqa: E402

VIEW_DISTANCE = 3
# MenuType.GENERIC_9X3 is the menu registry's third entry, so its wire id is 2
# (world/container.cpp pins it there for minecraft:chest).
CHEST_MENU = 2
CHEST_WINDOW_SLOTS = 63  # 27 chest slots + 27 main + 9 hotbar
PANEL_FILL = (0xC6, 0xC6, 0xC6)
SLOT_EDGE = (0x37, 0x37, 0x37)
TITLE_COLOUR = (0x3F, 0x3F, 0x3F)


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: container_stream_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-container-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache = root / "cache"
        made = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"],
                          {"PLUSMC_MINECRAFT_DIR": str(install)})
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        shutil.rmtree(install)
        gone = {"PLUSMC_MINECRAFT_DIR": str(root / "no-install")}

        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        log: list[str] = []
        proc = None
        try:
            proc, port = wire_client.start_server(
                [str(server), "--host", HOST, "--port", "0", "--motd", "container",
                 "--offline-mode", "--gamemode", "1", "--data", str(data),
                 "--worldgen", "42", "--dimension", "overworld",
                 "--view-distance", str(VIEW_DISTANCE)],
                lambda p: wait_listening(p, log),
                env={"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"},
                text=True)
            print(f"  server listening on {port}")

            image = root / "container.ppm"
            started = time.time()
            made = run_client(client, ["--world-container", str(image), "--host", HOST,
                                       "--port", str(port), "--cache", str(cache),
                                       "--json"], gone)
            elapsed = time.time() - started
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            report = json.loads(made.stdout)
        finally:
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    proc.kill()

        assert report["ok"] is True, report
        assert report["world"] is True, report
        assert not report["world_error"], report
        assert report["container_block"] == "minecraft:chest", report
        assert report["container_opens"] == 1, report
        assert report["container_window"] >= 1, report
        assert report["container_menu"] == CHEST_MENU, report
        assert report["container_title"] == "Chest", report
        assert report["container_slots"] == CHEST_WINDOW_SLOTS, report
        # The creative seeds are in the player's half of the window, so the
        # screen has stacks to draw (the chest itself is empty).
        assert report["container_items"] >= 4, report
        assert report["container_screen_slots"] == CHEST_WINDOW_SLOTS, report
        assert report["container_screen_icons"] >= 2, report
        assert report["container_screen_pixels"] > 0, report
        assert 0.0 <= report["container_wait_ms"] < 10000.0, report
        # The click: PICKUP the stone the run seeded into hotbar slot 3, which a
        # chest window numbers 57 (27 chest + 27 main + the 9 hotbar). The proof
        # is the server's own answer — a container_set_slot for that window that
        # empties the slot — not a local prediction.
        assert report["container_clicks"] == 2, report
        assert report["container_click_slot"] == 57, report
        assert report["container_click_taken"] is True, report
        assert 0.0 <= report["container_click_wait_ms"] < 10000.0, report
        # The second click puts the stone back from the cursor. It is only
        # applied if the client's carried stack matched the server's cursor, so
        # the slot filling again proves the cursor packet was decoded; a stale
        # cursor would have made the server resync and leave the slot empty.
        assert report["container_click_restored"] is True, report
        assert 0.0 <= report["container_click_restored_ms"] < 10000.0, report
        assert report["container_updates"] >= 2, report
        print(f"  window {report['container_window']} '{report['container_title']}' "
              f"(menu {report['container_menu']}), {report['container_slots']} slots, "
              f"{report['container_items']} stacks, screen drew "
              f"{report['container_screen_slots']} slots / {report['container_screen_icons']} "
              f"icons / {report['container_screen_pixels']} pixels "
              f"after {report['container_wait_ms']:.0f} ms; clicks on slot "
              f"{report['container_click_slot']} answered in "
              f"{report['container_click_wait_ms']:.0f} ms (taken) and "
              f"{report['container_click_restored_ms']:.0f} ms (put back), "
              f"{report['container_updates']} slot updates (run {elapsed:.1f} s)")

        width, height, pixels = read_ppm(image)
        assert (width, height) == (640, 360), (width, height)

        def pixel(x: int, y: int) -> tuple[int, int, int]:
            i = (y * width + x) * 3
            return tuple(pixels[i:i + 3])

        panel = sum(1 for x in range(width) for y in range(height)
                    if pixel(x, y) == PANEL_FILL)
        edges = sum(1 for x in range(width) for y in range(height)
                    if pixel(x, y) == SLOT_EDGE)
        title = sum(1 for x in range(width) for y in range(height)
                    if pixel(x, y) == TITLE_COLOUR)
        assert panel > 1000, panel
        assert edges > 200, edges
        assert title > 0, title
        # The panel is centred and does not cover the frame: the top of a 360-row
        # frame is still the world.
        assert pixel(width // 2, 4) != PANEL_FILL
        print(f"  frame: {panel} panel pixels, {edges} slot-edge pixels, "
              f"{title} title pixels")

    print("container stream: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
