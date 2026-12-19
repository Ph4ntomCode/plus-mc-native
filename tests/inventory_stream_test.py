#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The player's inventory off the wire, and the hotbar (14C, inventory slice).

The client's hotbar is the server's player menu, not a local sample:

  * a creative session owns its inventory, so the client seeds four hotbar slots
    with `set_creative_mode_slot` at join — the same write the creative screen
    sends, and the only way an empty hand could place a block;
  * the server answers with `container_set_content` (the whole 46-slot menu at
    join) and one `container_set_slot` per seeded slot;
  * the client applies both to its own `PlayerInventory`, and the one frame the
    run draws shows that inventory: nine slot frames, the block textures from
    the prepared cache as icons, and the stack counts;
  * the run only draws once both halves of the answer have arrived, so the
    report's numbers are what came off the socket.

Run: inventory_stream_test.py <plusmc-client> <plusmc>
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_client  # noqa: E402
from asset_atlas_test import read_ppm  # noqa: E402
from world_mesh_test import (BLOCK_TEXTURES, HOST, STONE, make_install,  # noqa: E402
                             run_client, wait_listening)

VIEW_DISTANCE = 3
# The four slots the creative seed writes (client/window.cpp): stone, dirt, oak
# planks and glass. The synthetic cache has block textures for the first two.
SEEDED_ITEMS = ("minecraft:stone", "minecraft:dirt",
                "minecraft:oak_planks", "minecraft:glass")


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: inventory_stream_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-inventory-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache = root / "cache"
        made = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"],
                          {"PLUSMC_MINECRAFT_DIR": str(install)})
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        print(f"  prepared {prepared['files']} files into {cache}")
        installed_env = {"PLUSMC_MINECRAFT_DIR": str(install)}

        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        if not wire_client.require_vanilla_data(data):
            return 77
        log: list[str] = []
        proc = None
        try:
            proc, port = wire_client.start_server(
                [str(server), "--host", HOST, "--port", "0", "--motd", "inventory",
                 "--offline-mode", "--gamemode", "1", "--data", str(data),
                 "--worldgen", "42", "--dimension", "overworld",
                 "--view-distance", str(VIEW_DISTANCE)],
                lambda p: wait_listening(p, log),
                env={"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"},
                text=True)
            print(f"  server listening on {port}")

            image = root / "inventory.ppm"
            started = time.time()
            made = run_client(client, ["--world-inventory", str(image), "--host", HOST,
                                       "--port", str(port), "--cache", str(cache),
                                       "--json"], installed_env)
            elapsed = time.time() - started
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            if os.environ.get("PLUSMC_WORLD_DEBUG"):
                print(made.stderr[:4000])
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
        assert report["atlas_tiles"] == len(BLOCK_TEXTURES), report
        print(f"  {report['inventory_slots']} menu slots, "
              f"{report['inventory_updates']} slot updates, "
              f"{report['hotbar_items']} hotbar stacks, "
              f"{report['hotbar_icons']} icons, {report['hotbar_pixels']} HUD pixels, "
              f"held {report['held_item']} x{report['held_count']} "
              f"after {report['inventory_wait_ms']:.0f} ms (run {elapsed:.1f} s)")

        # The server described the whole player menu and answered every seeded
        # slot, which is what makes the hotbar below the server's.
        assert report["inventory_slots"] == 46, report
        assert report["inventory_updates"] >= len(SEEDED_ITEMS), report
        # Four slots were seeded, and two of them have a texture in this cache.
        assert report["hotbar_seeded"] == len(SEEDED_ITEMS), report
        assert report["hotbar_items"] == len(SEEDED_ITEMS), report
        assert report["hotbar_icons"] == 2, report
        # The held slot is the seed's first, with the stack the client wrote.
        assert report["held_item"] == SEEDED_ITEMS[0], report
        assert report["held_count"] == 64, report
        # The HUD drew all nine frames and wrote pixels inside the frame.
        assert report["hotbar_slots_drawn"] == 9, report
        assert report["hotbar_pixels"] > 0, report
        # The wait is measured, and it ended because the packets arrived.
        assert 0.0 <= report["inventory_wait_ms"] < 15000.0, report

        width, height, pixels = read_ppm(image)
        assert (width, height) == (640, 360), (width, height)
        row_width = 9 * 20
        left = (width - row_width) // 2
        top = height - 20 - 4

        def pixel(x: int, y: int) -> tuple[int, int, int]:
            i = (y * width + x) * 3
            return tuple(pixels[i:i + 3])

        row = {pixel(x, top + 10) for x in range(width)}
        fill = (0x6E, 0x6E, 0x6E)
        assert fill in row, "the hotbar's slot fill is in its own row"
        # Outside the row's 180 pixels the world is untouched: the HUD is not a
        # full-width bar.
        assert pixel(left - 2, top + 10) != fill, "the hotbar row starts at its own left edge"
        assert pixel(left + row_width + 1, top + 10) != fill, \
            "the hotbar row ends at its own right edge"
        # Nine frames: every cell's left edge is a frame pixel (the selected
        # one white, the rest the dark edge). A cell's centre is its icon when it
        # holds a stack, so the edge is what identifies the grid.
        edge_colours = {(0x24, 0x24, 0x24), (0xFF, 0xFF, 0xFF)}
        cells = sum(1 for slot in range(9)
                    if pixel(left + slot * 20, top + 10) in edge_colours)
        assert cells == 9, (cells, row)
        # The selected slot (the first) has the white edge.
        white = sum(1 for x in range(width) for y in range(top, height)
                    if pixel(x, y) == (0xFF, 0xFF, 0xFF))
        assert white > 20, white
        # Stone's icon is the cache's own stone texture, so the hotbar carries
        # that exact colour (the terrain does not: the seed is underground).
        stone = sum(1 for x in range(left, left + row_width) for y in range(top, height)
                    if pixel(x, y) == STONE)
        assert stone > 100, stone
        print(f"  hotbar: {cells} cells, {white} selected-edge pixels, "
              f"{stone} stone-icon pixels")

    print("inventory stream: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
