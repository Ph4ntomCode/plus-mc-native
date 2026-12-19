#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The JVM bridge's plugin front end (Phase 10, slice 1).

The bridge hosts unmodified Paper/Bukkit jars in an embedded JVM. Its loader
cannot start until it knows what the plugins directory contains and in what
order the plugins may be enabled, and that is what this test pins: real jars
built in Python (no JDK, no plugin binaries, no fixtures), each with a
`plugin.yml` or `paper-plugin.yml`, driven through `plusmc-bridge-plan plan`.

Covered here:
  * deterministic discovery and the alphabetical tie-break;
  * hard dependencies (`depend`, inline and block list) ordering, including a
    case-insensitive name and a chain;
  * `softdepend` and `loadbefore` ordering without requiring anything;
  * a missing hard dependency refusing the dependent and everything above it,
    with the absent name in the reason;
  * a hard-dependency cycle refusing every member and naming the cycle;
  * a soft cycle being broken by name order with a warning, not a refusal;
  * a duplicate plugin name refusing the later jar;
  * `libraries` carried for the host and a malformed coordinate warned about;
  * Paper's legacy required/optional lists and current server/bootstrap
    dependency sequence objects with required and BEFORE/AFTER ordering;
  * a jar with no manifest, a corrupt jar and a missing `name` each refused
    with their own reason, and non-jar files ignored.

Run: bridge_loader_test.py /path/to/plusmc-bridge-plan
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

TIMEOUT = 60


def make_jar(directory: Path, filename: str, manifest: str | None,
             manifest_name: str = "plugin.yml") -> Path:
    path = directory / filename
    with zipfile.ZipFile(path, "w") as archive:
        if manifest is not None:
            archive.writestr(manifest_name, manifest)
        archive.writestr("com/example/Plugin.class", b"\xca\xfe\xba\xbe")
    return path


def plugin(name: str, *, version: str = "1.0", main: str | None = None,
           extra: str = "") -> str:
    body = f"name: {name}\nversion: {version}\nmain: {main or f'com.example.{name}'}\n"
    return body + extra


def run(cli: Path, directory: Path, expect: int = 0) -> str:
    proc = subprocess.run([str(cli), "plan", str(directory)], text=True,
                          capture_output=True, timeout=TIMEOUT)
    if proc.returncode != expect:
        raise AssertionError(
            f"plusmc-bridge-plan exited {proc.returncode}, expected {expect}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
    return proc.stdout


def order(output: str) -> str:
    for line in output.splitlines():
        if line.startswith("order: "):
            return line[len("order: "):]
    raise AssertionError(f"no order line in:\n{output}")


def lines_starting(output: str, prefix: str) -> list[str]:
    return [line for line in output.splitlines() if line.startswith(prefix)]


def case_alphabetical(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "c.jar", plugin("charlie"))
        make_jar(directory, "a.jar", plugin("alpha"))
        make_jar(directory, "b.jar", plugin("bravo"))
        (directory / "notes.txt").write_text("not a plugin\n")
        output = run(cli, directory)
        assert order(output) == "alpha, bravo, charlie", output
        print("PASS discovery ignores non-jars and breaks ties by name")


def case_hard_dependencies(cli: Path) -> None:
    # Inline list, block list and a case-insensitive name in one graph:
    # bravo requires charlie, alpha requires BRAVO, delta requires a block list.
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar", plugin("alpha", extra="depend: [BRAVO]\n"))
        make_jar(directory, "b.jar", plugin("bravo", extra="depend: [charlie]\n"))
        make_jar(directory, "c.jar", plugin("charlie"))
        make_jar(directory, "d.jar", plugin("delta", extra="depend:\n  - alpha\n  - charlie\n"))
        output = run(cli, directory)
        assert order(output) == "charlie, bravo, alpha, delta", output
        print("PASS hard dependencies order the graph (inline, block list, any case)")


def case_ordering_only(cli: Path) -> None:
    # zulu must come first both for a softdepend of alpha and a loadbefore, and
    # neither edge may refuse anything when its target is absent.
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar", plugin("alpha", extra="softdepend: [zulu]\n"))
        make_jar(directory, "z.jar", plugin("zulu", extra="loadbefore: [alpha]\n"))
        output = run(cli, directory)
        assert order(output) == "zulu, alpha", output
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar",
                 plugin("alpha", extra="softdepend: [ghost]\nloadbefore: [spectre]\n"))
        output = run(cli, directory)
        assert order(output) == "alpha", output
        assert not lines_starting(output, "refused: "), output
        print("PASS softdepend/loadbefore order without requiring a target")


def case_missing_and_transitive(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar", plugin("alpha", extra="depend: [ghost]\n"))
        make_jar(directory, "b.jar", plugin("bravo", extra="depend: [alpha]\n"))
        make_jar(directory, "c.jar", plugin("charlie"))
        output = run(cli, directory, expect=1)
        assert order(output) == "charlie", output
        refused = lines_starting(output, "refused: ")
        assert any("alpha" in line and "requires 'ghost', which is not installed" in line
                   for line in refused), output
        assert any("bravo" in line and "requires 'alpha', which was refused" in line
                   for line in refused), output
        print("PASS a missing hard dependency refuses its dependents too")


def case_cycle(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar", plugin("Alpha", extra="depend: [Bravo]\n"))
        make_jar(directory, "b.jar", plugin("Bravo", extra="depend: [Alpha]\n"))
        make_jar(directory, "c.jar", plugin("Charlie"))
        output = run(cli, directory, expect=1)
        assert order(output) == "Charlie", output
        refused = lines_starting(output, "refused: ")
        assert len(refused) == 2, output
        assert all("part of a dependency cycle: Alpha -> Bravo -> Alpha" in line
                   for line in refused), output
        print("PASS a hard cycle is refused by name, not half-ordered")


def case_soft_cycle(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar", plugin("alpha", extra="softdepend: [zulu]\n"))
        make_jar(directory, "z.jar", plugin("zulu", extra="softdepend: [alpha]\n"))
        output = run(cli, directory)
        assert order(output) == "alpha, zulu", output
        assert any("soft dependency cycle broken by name order" in line
                   for line in lines_starting(output, "warning: ")), output
        print("PASS a soft cycle is broken by name order with a warning")


def case_duplicate(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar", plugin("demo"))
        make_jar(directory, "b.jar", plugin("DEMO"))
        output = run(cli, directory, expect=1)
        assert order(output) == "demo", output
        refused = lines_starting(output, "refused: ")
        assert len(refused) == 1 and "duplicate plugin name 'DEMO'" in refused[0], output
        assert "(also declared by a.jar)" in refused[0], output
        print("PASS a duplicate plugin name refuses the later jar")


def case_libraries(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "a.jar", plugin(
            "alpha",
            extra="libraries:\n"
                  "  - com.example:first:1.0\n"
                  "libraries-extra:\n"
                  "  - ignored\n"))
        make_jar(directory, "b.jar", plugin(
            "bravo", extra="libraries: [org.example:second:2.1, oops]\n"))
        output = run(cli, directory)
        libraries = lines_starting(output, "library: ")
        assert "library: alpha: com.example:first:1.0" in libraries, output
        assert "library: bravo: org.example:second:2.1" in libraries, output
        warnings = lines_starting(output, "warning: ")
        assert any("'oops'" in line and "not group:artifact:version" in line
                   for line in warnings), output
        print("PASS libraries are carried and a malformed coordinate is warned about")


def case_paper_manifest(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        paper = ("name: Paperish\n"
                 "version: '2.0'\n"
                 "main: com.example.Paperish\n"
                 "api-version: '1.21'\n"
                 "dependencies:\n"
                 "  server:\n"
                 "    required:\n"
                 "      - Alpha\n"
                 "    optional:\n"
                 "      - Zulu\n")
        make_jar(directory, "p.jar", paper, manifest_name="paper-plugin.yml")
        make_jar(directory, "a.jar", plugin("alpha"))
        make_jar(directory, "z.jar", plugin("zulu"))
        output = run(cli, directory)
        # The plan reports the name as declared, so the case is the manifest's.
        assert order(output) == "alpha, zulu, Paperish", output
        print("PASS paper-plugin.yml's dependencies block orders like depend/softdepend")


def case_paper_dependency_objects(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        paper = ("name: Paperish\n"
                 "version: '2.0'\n"
                 "main: com.example.Paperish\n"
                 "dependencies:\n"
                 "  server:\n"
                 "    - name: Alpha\n"
                 "      required: true\n"
                 "      load: AFTER\n"
                 "    - name: Zulu\n"
                 "      required: false\n"
                 "      load: BEFORE\n"
                 "    - name: Yankee\n"
                 "      required: false\n"
                 "      load: OMIT\n"
                 "    - name: Bravo\n"
                 "      required: true\n"
                 "      load: BEFORE\n"
                 "    - name: OptionalMissing\n"
                 "      required: false\n"
                 "      load: AFTER\n")
        make_jar(directory, "p.jar", paper, manifest_name="paper-plugin.yml")
        make_jar(directory, "a.jar", plugin("alpha"))
        make_jar(directory, "b.jar", plugin("bravo"))
        make_jar(directory, "z.jar", plugin("zulu"))
        make_jar(directory, "y.jar", plugin("yankee"))
        output = run(cli, directory)
        assert order(output) == "alpha, Paperish, bravo, yankee, zulu", output
        assert not lines_starting(output, "refused: "), output
        print("PASS Paper dependency objects preserve required flags and load direction")

    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        paper = ("name: MissingRequired\n"
                 "version: '1.0'\n"
                 "main: com.example.MissingRequired\n"
                 "dependencies:\n"
                 "  bootstrap:\n"
                 "    - name: Absent\n"
                 "      required: true\n"
                 "      load: BEFORE\n")
        make_jar(directory, "p.jar", paper, manifest_name="paper-plugin.yml")
        output = run(cli, directory, expect=1)
        assert order(output) == "(none)", output
        assert any("requires 'Absent', which is not installed" in line
                   for line in lines_starting(output, "refused: ")), output
        print("PASS a missing required Paper dependency refuses the plugin")

    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        alpha = ("name: Alpha\nversion: '1.0'\nmain: com.example.Alpha\n"
                 "dependencies:\n  server:\n    - name: Bravo\n"
                 "      required: true\n      load: BEFORE\n")
        bravo = ("name: Bravo\nversion: '1.0'\nmain: com.example.Bravo\n"
                 "dependencies:\n  server:\n    - name: Alpha\n"
                 "      required: true\n      load: BEFORE\n")
        make_jar(directory, "a.jar", alpha, manifest_name="paper-plugin.yml")
        make_jar(directory, "b.jar", bravo, manifest_name="paper-plugin.yml")
        output = run(cli, directory, expect=1)
        assert order(output) == "(none)", output
        refused = lines_starting(output, "refused: ")
        assert len(refused) == 2 and all("dependency cycle" in line for line in refused), output
        print("PASS required Paper BEFORE cycles refuse all cycle members")


def case_refusals(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        make_jar(directory, "empty.jar", None)
        (directory / "broken.jar").write_bytes(b"not a zip archive")
        make_jar(directory, "noname.jar", "version: 1.0\nmain: com.example.X\n")
        output = run(cli, directory, expect=1)
        assert order(output) == "(none)", output
        refused = lines_starting(output, "refused: ")
        assert any(line.startswith("refused: empty.jar: no plugin.yml") for line in refused), output
        assert any(line.startswith("refused: broken.jar:") for line in refused), output
        assert any("plugin.yml has no name" in line for line in refused), output
        print("PASS an empty, corrupt and nameless jar are each refused by name")


def case_empty_directory(cli: Path) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        output = run(cli, directory)
        assert order(output) == "(none)", output
        assert any("no plugin jars" in line for line in lines_starting(output, "warning: ")), output
        print("PASS an empty plugins directory is a warning, not an error")


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: bridge_loader_test.py /path/to/plusmc-bridge-plan", file=sys.stderr)
        return 2
    cli = Path(sys.argv[1]).resolve()
    case_alphabetical(cli)
    case_hard_dependencies(cli)
    case_ordering_only(cli)
    case_missing_and_transitive(cli)
    case_cycle(cli)
    case_soft_cycle(cli)
    case_duplicate(cli)
    case_libraries(cli)
    case_paper_manifest(cli)
    case_paper_dependency_objects(cli)
    case_refusals(cli)
    case_empty_directory(cli)
    print("bridge plugin loader: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
