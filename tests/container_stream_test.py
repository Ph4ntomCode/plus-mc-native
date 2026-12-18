#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The container screens off the wire (14C, the container-screen slice).

14C-3 decoded a chest's window and dropped it. This slice keeps it, and the
same run also feeds a furnace so its data slots reach the screen:

  * the client places a chest through the real click path (break the block under
    its feet, place the chest stack into the hole) and right-clicks it;
  * the server answers with open_screen (container id first, then the menu id and
    the title) and container_set_content for that window — 27 chest slots then
    the player's 36, which is 63;
  * the client keeps the window, and the one frame the run draws is that screen:
    a titled panel, the chest's own grid and the player's inventory below it.

The second client places a furnace instead, opens it, clicks coal into the fuel
slot and cobblestone into the input slot, and waits for container_set_data to
carry the 1600-tick flame and the 200-tick smelt: the frame then draws them.

The third places another chest and uses the click types that need drag or gather
state: a right drag puts one stack in each of three slots, a left drag divides
another between three more and leaves the odd one on the cursor, and a
double-click gathers every stone in the menu back onto the cursor.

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
# MenuType.FURNACE is 14 in the same registry, and its window is the three block
# slots then the player's 36. Coal burns 1600 ticks; cobblestone smelts in 200.
FURNACE_MENU = 14
FURNACE_WINDOW_SLOTS = 39
COAL_BURN_TICKS = 1600
SMELT_TICKS = 200
PANEL_FILL = (0xC6, 0xC6, 0xC6)
SLOT_EDGE = (0x37, 0x37, 0x37)
TITLE_COLOUR = (0x3F, 0x3F, 0x3F)
FLAME_FILL = (0xFF, 0x9A, 0x20)
COOKING_FILL = (0xF0, 0xF0, 0xF0)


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
        installed_env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        if not wire_client.require_vanilla_data(data):
            return 77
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
                                       "--json"], installed_env)
            elapsed = time.time() - started
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            report = json.loads(made.stdout)

            # The same server, a second client: a furnace placed, opened, fed coal
            # and cobblestone through real menu clicks, and its four timers read
            # off container_set_data and drawn as the flame and cooking meters.
            furnace_image = root / "furnace.ppm"
            started = time.time()
            made = run_client(client, ["--world-furnace", str(furnace_image), "--host", HOST,
                                       "--port", str(port), "--cache", str(cache),
                                       "--json"], installed_env)
            furnace_elapsed = time.time() - started
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            furnace = json.loads(made.stdout)

            # And a third: a chest where one stack is dragged across its slots and
            # the menu's stone is gathered back onto the cursor.
            drag_image = root / "drag.ppm"
            started = time.time()
            made = run_client(client, ["--world-drag", str(drag_image), "--host", HOST,
                                       "--port", str(port), "--cache", str(cache),
                                       "--json"], installed_env)
            drag_elapsed = time.time() - started
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            drag = json.loads(made.stdout)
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

        # The furnace run: the serverside fuel is 1600 ticks of coal and a 200
        # tick cobblestone smelt, so the totals are what the client must have
        # read out of the data packets; the flame and the meter are pixels the
        # screen drew from them.
        assert furnace["ok"] is True, furnace
        assert not furnace["world_error"], furnace
        assert furnace["container_block"] == "minecraft:furnace", furnace
        assert furnace["container_opens"] == 1, furnace
        assert furnace["container_menu"] == FURNACE_MENU, furnace
        assert furnace["container_title"] == "Furnace", furnace
        assert furnace["container_slots"] == FURNACE_WINDOW_SLOTS, furnace
        assert furnace["furnace_fed"] is True, furnace
        assert furnace["container_clicks"] == 4, furnace
        assert furnace["furnace_data_slots"] == 4, furnace
        assert furnace["furnace_lit"] > 0, furnace
        assert furnace["furnace_lit_total"] == COAL_BURN_TICKS, furnace
        assert furnace["furnace_cooking"] >= 2, furnace
        assert furnace["furnace_cooking_total"] == SMELT_TICKS, furnace
        assert 0.0 <= furnace["furnace_wait_ms"] < 10000.0, furnace
        # A full-ish flame is 18 columns of 8 rows; the meter is 100 columns and
        # at least two cooking ticks are on it (100 * 2 / 200 = 1 column).
        assert 0 < furnace["furnace_screen_flame"] <= 18 * 8, furnace
        assert 8 <= furnace["furnace_screen_progress"] <= 100 * 8, furnace
        print(f"  furnace window {furnace['container_window']} '{furnace['container_title']}' "
              f"(menu {furnace['container_menu']}), {furnace['container_slots']} slots; "
              f"{furnace['container_clicks']} feeding clicks; timers "
              f"{furnace['furnace_lit']}/{furnace['furnace_lit_total']} fuel and "
              f"{furnace['furnace_cooking']}/{furnace['furnace_cooking_total']} cooking "
              f"after {furnace['furnace_wait_ms']:.0f} ms; screen drew "
              f"{furnace['furnace_screen_flame']} flame px / "
              f"{furnace['furnace_screen_progress']} cooking px (run {furnace_elapsed:.1f} s)")

        # The drag run: three clicks per gesture plus the pick-up and the
        # gather. Three stone right-dragged over three slots is one each; seven
        # more left-dragged over three slots is two each with the odd one left on
        # the cursor; the gather then takes every stone in the menu, the chest's
        # and the hotbar's, to fifteen.
        assert drag["ok"] is True, drag
        assert not drag["world_error"], drag
        assert drag["container_block"] == "minecraft:chest", drag
        assert drag["container_opens"] == 1, drag
        assert drag["container_menu"] == CHEST_MENU, drag
        assert drag["container_slots"] == CHEST_WINDOW_SLOTS, drag
        assert drag["container_clicks"] == 13, drag
        assert (drag["drag_single_a"], drag["drag_single_b"],
                drag["drag_single_c"]) == (1, 1, 1), drag
        assert (drag["drag_even_a"], drag["drag_even_b"], drag["drag_even_c"]) == (2, 2, 2), drag
        assert drag["drag_cursor"] == 1, drag
        assert drag["drag_gathered"] == 15, drag
        assert drag["drag_chest_stone"] == 0, drag
        print(f"  drag window {drag['container_window']} (menu {drag['container_menu']}), "
              f"{drag['container_slots']} slots; {drag['container_clicks']} clicks: right drag "
              f"placed {drag['drag_single_a']}/{drag['drag_single_b']}/"
              f"{drag['drag_single_c']}, left drag spread "
              f"{drag['drag_even_a']}/{drag['drag_even_b']}/{drag['drag_even_c']} with "
              f"{drag['drag_cursor']} left on the cursor, gather took "
              f"{drag['drag_gathered']} and left {drag['drag_chest_stone']} in the chest "
              f"(run {drag_elapsed:.1f} s)")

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

        # The furnace frame's own pixels: the flame and the cooking meter came
        # from the server's data slots, so their colours are proof the band drew.
        width, height, pixels = read_ppm(furnace_image)
        assert (width, height) == (640, 360), (width, height)
        flame = sum(1 for i in range(0, len(pixels), 3)
                    if tuple(pixels[i:i + 3]) == FLAME_FILL)
        cooking = sum(1 for i in range(0, len(pixels), 3)
                      if tuple(pixels[i:i + 3]) == COOKING_FILL)
        assert flame > 0, flame
        assert cooking > 0, cooking
        print(f"  furnace frame: {flame} flame pixels, {cooking} cooking-meter pixels")

    print("container stream: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
