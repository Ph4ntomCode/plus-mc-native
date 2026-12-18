#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fetch the pinned Paper server JAR, without bundling it.

The +MC bridge can only inherit Paper's compatibility by running Paper's own
server classes (docs/PAPER_100_PLAN.md). Paper is never redistributed here:
this tool asks PaperMC's Fill API for one immutable build, records the build's
SHA-256 and Java minimum in a profile, downloads the jar into the user's cache,
verifies the bytes before they are renamed into place, and refuses to guess.

`resolve` prints the profile and never downloads. `fetch` downloads once and
then serves cache hits without the network. `--accept-eula` is required to
fetch, because running the jar accepts Mojang's EULA; this tool never writes a
server directory and never edits an `eula.txt`.

PaperMC retired API v2 (HTTP 410); this tool uses Fill v3 only:

  GET /v3/projects/paper/versions/{version}
  GET /v3/projects/paper/versions/{version}/builds
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import tempfile
from pathlib import Path
from typing import Any
from urllib.error import HTTPError, URLError
from urllib.parse import quote, urlparse
from urllib.request import Request, urlopen

PROFILE_SCHEMA = "plusmc.paper-artifact-profile.v1"
DEFAULT_API_BASE = "https://fill.papermc.io"
PUBLIC_SOURCE = "https://fill.papermc.io/v3/projects/paper/versions/{version}/builds"
EULA_URL = "https://www.minecraft.net/en-us/eula"
USER_AGENT = "plusmc-paper-artifact/1"
DEFAULT_TIMEOUT = 30.0
MAX_METADATA_BYTES = 16 * 1024 * 1024
MAX_ARTIFACT_BYTES = 256 * 1024 * 1024
HASH_CHUNK = 1024 * 1024
PROFILE_NAME = "artifact.profile.json"
VERSION_RE = re.compile(r"[0-9A-Za-z][0-9A-Za-z._-]{0,63}")
SHA256_RE = re.compile(r"[0-9a-f]{64}")


class ArtifactError(RuntimeError):
    """A refusal that an operator can act on."""


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(HASH_CHUNK), b""):
            digest.update(block)
    return digest.hexdigest()


def validate_version(version: str) -> str:
    if not VERSION_RE.fullmatch(version):
        raise ArtifactError(
            f"invalid Paper version {version!r}: expected a version such as 26.3"
        )
    return version


def api_base_url(value: str) -> str:
    parsed = urlparse(value)
    if parsed.scheme not in ("http", "https") or not parsed.netloc:
        raise ArtifactError(f"--api-base must be an http(s) URL, got {value!r}")
    return value.rstrip("/")


def download_base_url(value: str | None) -> str | None:
    if value is None:
        return None
    parsed = urlparse(value)
    if parsed.scheme not in ("http", "https") or not parsed.netloc:
        raise ArtifactError(f"--download-base must be an http(s) URL, got {value!r}")
    return value.rstrip("/")


def http_json(url: str, timeout: float) -> Any:
    request = Request(url, headers={"User-Agent": USER_AGENT, "Accept": "application/json"})
    try:
        with urlopen(request, timeout=timeout) as response:
            if response.status != 200:
                raise ArtifactError(f"{url}: HTTP {response.status}")
            body = response.read(MAX_METADATA_BYTES + 1)
    except HTTPError as error:
        raise ArtifactError(f"{url}: HTTP {error.code} {error.reason}") from error
    except (URLError, TimeoutError) as error:
        reason = getattr(error, "reason", error)
        raise ArtifactError(
            f"{url}: cannot reach PaperMC Fill ({reason}); "
            "use --offline to run from the cache"
        ) from error
    if len(body) > MAX_METADATA_BYTES:
        raise ArtifactError(f"{url}: response is larger than this tool accepts")
    try:
        return json.loads(body)
    except json.JSONDecodeError as error:
        raise ArtifactError(f"{url}: response is not JSON ({error})") from error


def fetch_builds(api_base: str, version: str, timeout: float) -> list[dict[str, Any]]:
    url = f"{api_base}/v3/projects/paper/versions/{version}/builds"
    payload = http_json(url, timeout)
    if not isinstance(payload, list) or not payload:
        raise ArtifactError(f"{url}: expected a non-empty array of builds")
    builds: list[dict[str, Any]] = []
    for item in payload:
        if not isinstance(item, dict) or not isinstance(item.get("id"), int):
            raise ArtifactError(f"{url}: a build entry has no integer id")
        if not isinstance(item.get("downloads"), dict):
            raise ArtifactError(f"{url}: build {item['id']} has no downloads object")
        builds.append(item)
    return builds


def fetch_java_minimum(api_base: str, version: str, timeout: float) -> int | None:
    """The minimum Java major for this Paper version, or None if unavailable."""
    try:
        payload = http_json(f"{api_base}/v3/projects/paper/versions/{version}", timeout)
    except ArtifactError:
        return None
    try:
        minimum = payload["version"]["java"]["version"]["minimum"]
    except (KeyError, TypeError):
        return None
    return minimum if isinstance(minimum, int) and minimum > 0 else None


def select_build(builds: list[dict[str, Any]], requested: int | None) -> dict[str, Any]:
    if requested is not None:
        for build in builds:
            if build["id"] == requested:
                return build
        known = ", ".join(str(build["id"]) for build in builds[:12])
        raise ArtifactError(
            f"Paper build {requested} is not published for this version "
            f"(known builds: {known})"
        )
    for build in builds:
        if str(build.get("channel", "")).upper() == "STABLE":
            return build
    return builds[0]


def rebase_download(url: str, base: str | None) -> str:
    if base is None:
        return url
    name = Path(urlparse(url).path).name
    if not name:
        raise ArtifactError(f"cannot derive a file name from download URL {url!r}")
    return f"{base}/{quote(name)}"


def resolve_profile(
    api_base: str,
    version: str,
    build_id: int | None,
    download_base: str | None,
    timeout: float,
) -> dict[str, Any]:
    validate_version(version)
    builds = fetch_builds(api_base, version, timeout)
    build = select_build(builds, build_id)
    download = build["downloads"].get("server:default")
    if not isinstance(download, dict):
        raise ArtifactError(
            f"Paper build {build['id']} has no server:default download"
        )
    name = download.get("name")
    url = download.get("url")
    size = download.get("size")
    checksums = download.get("checksums")
    if not isinstance(name, str) or not name or Path(name).name != name:
        raise ArtifactError(f"Paper build {build['id']}: unusable file name {name!r}")
    if not isinstance(url, str) or not url:
        raise ArtifactError(f"Paper build {build['id']}: no download URL")
    digest = checksums.get("sha256") if isinstance(checksums, dict) else None
    digest = str(digest or "").lower()
    if not SHA256_RE.fullmatch(digest):
        raise ArtifactError(
            f"Paper build {build['id']}: Fill published no usable SHA-256, so "
            "this tool will not download it"
        )
    if not isinstance(size, int) or size <= 0 or size > MAX_ARTIFACT_BYTES:
        raise ArtifactError(f"Paper build {build['id']}: unusable declared size {size!r}")

    commits = build.get("commits")
    commit = ""
    if isinstance(commits, list) and commits and isinstance(commits[0], dict):
        commit = str(commits[0].get("sha", ""))

    profile: dict[str, Any] = {
        "schema": PROFILE_SCHEMA,
        "version": version,
        "build": build["id"],
        "channel": str(build.get("channel", "")),
        "file": name,
        "url": rebase_download(url, download_base),
        "sha256": digest,
        "size": size,
        "java_minimum": fetch_java_minimum(api_base, version, timeout),
        "source": PUBLIC_SOURCE.format(version=version),
        "build_time": str(build.get("time", "")),
        "commit": commit,
    }
    return profile


def cache_root(explicit: str | None) -> Path:
    if explicit:
        return Path(explicit).expanduser()
    configured = os.environ.get("PLUSMC_CONFIG_DIR")
    if configured:
        return Path(configured).expanduser() / "paper-artifacts"
    return Path.home() / ".plusmc" / "paper-artifacts"


def contained(root: Path, path: Path) -> Path:
    """Resolve `path` and refuse it when it escapes `root`."""
    resolved = path.resolve()
    try:
        resolved.relative_to(root.resolve())
    except ValueError as error:
        raise ArtifactError(f"refusing a cache path outside {root}: {path}") from error
    return resolved


def build_directory(root: Path, version: str, build_id: int) -> Path:
    return contained(root, root / version / str(build_id))


def discover_cache(
    root: Path, version: str, build_id: int | None
) -> list[tuple[dict[str, Any], Path]]:
    """Cached profiles, newest build first. Never touches the network."""
    candidates: list[Path] = []
    if build_id is not None:
        candidates = [root / version / str(build_id) / PROFILE_NAME]
    else:
        version_dir = root / version
        if version_dir.is_dir():
            candidates = sorted(
                version_dir.glob(f"*/{PROFILE_NAME}"),
                key=lambda path: path.parent.name,
                reverse=True,
            )
    found: list[tuple[dict[str, Any], Path]] = []
    for candidate in candidates:
        if not candidate.is_file():
            continue
        try:
            profile = json.loads(candidate.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        if (
            isinstance(profile, dict)
            and profile.get("schema") == PROFILE_SCHEMA
            and profile.get("version") == version
            and isinstance(profile.get("build"), int)
            and isinstance(profile.get("file"), str)
            and SHA256_RE.fullmatch(str(profile.get("sha256", "")).lower())
        ):
            found.append((profile, candidate))
    return found


def inspect_cache(
    root: Path, version: str, build_id: int | None
) -> tuple[dict[str, Any], Path, bool] | None:
    """The best cached profile and jar, plus whether the bytes still match."""
    found = discover_cache(root, version, build_id)
    if not found:
        return None
    if build_id is None and len(found) > 1:
        known = ", ".join(str(profile["build"]) for profile, _ in found)
        raise ArtifactError(
            f"several cached Paper {version} builds ({known}); pass --build <id>"
        )
    profile, profile_path = found[0]
    jar = contained(root, profile_path.parent / profile["file"])
    if not jar.is_file():
        return profile, jar, False
    return profile, jar, sha256_file(jar) == str(profile["sha256"]).lower()


def write_json_atomic(path: Path, payload: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(
        prefix=".paper-profile-", suffix=".part", dir=path.parent
    )
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
            json.dump(payload, stream, indent=2, sort_keys=False)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    except BaseException:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass
        raise


def download(url: str, destination: Path, profile: dict[str, Any], timeout: float) -> None:
    """Download and verify into `destination`; leave nothing behind on failure."""
    expected_size = int(profile["size"])
    digest = hashlib.sha256()
    written = 0
    request = Request(url, headers={"User-Agent": USER_AGENT, "Accept": "*/*"})
    try:
        with urlopen(request, timeout=timeout) as response:
            if response.status != 200:
                raise ArtifactError(f"{url}: HTTP {response.status}")
            declared = response.headers.get("Content-Length")
            if declared is not None and declared.isdigit() and int(declared) > MAX_ARTIFACT_BYTES:
                raise ArtifactError(f"{url}: declares more than this tool accepts")
            with destination.open("wb") as stream:
                while True:
                    block = response.read(HASH_CHUNK)
                    if not block:
                        break
                    written += len(block)
                    if written > MAX_ARTIFACT_BYTES:
                        raise ArtifactError(f"{url}: download exceeds the size ceiling")
                    if written > expected_size:
                        raise ArtifactError(
                            f"{url}: download is larger than the declared "
                            f"{expected_size} bytes"
                        )
                    digest.update(block)
                    stream.write(block)
    except HTTPError as error:
        raise ArtifactError(f"{url}: HTTP {error.code} {error.reason}") from error
    except (URLError, TimeoutError) as error:
        reason = getattr(error, "reason", error)
        raise ArtifactError(f"{url}: download failed ({reason})") from error
    if written != expected_size:
        raise ArtifactError(
            f"{profile['file']}: downloaded {written} bytes, expected {expected_size}"
        )
    actual = digest.hexdigest()
    if actual != str(profile["sha256"]).lower():
        raise ArtifactError(
            f"SHA-256 mismatch for {profile['file']}: expected {profile['sha256']}, "
            f"got {actual}"
        )


def human_size(count: int) -> str:
    if count >= 1024 * 1024:
        return f"{count / (1024 * 1024):.0f} MiB"
    if count >= 1024:
        return f"{count / 1024:.0f} KiB"
    return f"{count} bytes"


def report_hit(profile: dict[str, Any], jar: Path) -> None:
    print(
        f"paper-artifact: cache hit {profile['file']} "
        f"(sha256 {profile['sha256']}) at {jar}"
    )


def command_resolve(args: argparse.Namespace) -> int:
    profile = resolve_profile(
        api_base_url(args.api_base),
        validate_version(args.version),
        args.build,
        download_base_url(args.download_base),
        args.timeout,
    )
    print(json.dumps(profile, indent=2, sort_keys=False))
    return 0


def command_fetch(args: argparse.Namespace) -> int:
    if not args.accept_eula:
        raise ArtifactError(
            "refusing to fetch Paper without --accept-eula: pass it only after you "
            f"accept the Minecraft EULA ({EULA_URL}). +MC does not bundle Paper."
        )
    version = validate_version(args.version)
    root = cache_root(args.cache_dir)
    root.mkdir(parents=True, exist_ok=True)
    root = root.resolve()

    if args.offline:
        cached = inspect_cache(root, version, args.build)
        if cached is None:
            wanted = f" build {args.build}" if args.build is not None else ""
            raise ArtifactError(
                f"offline and no verified cache for Paper {version}{wanted} under "
                f"{root}; run once with network to fetch it"
            )
        profile, jar, intact = cached
        if not intact:
            raise ArtifactError(
                f"cached {profile['file']} does not match its pinned SHA-256; "
                "run once without --offline to fetch it again"
            )
        report_hit(profile, jar)
        return 0

    profile: dict[str, Any]
    if args.build is not None:
        cached = inspect_cache(root, version, args.build)
        if cached is not None and cached[2]:
            report_hit(cached[0], cached[1])
            return 0
        if cached is not None and not cached[2]:
            print(
                f"paper-artifact: cached {cached[0]['file']} fails its pinned SHA-256; "
                "fetching it again",
                file=sys.stderr,
            )
            for path in (cached[1], cached[1].parent / PROFILE_NAME):
                try:
                    path.unlink()
                except FileNotFoundError:
                    pass

    profile = resolve_profile(
        api_base_url(args.api_base),
        version,
        args.build,
        download_base_url(args.download_base),
        args.timeout,
    )
    jar = contained(root, build_directory(root, version, profile["build"]) / profile["file"])
    if jar.is_file() and sha256_file(jar) == str(profile["sha256"]).lower():
        write_json_atomic(jar.parent / PROFILE_NAME, profile)
        report_hit(profile, jar)
        return 0
    jar.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(
        prefix=".paper-artifact-", suffix=".part", dir=jar.parent
    )
    os.close(descriptor)
    temporary_path = Path(temporary)
    try:
        download(profile["url"], temporary_path, profile, args.timeout)
        os.replace(temporary_path, jar)
    finally:
        try:
            temporary_path.unlink()
        except FileNotFoundError:
            pass
    write_json_atomic(jar.parent / PROFILE_NAME, profile)
    print(
        f"paper-artifact: fetched {profile['file']} "
        f"(sha256 {profile['sha256']}, {human_size(int(profile['size']))}) into {jar}"
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Resolve or fetch a pinned Paper server JAR from PaperMC Fill.",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    def common(sub: argparse.ArgumentParser) -> None:
        sub.add_argument("--version", required=True, help="Paper/Minecraft version, e.g. 26.3")
        sub.add_argument("--build", type=int, default=None, help="exact build id (default: latest stable)")
        sub.add_argument("--api-base", default=DEFAULT_API_BASE, help="Fill API base URL")
        sub.add_argument(
            "--download-base",
            default=None,
            help="serve the download from this base instead of the URL Fill returns",
        )
        sub.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT, help="HTTP timeout seconds")

    resolve = subparsers.add_parser("resolve", help="print the pinned profile; download nothing")
    common(resolve)
    resolve.set_defaults(handler=command_resolve)

    fetch = subparsers.add_parser("fetch", help="download, verify and cache the server JAR")
    common(fetch)
    fetch.add_argument("--cache-dir", default=None, help="artifact cache (default ~/.plusmc/paper-artifacts)")
    fetch.add_argument("--accept-eula", action="store_true", help="accept the Minecraft EULA and fetch")
    fetch.add_argument("--offline", action="store_true", help="use only the cache; never touch the network")
    fetch.set_defaults(handler=command_fetch)
    return parser


def main() -> int:
    args = build_parser().parse_args()
    if args.timeout <= 0 or args.timeout > 600:
        print("paper-artifact: --timeout must be between 0 and 600 seconds", file=sys.stderr)
        return 2
    if args.build is not None and args.build <= 0:
        print("paper-artifact: --build must be a positive integer", file=sys.stderr)
        return 2
    try:
        return int(args.handler(args))
    except ArtifactError as error:
        print(f"paper-artifact: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
