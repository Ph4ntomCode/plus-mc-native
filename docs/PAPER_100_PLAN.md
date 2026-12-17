# Paper status MOTD path

This document records the production status path that routes +MC status replies
through Paper's `PaperServerListPingEvent`.

## What it does

- When `--bridge-paper` boots Paper headless inside the JVM host, `src/main.cpp`
  installs `SessionSettings::status_motd_provider`.
- The provider calls `JvmHost::paper_ping` with the negotiated status values
  (`motd`, online/max players, protocol, version) under a 2 s timeout and the
  `kMaxOutstandingPaperPings` queue cap (8). A timeout, a full queue, or a
  failed ping returns the base MOTD.
- `serve_connection` copies the provider from `SessionSettings` before it calls
  `run_status_exchange`, so a lingering status thread owns its copy. The hook
  is a `StatusMotdProvider` parameter; `StatusInfo` stays plain data.
- `EmbeddedPaper.ping` fires Paper's real `PaperServerListPingEvent` on the JVM
  host worker and returns the MOTD loaded plugins left behind. Paper itself
  opens no listener: the production `PaperClassPatch` rewrites
  `ServerConnectionListener.startTcpServerListener` and
  `DedicatedServer.onServerExit`.

## Prerequisite: Paper host (slice 2b)

- `src/bridge/jvm_host.*` owns one JVM worker thread, loads the JDK at runtime,
  and exposes `boot_paper`, `stop_paper`, `paper_ping`, `plan_plugins` and
  `ping`.
- `java/bridge/src/org/plusmc/bridge/Bootstrap.java` and
  `BridgeRuntime.java`, plus `api/PluginEntrypoint.java`, form the isolated
  bridge runtime JAR.
- `java/bridge/src/org/plusmc/bridge/paper/EmbeddedPaper.java` and
  `PaperClassPatch.java` boot the genuine Paper classes with Paper's data
  directory passed as `user.dir`, never the host working directory, and allow
  one Paper boot per JVM.
- `tools/plusmc_paper_host.cpp` is the probe host for the same boot path;
  `tests/paper_motd_live_test.py` is the `paper-motd-live` gate.

## Evidence and limits

- `docs/evidence/paper/minimotd-2.2.5-live-ping.json` records the gate run:
  the unchanged MiniMOTD 2.2.5 Paper JAR loads in embedded Paper, a real status
  client receives its MOTD from the production `plusmc` port, and a forced
  3000 ms ping against the 2 s bound keeps the base MOTD (2002 ms) before the
  next request returns MiniMOTD's MOTD.
- The provider runs on the status connection thread; `paper_ping` waits at most
  2 s and a timed-out call stays on the single JVM worker until it finishes,
  bounded by the queue cap.
- A Paper update requires re-pinning the Paper hashes and rerunning the gate.
