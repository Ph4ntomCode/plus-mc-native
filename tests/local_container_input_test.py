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

Usage: local_container_input_test.py <plusmc-client>
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path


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
