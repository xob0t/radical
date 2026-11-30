#!/bin/bash
# Copies tools/vita-pack/pack.py's output to green's emulated ux0 (ux0:radical-data/atlas on every Vita3K instance,
# /opt/vita3k/data/Vita3K/ux0/radical-data/atlas on green, outside any repository), for the engine probe's pages
# check (hosts/vita/main.cpp, tools/vita-engine/emu.sh).
#
#   bash tools/vita-pack/stage.sh [--dir work/vita-pack/rgba4444] [--all]
#
# By default only atlas.bin and the pages the probe draws: those of pack 0's rects that fit its 1024x1024 target.
# --all copies every page (514 MiB as RGBA 4444).
set -euo pipefail
DIR=work/vita-pack/rgba4444
ALL=
while [ $# -gt 0 ]; do
  case "$1" in
    --dir) DIR="$2"; shift 2 ;;
    --all) ALL=1; shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
[ -f "$DIR/atlas.bin" ] || { echo "no $DIR/atlas.bin; run tools/vita-pack/pack.py" >&2; exit 1; }
if [ -n "$ALL" ]; then
  FILES=$(cd "$DIR" && ls atlas.bin p*.bin)
else
  FILES="atlas.bin $(python -I - "$DIR/atlas.bin" <<'EOF'
import struct, sys
d = open(sys.argv[1], 'rb').read()
_, npacks, npages = struct.unpack_from('<III', d, 4)
pos = 16 + 16 * npages
size, crc, pw, ph, n = struct.unpack_from('<IIHHI', d, pos)  # pack 0
pos += 16
pages = set()
for i in range(n):
    x, y, w, h, p, px, py = struct.unpack_from('<HHHHHHH', d, pos + 14 * i)
    if w + 4 <= 1024 and h + 4 <= 1024:
        pages.add(p)
print(' '.join('p%03d.bin' % p for p in sorted(pages)))
EOF
)"
fi
DEST=/opt/vita3k/data/Vita3K/ux0/radical-data/atlas
echo "staging $(echo $FILES | wc -w) files from $DIR"
(cd "$DIR" && tar -cf - $FILES) | ssh green "rm -rf $DEST && mkdir -p $DEST && cd $DEST && tar xf - && du -sh ."
