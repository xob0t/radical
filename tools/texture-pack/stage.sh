#!/bin/bash
# Copies a texture pack (a manifest and its pages, written by a game port's build step) to green's emulated ux0, at
# ux0:radical-data/texture-pack on every Vita3K instance (/opt/vita3k/data/Vita3K/ux0/radical-data/texture-pack on
# green, outside any repository), for the engine probe's texture-pack check (hosts/vita/main.cpp,
# tools/vita-engine/emu.sh). It also writes the manifest's SHA-256 to ux0:radical-data/texture-pack.request: the
# probe then checks that pack, and fails if it isn't there or is another.
#
#   bash tools/texture-pack/stage.sh <manifest> [--all]
#   bash tools/texture-pack/stage.sh --clear       # no pack requested: the probe runs its synthetic cases only
#
# By default only the manifest and the files the probe needs (manifest.py probe-pages): from format 7 every container,
# since the engine opens them all with the pack; before, source 0's pages. --all copies every file. Take green's shared
# lock first (rubinite-vita's docs/console-queue.md).
set -euo pipefail
MANIFEST=
ALL=
CLEAR=
while [ $# -gt 0 ]; do
  case "$1" in
    --all) ALL=1; shift ;;
    --clear) CLEAR=1; shift ;;
    -*) echo "unknown argument $1" >&2; exit 2 ;;
    *) MANIFEST="$1"; shift ;;
  esac
done
ROOT=/opt/vita3k/data/Vita3K/ux0/radical-data
DEST=$ROOT/texture-pack
if [ -n "$CLEAR" ]; then
  ssh green "rm -rf $DEST $ROOT/texture-pack.request"
  echo "cleared"
  exit 0
fi
[ -n "$MANIFEST" ] && [ -f "$MANIFEST" ] || { echo "usage: stage.sh <manifest> [--all] | --clear" >&2; exit 2; }
HERE=$(cd "$(dirname "$0")" && pwd)
DIR=$(cd "$(dirname "$MANIFEST")" && pwd)
NAME=$(basename "$MANIFEST")
if [ -n "$ALL" ]; then
  FILES=$(python -I -B "$HERE/manifest.py" "$MANIFEST" all-files)
else
  FILES=$(python -I -B "$HERE/manifest.py" "$MANIFEST" probe-pages)
fi
FILES=$(echo "$FILES" | tr -d '\r' | tr '\n' ' ')  # Windows' Python ends its lines with CRLF
SHA=$(python -I -B "$HERE/manifest.py" "$MANIFEST" sha256 | tr -d '\r\n')
echo "staging $(echo $FILES | wc -w) files from $DIR (manifest $SHA)"
# The probe opens manifest.bin: the manifest goes there under that name.
(cd "$DIR" && tar -cf - $FILES) | ssh green "rm -rf $DEST && mkdir -p $DEST && cd $DEST && tar xf - && { [ '$NAME' = manifest.bin ] || mv '$NAME' manifest.bin; } && echo $SHA > $ROOT/texture-pack.request && du -sh ."
