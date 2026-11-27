#!/usr/bin/env python3
"""Mojang's data is borrowed, never taken: nothing may write into data/vanilla.

The extracted jars are gitignored (`.gitignore`: `data/vanilla/`), so a test that
"caches" something by extracting into that tree quietly turns a local download
into an undeclared fixture: the next machine's tree lacks it, and `git status`
cannot tell you, because the whole tree is ignored.

`install()` makes that class of bug loud where it happens instead of at review
time. It hangs a PEP 578 audit hook off the interpreter, so it sees every
Python-level write — `open`, `os.mkdir`, `shutil.copy`, a library's own cache —
and raises `PermissionError` on a path under a watched root. The cost is a
string prefix test per open, which does not measure next to the seconds a wire
test spends booting a server; `wire_client` installs it on the repo's data root
at import, so every wire test gets it without a line of its own.

Preparing the tree is `tools/vanilla-data`'s job and it runs outside the tests.
A test that wants a file from the tree copies it to a temporary directory first.
"""

import os
import pathlib
import sys

_ROOTS = set()
_installed = False

# Audit events whose argument (or arguments, for the two-path ones) name
# something a mutating filesystem call acts on.
_ONE_PATH = ("os.mkdir", "os.rmdir", "os.remove", "os.truncate", "os.chmod",
             "os.utime", "os.chown")
_TWO_PATHS = ("os.rename", "os.replace", "os.link", "os.symlink")


def _root_containing(path):
    try:
        full = os.path.abspath(os.fspath(path))
    except (TypeError, ValueError):
        return None
    for root in _ROOTS:
        if full == root or full.startswith(root + os.sep):
            return root
    return None


def _opens_for_write(mode, flags):
    if isinstance(mode, str):
        return any(flag in mode for flag in "wax+")
    if isinstance(flags, int):
        return bool(flags & (os.O_WRONLY | os.O_RDWR | os.O_CREAT | os.O_TRUNC
                             | os.O_APPEND))
    return False


def _refuse(event, path, root):
    raise PermissionError(
        f"{path} is inside {root}, which holds Mojang's data and is borrowed "
        f"read-only ({event}). Copy what you need into a temporary directory "
        "instead of writing into the tree; see tests/vanilla_data_guard.py")


def _on_audit(event, args):
    if not _ROOTS:
        return
    try:
        if event == "open":
            path, mode, flags = args
            if _opens_for_write(mode, flags):
                root = _root_containing(path)
                if root is not None:
                    _refuse(event, path, root)
        elif event in _ONE_PATH:
            root = _root_containing(args[0])
            if root is not None:
                _refuse(event, args[0], root)
        elif event in _TWO_PATHS:
            for path in args[:2]:
                root = _root_containing(path)
                if root is not None:
                    _refuse(event, path, root)
    except (IndexError, TypeError):
        return


def install(root):
    """Refuse Python-level writes anywhere under `root`. Idempotent."""
    global _installed
    _ROOTS.add(os.path.abspath(os.fspath(root)))
    if not _installed:
        sys.addaudithook(_on_audit)
        _installed = True


def watch_repo():
    """Guard this checkout's data root, when the machine has one.

    Called from `wire_client`'s import, so a wire test never opts in and never
    has to remember: the tree is either absent (nothing to protect, nothing
    installed) or guarded for the life of the process.
    """
    root = pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla"
    if root.is_dir():
        install(root)
