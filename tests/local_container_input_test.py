#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end SDL window-input smoke for a local chest container.

Runs the native client with SDL's dummy video driver and
`--local-container-input-smoke`. The client places and opens a chest in its
local world, then pushes real SDL mouse-motion, mouse-button and keyboard
events through SDL_PushEvent: hover, left-click pickup/place, right-click
half-pickup/single-place, Shift-click quick move, number-key swap and Escape.
Each step is checked against the actual ContainerWindow and player inventory
state, not just callback counts.

The install also supplies solid-colour HUD crosshair and hotbar probe sprites.
The client counts those exact colours in the rendered frame: none may appear
while the local container is open, and both must appear with it closed so the
probe is proven to detect the HUD.

Usage: local_container_input_test.py <plusmc-client>
"""
from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

# Must match kLocalContainerCrosshairProbe and kLocalContainerHotbarProbe in
# client/window.cpp.
HUD_CROSSHAIR = (0xFA, 0x01, 0x7E, 0xFF)
HUD_HOTBAR = (0x01, 0xFA, 0xE7, 0xFF)
HUD_HOTBAR_SELECTION = (0xFA, 0xE7, 0x01, 0xFF)


def add_hud_probe_textures(install: Path) -> None:
    """Add solid HUD sprites so the rendered-frame probe can count them."""
    from asset_atlas_test import png, solid
    from world_mesh_test import VERSION

    jar = install / "versions" / VERSION / f"{VERSION}.jar"
    with zipfile.ZipFile(jar, "a") as archive:
        archive.writestr("assets/minecraft/textures/gui/sprites/hud/crosshair.png",
                         png(15, 15, solid(15, 15, HUD_CROSSHAIR)))
        archive.writestr("assets/minecraft/textures/gui/sprites/hud/hotbar.png",
                         png(182, 22, solid(182, 22, HUD_HOTBAR)))
        archive.writestr("assets/minecraft/textures/gui/sprites/hud/hotbar_selection.png",
                         png(24, 23, solid(24, 23, HUD_HOTBAR_SELECTION)))
    profile = jar.with_suffix(".json")
    data = json.loads(profile.read_text())
    data["downloads"]["client"]["sha1"] = hashlib.sha1(jar.read_bytes()).hexdigest()
    profile.write_text(json.dumps(data))


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: local_container_input_test.py <plusmc-client>", file=sys.stderr)
        return 2
    client = Path(sys.argv[1]).resolve()

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from world_mesh_test import make_install

    with tempfile.TemporaryDirectory(prefix="plusmc-local-container-input-") as temporary:
        root = Path(temporary)
        install = root / "install"
        make_install(install)
        add_hud_probe_textures(install)
        settings = root / "settings"
        settings.mkdir()
        (settings / "launcher.toml").write_text("")
        env = dict(os.environ)
        env["SDL_VIDEODRIVER"] = "dummy"
        env["PLUSMC_MINECRAFT_DIR"] = str(install)
        env["PLUSMC_ASSET_CACHE"] = str(root / "cache")
        run = subprocess.run(
            [str(client), "--window", "--local-container-input-smoke", "--frames", "3000",
             "--size", "640x360", "--launcher-settings", str(settings / "launcher.toml"),
             "--json"],
            text=True, capture_output=True, timeout=180, env=env)
        if run.returncode != 0:
            print(f"client exited {run.returncode}\nstdout: {run.stdout}\nstderr: {run.stderr}",
                  file=sys.stderr)
            return 1
        try:
            report = json.loads(run.stdout)
        except json.JSONDecodeError as exc:
            print(f"invalid JSON: {exc}\nstdout: {run.stdout}\nstderr: {run.stderr}",
                  file=sys.stderr)
            return 1
        ok = (report.get("ok") is True and
              report.get("local_container_input_ok") is True and
              report.get("local_container_input_error") == "" and
              report.get("local_container_hud_hidden") is True and
              report.get("local_container_hud_frames_checked", 0) > 0 and
              report.get("local_container_hud_open_crosshair_pixels") == 0 and
              report.get("local_container_hud_open_hotbar_pixels") == 0 and
              report.get("local_container_hud_closed_crosshair_pixels", 0) > 0 and
              report.get("local_container_hud_closed_hotbar_pixels", 0) > 0 and
              report.get("local_container_input_checks", 0) >= 20 and
              report.get("local_container_input_checks_passed") ==
              report.get("local_container_input_checks"))
        if not ok:
            print(f"local container input smoke failed: {json.dumps(report, indent=2)}\n"
                  f"stderr: {run.stderr}", file=sys.stderr)
            return 1
        print(f"local container input smoke: OK "
              f"({report['local_container_input_checks_passed']}/"
              f"{report['local_container_input_checks']} checks)")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
