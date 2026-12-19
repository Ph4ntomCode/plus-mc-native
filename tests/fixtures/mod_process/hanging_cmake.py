#!/usr/bin/env python3
"""Fake CMake for process-cancellation regression tests.

PLUSMC_TEST_PROCESS_MODE:
  orphan  - print output, spawn a child that inherits stdout and sleeps, exit 0
  hang    - print partial output, write the child pid file, sleep
  marker  - print partial output, write ready/child files, sleep
"""
import os
import subprocess
import sys
import time
from pathlib import Path

mode = os.environ.get("PLUSMC_TEST_PROCESS_MODE", "hang")
pid_file = os.environ.get("PLUSMC_TEST_CHILD_PID")
ready_file = os.environ.get("PLUSMC_TEST_READY")
partial = "plusmc fake cmake partial output\n"
sys.stdout.write(partial)
sys.stdout.flush()
child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(300)"])
if pid_file:
    Path(pid_file).write_text(str(child.pid), encoding="utf-8")
if ready_file:
    Path(ready_file).write_text("ready", encoding="utf-8")
if mode == "orphan":
    # Leave the grandchild holding stdout/stderr, then exit successfully like a
    # compiler daemon that forgot to close its pipe.
    os._exit(0)
time.sleep(300)
