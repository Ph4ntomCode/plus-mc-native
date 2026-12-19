# Retained local historical ABI execution

The JSON report records the same repository-authored C11 prefix consumer
compiled against the copied current header and executed on two hosts.
Both hosts ran its command and ordered load, enable, disable and unload hooks.

The prior host is a locally retained, unsigned macOS x86_64 binary associated
with clean checkout `50834316029a66fe2908f16c445e193cfe6f5876` from November 11,
2026. Attribution is inferred from the clean checkout, embedded build paths,
timestamps and hashes recorded in the report. This is not a published release
or reproducible-build attestation. The report preserves original absolute paths
as execution provenance; the retained artifacts below use relative paths.

The 336-byte prior host lacks the appended configuration slots. The same
current-header binary skips them there and exercises both on the 416-byte
current host. It writes [17,42] at /probe with config_set_json and reads 42 at
/probe/1 with config_json. A second binary compiled against the prior header
runs on the current host. Each case checks a real command and ordered hooks.
Independent publishers, Windows execution and released version pairs remain open.

Retained artifacts:

- `historical-abi.json`: result, compiler identity, source/header/module/host
  hashes, build-file provenance, replies, lifecycle checks and original commands.
- `run.py`, `prefix_plugin.c`: exact runner and standalone C11 consumer.
- `current-plugin.h`, `prior-plugin.h`: exact header snapshots for the report.
- `current/server.log`, `prior/server.log`, `prior-header-current-host/server.log`: full host execution logs.

Host and module binaries are not committed. To rerun, supply a retained matching
prior checkout/binary and a built current host to `run.py --help`; it imports
the repository acceptance client from the `--repo` argument. Hashes identify
which local binaries were observed without promising their availability.

The final current header and host expose a 416-byte ABI table. The retained
prior host exposes a 336-byte table; the same compiled module detected the
missing appended fields and ran its guarded prefix callbacks successfully.
