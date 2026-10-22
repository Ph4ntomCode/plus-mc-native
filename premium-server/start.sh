#!/usr/bin/env bash
# +MC premium server -- overworld seed 1, real post-surface terrain.
#
#   ./premium-server/start.sh        start in the foreground (Ctrl-C stops it)
#
# Premium only: --online-mode is passed explicitly as well as set in
# server.properties, so editing the properties cannot turn this into a cracked
# server by accident. --accept-eula is the headless-host equivalent of
# eula.txt's eula=true; no eula.txt is written here.
#
# This world is generated in memory (--worldgen has no disk backing), so a
# restart regenerates seed 1 and player edits do not survive it.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$here")"

cd "$root"
exec ./build-buffy/src/plusmc \
  --config-dir "$here" \
  --host 0.0.0.0 --port 25565 \
  --worldgen 1 \
  --online-mode \
  --data "$root/data/vanilla" \
  --accept-eula \
  --motd "+MC seed 1 (premium)" \
  --metrics-interval 10 \
  --metrics-file "$here/metrics.jsonl"
