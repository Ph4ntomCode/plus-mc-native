#!/usr/bin/env python3
"""Keep local game installations and server data read-only during wire tests.

Use synthetic fixtures for mutations. The Python audit hook catches filesystem
writes and explicit copies from watched roots, including through shutil.
"""

import os
import pathlib
import shutil
import sys

_ROOTS = set()
_installed = False

# Audit events whose argument (or arguments, for the two-path ones) name
# something a mutating filesystem call acts on.
_ONE_PATH = ("os.mkdir", "os.rmdir", "os.remove", "os.truncate", "os.chmod",
             "os.utime", "os.chown")
_TWO_PATHS = ("os.rename", "os.replace", "os.link", "os.symlink",
              "shutil.copyfile", "shutil.copytree")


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
        f"read-only ({event}). Use a synthetic fixture for mutation tests.")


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


def _check_copy_path(event, path):
    root = _root_containing(path)
    if root is not None:
        _refuse(event, path, root)


def _install_copy_guards():
    """Guard high-level copy helpers directly.

    Some Python builds (notably Windows shutil.copyfile paths) do not emit an
    audit event for the copy itself, so the audit hook alone can miss a copy
    whose source is inside the read-only data root. These wrappers keep the
    same contract on every platform.
    """
    original_copyfile = shutil.copyfile
    original_copy2 = shutil.copy2
    original_copytree = shutil.copytree

    def copyfile(src, dst, *args, **kwargs):
        _check_copy_path("shutil.copyfile", src)
        _check_copy_path("shutil.copyfile", dst)
        return original_copyfile(src, dst, *args, **kwargs)

    def copy2(src, dst, *args, **kwargs):
        _check_copy_path("shutil.copy2", src)
        _check_copy_path("shutil.copy2", dst)
        return original_copy2(src, dst, *args, **kwargs)

    def copytree(src, dst, *args, **kwargs):
        _check_copy_path("shutil.copytree", src)
        _check_copy_path("shutil.copytree", dst)
        return original_copytree(src, dst, *args, **kwargs)

    shutil.copyfile = copyfile
    shutil.copy2 = copy2
    shutil.copytree = copytree


def install(root):
    """Refuse Python-level writes anywhere under `root`. Idempotent."""
    global _installed
    _ROOTS.add(os.path.abspath(os.fspath(root)))
    if not _installed:
        _install_copy_guards()
        sys.addaudithook(_on_audit)
        _installed = True


def release(root):
    """Stop refusing writes under `root`, so a scratch fixture can be removed."""
    _ROOTS.discard(os.path.abspath(os.fspath(root)))


def watch_repo():
    """Protect the checkout data and installed games when present."""
    home = pathlib.Path.home()
    roots = [pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla",
             home / ".dawn/cache/minecraft", home / ".minecraft",
             home / "Library/Application Support/minecraft"]
    if os.environ.get("APPDATA"):
        roots.append(pathlib.Path(os.environ["APPDATA"]) / ".minecraft")
    if os.environ.get("PLUSMC_MINECRAFT_DIR"):
        roots.append(pathlib.Path(os.environ["PLUSMC_MINECRAFT_DIR"]).expanduser())
    for root in roots:
        if root.is_dir():
            install(root)
            install(root.resolve())
