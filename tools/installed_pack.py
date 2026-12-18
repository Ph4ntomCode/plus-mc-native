# SPDX-License-Identifier: GPL-3.0-or-later
"""Read-only paths in a verified installed datapack. No filesystem fallback."""
from dataclasses import dataclass
from fnmatch import fnmatchcase
from pathlib import PurePosixPath
from zipfile import ZipFile

from vanilla_assets import find_client_jar, safe_asset_rel


@dataclass(frozen=True)
class PackPath:
    archive: ZipFile
    path: PurePosixPath

    def __truediv__(self, name):
        if not safe_asset_rel(str(name)):
            raise ValueError(f"Invalid datapack path {name!r}")
        return PackPath(self.archive, self.path / name)

    def __lt__(self, other):
        return self.path < other.path

    def __str__(self):
        return str(self.path)

    @property
    def parent(self):
        return PackPath(self.archive, self.path.parent)

    @property
    def name(self):
        return self.path.name

    @property
    def stem(self):
        return self.path.stem

    def relative_to(self, base):
        return self.path.relative_to(base.path)

    def read_bytes(self):
        return self.archive.read(str(self.path))

    def read_text(self, encoding="utf-8"):
        return self.read_bytes().decode(encoding)

    def is_file(self):
        return str(self.path) in self.archive.NameToInfo

    def is_dir(self):
        return any(name.startswith(f"{self}/") for name in self.archive.namelist())

    def glob(self, pattern):
        depth = pattern.count('/')
        return (p for p in self.rglob(pattern) if len(p.relative_to(self).parts) == depth + 1)

    def rglob(self, pattern):
        prefix = f"{self}/"
        for name in self.archive.namelist():
            if name.startswith(prefix) and fnmatchcase(name[len(prefix):], pattern) and not name.endswith('/'):
                yield self / name[len(prefix):]


def installed_pack(version="26.2"):
    jar = find_client_jar(version=version)
    if not jar:
        raise SystemExit(f"Minecraft {version} installation required. Set PLUSMC_MINECRAFT_DIR.")
    return PackPath(ZipFile(jar, "r"), PurePosixPath("data/minecraft"))
