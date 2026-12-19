#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A streaming world on the real client path (14B step 5).

`docs/PHASE14.md` §4 step 5: "the batch is a snapshot; the session ends when the
spawn chunks do". This test walks the client far enough to cross chunk
boundaries and checks the server's streamed square replaces the spawn one:

  * the client's position packets move the server's chunk centre, and the server
    streams new columns for the new square (a chunk batch per crossing);
  * the client holds exactly the announced cache radius's square — the columns
    it walked out of are pruned, so the world cannot grow without bound, and its
    peak never exceeds the square;
  * every column of the final square arrives (the wait is on a full square, not
    on "some chunks");
  * the incremental mesh equals a from-scratch mesh of the same columns — the
    per-column invalidation has not missed a seam;
  * the final frame is drawn from the streamed columns, textured from the
    prepared cache, with the install deleted first (the jar is never read).

Run: world_stream_test.py <plusmc-client> <plusmc>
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
from world_mesh_test import (BEDROCK, BLOCK_TEXTURES, DIRT, FACE_SHADES, GRASS_SIDE,  # noqa: E402
                             GRASS_TOP, HOST, SAND, STONE, WATER, make_install,
                             run_client, sky_colour, wait_listening)

VIEW_DISTANCE = 3
WALK_BLOCKS = 48


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: world_stream_test.py <plusmc-client> <plusmc>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()
    server = Path(sys.argv[2]).resolve()

    with tempfile.TemporaryDirectory(prefix="plusmc-worldstream-") as tmp:
        root = Path(tmp)
        install = root / "install"
        make_install(install)
        cache = root / "cache"
        made = run_client(client, ["--prepare-assets", "--cache", str(cache), "--json"],
                          {"PLUSMC_MINECRAFT_DIR": str(install),
                           "PLUSMC_ASSET_CACHE_BYTES": "1"})
        assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
        prepared = json.loads(made.stdout)
        assert prepared["ok"] is True, prepared
        print(f"  prepared {prepared['files']} files into {cache}")
        # From here on the client cannot read the install: every texture it
        # draws must come from the prepared cache directory.
        shutil.rmtree(install)
        gone = {"PLUSMC_MINECRAFT_DIR": str(root / "no-install")}

        data = Path(__file__).resolve().parent.parent / "data" / "vanilla"
        if not wire_client.require_vanilla_data(data):
            return 77
        log: list[str] = []
        proc = None
        try:
            proc, port = wire_client.start_server(
                [str(server), "--host", HOST, "--port", "0", "--motd", "world stream",
                 "--offline-mode", "--gamemode", "1", "--data", str(data),
                 "--worldgen", "42", "--dimension", "overworld",
                 "--view-distance", str(VIEW_DISTANCE)],
                lambda p: wait_listening(p, log),
                env={"PLUSMC_MOB_SPAWNING": "0", "PLUSMC_KEEPALIVE_MS": "60000"},
                text=True)
            print(f"  server listening on {port}")

            image = root / "stream.ppm"
            started = time.time()
            # Two frames: the first pays the rasteriser's own cold start, the
            # second is the steady state a moving camera actually costs, and
            # they must be identical (the renderer reads no clock).
            made = run_client(client, ["--world-stream", str(image), "--walk",
                                       str(WALK_BLOCKS), "--frames", "2", "--host", HOST,
                                       "--port", str(port), "--cache", str(cache),
                                       "--json"], gone)
            elapsed = time.time() - started
            assert made.returncode == 0, (made.returncode, made.stdout, made.stderr)
            if os.environ.get("PLUSMC_WORLD_DEBUG"):
                print(made.stderr[:4000])
            report = json.loads(made.stdout)
            assert report["ok"] is True, report
            assert report["world"] is True, report
            assert not report["world_error"], report
            assert report["atlas_tiles"] == len(BLOCK_TEXTURES), report
            print(f"  walked {report['stream_walk_blocks']:.1f} blocks in {elapsed:.1f} s: "
                  f"{report['stream_chunks_loaded']} chunks loaded, "
                  f"{report['stream_chunks_pruned']} pruned, "
                  f"{report['stream_centre_moves']} centre moves, "
                  f"{report['stream_batches']} batches, "
                  f"{report['stream_columns_meshed']} columns meshed, "
                  f"{report['stream_wait_ms']:.0f} ms waiting, "
                  f"{report['world_chunks']} held, "
                  f"{report['stream_positions_sent']} position packets")
            meshed = max(1, report["stream_columns_meshed"])
            frames = max(1, report["frames"])
            print(f"  cost:   {report['world_ms']:.1f} ms to mesh {meshed} columns "
                  f"({report['world_ms'] / meshed:.2f} ms per column), "
                  f"{report['render_ms'] / frames:.1f} ms per frame "
                  f"({report['render_ms']:.1f} ms for {frames} frames, "
                  f"{report['world_quads_drawn']} quads / {report['world_pixels']} pixels)")
        finally:
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    proc.kill()

        square = (2 * VIEW_DISTANCE + 1) ** 2
        # The player really moved and the server really streamed: at least one
        # chunk boundary crossed, new columns delivered and old ones dropped.
        assert report["stream_walk_blocks"] >= 24.0, report
        # Position packets at 20 Hz are what move the server's centre; a session
        # that walks a boundary but sends nothing would fail every count below.
        assert report["stream_positions_sent"] >= 60, report
        assert report["stream_centre_moves"] >= 1, report
        assert report["stream_chunks_loaded"] >= 7, report
        assert report["stream_chunks_pruned"] >= 7, report
        assert report["stream_batches"] >= 1, report
        assert report["stream_columns_meshed"] >= square, report
        # The held set is the cache radius's square: pruning bounds it and the
        # final wait is satisfied only by the whole square.
        assert report["world_chunks"] == square, report
        assert report["stream_peak_chunks"] <= square, report
        assert report["stream_peak_chunks"] >= square, report
        # The incremental mesh is what a from-scratch mesh would produce.
        assert report["stream_mesh_matches_rebuild"] is True, report
        # The streamed mesh draws the same frame twice: no leaked dirty column
        # and no clock in the renderer.
        assert report["frame_stable"] is True, report
        assert report["world_quads"] > 20000, report
        # The frame draws only the quads in front of the camera; each drawn quad
        # fans into one to three triangles (a quad clipped by the near plane has
        # up to five corners). So the triangle count is a small multiple of the
        # quads actually drawn, never a multiple of the whole mesh's quad count.
        assert report["world_quads_drawn"] > 0, report
        assert report["world_triangles"] >= report["world_quads_drawn"], report
        assert report["world_triangles"] <= 3 * report["world_quads_drawn"], report
        assert report["world_pixels"] > 0, report
        assert not (set(report["untextured"]) &
                    {"grass_block", "dirt", "stone", "sand", "water", "bedrock"}), report
        # Signs of streaming bugs that a count alone would miss: a dropped column
        # leaves a hole (no terrain pixels), and a missing remesh leaves the seam
        # open (the rebuild comparison above catches that one).
        width, height, pixels = read_ppm(image)
        assert (width, height) == (640, 360), (width, height)
        rows = [sky_colour(y, height) for y in range(height)]
        terrain = sum(
            1 for y in range(height // 2, height) for x in range(width)
            if pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] != rows[y])
        assert terrain > width * height // 8, f"only {terrain} terrain pixels: a hole?"
        colours = {tuple(pixels[i:i + 3]) for i in range(0, len(pixels), 3)}
        # The streamed surface is textured grass: its exact colour is the
        # synthetic grass texture times the mesher's baked lightmap ramp and
        # face shade, using the same calculation as world_mesh_test.py. The
        # blitter truncates each channel, so no tolerance is needed.
        shaded_grass = set()
        for colour in (GRASS_TOP, GRASS_SIDE):
            for light in range(16):
                brightness = 0.15 + 0.85 * light / 15
                for shade in FACE_SHADES:
                    scale = brightness * shade
                    shaded_grass.add(tuple(int(channel * scale) for channel in colour))
        assert colours & shaded_grass, "the streamed surface is not shaded grass"
        print(f"  frame: {terrain} terrain pixels, {len(colours)} colours at "
              f"({report['camera'][0]:.2f},{report['camera'][2]:.2f})")

        # Cache-only means the cache must contain the bytes: remove the cached
        # jar and the same client run has to fail, not fall back to an install.
        snapshot_jars = list(cache.glob("*/source/versions/*/*.jar"))
        assert len(snapshot_jars) == 1, snapshot_jars
        snapshot_jars[0].unlink()
        missing = run_client(client, ["--world-stream", str(root / "missing.ppm"), "--walk",
                                      str(WALK_BLOCKS), "--frames", "2", "--host", HOST,
                                      "--port", "1", "--cache", str(cache), "--json"], gone)
        missing_report = json.loads(missing.stdout) if missing.stdout.strip() else {}
        assert missing_report.get("world_error"), (missing.returncode, missing.stdout,
                                                   missing.stderr)
        assert missing_report.get("atlas_tiles") == 0, missing_report
        print("  missing cached assets are reported as a world failure")

    print("world stream: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
