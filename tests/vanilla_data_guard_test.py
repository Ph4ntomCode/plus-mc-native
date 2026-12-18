#!/usr/bin/env python3
"""The guard on data/vanilla has to bite, or it is decoration.

A hook that quietly stopped intercepting — a path comparison that grew a bug, an
exception swallowed somewhere in the audit machinery — would leave every wire
test green while the tree underneath them was writable again. So the guard gets
its own pass: a scratch tree standing in for data/vanilla, one refusal per write
path it claims to cover, and the reads and sibling directories it must not
refuse.
"""

import os
import pathlib
import shutil
import sys
import tempfile

import vanilla_data_guard


def main() -> int:
    base = pathlib.Path(tempfile.mkdtemp(prefix="vanilla-guard-"))
    root = base / "vanilla"
    sibling = base / "vanilla-copy"        # shares the prefix, is not inside
    root.mkdir()
    sibling.mkdir()
    inside = root / "assets" / "stone.png"
    inside.parent.mkdir()
    inside.write_bytes(b"png")
    other = sibling / "stone.png"
    other.write_bytes(b"png")

    vanilla_data_guard.install(root)

    # Reads, listings and a sibling tree whose name starts with the root's name
    # keep working: a guard that refused those would be switched off the day it
    # landed.
    assert inside.read_bytes() == b"png"
    assert inside.stat().st_size == 3
    assert "assets" in [entry.name for entry in root.iterdir()]
    other.write_bytes(b"ok")

    refused = []

    def refuses(what, call):
        try:
            call()
        except PermissionError as error:
            assert "borrowed" in str(error), (what, error)
            refused.append(what)
            return
        raise AssertionError(f"{what} was allowed under the data root")

    refuses("open for write", lambda: open(inside, "wb"))
    refuses("append", lambda: open(inside, "ab"))
    refuses("read/write", lambda: open(inside, "r+b"))
    refuses("create", lambda: open(root / "new.bin", "xb"))
    refuses("os.open", lambda: os.open(inside, os.O_WRONLY))
    refuses("copyfile", lambda: shutil.copyfile(other, inside))
    refuses("copy out", lambda: shutil.copy2(inside, other))
    refuses("copytree out", lambda: shutil.copytree(root, sibling / "copy"))
    assert other.read_bytes() == b"ok"
    refuses("mkdir", lambda: (root / "newdir").mkdir())
    refuses("remove", lambda: inside.unlink())
    refuses("rename in", lambda: other.rename(root / "moved.png"))
    refuses("rename out", lambda: inside.rename(sibling / "moved.png"))
    refuses("replace", lambda: other.replace(inside))
    refuses("truncate", lambda: os.truncate(inside, 0))
    refuses("chmod", lambda: inside.chmod(0o644))

    # Windows removes files with full paths, which the audit hook checks; release
    # the scratch root before deleting the fixture tree.
    vanilla_data_guard.release(root)
    shutil.rmtree(base)
    print(f"vanilla data guard: {len(refused)} write paths refused, "
          f"reads and sibling trees allowed OK")

    # And the wiring every wire test relies on: `watch_repo()` has to guard this
    # checkout's own tree. The probe's parent does not exist, so a guard that
    # failed to install fails with FileNotFoundError rather than leaving a file
    # behind in the 2 GB tree.
    repo_root = pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla"
    if repo_root.is_dir():
        vanilla_data_guard.watch_repo()
        probe = repo_root / "__vanilla_data_guard_probe__" / "x"
        try:
            open(probe, "wb")
        except PermissionError:
            print(f"vanilla data guard: {repo_root} is guarded for this process")
        else:
            raise AssertionError(f"watch_repo() let a write through into {probe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
