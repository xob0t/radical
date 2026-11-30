#!/bin/bash
# Runs the engine probe VPK (tools/vita-engine/build.sh) headless in Vita3K on green and fetches its log,
# the PNGs it read back, and the emulator's own log and screenshots.
#
#   bash tools/vita-engine/emu.sh [--work work/vita-engine] [--instance 42] [--seconds 90] [--keep-cache] [--data NAME]
#
# The probes read a game's data from ux0:radical-data/<name>/Data (kData in hosts/vita/main.cpp) and the type-tree
# schemas from ux0:radical-data/typetrees (green: /opt/vita3k/data/Vita3K/ux0/radical-data, outside any repository).
# A game's port puts them there from the user's own install, after its ownership check; Radical has no staging tool
# of its own. --data NAME checks that ux0:radical-data/NAME/Data/globalgamemanagers is there before the run. The
# probes write ux0:data/radical-engine.
# --keep-cache keeps the GXP shader cache of the previous run (to time cached loads); by default it is cleared, so
# every program is compiled by SceShaccCg again.
#
# Shared emulator rules, as tools/vita-il2cpp/emu.sh (rubinite-vita docs/console-queue.md, the vita3k-debug skill):
# the instance is held with the lock vita3k-<n> through cleanup, an instance another session owns is refused, a
# trap stops our container however the run ends, and the VPK is unpacked straight into ux0/app/<TITLE_ID> without a
# Vita3K install session. Results: <work>/emu/<run>/.
set -euo pipefail
WORK=work/vita-engine
N=42
SECS=90
TITLE=RDCL00010
KEEP_CACHE=
DATA_NAME=
LOCKS='C:\Users\admin\.t3\projects\rubinite-vita'
OWNER_TAG='radical vita-engine probes'
ARGV=("$@")
while [ $# -gt 0 ]; do
  case "$1" in
    --work) WORK="$2"; shift 2 ;;
    --instance) N="$2"; shift 2 ;;
    --seconds) SECS="$2"; shift 2 ;;
    --keep-cache) KEEP_CACHE=1; shift ;;
    --data) DATA_NAME="$2"; shift 2 ;;
    --inner) INNER=1; shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
VPK="$WORK/out/radical_vita.vpk"
[ -f "$VPK" ] || { echo "no $VPK; run tools/vita-engine/build.sh" >&2; exit 1; }

if [ -z "${INNER:-}" ]; then
  LOCKDIR=$(cygpath -u "$LOCKS" 2>/dev/null || echo "$LOCKS")
  cd "$LOCKDIR"
  exec uv run tools/downgrade/lock.py run vita3k-$N "radical: vita-engine probes" --wait 1800 -- \
    bash "$ROOT/tools/vita-engine/emu.sh" --inner "${ARGV[@]}"
fi

# ---- From here on we hold vita3k-$N ----
NAME=vita3k-$N
cleanup() { ssh green "docker rm -f $NAME >/dev/null 2>&1; true" || true; }
OWNER=$(ssh green "if docker ps --format '{{.Names}}' | grep -qx $NAME; then echo RUNNING; \
  elif [ -f /opt/vita3k/inst/$N/owner.txt ] && ! grep -q '$OWNER_TAG' /opt/vita3k/inst/$N/owner.txt && \
       [ \$(( \$(date +%s) - \$(stat -c %Y /opt/vita3k/inst/$N/owner.txt) )) -lt 1200 ]; then echo OTHER; fi")
case "$OWNER" in
  RUNNING) echo "instance $N has a running container that isn't ours to stop; pick another --instance" >&2; exit 3 ;;
  OTHER) echo "instance $N belongs to another session (owner.txt under 20 minutes old); pick another --instance" >&2; exit 3 ;;
esac
trap cleanup EXIT INT TERM

APP=/opt/vita3k/data/Vita3K/ux0/app/$TITLE
DATA=/opt/vita3k/inst/$N/ux0-data/radical-engine
if [ -n "$DATA_NAME" ]; then
  case "$DATA_NAME" in *[!A-Za-z0-9_-]*) echo "--data takes a plain name" >&2; exit 2 ;; esac
  ssh green "test -f /opt/vita3k/data/Vita3K/ux0/radical-data/$DATA_NAME/Data/globalgamemanagers" ||
    { echo "no ux0:radical-data/$DATA_NAME/Data on green; stage it with the game port's tool" >&2; exit 1; }
fi
scp -q "$VPK" green:/opt/vita3k/apps/radical-$TITLE.vpk
ssh green "set -e
  mkdir -p /opt/vita3k/inst/$N && printf '%s\n$OWNER_TAG ($TITLE)\n' \"\$(date)\" > /opt/vita3k/inst/$N/owner.txt
  rm -rf $APP.new && mkdir -p $APP.new && cd $APP.new && python3 -c 'import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(\".\")' /opt/vita3k/apps/radical-$TITLE.vpk
  rm -rf $APP && mv $APP.new $APP
  mkdir -p $DATA
  # Read-back needs Vita3K to copy rendered surfaces back to guest memory, as the console's GPU writes them
  # (surface sync with double-buffer memory mapping), and draws must not be skipped while their pipelines
  # compile (no asynchronous compilation), or the first frames' read-backs are empty.
  CFG=/opt/vita3k/inst/$N/config/config.yml
  if [ ! -f \$CFG ]; then mkdir -p /opt/vita3k/inst/$N/config && cp /opt/vita3k/config/config.yml \$CFG; fi
  sed -i 's/^disable-surface-sync: .*/disable-surface-sync: false/; s/^memory-mapping: .*/memory-mapping: ${MEMMAP:-double-buffer}/; s/^async-pipeline-compilation: .*/async-pipeline-compilation: false/' \$CFG
  if [ -n '$KEEP_CACHE' ]; then find $DATA -mindepth 1 -maxdepth 1 ! -name shader-cache -exec rm -rf {} +; else rm -rf $DATA/*; fi"
SHOT=$(ssh green "VITA3K_IMG=${EMU_IMG:-vita3k-headless-rw} timeout $((SECS + 120)) vita3k -n $N shot $TITLE $SECS 3 2>&1" || true)
echo "$SHOT"
OUT=$(echo "$SHOT" | sed -n 's/^== //p')
[ -n "$OUT" ] || OUT=$(ssh green "ls -td /opt/vita3k/out/*-i$N | head -1")
RUN=$(basename "$OUT")
DEST="$WORK/emu/$RUN"
mkdir -p "$DEST"
scp -q "green:$OUT/vita3k.log" "green:$OUT/shot*.png" "$DEST/" 2>/dev/null || true
scp -q -r "green:$OUT/ux0-data/radical-engine/*" "$DEST/" 2>/dev/null || echo "(no ux0:data/radical-engine output)"
rm -rf "$DEST/shader-cache"
echo "results: $DEST"
grep -a "FAIL\|RESULT\|ERROR\|frames\]\|\[mem\]" "$DEST/log.txt" 2>/dev/null | tail -40 || true
