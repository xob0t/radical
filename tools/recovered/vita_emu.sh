#!/bin/bash
# Runs a game VPK (tools/recovered/build.py --arch armv7, stage vpk) headless in Vita3K on green and fetches what it
# wrote: radical.log, icall-report.txt and the screenshots RADICAL_RENDER_SHOT asked for, plus the emulator's own log
# and screenshots.
#
#   bash tools/recovered/vita_emu.sh --vpk <file> --out <dir> [--instance 44] [--seconds 120] [--frames N]
#                                    [--env NAME=VALUE]... [--keep-cache] [--shots 3]
#
# The title ID is read from the VPK. --frames and --env go into ux0:data/radical-game/<ID>/run.txt, which the game
# host reads after app0:radical-game.txt (hosts/vita/game_main.cpp): for example --env RADICAL_RENDER_SHOT=60,300.
# The game's data must already be staged where the VPK's radical-game.txt says (ux0:radical-data/..., by the game
# port's own tool, after its ownership check); the run refuses otherwise. --keep-cache keeps the previous run's GXP
# shader cache. Results: <out>/<run>/.
#
# Shared emulator rules, as tools/vita-engine/emu.sh (rubinite-vita docs/console-queue.md, the vita3k-debug skill):
# the instance is held with the lock vita3k-<n> through cleanup, an instance another session owns is refused, a trap
# stops our container however the run ends, and the VPK is unpacked straight into ux0/app/<ID> without a Vita3K
# install session. vita3k-headless-rw is used, since IL2CPP's File.Delete needs writable files (docs/vita-il2cpp.md).
set -euo pipefail
N=44
SECS=120
FRAMES=
SHOTS=3
VPK=
OUTDIR=
KEEP_CACHE=
ENVS=()
LOCKS='C:\Users\admin\.t3\projects\rubinite-vita'
OWNER_TAG='radical vita game'
ARGV=("$@")
while [ $# -gt 0 ]; do
  case "$1" in
    --vpk) VPK="$2"; shift 2 ;;
    --out) OUTDIR="$2"; shift 2 ;;
    --instance) N="$2"; shift 2 ;;
    --seconds) SECS="$2"; shift 2 ;;
    --frames) FRAMES="$2"; shift 2 ;;
    --shots) SHOTS="$2"; shift 2 ;;
    --env) ENVS+=("$2"); shift 2 ;;
    --keep-cache) KEEP_CACHE=1; shift ;;
    --inner) INNER=1; shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
[ -n "$VPK" ] && [ -n "$OUTDIR" ] || { echo "give --vpk <file> and --out <dir>" >&2; exit 2; }
[ -f "$VPK" ] || { echo "no $VPK" >&2; exit 1; }
case "$N$SECS$SHOTS${FRAMES:-0}" in *[!0-9]*) echo "--instance, --seconds, --shots and --frames take numbers" >&2; exit 2 ;; esac
for e in "${ENVS[@]}"; do
  [[ "$e" =~ ^RADICAL_[A-Z0-9_]+=[A-Za-z0-9_.,:/=+-]*$ ]] ||
    { echo "--env takes RADICAL_NAME=value (letters, digits and _.,:/=+- in the value), not $e" >&2; exit 2; }
done
VPK=$(cd "$(dirname "$VPK")" && pwd)/$(basename "$VPK")
mkdir -p "$OUTDIR"
OUTDIR=$(cd "$OUTDIR" && pwd)

# The inner run starts in the lock tool's folder: it gets the VPK and output folder as absolute paths (given last,
# so they win over the relative ones in ARGV).
if [ -z "${INNER:-}" ]; then
  LOCKDIR=$(cygpath -u "$LOCKS" 2>/dev/null || echo "$LOCKS")
  cd "$LOCKDIR"
  exec uv run tools/downgrade/lock.py run vita3k-$N "radical: vita game run" --wait 1800 -- \
    bash "$(cd "$(dirname "$0")" && pwd)/vita_emu.sh" --inner "${ARGV[@]}" --vpk "$VPK" --out "$OUTDIR"
fi

# The VPK's title ID and data folder, from its param.sfo and radical-game.txt.
read -r TITLE DATA_DIR < <(python -I - "$(cygpath -w "$VPK" 2>/dev/null || echo "$VPK")" <<'EOF'
import re, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
sfo = z.read("sce_sys/param.sfo")
tid = re.findall(rb"[A-Z]{4}[0-9]{5}", sfo)
cfg = dict(l.split(None, 1) for l in z.read("radical-game.txt").decode().splitlines() if l and not l.startswith("#") and " " in l)
print(tid[0].decode() if tid else "", cfg.get("data", "").strip())
EOF
)
DATA_DIR=${DATA_DIR%$'\r'}  # Windows Python ends its line with CR LF
[[ "$TITLE" =~ ^[A-Z]{4}[0-9]{5}$ ]] || { echo "no title ID in $VPK's param.sfo" >&2; exit 1; }
[[ "$DATA_DIR" =~ ^ux0:[A-Za-z0-9_./-]+$ ]] || { echo "radical-game.txt's data '$DATA_DIR' is not a ux0: folder" >&2; exit 1; }
DATA_HOST=/opt/vita3k/data/Vita3K/ux0/${DATA_DIR#ux0:}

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

ssh green "test -f '$DATA_HOST/globalgamemanagers'" ||
  { echo "no game data at $DATA_DIR on green; stage it with the game port's tool" >&2; exit 1; }
APP=/opt/vita3k/data/Vita3K/ux0/app/$TITLE
OUT=/opt/vita3k/inst/$N/ux0-data/radical-game/$TITLE
RUNCFG="# tools/recovered/vita_emu.sh, $(date -u +%Y-%m-%dT%H:%M:%SZ)"$'\n'
[ -n "$FRAMES" ] && RUNCFG+="frames $FRAMES"$'\n'
for e in "${ENVS[@]}"; do RUNCFG+="env $e"$'\n'; done
scp -q "$VPK" green:/opt/vita3k/apps/radical-$TITLE.vpk
printf '%s' "$RUNCFG" | ssh green "set -e
  mkdir -p /opt/vita3k/inst/$N && printf '%s\n$OWNER_TAG ($TITLE)\n' \"\$(date)\" > /opt/vita3k/inst/$N/owner.txt
  rm -rf $APP.new && mkdir -p $APP.new && cd $APP.new && python3 -c 'import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(\".\")' /opt/vita3k/apps/radical-$TITLE.vpk
  rm -rf $APP && mv $APP.new $APP
  mkdir -p $OUT
  # Read-back (RADICAL_RENDER_SHOT) needs surface sync with double-buffer memory mapping and no asynchronous
  # pipeline compilation (docs/vita-engine.md).
  CFG=/opt/vita3k/inst/$N/config/config.yml
  if [ ! -f \$CFG ]; then mkdir -p /opt/vita3k/inst/$N/config && cp /opt/vita3k/config/config.yml \$CFG; fi
  sed -i 's/^disable-surface-sync: .*/disable-surface-sync: false/; s/^memory-mapping: .*/memory-mapping: double-buffer/; s/^async-pipeline-compilation: .*/async-pipeline-compilation: false/' \$CFG
  if [ -n '$KEEP_CACHE' ]; then find $OUT -mindepth 1 -maxdepth 1 ! -name shader-cache -exec rm -rf {} +; else rm -rf $OUT/*; fi
  cat > $OUT/run.txt"
SHOT=$(ssh green "VITA3K_IMG=vita3k-headless-rw timeout $((SECS + 120)) vita3k -n $N shot $TITLE $SECS $SHOTS 2>&1" || true)
echo "$SHOT"
RUNOUT=$(echo "$SHOT" | sed -n 's/^== //p')
[ -n "$RUNOUT" ] || RUNOUT=$(ssh green "ls -td /opt/vita3k/out/*-i$N | head -1")
DEST="$OUTDIR/$(basename "$RUNOUT")"
mkdir -p "$DEST"
scp -q "green:$RUNOUT/vita3k.log" "green:$RUNOUT/shot*.png" "$DEST/" 2>/dev/null || true
scp -q -r "green:$RUNOUT/ux0-data/radical-game/$TITLE/*" "$DEST/" 2>/dev/null || echo "(no ux0:data/radical-game/$TITLE output)"
rm -rf "$DEST/shader-cache"
echo "results: $DEST"
grep -a "RESULT\|ERROR\|FAIL\|refus\|\[mem\]" "$DEST/radical.log" 2>/dev/null | tail -30 || true
