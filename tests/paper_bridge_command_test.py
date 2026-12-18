#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The `paper-bridge-command` gate: a real +MC client runs Paper plugin commands.

The `paper-bridge-join` gate proves Paper's `PlayerJoinEvent` and
`PlayerQuitEvent` reach a plugin when a +MC session joins and leaves as a real
Paper player. This gate is the next step: the join burst's Commands packet is
parsed node by node to prove the MiniMOTD root carries a greedy `args` argument
with `minecraft:ask_server` suggestions, `/help` lists the Paper plugin roots,
and Command Suggestion requests are relayed through Paper's server Brigadier
dispatcher for MiniMOTD, EssentialsX and an AsyncCommands fixture whose
suggester completes 150 ms later on another thread (the suggestion future is
awaited). The same session also sends command lines, the bridge hands them to
Paper's real command map as that player, an unmodified plugin answers, and the
reply comes back to the +MC client as chat.

The native Paper root cache is checked directly: repeated `/help` and root
completion calls inside its 5 s TTL must not refresh it; after the
PlayerCommands fixture arms the test failure hook and the TTL expires, the
last roots must still be served and a second query must not retry the JNI
refresh. A slow AsyncCommands root completes its suggestion future after 8 s:
the request must return empty after the 1.5 s bound, the fixture's per-tick
heartbeat must show Paper kept ticking during the wait, and `/minimotd` must
still answer before the slow future finishes.

The path under test, not a fixture:

  +MC client chat_command (0x07)
    -> session handle_command
    -> native Paper command observer
    -> JvmHost::paper_command
    -> Bootstrap.commandPaper
    -> EmbeddedPaper.command (Paper server thread)
    -> Paper dispatchCommand with a real CraftPlayer/ServerPlayer
    -> plugin's chat becomes ClientboundSystemChatPacket on the player's
       embedded loopback-only connection
    -> response lines become the +MC client's system chat

The anchor plugin is the unchanged MiniMOTD 2.2.5 JAR: `/minimotd` must answer
with its real help header. If the pinned EssentialsX 2.22.0 JAR is present it is
staged beside MiniMOTD, `/essentials` must answer, and the unchanged `/home`
must take its player-only path. The repository PlayerCommands fixture proves
the sender's real runtime class, sends one reply from its next tick (after the
command returns), and throws to check that a bad plugin is contained. The
repository AsyncCommands fixture registers a Brigadier root whose suggestion
future finishes on another thread; its suggestions must return after the
delay, so a synchronous CommandMap.tabComplete bridge would fail this gate. A
line no plugin owns must still produce an `Unknown command` reply, so the
bridge cannot swallow arbitrary chat.

Run:
  paper_bridge_command_test.py --host PATH --data DIR --bridge-jar PATH
                               [--runtime DIR] [--java-home DIR]
                               [--plugin JAR] [--essentials JAR]
                               [--evidence PATH]

Without the Paper runtime, MiniMOTD JAR or JDK 25 the gate prints SKIP and
exits 77.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import paper_bridge_join_test as join_gate  # noqa: E402
import paper_listener_join_test as paper_gate  # noqa: E402
import wire_client  # noqa: E402

BOOT_TIMEOUT = 240.0
STOP_TIMEOUT = 180.0
JOIN_TIMEOUT = 60.0
DRAIN_SECONDS = 3.0
REPLY_TIMEOUT = 20.0
ESSENTIALS_REPLY_TIMEOUT = 30.0
BOT_NAME = "CommandBot"
ESSENTIALS_VERSION = "2.22.0"
ESSENTIALS_SHA256 = "bda4685105977fca2e209820a9f0ad24275bd103390a03236f38e59bfdac58e6"
ESSENTIALS_SIZE = 4_861_125
ESSENTIALS_URL = ("https://github.com/EssentialsX/Essentials/releases/download/"
                  "2.22.0/EssentialsX-2.22.0.jar")
DEFAULT_ESSENTIALS = "/tmp/EssentialsX-2.22.0.jar"
PLAYER_FIXTURE = HERE / "fixtures" / "paper" / "player-commands"
ASYNC_FIXTURE = HERE / "fixtures" / "paper" / "async-commands"
ASYNC_SUGGESTION_DELAY_MS = 150
SLOW_SUGGESTION_DELAY_MS = 8000
SUGGESTION_AWAIT_TIMEOUT_MS = 1500
CACHE_TTL_SECONDS = 5.0
MIN_SLOW_WAIT_TICKS = 10
MAX_SLOW_WAIT_TICK_GAP_MS = 500
SLOW_COMMAND_LIMIT_MS = 2500
HEARTBEAT_PATH = Path("plugins") / "AsyncCommands" / "heartbeat.txt"
REFRESH_LOG = "bridge: Paper command roots refreshed"
STALE_LOG = "bridge: Paper command roots stale"
LIST_FAILED_LOG = "bridge: Paper command list failed:"
HIT_LOG = "bridge: Paper command root cache hit"

# The +MC protocol ids this gate uses. Chat Command is the modern unsigned
# packet: one VarInt-length string, command without its leading slash.
SB_CHAT_COMMAND = 0x07
SB_COMMAND_SUGGESTION = 0x0F
CB_COMMAND_SUGGESTIONS = 0x0F
CB_COMMANDS = 0x10

Failure = paper_gate.Failure
Skip = paper_gate.Skip


def prepare_server_dir(work: Path, minimotd: Path, essentials: Path | None,
                       commands: Path, async_commands: Path) -> tuple[Path, Path]:
    """A fresh Paper data directory and a staging directory of real JARs."""
    data = work / "server"
    data.mkdir()
    (data / "eula.txt").write_text("eula=true\n", encoding="utf-8")
    (data / "server.properties").write_text(
        "server-ip=127.0.0.1\n"
        "server-port=0\n"
        "online-mode=false\n"
        "white-list=false\n"
        "enforce-whitelist=false\n"
        "level-type=flat\n"
        "max-players=20\n"
        "spawn-protection=0\n"
        "view-distance=2\n"
        "simulation-distance=2\n"
        "motd=plusmc-command\n",
        encoding="utf-8")
    staging = work / "plugin-staging"
    staging.mkdir()
    shutil.copy2(minimotd, staging / minimotd.name)
    if essentials is not None:
        shutil.copy2(essentials, staging / essentials.name)
    shutil.copy2(commands, staging / commands.name)
    shutil.copy2(async_commands, staging / async_commands.name)
    return data, staging


def build_player_commands(home: Path, runtime: Path, work: Path) -> Path:
    """Compile the repository PlayerCommands fixture against the pinned API."""
    classes = work / "player-commands-classes"
    classes.mkdir()
    source = (PLAYER_FIXTURE / "src" / "plusmc" / "fixtures" /
              "playercommands" / "PlayerCommands.java")
    compiled = paper_gate.run(
        [str(home / "bin" / "javac"), "--release", "25", "-cp",
         paper_gate.library_classpath(runtime), "-d", str(classes),
         str(source)], cwd=work, timeout=120)
    if compiled.returncode != 0:
        raise Failure("PlayerCommands javac failed:\n"
                      + compiled.stdout + compiled.stderr)
    shutil.copy2(PLAYER_FIXTURE / "plugin.yml", classes / "plugin.yml")
    jar = work / "PlayerCommands.jar"
    archived = paper_gate.run(
        [str(home / "bin" / "jar"), "--create", "--file", str(jar),
         "-C", str(classes), "."], cwd=work, timeout=120)
    if archived.returncode != 0:
        raise Failure("PlayerCommands jar failed:\n"
                      + archived.stdout + archived.stderr)
    print(f"PASS player-command fixture: {jar.name} ({jar.stat().st_size} bytes)")
    return jar


def build_async_commands(home: Path, runtime: Path, work: Path) -> Path:
    """Compile the repository AsyncCommands fixture against the pinned API."""
    classes = work / "async-commands-classes"
    classes.mkdir()
    source = (ASYNC_FIXTURE / "src" / "plusmc" / "fixtures" /
              "asynccommands" / "AsyncCommands.java")
    compiled = paper_gate.run(
        [str(home / "bin" / "javac"), "--release", "25", "-cp",
         paper_gate.library_classpath(runtime), "-d", str(classes),
         str(source)], cwd=work, timeout=120)
    if compiled.returncode != 0:
        raise Failure("AsyncCommands javac failed:\n"
                      + compiled.stdout + compiled.stderr)
    shutil.copy2(ASYNC_FIXTURE / "paper-plugin.yml", classes / "paper-plugin.yml")
    jar = work / "AsyncCommands.jar"
    archived = paper_gate.run(
        [str(home / "bin" / "jar"), "--create", "--file", str(jar),
         "-C", str(classes), "."], cwd=work, timeout=120)
    if archived.returncode != 0:
        raise Failure("AsyncCommands jar failed:\n"
                      + archived.stdout + archived.stderr)
    print(f"PASS async-command fixture: {jar.name} ({jar.stat().st_size} bytes)")
    return jar


class HostLog:
    """Drain plusmc's stdout/stderr on a thread.

    `select()` on a text-mode pipe can miss lines the TextIOWrapper has already
    buffered: the boot lines are read, then the join and command lines sit in
    the Python buffer while select polls an empty file descriptor. A reader
    thread plus a condition sees every line.
    """

    def __init__(self, proc: subprocess.Popen, lines: list[str]):
        self.proc = proc
        self.lines = lines
        self.times: list[float] = []
        self.condition = threading.Condition()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def _run(self) -> None:
        if self.proc.stdout is None:
            return
        for line in self.proc.stdout:
            with self.condition:
                self.lines.append(line.rstrip("\n"))
                self.times.append(time.monotonic())
                self.condition.notify_all()
        with self.condition:
            self.condition.notify_all()

    def wait(self, needle: str, deadline: float) -> str | None:
        with self.condition:
            while True:
                for line in self.lines:
                    if needle in line:
                        return line
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return None
                self.condition.wait(timeout=min(remaining, 0.2))

    def count(self, needle: str) -> int:
        with self.condition:
            return sum(1 for line in self.lines if needle in line)

    def last_time(self, needle: str) -> float | None:
        with self.condition:
            for line, at in reversed(list(zip(self.lines, self.times))):
                if needle in line:
                    return at
        return None

    def wait_count(self, needle: str, minimum: int,
                   deadline: float) -> str | None:
        with self.condition:
            while True:
                matches = [line for line in self.lines if needle in line]
                if len(matches) >= minimum:
                    return matches[-1]
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return None
                self.condition.wait(timeout=min(remaining, 0.2))

    def join(self, timeout: float) -> None:
        self.thread.join(timeout)


def parse_root_count(line: str) -> int | None:
    """The root count in a `Paper command roots refreshed (N roots)` line."""
    match = re.search(r"Paper command roots refreshed \((\d+) roots\)", line)
    return int(match.group(1)) if match else None


def read_heartbeat(path: Path) -> list[int]:
    """Read the per-tick epoch-millisecond timestamps from the fixture file."""
    try:
        text = path.read_text(encoding="utf-8")
    except FileNotFoundError:
        return []
    return [int(line) for line in text.splitlines() if line.strip().isdigit()]


def drain_burst(reader: wire_client.Reader) -> list[tuple[int, bytes]]:
    """Clear the join burst so a later reply cannot be confused with it.

    `Reader.collect` compares its deadline with `time.time()`, not
    `time.monotonic()`; a monotonic deadline is already in the past and the
    drain would return nothing.
    """
    return reader.collect(deadline=time.time() + DRAIN_SECONDS,
                          quiet=0.5, wait_first=True)


def send_command(bot, command: str) -> None:
    """Send a Chat Command packet through the reader's serialised writer."""
    encoded = command.encode("utf-8")
    body = wire_client.varint(len(encoded)) + encoded
    bot.reader.send(SB_CHAT_COMMAND, body)


def request_suggestions(reader: wire_client.Reader, text: str, transaction: int,
                        seconds: float = REPLY_TIMEOUT) -> tuple[int, int, list[str]]:
    """Ask for tab completions and decode the clientbound suggestion packet."""
    encoded = text.encode("utf-8")
    reader.send(SB_COMMAND_SUGGESTION,
                wire_client.varint(transaction) + wire_client.varint(len(encoded))
                + encoded)
    deadline = time.time() + seconds
    while time.time() < deadline:
        window = reader.collect(deadline=min(deadline, time.time() + 1.0),
                                quiet=0.25, wait_first=True)
        if reader.error is not None:
            raise Failure(f"the +MC reader stopped during a suggestion: "
                          f"{reader.error!r}")
        for pid, body in window:
            if pid != CB_COMMAND_SUGGESTIONS:
                continue
            pos = 0
            got_transaction, pos = wire_client.rd_varint(body, pos)
            start, pos = wire_client.rd_varint(body, pos)
            length, pos = wire_client.rd_varint(body, pos)
            count, pos = wire_client.rd_varint(body, pos)
            values: list[str] = []
            for _ in range(count):
                value, pos = join_gate.rd_string(body, pos)
                if pos >= len(body):
                    raise Failure("suggestion body ended before its tooltip flag")
                if body[pos] != 0:
                    raise Failure("Paper suggestions unexpectedly carried a tooltip")
                pos += 1
                values.append(value)
            if pos != len(body):
                raise Failure(f"suggestion body has {len(body) - pos} trailing byte(s)")
            if got_transaction == transaction:
                return start, length, values
    raise Failure(f"no suggestion reply for transaction {transaction} "
                  f"for input {text!r}")


def read_tree_string(body: bytes, offset: int) -> tuple[str, int]:
    """Read a wire string from the command tree, with length bounds."""
    try:
        length, offset = wire_client.rd_varint(body, offset)
    except ValueError as error:
        raise Failure(f"command tree string length: {error}") from error
    end = offset + length
    if end > len(body):
        raise Failure("command tree string runs past the packet")
    return body[offset:end].decode("utf-8"), end


def skip_argument_properties(parser_id: int, body: bytes, offset: int) -> int:
    """Skip the raw argument properties written by src/server/session.cpp.

    The session writes a fixed property shape per parser id: range flags and
    optional numbers for numeric parsers, a string kind for the string parser,
    one byte for entity/score-holder flags, four bytes for time, and a registry
    string for resource parsers. Other parsers in this tree have no properties.
    """
    if parser_id in (1, 2, 3, 4):
        if offset >= len(body):
            raise Failure("command tree numeric argument lacks its range flags")
        flags = body[offset]
        offset += 1
        width = 4 if parser_id in (1, 3) else 8
        if flags & 0x01:
            offset += width
        if flags & 0x02:
            offset += width
    elif parser_id == 5:
        try:
            _, offset = wire_client.rd_varint(body, offset)
        except ValueError as error:
            raise Failure(f"command tree string kind: {error}") from error
    elif parser_id in (6, 31):
        offset += 1
    elif parser_id == 43:
        offset += 4
    elif parser_id in (44, 45, 46, 47):
        _, offset = read_tree_string(body, offset)
    if offset > len(body):
        raise Failure("command tree argument properties run past the packet")
    return offset


def parse_command_tree(body: bytes) -> dict:
    """Parse a clientbound Commands packet into its node table."""
    offset = 0
    try:
        node_count, offset = wire_client.rd_varint(body, offset)
    except ValueError as error:
        raise Failure(f"command tree node count: {error}") from error
    nodes: list[dict] = []
    for node_index in range(node_count):
        if offset >= len(body):
            raise Failure(f"command tree ended before node {node_index}")
        flags = body[offset]
        offset += 1
        try:
            child_count, offset = wire_client.rd_varint(body, offset)
        except ValueError as error:
            raise Failure(f"node {node_index} child count: {error}") from error
        children: list[int] = []
        for _ in range(child_count):
            try:
                child, offset = wire_client.rd_varint(body, offset)
            except ValueError as error:
                raise Failure(f"node {node_index} child index: {error}") from error
            children.append(child)
        redirect = None
        if flags & 0x08:
            try:
                redirect, offset = wire_client.rd_varint(body, offset)
            except ValueError as error:
                raise Failure(f"node {node_index} redirect: {error}") from error
        node_type = flags & 0x03
        node = {
            "flags": flags,
            "children": children,
            "redirect": redirect,
            "type": node_type,
            "name": None,
            "parser": None,
            "properties": b"",
            "suggestion_provider": None,
        }
        if node_type == 1:
            node["name"], offset = read_tree_string(body, offset)
        elif node_type == 2:
            node["name"], offset = read_tree_string(body, offset)
            try:
                parser_id, offset = wire_client.rd_varint(body, offset)
            except ValueError as error:
                raise Failure(f"node {node_index} parser id: {error}") from error
            props_start = offset
            offset = skip_argument_properties(parser_id, body, offset)
            node["parser"] = parser_id
            node["properties"] = body[props_start:offset]
            if flags & 0x10:
                node["suggestion_provider"], offset = read_tree_string(body, offset)
        elif node_type != 0:
            raise Failure(f"node {node_index} has invalid type {node_type}")
        nodes.append(node)
    try:
        root, offset = wire_client.rd_varint(body, offset)
    except ValueError as error:
        raise Failure(f"command tree root index: {error}") from error
    if offset != len(body):
        raise Failure(f"command tree has {len(body) - offset} trailing byte(s)")
    if root >= len(nodes) or nodes[root]["type"] != 0:
        raise Failure(f"command tree root index {root} does not point at a root node")
    for index, node in enumerate(nodes):
        for child in node["children"]:
            if child >= len(nodes):
                raise Failure(f"command tree node {index} names child {child} past {len(nodes)} nodes")
    return {"nodes": nodes, "root": root}


def collect_until(reader: wire_client.Reader, needles: tuple[str, ...],
                  seconds: float) -> tuple[list[tuple[int, bytes]], str]:
    """Packets until every needle is in the joined bodies, or the wait ends."""
    deadline = time.time() + seconds
    packets: list[tuple[int, bytes]] = []
    texts: list[str] = []
    while time.time() < deadline:
        window = reader.collect(deadline=min(deadline, time.time() + 1.0),
                                quiet=0.35, wait_first=not packets)
        for _pid, body in window:
            packets.append((_pid, body))
            texts.append(body.decode("utf-8", "replace"))
        joined = "\n".join(texts)
        if all(needle in joined for needle in needles):
            return packets, joined
        if reader.error is not None:
            raise Failure(f"the +MC reader stopped: {reader.error!r}; "
                          f"reply so far={joined[-800:]!r}")
    return packets, "\n".join(texts)


def matched_excerpt(text: str, needle: str, before: int = 80,
                    after: int = 1200) -> str:
    """The text around the matched needle, so the evidence shows the answer."""
    position = text.find(needle)
    if position < 0:
        return text[:before + after]
    return text[max(0, position - before):position + after]


def read_record(marker: Path, deadline: float) -> str:
    """The last line the PlayerCommands fixture wrote, or a failure."""
    while not marker.is_file() and time.monotonic() < deadline:
        time.sleep(0.1)
    if not marker.is_file():
        raise Failure("the PlayerCommands fixture did not record the command")
    return marker.read_text(encoding="utf-8").strip().splitlines()[-1]


def record_position(record: str) -> dict[str, float]:
    """The x/y/z fields of one fixture record as floats."""
    position: dict[str, float] = {}
    for key in ("x", "y", "z"):
        prefix = key + "="
        value = next((part[len(prefix):] for part in record.split()
                      if part.startswith(prefix)), None)
        if value is None:
            raise Failure(f"the fixture record has no {key}: {record!r}")
        position[key] = float(value)
    return position


def close_position(left: dict[str, float], right: dict[str, float],
                   tolerance: float = 0.5) -> bool:
    return all(abs(left[key] - right[key]) <= tolerance for key in left)


def check_reply(reader: wire_client.Reader, command: str, needles: tuple[str, ...],
                seconds: float, description: str) -> tuple[str, int]:
    """Send `command`, require every needle, and return the reply text."""
    started = time.monotonic()
    send_command(reader.bot, command)
    _packets, text = collect_until(reader, needles, seconds)
    elapsed_ms = int((time.monotonic() - started) * 1000)
    missing = [needle for needle in needles if needle not in text]
    if missing:
        ids = sorted({pid for pid, _body in _packets})
        tail = " | ".join(f"0x{pid:02x}:{len(body)}:{body[:80]!r}"
                          for pid, body in _packets[-12:])
        raise Failure(f"{description}: /{command} answered without {missing!r} "
                      f"after {elapsed_ms} ms; ids={ids}; tail={tail}; "
                      f"reply={text[-1200:]!r}")
    answer = matched_excerpt(text, needles[0])
    print(f"PASS {description}: /{command} answered in {elapsed_ms} ms "
          f"with {answer[:180]!r}")
    return text, elapsed_ms


def run_gate(host: Path, data_root: Path, bridge: Path, home: Path,
             runtime: Path, minimotd: Path,
             essentials: Path | None) -> dict:
    paper_gate.check_compiler(home)
    plugin_hash = paper_gate.sha256_file(minimotd)
    if plugin_hash != paper_gate.MINIMOTD_SHA256:
        raise Failure(f"MiniMOTD JAR SHA-256 is {plugin_hash}, expected "
                      f"{paper_gate.MINIMOTD_SHA256}")
    print(f"PASS pinned MiniMOTD {paper_gate.MINIMOTD_VERSION} JAR "
          f"sha256={plugin_hash[:16]}…")

    essentials_evidence = None
    if essentials is None:
        print("SKIP EssentialsX half: no pinned EssentialsX JAR; the MiniMOTD "
              "command is still checked")
    else:
        essentials_hash = paper_gate.sha256_file(essentials)
        if essentials_hash != ESSENTIALS_SHA256:
            raise Failure(f"EssentialsX JAR SHA-256 is {essentials_hash}, "
                          f"expected {ESSENTIALS_SHA256}")
        if essentials.stat().st_size != ESSENTIALS_SIZE:
            raise Failure(f"EssentialsX JAR is {essentials.stat().st_size} bytes, "
                          f"expected {ESSENTIALS_SIZE}")
        print(f"PASS pinned EssentialsX {ESSENTIALS_VERSION} JAR "
              f"sha256={essentials_hash[:16]}…")
        essentials_evidence = {
            "name": "Essentials",
            "version": ESSENTIALS_VERSION,
            "file": essentials.name,
            "sha256": essentials_hash,
            "size": essentials.stat().st_size,
            "source": ESSENTIALS_URL,
            "unmodified": True,
        }

    if not bridge.is_file():
        raise Skip(f"bridge JAR not found at {bridge}")
    if not data_root.is_dir():
        raise Skip(f"vanilla data not found at {data_root}")
    lsof = paper_gate.find_lsof()
    if lsof is None:
        raise Failure("lsof is not available; the no-listener claim cannot be checked")

    evidence: dict = {
        "schema": "plusmc.paper-bridge-command.v1",
        "recorded_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "host": {"platform": sys.platform, "java_home": str(home)},
        "paper": {
            "version": paper_gate.VERSION,
            "build": paper_gate.BUILD,
            "paperclip_sha256": paper_gate.PAPERCLIP_SHA256,
            "server_sha256": paper_gate.PINNED_SERVER_SHA256,
        },
        "plugins": {
            "minimotd": {
                "name": "MiniMOTD",
                "version": paper_gate.MINIMOTD_VERSION,
                "file": minimotd.name,
                "sha256": plugin_hash,
                "unmodified": True,
            },
            "essentials": essentials_evidence,
            "player_commands": {
                "name": "PlayerCommands",
                "version": "1.0.0",
                "source": "tests/fixtures/paper/player-commands",
                "fixture": True,
            },
            "async_commands": {
                "name": "AsyncCommands",
                "version": "1.0.0",
                "source": "tests/fixtures/paper/async-commands",
                "fixture": True,
                "suggestion_delay_ms": ASYNC_SUGGESTION_DELAY_MS,
                "slow_suggestion_delay_ms": SLOW_SUGGESTION_DELAY_MS,
                "heartbeat": "plugins/AsyncCommands/heartbeat.txt",
            },
        },
        "join": {"name": BOT_NAME},
        "commands": [],
        "result": "PASS",
    }

    with tempfile.TemporaryDirectory(prefix="plusmc-paper-bridge-command-") as temporary:
        work = Path(temporary)
        # Production patches: Paper owns no TCP listener.
        jar, patch, boot_jar = paper_gate.prepare(home, runtime, work,
                                                  keep_listener=False)
        commands = build_player_commands(home, runtime, work)
        async_commands = build_async_commands(home, runtime, work)
        paper_data, staging = prepare_server_dir(work, minimotd, essentials,
                                                 commands, async_commands)
        config = work / "config"
        config.mkdir()
        parent = work / "cwd"
        parent.mkdir()
        collected: list[str] = []
        environment = dict(os.environ)
        # This gate must never inherit another test's listener opt-in.
        environment.pop("JAVA_TOOL_OPTIONS", None)
        environment.pop("_JAVA_OPTIONS", None)
        environment["PLUSMC_SURVIVAL_CLOCK"] = "packet"
        command = [
            str(host),
            "--host", "127.0.0.1",
            "--port", "0",
            "--motd", "bridge command",
            "--offline-mode",
            "--debug",
            "--view-distance", "1",
            "--data", str(data_root),
            "--config-dir", str(config),
            "--accept-eula",
            "--bridge-jvm", str(home),
            "--bridge-classpath", str(bridge),
            "--bridge-plugins", str(staging),
            "--bridge-paper",
            "--paper-boot-jar", str(boot_jar),
            "--paper-server-jar", str(jar),
            "--paper-libraries", str(runtime / "libraries"),
            "--paper-patch-dir", str(patch),
            "--paper-data-dir", str(paper_data),
        ]
        boot_started = time.monotonic()
        proc = subprocess.Popen(command, cwd=parent, env=environment, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                bufsize=1)
        host_log = HostLog(proc, collected)
        host_log.start()
        bot = None
        try:
            ready_line = host_log.wait("bridge: Paper ready",
                                       time.monotonic() + BOOT_TIMEOUT)
            if ready_line is None:
                raise Failure("the bridge command run did not boot Paper:\n"
                              + "\n".join(collected[-60:]))
            boot_ms = int((time.monotonic() - boot_started) * 1000)
            fields = dict(paper_gate.FIELDS.findall(ready_line))
            expected_plugins = "4" if essentials is not None else "3"
            if fields.get("plugins") != expected_plugins:
                raise Failure(f"expected {expected_plugins} Paper plugin(s), got "
                              f"{fields.get('plugins')}: " + ready_line)
            if fields.get("listener") != "false":
                raise Failure("the production boot left Paper a listener: "
                              + ready_line)
            print("PASS Paper booted headless with MiniMOTD, the PlayerCommands "
                  "and AsyncCommands fixtures, EssentialsX when present, and no "
                  "listener: " + ready_line)

            listen_line = host_log.wait("listening on", time.monotonic() + 30.0)
            if listen_line is None:
                raise Failure("the +MC listener did not start:\n"
                              + "\n".join(collected[-60:]))
            match = re.search(r"listening on [\d.]+:(\d+)", listen_line)
            if not match:
                raise Failure(f"cannot parse the +MC port: {listen_line!r}")
            port = int(match.group(1))
            print(f"PASS +MC listener on 127.0.0.1:{port}")

            listeners = paper_gate.tcp_listeners(lsof, proc.pid)
            ports: list[int] = []
            for line in listeners:
                match = re.search(r"TCP\s+127\.0\.0\.1:(\d+)\s+\(LISTEN\)", line)
                if not match:
                    raise Failure(f"unexpected non-loopback listener: {line}")
                ports.append(int(match.group(1)))
            if ports != [port]:
                raise Failure(f"expected only +MC's listener {port}, got {ports}:\n"
                              + "\n".join(listeners))
            print(f"PASS Paper owns no TCP listener (lsof: only +MC's {port})")

            bot = join_gate.BridgeBot(port, BOT_NAME)
            bot.login()
            print("PASS real +MC client completed login")
            bot.configuration()
            print("PASS real +MC client completed configuration")
            bot.wait_for_join()
            bot.reader = wire_client.Reader(bot.sock, bot)
            bot.reader.start()
            burst = drain_burst(bot.reader)
            if bot.reader.error is not None:
                raise Failure(f"the +MC reader stopped: {bot.reader.error!r}")
            print(f"PASS +MC client reached play and drained the join burst "
                  f"({len(burst)} packet(s))")

            commands_body = next((body for pid, body in burst
                                  if pid == CB_COMMANDS), None)
            if commands_body is None:
                raise Failure("the join burst had no clientbound Commands packet "
                              f"(ids={sorted({pid for pid, _ in burst})})")
            advertised_roots = ["minimotd", "plusmc-async-tab",
                                "plusmc-slow-tab"]
            if essentials is not None:
                advertised_roots.append("essentials")
            command_tree = parse_command_tree(commands_body)
            nodes = command_tree["nodes"]
            root_children = set(nodes[command_tree["root"]]["children"])
            root_literals = {
                node["name"]: index for index, node in enumerate(nodes)
                if node["type"] == 1 and index in root_children
            }
            missing_roots = [root for root in advertised_roots
                             if root not in root_literals]
            if missing_roots:
                raise Failure("the +MC command tree lacks Paper plugin root literal(s) "
                              f"{missing_roots!r}; roots={sorted(root_literals)!r}")
            minimotd_idx = root_literals["minimotd"]
            minimotd_children = set(nodes[minimotd_idx]["children"])
            args_nodes = [
                (index, node) for index, node in enumerate(nodes)
                if index in minimotd_children
                and node["type"] == 2 and node["name"] == "args"
            ]
            if len(args_nodes) != 1:
                raise Failure("minimotd must have exactly one argument child named "
                              f"'args', found {len(args_nodes)}: "
                              f"{[node for _, node in args_nodes]!r}")
            _, args_node = args_nodes[0]
            expected_arg_flags = 0x02 | 0x04 | 0x10
            if (args_node["flags"] & expected_arg_flags) != expected_arg_flags:
                raise Failure("minimotd/args flags are not argument+executable+"
                              f"server_suggestions: 0x{args_node['flags']:02x}")
            if args_node["flags"] & 0x08:
                raise Failure("minimotd/args unexpectedly has a redirect")
            if args_node["parser"] != 5:
                raise Failure("minimotd/args parser is "
                              f"{args_node['parser']}, expected 5 (minecraft:string)")
            try:
                greedy_kind, greedy_end = wire_client.rd_varint(
                    args_node["properties"], 0)
            except ValueError as error:
                raise Failure("minimotd/args string properties are truncated: "
                              f"{error}") from error
            if greedy_kind != 2 or greedy_end != len(args_node["properties"]):
                raise Failure("minimotd/args is not greedy string kind 2: "
                              f"kind={greedy_kind}, "
                              f"trailing={len(args_node['properties']) - greedy_end}")
            if args_node["suggestion_provider"] != "minecraft:ask_server":
                raise Failure("minimotd/args suggestion provider is "
                              f"{args_node['suggestion_provider']!r}, expected "
                              "'minecraft:ask_server'")
            print("PASS parsed the +MC command tree structurally "
                  f"({len(nodes)} nodes, {len(root_literals)} root literals); "
                  "minimotd/args is greedy string parser 5 with ask_server")

            # Cache check: first let the join observer settle. On a busy host
            # the Paper join task can outlast the native 5 s join call, so a
            # warm-up /help can fail its refresh while the single JVM worker is
            # still finishing that task; retry after the next TTL until a
            # refresh succeeds. Then check hits inside that fresh TTL.
            help_needles = tuple(advertised_roots)
            join_line = host_log.wait(
                f"bridge: Paper PlayerJoinEvent for {BOT_NAME}",
                time.monotonic() + 30.0)
            if join_line is None:
                raise Failure("the join observer did not settle before the cache "
                              "check:\n" + "\n".join(collected[-40:]))
            refresh_before_warm = host_log.count(REFRESH_LOG)
            warm_deadline = time.monotonic() + 40.0
            warm_refresh = None
            warm_attempts = 0
            while time.monotonic() < warm_deadline:
                warm_attempts += 1
                attempt_times = [
                    at for at in (
                        host_log.last_time(REFRESH_LOG),
                        host_log.last_time(LIST_FAILED_LOG),
                        host_log.last_time(STALE_LOG))
                    if at is not None
                ]
                if not attempt_times:
                    raise Failure("the join did not log a Paper command root "
                                  "refresh")
                warm_wait = (max(attempt_times) + CACHE_TTL_SECONDS + 0.4
                             - time.monotonic())
                if warm_wait > 0:
                    time.sleep(warm_wait)
                _warm_text, _warm_ms = check_reply(
                    bot.reader, "help", help_needles, REPLY_TIMEOUT,
                    f"cache warm-up attempt {warm_attempts}: /help after the TTL")
                warm_refresh = host_log.wait_count(
                    REFRESH_LOG, refresh_before_warm + 1,
                    time.monotonic() + 5.0)
                if warm_refresh is not None:
                    break
            if warm_refresh is None:
                raise Failure("the cache warm-up did not log a fresh Paper root "
                              f"refresh after {warm_attempts} attempt(s):\n"
                              + "\n".join(collected[-60:]))
            initial_roots = parse_root_count(warm_refresh)
            if initial_roots is None or initial_roots < len(advertised_roots):
                raise Failure("the warm Paper root refresh reported "
                              f"{warm_refresh!r}")
            refresh_baseline = host_log.count(REFRESH_LOG)
            if refresh_baseline != refresh_before_warm + 1:
                raise Failure("the cache warm-up logged "
                              f"{refresh_baseline - refresh_before_warm} "
                              "refresh(es), expected 1")
            initial_refresh_at = host_log.last_time(REFRESH_LOG)
            if initial_refresh_at is None:
                raise Failure("the warm Paper root refresh had no log timestamp")
            hit_hits_before = host_log.count(HIT_LOG)
            hit_failures_before = host_log.count(LIST_FAILED_LOG)
            hit_stale_before = host_log.count(STALE_LOG)
            hit_started = time.monotonic()
            _hit_text, hit_ms = check_reply(
                bot.reader, "help", help_needles, REPLY_TIMEOUT,
                "cache hit check: /help answers from the cached Paper roots")
            _hit_text_2, hit_ms_2 = check_reply(
                bot.reader, "help", help_needles, REPLY_TIMEOUT,
                "cache hit check: second /help answers from the same cache")
            hit_start, hit_length, hit_values = request_suggestions(
                bot.reader, "minim", 190)
            if (hit_start, hit_length) != (0, 5) or "minimotd" not in {
                    value.lower() for value in hit_values}:
                raise Failure("cache hit root completion for 'minim' returned "
                              f"start={hit_start} length={hit_length} "
                              f"values={hit_values!r}")
            hit_elapsed_ms = int((time.monotonic() - hit_started) * 1000)
            hit_finished_at = time.monotonic()
            if hit_finished_at - initial_refresh_at >= CACHE_TTL_SECONDS:
                raise Failure("cache hit checks finished "
                              f"{hit_finished_at - initial_refresh_at:.2f} s after "
                              f"the refresh, past the {CACHE_TTL_SECONDS} s TTL; "
                              "cannot prove cache hits")
            hit_hit_line = host_log.wait_count(
                HIT_LOG, hit_hits_before + 3, time.monotonic() + 2.0)
            if hit_hit_line is None:
                raise Failure("expected 3 Paper command root cache hit log "
                              "lines during the hit window, saw "
                              f"{host_log.count(HIT_LOG) - hit_hits_before}")
            hit_hits = host_log.count(HIT_LOG) - hit_hits_before
            if hit_hits != 3:
                raise Failure("expected 3 measured Paper command root cache "
                              f"hits during the hit window, saw {hit_hits}")
            if host_log.count(REFRESH_LOG) != refresh_baseline:
                raise Failure("Paper command roots refreshed during the cache "
                              f"hit window: {refresh_baseline} -> "
                              f"{host_log.count(REFRESH_LOG)} refresh line(s)")
            if host_log.count(LIST_FAILED_LOG) != hit_failures_before:
                raise Failure("a Paper command root refresh failed during the "
                              "cache hit window")
            if host_log.count(STALE_LOG) != hit_stale_before:
                raise Failure("a stale Paper root fallback occurred during the "
                              "cache hit window")
            print("PASS Paper command root cache served two /help calls and a "
                  f"root completion in {hit_elapsed_ms} ms with no refresh "
                  f"(refresh_count={refresh_baseline}, roots={initial_roots}, "
                  f"measured_cache_hits={hit_hits})")

            failure_count_before = host_log.count(LIST_FAILED_LOG)
            stale_count_before = host_log.count(STALE_LOG)
            stale_hits_before = host_log.count(HIT_LOG)
            _armed_text, _armed_ms = check_reply(
                bot.reader, "plusmc-command-list-test fail",
                ("plusmc fixture command-list refresh failure armed",),
                REPLY_TIMEOUT,
                "the fixture armed the Paper command-list refresh failure")
            stale_wait = (initial_refresh_at + CACHE_TTL_SECONDS + 0.4
                          - time.monotonic())
            if stale_wait > 0:
                time.sleep(stale_wait)
            _stale_text, stale_ms = check_reply(
                bot.reader, "help", help_needles, REPLY_TIMEOUT,
                "stale fallback /help after the Paper root TTL expired")
            stale_line = host_log.wait_count(
                STALE_LOG, stale_count_before + 1, time.monotonic() + 5.0)
            failed_line = host_log.wait_count(
                LIST_FAILED_LOG, failure_count_before + 1, time.monotonic() + 5.0)
            if stale_line is None or failed_line is None:
                raise Failure("the failed Paper root refresh did not log both the "
                              "failure and the stale fallback:\n"
                              + "\n".join(collected[-60:]))
            failure_at = host_log.last_time(LIST_FAILED_LOG)
            if failure_at is None:
                raise Failure("the Paper root refresh failure had no timestamp")
            # The failed refresh stamped the cache, so a second query inside the
            # TTL reuses the stale list without crossing JNI again.
            if time.monotonic() - failure_at >= CACHE_TTL_SECONDS:
                raise Failure("the stale cache checks ran past the "
                              f"{CACHE_TTL_SECONDS} s TTL")
            stale_start, stale_length, stale_values = request_suggestions(
                bot.reader, "minim", 191)
            if (stale_start, stale_length) != (0, 5) or "minimotd" not in {
                    value.lower() for value in stale_values}:
                raise Failure("stale cache root completion for 'minim' returned "
                              f"start={stale_start} length={stale_length} "
                              f"values={stale_values!r}")
            stale_hit_line = host_log.wait_count(
                HIT_LOG, stale_hits_before + 1, time.monotonic() + 2.0)
            if stale_hit_line is None:
                raise Failure("the stale root completion did not log a cache "
                              "hit")
            stale_hits = host_log.count(HIT_LOG) - stale_hits_before
            if stale_hits != 1:
                raise Failure("expected 1 measured stale Paper root cache hit "
                              f"after the failure, saw {stale_hits}")
            if host_log.count(LIST_FAILED_LOG) != failure_count_before + 1:
                raise Failure("the failed Paper root refresh repeated inside the "
                              f"TTL: {host_log.count(LIST_FAILED_LOG)} failure "
                              f"line(s), expected {failure_count_before + 1}")
            if host_log.count(STALE_LOG) != stale_count_before + 1:
                raise Failure("the stale fallback repeated inside the TTL: "
                              f"{host_log.count(STALE_LOG)} stale line(s), "
                              f"expected {stale_count_before + 1}")
            if host_log.count(REFRESH_LOG) != refresh_baseline:
                raise Failure("a stale fallback query refreshed Paper roots")
            print("PASS Paper command root cache kept "
                  f"{initial_roots} stale roots after a refresh failure; /help and "
                  "a root completion answered with no retry inside the TTL "
                  f"(measured_cache_hits={stale_hits})")

            _cleared_text, _cleared_ms = check_reply(
                bot.reader, "plusmc-command-list-test ok",
                ("plusmc fixture command-list refresh failure cleared",),
                REPLY_TIMEOUT,
                "the fixture cleared the Paper command-list refresh failure")
            recover_wait = failure_at + CACHE_TTL_SECONDS + 0.4 - time.monotonic()
            if recover_wait > 0:
                time.sleep(recover_wait)
            _recovered_text, recovered_ms = check_reply(
                bot.reader, "help", help_needles, REPLY_TIMEOUT,
                "Paper root refresh recovered after the failure hook cleared")
            recovered_refresh = host_log.wait_count(
                REFRESH_LOG, refresh_baseline + 1, time.monotonic() + 5.0)
            if recovered_refresh is None:
                raise Failure("Paper command roots did not refresh after the "
                              "failure hook cleared:\n"
                              + "\n".join(collected[-60:]))
            recovered_roots = parse_root_count(recovered_refresh)
            if recovered_roots is None or recovered_roots < len(advertised_roots):
                raise Failure("the recovered Paper root refresh reported "
                              f"{recovered_refresh!r}")
            if host_log.count(REFRESH_LOG) != refresh_baseline + 1:
                raise Failure("expected exactly one recovery refresh, got "
                              f"{host_log.count(REFRESH_LOG) - refresh_baseline}")
            print("PASS Paper command root cache recovered after the failure "
                  f"hook cleared (roots={recovered_roots})")
            evidence["paper_command_cache"] = {
                "ttl_seconds": CACHE_TTL_SECONDS,
                "warm_refresh_roots": initial_roots,
                "warm_refresh_attempts": warm_attempts,
                "warm_refresh_count": refresh_baseline,
                "observed_cache_hit_log": HIT_LOG,
                "hit_window": {
                    "queries": ["help", "help", "minim"],
                    "refresh_count_before": refresh_baseline,
                    "refresh_count_after": refresh_baseline,
                    "elapsed_ms": hit_elapsed_ms,
                    "within_ttl": True,
                    "cache_hits": hit_hits,
                    "cache_hit_log_lines": hit_hits,
                    "minimotd_completed": True,
                    "help_elapsed_ms": [hit_ms, hit_ms_2],
                },
                "stale_fallback": {
                    "armed_by": "plusmc-command-list-test fail",
                    "failed_refresh_warning": failed_line.strip(),
                    "stale_fallback_warning": stale_line.strip(),
                    "refresh_count_after_failure": refresh_baseline,
                    "failure_warning_count": (
                        host_log.count(LIST_FAILED_LOG) - failure_count_before),
                    "stale_warning_count": (
                        host_log.count(STALE_LOG) - stale_count_before),
                    "cache_hits_after_failure": stale_hits,
                    "help_roots_present": list(help_needles),
                    "minimotd_completed": True,
                    "no_retry_inside_ttl": True,
                    "help_elapsed_ms": stale_ms,
                },
                "recovered": {
                    "cleared_by": "plusmc-command-list-test ok",
                    "refresh_count": refresh_baseline + 1,
                    "roots": recovered_roots,
                    "help_elapsed_ms": recovered_ms,
                },
            }

            minimotd_reply = ""

            # The client's own command path first: a built-in command proves the
            # packet reached the session, so a later failure is the Paper bridge
            # and not the wire.
            text, elapsed_ms = check_reply(
                bot.reader, "time query daytime", ("daytime is",), REPLY_TIMEOUT,
                "the +MC client can run a built-in command")
            evidence["commands"].append({
                "command": "time query daytime",
                "plugin": "+MC native",
                "needles": ["daytime is"],
                "elapsed_ms": elapsed_ms,
                "reply": matched_excerpt(text, "daytime is", 40, 300),
                "matched": True,
            })

            text, elapsed_ms = check_reply(
                bot.reader, "minimotd",
                ("[MiniMOTD]", "MiniMOTD command help"),
                REPLY_TIMEOUT,
                "the unchanged MiniMOTD JAR answered the +MC client")
            minimotd_reply = text
            evidence["commands"].append({
                "command": "minimotd",
                "plugin": "MiniMOTD 2.2.5",
                "needles": ["[MiniMOTD]", "MiniMOTD command help"],
                "elapsed_ms": elapsed_ms,
                "reply": matched_excerpt(text, "[MiniMOTD]", 80, 1200),
                "matched": True,
            })
            log_line = host_log.wait(
                f"bridge: Paper command /minimotd for {BOT_NAME} handled",
                time.monotonic() + 20.0)
            if log_line is None:
                raise Failure("the reply arrived but no native bridge log line "
                              "proved Paper handled /minimotd:\n"
                              + "\n".join(collected[-40:]))
            print("PASS the native bridge path handled the command: "
                  + log_line.strip())

            help_text, help_ms = check_reply(
                bot.reader, "help", help_needles, REPLY_TIMEOUT,
                "+MC /help lists the Paper plugin command roots")
            evidence["commands"].append({
                "command": "help",
                "plugin": "+MC native",
                "needles": list(help_needles),
                "elapsed_ms": help_ms,
                "reply": matched_excerpt(help_text, help_needles[0], 40, 600),
                "matched": True,
            })
            suggestions_evidence = []
            for label, text, transaction, expected_bounds, needles in (
                ("root prefix", "minim", 200, (0, 5), ("minimotd",)),
                ("root prefix with slash", "/minim", 201, (1, 5), ("minimotd",)),
                ("MiniMOTD arguments", "minimotd ", 202, (9, 0),
                 ("about", "reload", "help")),
                ("MiniMOTD partial with slash", "/minimotd re", 203, (10, 2),
                 ("reload",)),
            ):
                start, length, values = request_suggestions(
                    bot.reader, text, transaction)
                if (start, length) != expected_bounds:
                    raise Failure(f"suggestion bounds for {text!r} were "
                                  f"({start}, {length}), expected {expected_bounds}")
                lowered = {value.lower() for value in values}
                missing = [needle for needle in needles if needle not in lowered]
                if missing:
                    raise Failure(f"suggestions for {text!r} lacked {missing!r}: "
                                  f"{values!r}")
                print(f"PASS tab completion ({label}) for {text!r}: "
                      f"start={start} length={length} values={values[:12]}")
                suggestions_evidence.append({
                    "input": text,
                    "start": start,
                    "length": length,
                    "values": values,
                    "needles": list(needles),
                    "matched": True,
                })

            for label, text, transaction, expected_bounds, needles in (
                ("async provider", "plusmc-async-tab ", 204, (17, 0),
                 ("async-alpha", "async-beta")),
                ("async provider partial", "plusmc-async-tab async-a", 205,
                 (17, 7), ("async-alpha",)),
            ):
                started = time.monotonic()
                start, length, values = request_suggestions(
                    bot.reader, text, transaction)
                elapsed_ms = int((time.monotonic() - started) * 1000)
                if (start, length) != expected_bounds:
                    raise Failure(f"suggestion bounds for {text!r} were "
                                  f"({start}, {length}), expected {expected_bounds}")
                lowered = {value.lower() for value in values}
                missing = [needle for needle in needles if needle not in lowered]
                if missing:
                    raise Failure(f"suggestions for {text!r} lacked {missing!r}: "
                                  f"{values!r}")
                if elapsed_ms < ASYNC_SUGGESTION_DELAY_MS - 50:
                    raise Failure(f"async suggestions for {text!r} returned in "
                                  f"{elapsed_ms} ms; the fixture's "
                                  f"{ASYNC_SUGGESTION_DELAY_MS} ms future was not "
                                  "awaited")
                print(f"PASS tab completion ({label}) for {text!r}: "
                      f"start={start} length={length} values={values[:12]} "
                      f"elapsed_ms={elapsed_ms}")
                suggestions_evidence.append({
                    "input": text,
                    "start": start,
                    "length": length,
                    "values": values,
                    "needles": list(needles),
                    "elapsed_ms": elapsed_ms,
                    "provider_delay_ms": ASYNC_SUGGESTION_DELAY_MS,
                    "awaited_async_future": True,
                    "matched": True,
                })

            # Slow suggester: the 8 s future must time out to empty results at
            # the 1.5 s bound without stopping Paper's server thread. The
            # fixture records one timestamp per Paper tick; ticks inside the
            # wait and the gap around it show the server thread stayed free.
            heartbeat_path = paper_data / HEARTBEAT_PATH
            suggestion_failure_log = (
                f"bridge: Paper command suggestion for {BOT_NAME} failed:")
            suggestion_failures_before = host_log.count(suggestion_failure_log)
            slow_started = time.monotonic()
            slow_start_wall_ms = int(time.time() * 1000)
            slow_start, slow_length, slow_values = request_suggestions(
                bot.reader, "plusmc-slow-tab ", 207, seconds=REPLY_TIMEOUT)
            slow_elapsed_ms = int((time.monotonic() - slow_started) * 1000)
            slow_end_wall_ms = int(time.time() * 1000)
            if (slow_start, slow_length) != (16, 0) or slow_values:
                raise Failure("the slow suggester must time out to empty results: "
                              f"start={slow_start} length={slow_length} "
                              f"values={slow_values!r}")
            if slow_elapsed_ms < SUGGESTION_AWAIT_TIMEOUT_MS - 100:
                raise Failure(f"the slow suggestion returned in {slow_elapsed_ms} ms, "
                              f"before the {SUGGESTION_AWAIT_TIMEOUT_MS} ms wait")
            if slow_elapsed_ms > SUGGESTION_AWAIT_TIMEOUT_MS + 1800:
                raise Failure(f"the slow suggestion took {slow_elapsed_ms} ms; the "
                              f"{SUGGESTION_AWAIT_TIMEOUT_MS} ms bound did not hold")
            slow_warning = host_log.wait_count(
                suggestion_failure_log, suggestion_failures_before + 1,
                time.monotonic() + 5.0)
            if slow_warning is None:
                raise Failure("the slow suggestion timed out without a bridge "
                              "warning log line:\n"
                              + "\n".join(collected[-60:]))
            if f"{SUGGESTION_AWAIT_TIMEOUT_MS} ms" not in slow_warning:
                raise Failure("the slow suggestion warning did not name the "
                              f"{SUGGESTION_AWAIT_TIMEOUT_MS} ms bound: "
                              f"{slow_warning!r}")
            time.sleep(0.25)
            beats_after = read_heartbeat(heartbeat_path)
            window_end_wall_ms = slow_end_wall_ms + 250
            beats_window = [beat for beat in beats_after
                            if slow_start_wall_ms <= beat <= window_end_wall_ms]
            ticks_during_wait = [beat for beat in beats_after
                                 if slow_start_wall_ms <= beat <= slow_end_wall_ms]
            if not beats_window:
                raise Failure("AsyncCommands wrote no heartbeat ticks around "
                              "the slow suggestion wait")
            timing_points = [slow_start_wall_ms] + beats_window
            if timing_points[-1] < window_end_wall_ms:
                timing_points.append(window_end_wall_ms)
            max_gap_ms = max((right - left for left, right in zip(
                timing_points, timing_points[1:])), default=0)
            if len(ticks_during_wait) < MIN_SLOW_WAIT_TICKS:
                raise Failure("Paper ticked only "
                              f"{len(ticks_during_wait)} time(s) during the "
                              f"{slow_elapsed_ms} ms slow suggestion wait; expected "
                              f"at least {MIN_SLOW_WAIT_TICKS}")
            if max_gap_ms > MAX_SLOW_WAIT_TICK_GAP_MS:
                raise Failure(f"Paper had a {max_gap_ms} ms tick gap around the "
                              f"slow suggestion wait; expected at most "
                              f"{MAX_SLOW_WAIT_TICK_GAP_MS} ms")
            _slow_command_text, slow_command_ms = check_reply(
                bot.reader, "minimotd", ("[MiniMOTD]", "MiniMOTD command help"),
                REPLY_TIMEOUT,
                "Paper answered a command after the slow suggestion wait")
            after_slow_start_ms = int((time.monotonic() - slow_started) * 1000)
            if after_slow_start_ms >= SLOW_SUGGESTION_DELAY_MS:
                raise Failure(f"the command answered {after_slow_start_ms} ms "
                              f"after the slow request started; the "
                              f"{SLOW_SUGGESTION_DELAY_MS} ms slow future had "
                              "completed, so responsiveness was not proved")
            if slow_command_ms > SLOW_COMMAND_LIMIT_MS:
                raise Failure(f"Paper command after the slow wait took "
                              f"{slow_command_ms} ms; expected at most "
                              f"{SLOW_COMMAND_LIMIT_MS} ms")
            print("PASS Paper stayed responsive during and after the slow "
                  f"suggestion wait: {len(ticks_during_wait)} ticks, max gap "
                  f"{max_gap_ms} ms, /minimotd answered in {slow_command_ms} ms "
                  f"({after_slow_start_ms} ms after the slow request started)")
            slow_evidence = {
                "input": "plusmc-slow-tab ",
                "provider_delay_ms": SLOW_SUGGESTION_DELAY_MS,
                "await_limit_ms": SUGGESTION_AWAIT_TIMEOUT_MS,
                "elapsed_ms": slow_elapsed_ms,
                "empty_suggestions": True,
                "warning": slow_warning.strip(),
                "paper_ticks_during_wait": len(ticks_during_wait),
                "max_paper_tick_gap_ms": max_gap_ms,
                "paper_command_after_wait": {
                    "command": "minimotd",
                    "elapsed_ms": slow_command_ms,
                    "after_slow_start_ms": after_slow_start_ms,
                    "slow_future_still_pending": (
                        after_slow_start_ms < SLOW_SUGGESTION_DELAY_MS),
                },
            }

            evidence["command_tree"] = {
                "packet_id": "0x10",
                "advertised_paper_roots": advertised_roots,
                "wire_nodes": len(nodes),
                "root_literal_count": len(root_literals),
                "advertised_paper_roots_parsed": True,
                "server_suggestion_argument": True,
                "minimotd_args": {
                    "node_type": "argument",
                    "name": "args",
                    "flags": f"0x{args_node['flags']:02x}",
                    "parser_id": args_node["parser"],
                    "parser": "minecraft:string",
                    "greedy_kind": greedy_kind,
                    "suggestion_provider": args_node["suggestion_provider"],
                    "server_suggestions": bool(args_node["flags"] & 0x10),
                    "executable": bool(args_node["flags"] & 0x04),
                },
                "structural_parse": ("clientbound Commands nodes parsed byte-for-byte; "
                                     "no substring checks"),
                "built_from": ("SessionSettings::plugin_command_names -> 5 s native "
                               "cache -> JvmHost::paper_commands -> "
                               "Bootstrap.commandsPaper -> EmbeddedPaper.commands -> "
                               "Paper plugin command map"),
            }
            evidence["suggestions"] = {
                "entry": ("serverbound Command Suggestion (0x0F) -> session "
                          "handle_tab_complete -> command_suggestion_provider -> "
                          "JvmHost::paper_suggest -> Bootstrap.suggestPaper -> "
                          "EmbeddedPaper.suggest -> Paper server Brigadier dispatcher "
                          "(MinecraftServer.getCommands().getDispatcher()) "
                          "getCompletionSuggestions -> suggestion future awaited off "
                          "Paper's server thread (1.5 s bound)"),
                "requests": suggestions_evidence,
                "slow_provider": slow_evidence,
            }
            evidence["bridge"] = {
                "entry": ("session handle_command -> fire_player_command -> "
                          "JvmHost::paper_command -> Bootstrap.commandPaper -> "
                          "EmbeddedPaper.command -> Paper dispatchCommand"),
                "player_view": ("the join and the command share one real "
                                "org.bukkit.craftbukkit.entity.CraftPlayer backed "
                                "by a Paper ServerPlayer with the session's name "
                                "and offline UUID; Paper's player list contains it"),
                "join": "PlayerList.placeNewPlayer fires Paper's PlayerJoinEvent",
                "connection": ("an embedded, loopback-only Netty channel carries "
                               "the player's chat; it is not a TCP socket"),
                "dispatch": "MinecraftServer.execute(Runnable) on Paper's server thread",
                "reply": ("ClientboundSystemChatPacket replies are drained from the "
                          "embedded connection; the 500 ms post-command window "
                          "collects a next-tick reply"),
            }

            if essentials is not None:
                text, elapsed_ms = check_reply(
                    bot.reader, "essentials", ("Reloads essentials",),
                    ESSENTIALS_REPLY_TIMEOUT,
                    "the unchanged EssentialsX JAR answered the +MC client")
                evidence["commands"].append({
                    "command": "essentials",
                    "plugin": "EssentialsX 2.22.0",
                    "needles": ["Reloads essentials"],
                    "elapsed_ms": elapsed_ms,
                    "reply": matched_excerpt(text, "Reloads essentials", 80, 1200),
                    "matched": True,
                })
                log_line = host_log.wait(
                    f"bridge: Paper command /essentials for {BOT_NAME} handled",
                    time.monotonic() + 20.0)
                if log_line is None:
                    raise Failure("the reply arrived but no native bridge log line "
                                  "proved Paper handled /essentials:\n"
                                  + "\n".join(collected[-40:]))
                print("PASS the native bridge path handled /essentials: "
                      + log_line.strip())
                start, length, values = request_suggestions(
                    bot.reader, "essentials ", 206)
                if (start, length) != (11, 0) or not values:
                    raise Failure("EssentialsX returned no tab completions for "
                                  f"'essentials ': start={start} length={length} "
                                  f"values={values[:12]!r}")
                print(f"PASS tab completion for 'essentials ': "
                      f"start={start} length={length} values={values[:12]}")
                evidence["suggestions"]["requests"].append({
                    "input": "essentials ",
                    "start": start,
                    "length": length,
                    "values": values[:32],
                    "truncated": len(values) > 32,
                    "matched": True,
                })
            else:
                print("SKIP EssentialsX command half: the JAR was not available")

            marker = paper_data / "plugins" / "PlayerCommands" / "commands.txt"
            expected_uuid = join_gate.offline_uuid(BOT_NAME)

            text, elapsed_ms = check_reply(
                bot.reader, "plusmc-player",
                ("plusmc fixture sees player", BOT_NAME), REPLY_TIMEOUT,
                "the fixture command ran as the +MC player")
            record = read_record(marker, time.monotonic() + 10.0)
            expected = [
                "sender=org.bukkit.craftbukkit.entity.CraftPlayer",
                "isPlayer=true",
                "op=true",
                f"name={BOT_NAME}",
                f"uuid={expected_uuid}",
                "world=world",
            ]
            missing = [value for value in expected if value not in record]
            if missing:
                raise Failure("the command sender was not the real +MC player: "
                              f"missing {missing!r}; record={record!r}")
            print(f"PASS the plugin saw a real CraftPlayer as the sender: {record}")
            initial = record_position(record)
            evidence["player"] = {
                "name": BOT_NAME,
                "uuid": expected_uuid,
                "sender_class": "org.bukkit.craftbukkit.entity.CraftPlayer",
                "record": record,
                "initial_position": initial,
            }
            evidence["commands"].append({
                "command": "plusmc-player",
                "plugin": "PlayerCommands fixture",
                "needles": ["plusmc fixture sees player", BOT_NAME],
                "elapsed_ms": elapsed_ms,
                "reply": matched_excerpt(text, "plusmc fixture sees player", 40, 300),
                "matched": True,
            })

            if essentials is not None:
                # /sethome is player-only and answers with a chat line; the old
                # console sender got onlyPlayers instead.
                text, elapsed_ms = check_reply(
                    bot.reader, "sethome", ("Home set to current location",),
                    ESSENTIALS_REPLY_TIMEOUT,
                    "the unchanged EssentialsX /sethome ran as the +MC player")
                evidence["commands"].append({
                    "command": "sethome",
                    "plugin": "EssentialsX 2.22.0",
                    "needles": ["Home set to current location"],
                    "elapsed_ms": elapsed_ms,
                    "reply": matched_excerpt(text, "Home set to current location",
                                             80, 1200),
                    "matched": True,
                })
                log_line = host_log.wait(
                    f"bridge: Paper command /sethome for {BOT_NAME} handled",
                    time.monotonic() + 20.0)
                if log_line is None:
                    raise Failure("the /sethome reply arrived but no native "
                                  "bridge log line proved Paper handled it:\n"
                                  + "\n".join(collected[-40:]))
                print("PASS the native bridge path handled the player-only "
                      "/sethome: " + log_line.strip())

                text, elapsed_ms = check_reply(
                    bot.reader, "plusmc-move 10 -60 10",
                    ("moved to 10.00, -60.00, 10.00",), REPLY_TIMEOUT,
                    "the fixture moved the real Paper player")
                text, elapsed_ms = check_reply(
                    bot.reader, "plusmc-player",
                    ("plusmc fixture sees player", BOT_NAME), REPLY_TIMEOUT,
                    "the fixture read the player's position after the move")
                record = read_record(marker, time.monotonic() + 10.0)
                moved = record_position(record)
                if not close_position(moved, {"x": 10.0, "y": -60.0, "z": 10.0},
                                      tolerance=1.5):
                    raise Failure(f"the Paper player did not move: {record!r}")
                print(f"PASS the Paper player moved: {record}")

                # /home teleports without a chat line; its effect is the
                # position the next fixture command reads.
                send_command(bot, "home")
                log_line = host_log.wait(
                    f"bridge: Paper command /home for {BOT_NAME} handled",
                    time.monotonic() + 20.0)
                if log_line is None:
                    raise Failure("no native bridge log line proved Paper "
                                  "handled /home:\n" + "\n".join(collected[-40:]))
                time.sleep(0.5)
                text, elapsed_ms = check_reply(
                    bot.reader, "plusmc-player",
                    ("plusmc fixture sees player", BOT_NAME), REPLY_TIMEOUT,
                    "the fixture read the player's position after /home")
                record = read_record(marker, time.monotonic() + 10.0)
                home = record_position(record)
                if not close_position(home, initial):
                    raise Failure("/home did not return the player to the saved "
                                  f"home: initial={initial!r} after={home!r}; "
                                  f"record={record!r}")
                print("PASS the unchanged EssentialsX /home teleported the "
                      f"player home: {record}")
                evidence["commands"].append({
                    "command": "home",
                    "plugin": "EssentialsX 2.22.0",
                    "needles": ["position returned to the saved home"],
                    "elapsed_ms": elapsed_ms,
                    "reply": f"initial={initial} after={home}",
                    "matched": True,
                })
            else:
                print("SKIP EssentialsX player-only command half: the JAR was not "
                      "available")

            text, elapsed_ms = check_reply(
                bot.reader, "plusmc-async",
                ("async reply scheduled", "async reply from plusmc fixture"),
                REPLY_TIMEOUT,
                "a reply sent after the command returned still reached the client")
            evidence["commands"].append({
                "command": "plusmc-async",
                "plugin": "PlayerCommands fixture",
                "needles": ["async reply scheduled",
                            "async reply from plusmc fixture"],
                "elapsed_ms": elapsed_ms,
                "reply": matched_excerpt(text, "async reply scheduled", 40, 300),
                "matched": True,
            })

            text, elapsed_ms = check_reply(
                bot.reader, "plusmc-throw",
                ("Paper command failed", "plusmc fixture boom"), REPLY_TIMEOUT,
                "a throwing command is contained and reported")
            evidence["commands"].append({
                "command": "plusmc-throw",
                "plugin": "PlayerCommands fixture",
                "needles": ["Paper command failed", "plusmc fixture boom"],
                "elapsed_ms": elapsed_ms,
                "reply": matched_excerpt(text, "Paper command failed", 40, 600),
                "matched": True,
            })
            log_line = host_log.wait(
                f"bridge: Paper command /plusmc-throw for {BOT_NAME} failed",
                time.monotonic() + 20.0)
            if log_line is None:
                raise Failure("the throwing command reply arrived but no native "
                              "bridge log line proved the failure:\n"
                              + "\n".join(collected[-40:]))
            print("PASS the bridge contained the throwing plugin: "
                  + log_line.strip())

            # The throwing command must not stop Paper: the anchor answers
            # again on the same live player.
            text, elapsed_ms = check_reply(
                bot.reader, "minimotd", ("[MiniMOTD]", "MiniMOTD command help"),
                REPLY_TIMEOUT, "Paper and the plugin still answer after the throw")
            evidence["commands"].append({
                "command": "minimotd (after throw)",
                "plugin": "MiniMOTD 2.2.5",
                "needles": ["[MiniMOTD]", "MiniMOTD command help"],
                "elapsed_ms": elapsed_ms,
                "reply": matched_excerpt(text, "[MiniMOTD]", 80, 600),
                "matched": True,
            })

            text, elapsed_ms = check_reply(
                bot.reader, "not-a-command", ("Unknown command",), REPLY_TIMEOUT,
                "+MC still rejects a line no plugin owns")
            _extra_packets, extra_text = collect_until(
                bot.reader, ("__plusmc_never__",), 0.8)
            combined = text + "\n" + extra_text
            if combined.count("Unknown command") != 1:
                raise Failure("the unknown command produced "
                              f"{combined.count('Unknown command')} replies, "
                              f"expected 1: {combined[-800:]!r}")
            evidence["commands"].append({
                "command": "not-a-command",
                "needles": ["Unknown command"],
                "elapsed_ms": elapsed_ms,
                "reply": matched_excerpt(text, "Unknown command", 40, 300),
                "matched": True,
            })
            log_line = host_log.wait(
                f"bridge: Paper command /not-a-command for {BOT_NAME} not handled",
                time.monotonic() + 20.0)
            if log_line is None:
                raise Failure("the unknown-command reply arrived but no native "
                              "bridge log line proved the bridge declined it:\n"
                              + "\n".join(collected[-40:]))
            print("PASS the bridge declined the unknown command: "
                  + log_line.strip())
            if minimotd_reply == text:
                raise Failure("the unknown-command reply repeated the MiniMOTD reply")

            proc.terminate()
            try:
                proc.wait(timeout=STOP_TIMEOUT)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=30)
                raise Failure("plusmc did not stop after SIGTERM:\n"
                              + "\n".join(collected[-60:]))
            host_log.join(timeout=5)
            if proc.returncode != 0:
                raise Failure(f"plusmc exited with {proc.returncode}:\n"
                              + "\n".join(collected[-60:]))
            joined = "\n".join(collected)
            if "bridge: Paper stopped (paper:STOPPED fully=true" not in joined:
                raise Failure("Paper did not report a clean stop:\n"
                              + "\n".join(collected[-60:]))
            if "bridge: JVM stopped" not in joined:
                raise Failure("the bridge JVM did not report a clean stop:\n"
                              + "\n".join(collected[-60:]))
            stop_line = next((line for line in collected
                              if "bridge: Paper stopped" in line), "")
            print("PASS plusmc stopped Paper and the bridge JVM cleanly: "
                  + stop_line.strip())

            evidence["timings"] = {"boot_ms": boot_ms}
            evidence["known_limits"] = [
                "The Paper player has an embedded connection that never binds a "
                "TCP socket. Chat replies are captured, but client-side effects "
                "such as a teleport are not sent to the +MC client.",
                "A plugin reply sent more than 500 ms after the command returns "
                "is dropped. The 500 ms capture window is part of the native 5 s "
                "command budget, so a command that runs close to 5 s can time out "
                "before its reply is returned.",
                "The Paper player is op because +MC has already accepted the "
                "session's command and the console sender was op; the op is "
                "persisted in Paper's ops.json. Per-session op levels and Bukkit "
                "permission attachments are not projected.",
                "MiniMOTD, EssentialsX when present, the repository PlayerCommands "
                "fixture and the repository AsyncCommands fixture are the only "
                "plugins in this run; other anchors remain separate gates.",
                "Paper plugin command roots are advertised with one greedy `args` "
                "argument; their subcommand grammar is not projected into the "
                "client tree. The bridge caches those roots in native memory for "
                "5 seconds; the gate checks cache hits inside the TTL, the stale "
                "fallback after a fixture-armed refresh failure with no retry per "
                "query, and recovery after the next successful refresh. Suggestions "
                "come from Paper's server Brigadier dispatcher on demand. Each "
                "request starts completion on Paper's server thread and awaits the "
                "suggestion future on the bridge worker thread for up to 1.5 s "
                "inside the native 2 s suggestion budget; a future still pending at "
                "that bound fails the request and the client gets no suggestions. "
                "The AsyncCommands slow fixture's 8 s future checks this path: the "
                "request returns empty at the bound, the fixture's per-tick "
                "heartbeat shows Paper kept ticking during the wait, and /minimotd "
                "still answers before the slow future finishes.",
                "The command-line suggestion path is limited to 128 values and "
                "4096 input bytes; values over 256 chars are dropped. Per-session "
                "permissions are not applied to the advertised roots or suggestions "
                "beyond Paper running them as the session's op player.",
                "The two Paper class rewrites are version-specific; a Paper update "
                "must re-pin both hashes and rerun this gate.",
            ]
            return evidence
        except Exception:
            # A failed command is a server-side event: keep the host output and
            # Paper's own log in the failure, not only the empty reply.
            print("--- plusmc output (last 120 lines) ---")
            print("\n".join(collected[-120:]))
            log = paper_data / "logs" / "latest.log"
            if log.is_file():
                print("--- Paper log (last 120 lines) ---")
                print("\n".join(log.read_text(encoding="utf-8", errors="replace")
                               .splitlines()[-120:]))
            raise
        finally:
            if bot is not None:
                bot.close()
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=30)
            host_log.join(timeout=2)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", type=Path, required=True,
                        help="production plusmc executable")
    parser.add_argument("--data", type=Path, required=True,
                        help="vanilla data root (data/vanilla)")
    parser.add_argument("--bridge-jar", type=Path, required=True)
    parser.add_argument("--runtime", default=None)
    parser.add_argument("--java-home", default=None)
    parser.add_argument("--plugin", default=None, help="MiniMOTD Paper JAR")
    parser.add_argument("--essentials", default=None,
                        help=f"EssentialsX JAR (default {DEFAULT_ESSENTIALS})")
    parser.add_argument("--evidence", type=Path, default=None,
                        help="write the run record as JSON here")
    args = parser.parse_args()
    try:
        home = paper_gate.java_home(args.java_home)
        runtime = paper_gate.runtime_dir(args.runtime)
        minimotd = paper_gate.plugin_jar(args.plugin)
        if not minimotd.is_file():
            raise Skip(f"MiniMOTD JAR not found at {minimotd}")
        essentials_path = Path(args.essentials or DEFAULT_ESSENTIALS)
        essentials = essentials_path if essentials_path.is_file() else None
        if essentials is None:
            print(f"SKIP EssentialsX half: {essentials_path} is not present")
        evidence = run_gate(Path(args.host).resolve(), Path(args.data).resolve(),
                            Path(args.bridge_jar).resolve(), home, runtime,
                            minimotd, essentials)
    except Skip as skip:
        print(f"SKIP {skip}")
        return 77
    except Failure as failure:
        print(f"FAIL {failure}")
        return 1
    if args.evidence is not None:
        args.evidence.parent.mkdir(parents=True, exist_ok=True)
        args.evidence.write_text(json.dumps(evidence, indent=2) + "\n",
                                 encoding="utf-8")
        print(f"PASS evidence written to {args.evidence}")
    print("PASS paper-bridge-command: a real +MC client saw and completed Paper "
          "plugin commands, ran them as the joining player and received their "
          "replies, including a reply sent after the command returned")
    return 0


if __name__ == "__main__":
    sys.exit(main())
