#!/bin/bash
# Runs a game VPK (tools/recovered/build.py --arch armv7, stage vpk) headless in Vita3K on green and fetches what it
# wrote: radical.log, icall-report.txt and the screenshots RADICAL_RENDER_SHOT asked for, the game's saves, and the
# emulator's own log and screenshots.
#
#   bash tools/recovered/vita_emu.sh --vpk <file> --out <dir> [--instance 44] [--seconds 120] [--frames N]
#                                    [--env NAME=VALUE]... [--input <script>] [--clear-saves] [--keep-cache]
#                                    [--shots 3]
#
# The title ID is read from the VPK's param.sfo (its TITLE_ID entry). --frames and --env go into
# ux0:data/radical-game/<ID>/run.txt, which the game host reads after app0:radical-game.txt
# (hosts/vita/game_main.cpp): for example --env RADICAL_RENDER_SHOT=60,300. --input copies an input script
# (runtime/input/script.cpp) beside it and sets RADICAL_INPUT_SCRIPT to it. The game's data must already be staged
# where the VPK's radical-game.txt says (ux0:radical-data/..., by the game port's own tool, after its ownership check);
# the run refuses otherwise. The saves (ux0:data/radical, the host's persistentDataPath root) stay on the instance
# from one run to the next, so a second run reads what the first wrote; --clear-saves empties them first. --keep-cache
# keeps the previous run's GXP shader cache. Results: <out>/<run>/, the saves in <out>/<run>/saves/.
#
# The run passes (exit 0) only when this invocation's results came back and the guest's radical.log is this run's
# (it names the run ID this script put in run.txt) and ends with "RESULT exit 0". With --frames, the icall report must
# also say that many frames completed. Otherwise it exits 1 and says why (tools/recovered/vita_result.py decides).
#
# Shared emulator rules, as tools/vita-engine/emu.sh (rubinite-vita docs/console-queue.md, the vita3k-debug skill):
# the instance is held with the lock vita3k-<n> through cleanup, an instance another session owns is refused, a trap
# stops our container however the run ends, and the VPK is unpacked straight into ux0/app/<ID> without a Vita3K
# install session. The installed app folder is shared by every instance, so the title is held too, from the install
# to the end of the run: flock on green's /opt/vita3k/radical/locks/app-<ID>.lock, by an ssh session that lives as
# long as this script. vita3k-headless-rw is used, since IL2CPP's File.Delete needs writable files
# (docs/vita-il2cpp.md).
set -euo pipefail
N=44
SECS=120
FRAMES=
SHOTS=3
VPK=
OUTDIR=
INPUT=
KEEP_CACHE=
CLEAR_SAVES=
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
    --input) INPUT="$2"; shift 2 ;;
    --keep-cache) KEEP_CACHE=1; shift ;;
    --clear-saves) CLEAR_SAVES=1; shift ;;
    --inner) INNER=1; shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
[ -n "$VPK" ] && [ -n "$OUTDIR" ] || { echo "give --vpk <file> and --out <dir>" >&2; exit 2; }
[ -f "$VPK" ] || { echo "no $VPK" >&2; exit 1; }
[ -z "$INPUT" ] || [ -f "$INPUT" ] || { echo "no $INPUT" >&2; exit 1; }
case "$N$SECS$SHOTS${FRAMES:-0}" in *[!0-9]*) echo "--instance, --seconds, --shots and --frames take numbers" >&2; exit 2 ;; esac
for e in "${ENVS[@]}"; do
  [[ "$e" =~ ^RADICAL_[A-Z0-9_]+=[A-Za-z0-9_.,:/=+-]*$ ]] ||
    { echo "--env takes RADICAL_NAME=value (letters, digits and _.,:/=+- in the value), not $e" >&2; exit 2; }
  case "$e" in RADICAL_RUN_ID=*|RADICAL_INPUT_SCRIPT=*)
    echo "--env ${e%%=*} is this script's (see --input)" >&2; exit 2 ;; esac
done
VPK=$(cd "$(dirname "$VPK")" && pwd)/$(basename "$VPK")
[ -z "$INPUT" ] || INPUT=$(cd "$(dirname "$INPUT")" && pwd)/$(basename "$INPUT")
mkdir -p "$OUTDIR"
OUTDIR=$(cd "$OUTDIR" && pwd)

# The inner run starts in the lock tool's folder: it gets the VPK, the input and the output folder as absolute paths
# (given last, so they win over the relative ones in ARGV).
if [ -z "${INNER:-}" ]; then
  LOCKDIR=$(cygpath -u "$LOCKS" 2>/dev/null || echo "$LOCKS")
  cd "$LOCKDIR"
  MORE=()
  [ -z "$INPUT" ] || MORE=(--input "$INPUT")
  exec uv run tools/downgrade/lock.py run vita3k-$N "radical: vita game run" --wait 1800 -- \
    bash "$(cd "$(dirname "$0")" && pwd)/vita_emu.sh" --inner "${ARGV[@]}" --vpk "$VPK" --out "$OUTDIR" "${MORE[@]}"
fi

# The VPK's title ID (param.sfo's TITLE_ID entry, read by its key) and data folder (radical-game.txt).
read -r TITLE DATA_DIR < <(python -I - "$(cygpath -w "$VPK" 2>/dev/null || echo "$VPK")" <<'EOF'
import struct, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
sfo = z.read("sce_sys/param.sfo")
tid = ""
if sfo[:4] == b"\0PSF":
    keys, data, count = struct.unpack_from("<III", sfo, 8)
    for i in range(count):
        koff, fmt, length, _, doff = struct.unpack_from("<HHIII", sfo, 20 + 16 * i)
        key = sfo[keys + koff:sfo.index(b"\0", keys + koff)]
        if key == b"TITLE_ID" and fmt == 0x0204:
            tid = sfo[data + doff:data + doff + length].rstrip(b"\0").decode("ascii", "replace")
cfg = dict(l.split(None, 1) for l in z.read("radical-game.txt").decode().splitlines() if l and not l.startswith("#") and " " in l)
print(tid or "-", cfg.get("data", "").strip() or "-")
EOF
)
DATA_DIR=${DATA_DIR%$'\r'}  # Windows Python ends its line with CR LF
[[ "$TITLE" =~ ^[A-Z]{4}[0-9]{5}$ ]] || { echo "$VPK's param.sfo has no TITLE_ID of four capital letters and five digits" >&2; exit 1; }
# Inside ux0:radical-data, as pack.py requires (a safe eboot can't open ux0:app; ux0:data is per instance here).
[[ "$DATA_DIR" =~ ^ux0:radical-data/[A-Za-z0-9_./-]+$ ]] && [[ ! "$DATA_DIR" =~ (^|/)\.\.(/|$) ]] ||
  { echo "radical-game.txt's data '$DATA_DIR' is not a folder inside ux0:radical-data" >&2; exit 1; }
DATA_HOST=/opt/vita3k/data/Vita3K/ux0/${DATA_DIR#ux0:}

# ---- From here on we hold vita3k-$N ----
NAME=vita3k-$N
TLOCK_PID=
TLOCK_IN=
cleanup() {
  ssh green "docker rm -f $NAME >/dev/null 2>&1; true" || true
  if [ -n "$TLOCK_PID" ]; then
    # Its input closed, the remote holder ends and the title's lock goes.
    [ -z "$TLOCK_IN" ] || eval "exec $TLOCK_IN>&-" 2>/dev/null || true
    kill "$TLOCK_PID" 2>/dev/null || true
    wait "$TLOCK_PID" 2>/dev/null || true
  fi
}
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

# ---- The title: held from the install to the end of the run ----
coproc TLOCK { exec ssh green "mkdir -p /opt/vita3k/radical/locks && exec flock -w 1800 /opt/vita3k/radical/locks/app-$TITLE.lock sh -c 'echo LOCKED; exec cat >/dev/null'"; }
TLOCK_PID=$TLOCK_PID
TLOCK_IN=${TLOCK[1]}
LINE=
read -r -t 1900 LINE <&"${TLOCK[0]}" || true
[ "${LINE%$'\r'}" = LOCKED ] || { echo "the title $TITLE stayed held on green (another run of it)" >&2; exit 3; }

APP=/opt/vita3k/data/Vita3K/ux0/app/$TITLE
OUT=/opt/vita3k/inst/$N/ux0-data/radical-game/$TITLE
SAVES=/opt/vita3k/inst/$N/ux0-data/radical
RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-$$-$RANDOM$RANDOM"
RUNCFG="# tools/recovered/vita_emu.sh, run $RUN_ID"$'\n'
[ -n "$FRAMES" ] && RUNCFG+="frames $FRAMES"$'\n'
for e in "${ENVS[@]}"; do RUNCFG+="env $e"$'\n'; done
[ -z "$INPUT" ] || RUNCFG+="env RADICAL_INPUT_SCRIPT=ux0:data/radical-game/$TITLE/input.txt"$'\n'
RUNCFG+="env RADICAL_RUN_ID=$RUN_ID"$'\n'
scp -q "$VPK" green:/opt/vita3k/apps/radical-$TITLE.vpk
printf '%s' "$RUNCFG" | ssh green "set -e
  mkdir -p /opt/vita3k/inst/$N && printf '%s\n$OWNER_TAG ($TITLE)\n' \"\$(date)\" > /opt/vita3k/inst/$N/owner.txt
  rm -rf $APP.new && mkdir -p $APP.new && cd $APP.new && python3 -c 'import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(\".\")' /opt/vita3k/apps/radical-$TITLE.vpk
  rm -rf $APP && mv -T $APP.new $APP
  mkdir -p $OUT
  # Read-back (RADICAL_RENDER_SHOT) needs surface sync with double-buffer memory mapping and no asynchronous
  # pipeline compilation (docs/vita-engine.md).
  CFG=/opt/vita3k/inst/$N/config/config.yml
  if [ ! -f \$CFG ]; then mkdir -p /opt/vita3k/inst/$N/config && cp /opt/vita3k/config/config.yml \$CFG; fi
  sed -i 's/^disable-surface-sync: .*/disable-surface-sync: false/; s/^memory-mapping: .*/memory-mapping: double-buffer/; s/^async-pipeline-compilation: .*/async-pipeline-compilation: false/' \$CFG
  if [ -n '$KEEP_CACHE' ]; then find $OUT -mindepth 1 -maxdepth 1 ! -name shader-cache -exec rm -rf {} +; else rm -rf $OUT/*; fi
  if [ -n '$CLEAR_SAVES' ]; then rm -rf $SAVES; fi
  cat > $OUT/run.txt"
[ -z "$INPUT" ] || scp -q "$INPUT" "green:$OUT/input.txt"
SHOT_RC=0
SHOT=$(ssh green "VITA3K_IMG=vita3k-headless-rw timeout $((SECS + 120)) vita3k -n $N shot $TITLE $SECS $SHOTS 2>&1") || SHOT_RC=$?
echo "$SHOT"
# Only this invocation's own results: the folder the wrapper named for this run ("== <folder>"), never an older one.
RUNOUT=$(echo "$SHOT" | sed -n 's/^== //p' | tail -1)
DEST="$OUTDIR/no-results-$RUN_ID"
if [[ "$(basename "${RUNOUT:-x}")" =~ ^[0-9]{8}-[0-9]{6}-i$N$ ]]; then
  DEST="$OUTDIR/$(basename "$RUNOUT")"
  mkdir -p "$DEST"
  scp -q "green:$RUNOUT/vita3k.log" "green:$RUNOUT/shot*.png" "$DEST/" 2>/dev/null || true
  scp -q -r "green:$RUNOUT/ux0-data/radical-game/$TITLE/*" "$DEST/" 2>/dev/null || echo "(no ux0:data/radical-game/$TITLE output)"
  rm -rf "$DEST/shader-cache"
  if ssh green "test -d $RUNOUT/ux0-data/radical"; then
    mkdir -p "$DEST/saves" && scp -q -r "green:$RUNOUT/ux0-data/radical/." "$DEST/saves/" 2>/dev/null || true
  fi
  echo "results: $DEST"
  grep -a "RESULT\|ERROR\|FAIL\|refus\|\[mem\]" "$DEST/radical.log" 2>/dev/null | tail -30 || true
fi
HERE=$(cd "$(dirname "$0")" && pwd)
python -I "$(cygpath -w "$HERE/vita_result.py" 2>/dev/null || echo "$HERE/vita_result.py")" \
  --results "$(cygpath -w "$DEST" 2>/dev/null || echo "$DEST")" --run-id "$RUN_ID" --instance "$N" --shot-rc "$SHOT_RC" \
  --run-folder "${RUNOUT:-}" ${FRAMES:+--frames "$FRAMES"}
