#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Audit an installed Minecraft game. Only a metadata report is saved."""

from __future__ import annotations

import argparse
import json
import os
import hashlib
import sys
import zipfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parent.parent


def default_minecraft_dir() -> Path | None:
    """The standard Java Edition game directory, when it exists."""
    env = os.environ.get("PLUSMC_MINECRAFT_DIR")
    if env:
        path = Path(env).expanduser()
        return path if path.is_dir() else None
    home = Path.home()
    if sys.platform == "darwin":
        candidates = [home / "Library" / "Application Support" / "minecraft"]
    elif os.name == "nt":
        appdata = os.environ.get("APPDATA")
        candidates = [Path(appdata) / ".minecraft"] if appdata else []
    else:
        candidates = [home / ".minecraft"]
        xdg = os.environ.get("XDG_DATA_HOME")
        if xdg:
            candidates.append(Path(xdg) / "minecraft")
    candidates.insert(0, home / ".dawn/cache/minecraft")
    for candidate in candidates:
        if (candidate / "versions").is_dir():
            return candidate
    return None


def installed_jar(path: Path) -> Path:
    path = path.expanduser().resolve()
    if not path.is_file() or path.suffix != ".jar" or path.parent.parent.name != "versions":
        raise ValueError(f"Expected an installed jar under versions/<profile>/: {path}")
    profile = _read_json(path.with_suffix(".json"))
    try:
        digest = profile["downloads"]["client"]["sha1"]
        if digest != hashlib.sha1(path.read_bytes()).hexdigest():
            raise ValueError(f"Client jar disagrees with installed profile: {path}")
    except (TypeError, KeyError) as error:
        raise ValueError(f"Missing or invalid installed profile: {path}") from error
    return path


def find_client_jar(repo: Path = REPO, version: str | None = None,
                    root: Path | None = None) -> Path | None:
    explicit = os.environ.get("PLUSMC_CLIENT_JAR")
    if explicit and root is None:
        jar = installed_jar(Path(explicit))
        return jar if not version or jar.parent.name == version else None
    root = root or default_minecraft_dir()
    if not root:
        return None
    jars = (p for p in (root / "versions").glob("*/*.jar")
            if not version or p.parent.name == version)
    best = max(jars, key=lambda p: (p.parent.name == "26.3", p.parent.name.startswith("26."),
                                    p.stat().st_mtime), default=None)
    return installed_jar(best) if best else None


def safe_asset_rel(name: str) -> str | None:
    """Accept a relative asset path, refusing traversal and absolute names."""
    if not name or "\x00" in name or "\\" in name or name.startswith("/"):
        return None
    parts = name.split("/")
    if any(part in ("", ".", "..") for part in parts):
        return None
    if ":" in parts[0]:
        return None
    return "/".join(parts)


def _read_json(path: Path | None) -> dict[str, Any] | None:
    if path is None:
        return None
    try:
        doc = json.loads(path.read_text())
    except (OSError, ValueError):
        return None
    return doc if isinstance(doc, dict) else None


def _jar_version(jar: Path | None) -> dict[str, Any]:
    if jar is None:
        return {}
    try:
        with zipfile.ZipFile(jar) as archive:
            doc = json.loads(archive.read("version.json"))
    except (KeyError, OSError, ValueError, zipfile.BadZipFile):
        return {}
    return doc if isinstance(doc, dict) else {}


def _infer_version(jar: Path | None, version_doc: dict[str, Any]) -> str:
    value = version_doc.get("id")
    if isinstance(value, str) and value:
        return value
    if jar is not None and jar.name.startswith("client-") and jar.name.endswith(".jar"):
        return jar.name[len("client-"):-len(".jar")]
    return "unknown"


def _index_id_from_doc(doc: dict[str, Any]) -> str | None:
    asset_index = doc.get("assetIndex")
    if isinstance(asset_index, dict):
        value = asset_index.get("id")
        if isinstance(value, str) and value:
            return value
    if isinstance(asset_index, str) and asset_index:
        return asset_index
    # Older version JSONs spell the id at the top level.
    value = doc.get("assets")
    if isinstance(value, str) and value:
        return value
    return None


def discover_asset_index_id(
    version: str,
    jar_doc: dict[str, Any],
    minecraft_dir: Path | None,
    repo: Path = REPO,
) -> str | None:
    """Find the asset index belonging to this exact version."""
    value = _index_id_from_doc(jar_doc)
    if value:
        return value
    candidates: list[Path] = []
    if minecraft_dir is not None and version != "unknown":
        candidates.extend([
            minecraft_dir / "versions" / version / f"{version}.json",
            minecraft_dir / "versions" / version / "version.json",
        ])
    for path in candidates:
        value = _index_id_from_doc(_read_json(path) or {})
        if value:
            return value
    return None


def audit_assets(
    *,
    client_jar: Path | None,
    assets_dir: Path | None,
    index_id: str | None,
    out: Path,
    repo: Path = REPO,
    version: str | None = None,
    minecraft_dir: Path | None = None,
) -> dict[str, Any]:
    """Verify jar assets and, when available, the matching asset store."""
    if not client_jar:
        raise ValueError("An installed client jar and launcher profile are required")
    jar = installed_jar(client_jar)
    game = jar.parents[2]
    if minecraft_dir is not None and game != minecraft_dir.resolve():
        raise ValueError("Client jar belongs to another installation")
    if assets_dir is not None and assets_dir.resolve() != (game / "assets").resolve():
        raise ValueError("Use this installation's own asset store")
    profile = _read_json(jar.with_suffix(".json")) or {}
    index = profile.get("assetIndex")
    expected = _index_id_from_doc(profile)
    if not expected or not isinstance(index, dict) or safe_asset_rel(expected) != expected or "/" in expected:
        raise ValueError("Missing or invalid installed asset index id")
    if index_id and index_id != expected:
        raise ValueError("Requested index disagrees with the installed profile")
    index_id = expected
    version = version or _infer_version(jar, _jar_version(jar))
    index_path = assets_dir / "indexes" / f"{index_id}.json" if assets_dir else None
    index_doc = None
    if index_path and index_path.exists():
        data = index_path.read_bytes()
        if hashlib.sha1(data).hexdigest() != index.get("sha1"):
            raise ValueError("Installed asset index disagrees with the launcher profile")
        index_doc = json.loads(data)
    out = out.resolve()
    report = out / "_manifest.json"
    if out == game or game in out.parents or report.is_symlink() or (report.exists() and report.stat().st_nlink != 1):
        raise ValueError("Choose a separate report directory outside the game installation")
    out.mkdir(parents=True, exist_ok=True)
    sizes: dict[str, int] = {}
    from_jar = 0
    from_index = 0
    missing: list[str] = []
    skipped: list[str] = []

    if jar is not None:
        with zipfile.ZipFile(jar) as archive:
            for info in archive.infolist():
                if info.is_dir() or not info.filename.startswith("assets/"):
                    continue
                rel = safe_asset_rel(info.filename[len("assets/"):])
                if rel is None:
                    skipped.append(info.filename)
                    continue
                with archive.open(info) as src:
                    sizes[rel] = len(src.read())
                from_jar += 1

    if index_doc is not None:
        objects = index_doc.get("objects")
        if not isinstance(objects, dict):
            raise ValueError(f"{index_path}: no objects map")
        assert assets_dir is not None
        for logical, meta in objects.items():
            logical = str(logical)
            rel = safe_asset_rel(logical)
            if rel is None:
                skipped.append(logical)
                continue
            if not isinstance(meta, dict):
                missing.append(logical)
                continue
            digest = meta.get("hash")
            if not isinstance(digest, str) or len(digest) != 40:
                missing.append(logical)
                continue
            digest = digest.lower()
            if any(c not in "0123456789abcdef" for c in digest):
                missing.append(logical)
                continue
            obj = assets_dir / "objects" / digest[:2] / digest
            if not obj.is_file():
                missing.append(logical)
                continue
            expected = meta.get("size")
            if isinstance(expected, int) and expected >= 0 and obj.stat().st_size != expected:
                missing.append(logical)
                continue
            with obj.open("rb") as src:
                if hashlib.sha1(src.read()).hexdigest() != digest:
                    missing.append(logical)
                    continue
                sizes[rel] = obj.stat().st_size
            from_index += 1

    manifest: dict[str, Any] = {
        "version": version,
        "assetIndex": index_id,
        "clientJar": str(jar) if jar is not None else None,
        "assetStore": str(assets_dir) if assets_dir is not None else None,
        "assetIndexFile": str(index_path) if index_doc is not None else None,
        "indexAvailable": index_doc is not None,
        "files": len(sizes),
        "bytes": sum(sizes.values()),
        "fromJar": from_jar,
        "fromIndex": from_index,
        "missingCount": len(missing),
        "missingObjects": missing[:50],
        "skippedCount": len(skipped),
        "skippedEntries": skipped[:50],
        "generatedAtUtc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }
    (out / "_manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return manifest


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Check the installed game and write a metadata report")
    parser.add_argument("--minecraft-dir", type=Path,
                        help="Java Edition game directory (or PLUSMC_MINECRAFT_DIR)")
    parser.add_argument("--assets-dir", type=Path,
                        help="the game's assets/ directory (contains indexes/ and objects/)")
    parser.add_argument("--client-jar", type=Path,
                        help="installed client jar")
    parser.add_argument("--index", dest="index_id",
                        help="asset-index id (default: from the version metadata)")
    parser.add_argument("--version",
                        help="version id (default: the client jar's version.json)")
    parser.add_argument("--out", type=Path,
                        help="report directory (default: ~/.plusmc/asset-audits/<version>)")
    parser.add_argument("--strict", action="store_true",
                        help="fail when the asset index or any indexed object is missing")
    parser.add_argument("--json", action="store_true",
                        help="print the manifest as JSON")
    args = parser.parse_args(argv)

    root = args.minecraft_dir.expanduser() if args.minecraft_dir else None
    jar = installed_jar(args.client_jar) if args.client_jar else find_client_jar(REPO, args.version, root)
    if not jar:
        parser.error("No installed client found. Set PLUSMC_MINECRAFT_DIR.")
    minecraft_dir = root or jar.parents[2]
    assets_dir = args.assets_dir.expanduser() if args.assets_dir else minecraft_dir / "assets"
    version_doc = _jar_version(jar)
    version = args.version or _infer_version(jar, version_doc)
    if version == "unknown" and args.out is None:
        parser.error("cannot infer the version; pass --version or --out")
    if version in (".", "..") or any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-"
           for c in version):
        parser.error(f"version id has unsafe characters: {version!r}")
    index_id = args.index_id or discover_asset_index_id(
        version, version_doc, minecraft_dir, REPO)
    out = (args.out.expanduser()
           if args.out is not None else Path.home() / ".plusmc" / "asset-audits" / version)

    result = audit_assets(
        client_jar=jar,
        assets_dir=assets_dir,
        index_id=index_id,
        out=out,
        repo=REPO,
        version=version,
        minecraft_dir=minecraft_dir,
    )

    if not result["indexAvailable"]:
        if result["assetIndex"]:
            print(f"warning: asset index {result['assetIndex']} was not found under "
                  f"{assets_dir / 'indexes' if assets_dir else '(no assets directory)'}; "
                  "store-only assets such as sounds are absent", file=sys.stderr)
        else:
            print("warning: no asset-index id; store-only assets such as sounds are absent",
                  file=sys.stderr)
    if result["missingCount"]:
        print(f"warning: {result['missingCount']} indexed objects are missing from the store "
              f"(first: {result['missingObjects'][0]})", file=sys.stderr)

    if args.json:
        print(json.dumps(result, indent=2))
    else:
        if result["clientJar"]:
            print(f"client jar:   {result['clientJar']} ({result['fromJar']} assets)")
        if result["assetIndex"]:
            state = "available" if result["indexAvailable"] else "missing"
            print(f"asset index: {result['assetIndex']} ({state}; "
                  f"{result['fromIndex']} objects verified)")
        print(f"checked:     {result['files']} files, "
              f"{result['bytes'] / 1_000_000:.1f} MB -> {out}")

    if args.strict and (result["missingCount"] or not result["indexAvailable"]):
        return 1
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError, zipfile.BadZipFile) as error:
        sys.exit(str(error))
