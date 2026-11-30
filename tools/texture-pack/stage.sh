#!/bin/bash
# Copies a texture pack (a manifest and its pages, written by a game port's build step) to green's emulated ux0, at
# ux0:radical-data/texture-pack on every Vita3K instance (/opt/vita3k/data/Vita3K/ux0/radical-data/texture-pack on
# green, outside any repository), for the engine probe's texture-pack check (hosts/vita/main.cpp,
# tools/vita-engine/emu.sh).
#
#   bash tools/texture-pack/stage.sh <manifest> [--all]
#
# By default only the manifest and the pages the probe draws: those of source 0's frames that fit its 1024x1024
# target. --all copies every page. Take green's shared lock first (rubinite-vita's docs/console-queue.md).
set -euo pipefail
MANIFEST=
ALL=
while [ $# -gt 0 ]; do
  case "$1" in
    --all) ALL=1; shift ;;
    -*) echo "unknown argument $1" >&2; exit 2 ;;
    *) MANIFEST="$1"; shift ;;
  esac
done
[ -n "$MANIFEST" ] && [ -f "$MANIFEST" ] || { echo "usage: stage.sh <manifest> [--all]" >&2; exit 2; }
HERE=$(cd "$(dirname "$0")" && pwd)
DIR=$(cd "$(dirname "$MANIFEST")" && pwd)
NAME=$(basename "$MANIFEST")
if [ -n "$ALL" ]; then
  FILES=$(python -I -B "$HERE/manifest.py" "$MANIFEST" all-files)
else
  FILES=$(python -I -B "$HERE/manifest.py" "$MANIFEST" probe-pages)
fi
FILES=$(echo "$FILES" | tr -d '\r' | tr '\n' ' ')  # Windows' Python ends its lines with CRLF
DEST=/opt/vita3k/data/Vita3K/ux0/radical-data/texture-pack
echo "staging $(echo $FILES | wc -w) files from $DIR"
# The probe opens manifest.bin: the manifest goes there under that name.
(cd "$DIR" && tar -cf - $FILES) | ssh green "rm -rf $DEST && mkdir -p $DEST && cd $DEST && tar xf - && { [ '$NAME' = manifest.bin ] || mv '$NAME' manifest.bin; } && du -sh ."
