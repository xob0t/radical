#!/bin/bash
# Runs the engine probe VPK (tools/vita-engine/build.sh) headless in Vita3K on the Vita host: tools/recovered/vita_emu.sh
# --probes, Radical's one Vita3K runner (its header has the rules: locks, the texture-pack hold, what comes back).
#
#   bash tools/vita-engine/emu.sh [--work work/vita-engine] [--instance 42] [--seconds 90] [--keep-cache] [--data NAME]
#
# Runs <work>/out/radical_vita.vpk; results in <work>/emu/<run>/. A relative --work is the launch folder's.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK="$ROOT/work/vita-engine"
ARGS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --work) WORK=$(cygpath -u "$2" 2>/dev/null || echo "$2"); case "$WORK" in /*) ;; *) WORK="$PWD/$WORK" ;; esac; shift 2 ;;
    *) ARGS+=("$1"); shift ;;
  esac
done
[ -f "$WORK/out/radical_vita.vpk" ] || { echo "no $WORK/out/radical_vita.vpk; run tools/vita-engine/build.sh" >&2; exit 1; }
exec bash "$ROOT/tools/recovered/vita_emu.sh" --probes --vpk "$WORK/out/radical_vita.vpk" --out "$WORK/emu" ${ARGS[@]+"${ARGS[@]}"}
