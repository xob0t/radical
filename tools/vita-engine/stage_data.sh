#!/bin/bash
# Copies the user's own T2D data folder and the generated type-tree schema to green's emulated ux0, for the engine
# probes (tools/vita-engine/emu.sh). Nothing goes into a repository: the data lands in
# /opt/vita3k/data/Vita3K/ux0/radical-data/ on green (ux0:radical-data on every Vita3K instance), and the game
# folder here is only read.
#
#   bash tools/vita-engine/stage_data.sh [--game "<T2D folder>"] [--schemas work/typetrees]
#
# il2cpp_data and Plugins are left out: the engine-only probes run no managed code.
set -euo pipefail
GAME='C:\Program Files (x86)\Steam\steamapps\common\Terminator 2D NO FATE'
SCHEMAS=work/typetrees
VERSIONS="6000.0.60f1 6000.0.51f1"  # the game's, and its built-in resources'
while [ $# -gt 0 ]; do
  case "$1" in
    --game) GAME="$2"; shift 2 ;;
    --schemas) SCHEMAS="$2"; shift 2 ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
DATA="$(cygpath -u "$GAME" 2>/dev/null || echo "$GAME")/Terminator 2D NO FATE_Data"
[ -f "$DATA/globalgamemanagers" ] || { echo "no $DATA/globalgamemanagers" >&2; exit 1; }
for v in $VERSIONS; do [ -f "$SCHEMAS/$v.bin" ] || { echo "no $SCHEMAS/$v.bin; run tools/typetrees/gen_schema.py" >&2; exit 1; }; done
DEST=/opt/vita3k/data/Vita3K/ux0/radical-data
(cd "$DATA" && tar -cf - --exclude=il2cpp_data --exclude=Plugins .) |
  ssh green "mkdir -p $DEST/t2d/Data && cd $DEST/t2d/Data && tar xf - && du -sh ."
(cd "$SCHEMAS" && tar -cf - $(for v in $VERSIONS; do echo "$v.bin"; done)) | ssh green "mkdir -p $DEST/typetrees && cd $DEST/typetrees && tar xf - && ls -la"
