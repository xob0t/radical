#!/bin/bash
# Runs the engine probe VPK (tools/vita-engine/build.sh) headless in Vita3K on green and fetches its log,
# the PNGs it read back, and the emulator's own log and screenshots.
#
#   bash tools/vita-engine/emu.sh [--work work/vita-engine] [--instance 42] [--seconds 90] [--keep-cache] [--data NAME]
#
# The probes read a game's data from ux0:radical-data/<name>/Data (kData in hosts/vita/main.cpp) and the type-tree
# schemas from ux0:radical-data/typetrees (green: /opt/vita3k/data/Vita3K/ux0/radical-data, outside any repository).
# A game's port puts them there from the user's own install, after its build identity check; Radical has no staging tool
# of its own. --data NAME checks that ux0:radical-data/NAME/Data/globalgamemanagers is there before the run. The
# probes write ux0:data/radical-engine.
# --keep-cache keeps the GXP shader cache of the previous run (to time cached loads); by default it is cleared, so
# every program is compiled by SceShaccCg again.
#
# Shared emulator rules, as tools/recovered/vita_emu.sh (rubinite-vita docs/console-queue.md, the vita3k-debug skill):
# - --instance must be >= 1 (instance 0 uses the shared default config and container name 'vita3k').
# - The client holds rubinite-vita's vita3k-<n> lock through the fetch, and a single ssh session on green holds both
#   the remote instance lock (/opt/vita3k/radical/locks/vita3k-inst-<n>.lock) and the remote title lock
#   (/opt/vita3k/radical/locks/app-RDCL00010.lock) across foreign-owner checks, VPK upload/install, container run, and
#   label-based cleanup. These remote locks coordinate Radical's own tools; foreign sessions are checked via
#   `docker ps -a` and owner.txt.
# - Reader hold & pin: before launching Vita3K, the remote session briefly acquires the texture-pack staging lock,
#   inspects texture-pack.request, holds a shared flock on `<version>.hold` for the entire container run so concurrent
#   `tools/texture-pack/stage.sh` publishes/pruning or `--clear` cannot delete the version in use, and snapshots the
#   held request (or "none") into the instance-private ux0:data/radical-engine/texture-pack.request so the guest reads
#   only what was held rather than the mutable shared request file.
# - Result fetch safety: fetching from /opt/vita3k/out/<YYYYMMDD-HHMMSS>-i<n> after the remote locks release is safe
#   because each run creates a unique directory (mkdir retrying only on EEXIST), populates it before exiting, and later
#   runs never overwrite or remove it (while the client still holds vita3k-<n>). scp errors are never swallowed.
# Results: <work>/emu/<run>/.
set -euo pipefail
LAUNCH_DIR=$PWD
WORK=
N=42
SECS=90
TITLE=RDCL00010
KEEP_CACHE=
DATA_NAME=
LOCKS="${RUBINITE_VITA:-$HOME/.t3/projects/rubinite-vita}"
OWNER_TAG='radical vita-engine probes'
LOCK_WAIT="${RADICAL_EMU_LOCK_WAIT:-1800}"
MEMMAP="${MEMMAP:-double-buffer}"
EMU_IMG="${EMU_IMG:-vita3k-headless-rw}"
DEFAULT_TP_ROOT="/opt/vita3k/data/Vita3K/ux0/radical-data"
TP_ROOT="${RADICAL_STAGE_ROOT:-$DEFAULT_TP_ROOT}"
while [ "$TP_ROOT" != "/" ] && [ "${TP_ROOT%/}" != "$TP_ROOT" ]; do
  TP_ROOT="${TP_ROOT%/}"
done
if [ -n "${RADICAL_STAGE_LOCK:-}" ]; then
  TP_LOCK="$RADICAL_STAGE_LOCK"
elif [ "$TP_ROOT" = "$DEFAULT_TP_ROOT" ]; then
  TP_LOCK="/opt/vita3k/radical/locks/stage-texture-pack.lock"
else
  TP_LOCK="$TP_ROOT/.texture-pack.lock"
fi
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
[[ "$N" =~ ^[1-9][0-9]*$ ]] ||
  { echo "--instance must be a positive integer >= 1 (instance 0 uses the shared default Vita3K config and container name 'vita3k')" >&2; exit 2; }
[[ "$SECS" =~ ^[1-9][0-9]*$ ]] || { echo "--seconds takes a positive number" >&2; exit 2; }
[[ "$LOCK_WAIT" =~ ^[0-9]+$ ]] || { echo "bad RADICAL_EMU_LOCK_WAIT: $LOCK_WAIT" >&2; exit 2; }
[[ "$MEMMAP" =~ ^[A-Za-z0-9_-]+$ ]] || { echo "bad MEMMAP: $MEMMAP" >&2; exit 2; }
[[ "$EMU_IMG" =~ ^[A-Za-z0-9_.:/-]+$ ]] || { echo "bad EMU_IMG: $EMU_IMG" >&2; exit 2; }
[ "$TP_ROOT" != "/" ] && [[ "$TP_ROOT" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$TP_ROOT" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_STAGE_ROOT: $TP_ROOT" >&2; exit 2; }
[ "$TP_LOCK" != "/" ] && [[ "$TP_LOCK" != */ ]] && [[ "$TP_LOCK" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$TP_LOCK" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_STAGE_LOCK: $TP_LOCK" >&2; exit 2; }
if [ -n "$DATA_NAME" ]; then
  [[ "$DATA_NAME" =~ ^[A-Za-z0-9_-]+$ ]] || { echo "--data takes a plain name" >&2; exit 2; }
fi

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
if [ -z "$WORK" ]; then
  WORK="$ROOT/work/vita-engine"
else
  WORK=$(cygpath -u "$WORK" 2>/dev/null || echo "$WORK")
  case "$WORK" in
    /*) ;;
    *) WORK="$LAUNCH_DIR/$WORK" ;;
  esac
fi
cd "$ROOT"
VPK="$WORK/out/radical_vita.vpk"
[ -f "$VPK" ] || { echo "no $VPK; run tools/vita-engine/build.sh" >&2; exit 1; }

if [ -z "${INNER:-}" ]; then
  LOCKDIR=$(cygpath -u "$LOCKS" 2>/dev/null || echo "$LOCKS")
  [ -f "$LOCKDIR/tools/downgrade/lock.py" ] || { echo "no rubinite-vita lock.py at $LOCKDIR (set RUBINITE_VITA)" >&2; exit 1; }
  cd "$LOCKDIR"
  export MSYS2_ENV_CONV_EXCL="${MSYS2_ENV_CONV_EXCL:+$MSYS2_ENV_CONV_EXCL;}RADICAL_STAGE_ROOT;RADICAL_STAGE_LOCK"
  exec uv run tools/downgrade/lock.py run vita3k-$N "radical: vita-engine probes" --wait "$LOCK_WAIT" -- \
    bash "$ROOT/tools/vita-engine/emu.sh" --inner "${ARGV[@]}" --work "$WORK"
fi

# ---- From here on we hold client lock vita3k-$N; remote session holds instance + title locks ----
RUN_HEX=$(python -I -c "import secrets; print(secrets.token_hex(6))" | tr -d '\r')
RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-$RUN_HEX"
RUN_LABEL="radical.emu-run=$RUN_ID"
SHOT_FILE=
SSH_IN_FLIGHT=0
CLEANED=0
cleanup() {
  [ "$CLEANED" = 1 ] && return
  CLEANED=1
  [ -z "$SHOT_FILE" ] || rm -f -- "$SHOT_FILE"
  if [ "$SSH_IN_FLIGHT" = 1 ]; then
    ssh green "docker ps -aq --filter 'label=$RUN_LABEL' | xargs -r docker rm -f >/dev/null 2>&1; true" || true
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

VPK_DIR=$(dirname "$VPK")
VPK_BASE=$(basename "$VPK")
SHOT_FILE=$(mktemp)

REMOTE_SCRIPT='
set -euo pipefail
N=$1
TITLE=$2
SECS=$3
KEEP_CACHE=$4
DATA_NAME=$5
OWNER_TAG=$6
RUN_LABEL=$7
LOCK_WAIT=$8
MEMMAP=$9
EMU_IMG=${10}
VPK_BASE=${11}
TP_ROOT=${12}
TP_LOCK=${13}
NAME="vita3k-$N"
APP="/opt/vita3k/data/Vita3K/ux0/app/$TITLE"
DATA="/opt/vita3k/inst/$N/ux0-data/radical-engine"
RSTAGE=""
DPID=""
cleanup_remote() {
  local rc=$?
  trap - EXIT INT TERM HUP
  docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
  if [ -n "$DPID" ]; then
    kill "$DPID" 2>/dev/null || true
    wait "$DPID" 2>/dev/null || true
    docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
  fi
  [ -z "$RSTAGE" ] || rm -rf -- "$RSTAGE"
  exec 7>&- 2>/dev/null || true
  exit "$rc"
}
trap cleanup_remote EXIT
trap "exit 130" INT
trap "exit 143" TERM
trap "exit 129" HUP

mkdir -p /opt/vita3k/radical/locks
exec 8>"/opt/vita3k/radical/locks/vita3k-inst-$N.lock"
flock -w "$LOCK_WAIT" 8 || { echo "instance $N stayed held on green (another run on this instance)" >&2; exit 74; }

if docker ps -a --format "{{.Names}}" | grep -qx "$NAME"; then
  echo "instance $N has an existing container that isn'\''t ours to stop; pick another --instance" >&2
  exit 76
fi
if [ -f "/opt/vita3k/inst/$N/owner.txt" ] && ! grep -Fq "$OWNER_TAG" "/opt/vita3k/inst/$N/owner.txt" && \
   [ $(( $(date +%s) - $(stat -c %Y "/opt/vita3k/inst/$N/owner.txt") )) -lt 1200 ]; then
  echo "instance $N belongs to another session (owner.txt under 20 minutes old); pick another --instance" >&2
  exit 76
fi

exec 9>"/opt/vita3k/radical/locks/app-$TITLE.lock"
flock -w "$LOCK_WAIT" 9 || { echo "the title $TITLE stayed held on green (another run of it)" >&2; exit 75; }

if [ -n "$DATA_NAME" ] && [ ! -f "/opt/vita3k/data/Vita3K/ux0/radical-data/$DATA_NAME/Data/globalgamemanagers" ]; then
  echo "no ux0:radical-data/$DATA_NAME/Data on green; stage it with the game port'\''s tool" >&2
  exit 77
fi

# Hold the active staged texture pack version (if any) with a shared flock on `<version>.hold` for the whole run,
# acquired briefly under the texture-pack staging lock so pruning or --clear cannot delete it mid-run. Snapshot the
# held request (or "none") so the guest reads this private pinned file instead of the mutable shared request file.
mkdir -p -- "$(dirname "$TP_LOCK")"
exec 6>"$TP_LOCK"
flock -w "$LOCK_WAIT" 6 || { echo "texture-pack staging lock stayed held on green" >&2; exit 75; }
TP_REQ="$TP_ROOT/texture-pack.request"
TP_VER=""
TP_PIN="none"
if [ -f "$TP_REQ" ] && [ ! -L "$TP_REQ" ]; then
  REQ_LINE=$(tr -d "\r\n" < "$TP_REQ" 2>/dev/null || true)
  REQ_LINE="${REQ_LINE#"${REQ_LINE%%[![:space:]]*}"}"
  REQ_LINE="${REQ_LINE%"${REQ_LINE##*[![:space:]]}"}"
  if [ -n "$REQ_LINE" ] && [ "$REQ_LINE" != "none" ]; then
    if [[ "$REQ_LINE" =~ ^([0-9a-f]{64})[[:space:]]+(ux0:radical-data/(texture-pack\.v-[0-9a-f]{16}-[0-9a-f]{16})/manifest\.bin)$ ]]; then
      TP_VER="${BASH_REMATCH[3]}"
      TP_PIN="${BASH_REMATCH[1]} ${BASH_REMATCH[2]}"
    elif [[ "$REQ_LINE" =~ ^[0-9a-f]{64}$ ]]; then
      if [ -L "$TP_ROOT/texture-pack" ]; then
        SYM=$(readlink "$TP_ROOT/texture-pack" || true)
        if [[ "$SYM" =~ ^texture-pack\.v-[0-9a-f]{16}-[0-9a-f]{16}$ ]] && [ -d "$TP_ROOT/$SYM" ] && [ ! -L "$TP_ROOT/$SYM" ]; then
          TP_VER="$SYM"
          TP_PIN="$REQ_LINE ux0:radical-data/$TP_VER/manifest.bin"
        else
          TP_PIN="$REQ_LINE"
        fi
      elif [ -d "$TP_ROOT/texture-pack" ]; then
        TP_VER="texture-pack"
        TP_PIN="$REQ_LINE ux0:radical-data/texture-pack/manifest.bin"
      else
        TP_PIN="$REQ_LINE"
      fi
    else
      TP_PIN="$REQ_LINE"
    fi
    if [ -n "$TP_VER" ] && [ -d "$TP_ROOT/$TP_VER" ] && [ ! -L "$TP_ROOT/$TP_VER" ]; then
      exec 7>>"$TP_ROOT/$TP_VER.hold"
      flock -s 7
    fi
  fi
fi
flock -u 6
exec 6>&-

mkdir -p /opt/vita3k/apps
RSTAGE=$(mktemp -d "/opt/vita3k/apps/.radical-$TITLE.XXXXXX")
tar -C "$RSTAGE" -xf -
mkdir -p "/opt/vita3k/inst/$N" && printf "%s\n%s (%s)\n" "$(date)" "$OWNER_TAG" "$TITLE" > "/opt/vita3k/inst/$N/owner.txt"

rm -rf -- "$APP.new" && mkdir -p -- "$APP.new"
(cd "$APP.new" && python3 -c "import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(\".\")" "$RSTAGE/$VPK_BASE")
rm -rf -- "$APP.old"
if [ -e "$APP" ]; then mv -T -- "$APP" "$APP.old"; fi
if ! mv -T -- "$APP.new" "$APP"; then
  if [ ! -e "$APP" ] && [ -d "$APP.old" ]; then mv -T -- "$APP.old" "$APP" || true; fi
  exit 1
fi
rm -rf -- "$APP.old"
rm -rf -- "$RSTAGE"
RSTAGE=""

mkdir -p -- "$DATA"
# Read-back needs Vita3K to copy rendered surfaces back to guest memory, as the console'\''s GPU writes them
# (surface sync with double-buffer memory mapping), and draws must not be skipped while their pipelines
# compile (no asynchronous compilation), or the first frames'\'' read-backs are empty.
I="/opt/vita3k/inst/$N"
CFG="$I/config/config.yml"
mkdir -p "$I/ux0-data" "$I/ux0-user" "$I/config"
[ -f "$CFG" ] || cp /opt/vita3k/config/config.yml "$CFG"
sed -i "s/^gdbstub: .*/gdbstub: false/; s/^disable-surface-sync: .*/disable-surface-sync: false/; s/^memory-mapping: .*/memory-mapping: $MEMMAP/; s/^async-pipeline-compilation: .*/async-pipeline-compilation: false/" "$CFG"
if [ -n "$KEEP_CACHE" ]; then
  find "$DATA" -mindepth 1 -maxdepth 1 ! -name shader-cache -exec rm -rf {} +
else
  rm -rf "$DATA"/*
fi
printf "%s\n" "$TP_PIN" > "$DATA/texture-pack.request"
echo "texture-pack pin: $TP_PIN"

RUN_DIR=$(python3 - "$N" << "PYEOF"
import os, sys, time
n = sys.argv[1]
base = "/opt/vita3k/out"
os.makedirs(base, exist_ok=True)
last = ""
for i in range(10):
    ts = time.strftime("%Y%m%d-%H%M%S")
    p = f"{base}/{ts}-i{n}"
    last = p
    try:
        os.mkdir(p)
        print(p)
        sys.exit(0)
    except FileExistsError:
        if i < 9:
            time.sleep(1)
    except OSError as e:
        sys.exit(f"cannot create run directory {p}: {e}")
sys.exit(f"could not create unique run directory under {base} for instance {n} after 10 attempts (last: {last})")
PYEOF
)
RUN_NAME=$(basename "$RUN_DIR")

VFS=/root/.local/share/Vita3K/Vita3K
DEFAULT_TP_ROOT="/opt/vita3k/data/Vita3K/ux0/radical-data"
EXTRA_MOUNTS=()
if [ "$TP_ROOT" != "$DEFAULT_TP_ROOT" ]; then
  mkdir -p -- "$TP_ROOT"
  EXTRA_MOUNTS+=(-v "$TP_ROOT:$VFS/ux0/radical-data:ro")
  for sub in typetrees t2d; do
    if [ -d "$DEFAULT_TP_ROOT/$sub" ]; then
      REAL_SUB=$(readlink -f "$DEFAULT_TP_ROOT/$sub")
      [ -e "$TP_ROOT/$sub" ] || mkdir -p -- "$TP_ROOT/$sub"
      if [ -d "$TP_ROOT/$sub" ] && [ -z "$(ls -A "$TP_ROOT/$sub" 2>/dev/null || true)" ]; then
        EXTRA_MOUNTS+=(-v "$REAL_SUB:$VFS/ux0/radical-data/$sub:ro")
      fi
    fi
  done
  if [ -n "$DATA_NAME" ] && [ "$DATA_NAME" != "typetrees" ] && [ "$DATA_NAME" != "t2d" ] && [ -d "$DEFAULT_TP_ROOT/$DATA_NAME" ]; then
    REAL_SUB=$(readlink -f "$DEFAULT_TP_ROOT/$DATA_NAME")
    [ -e "$TP_ROOT/$DATA_NAME" ] || mkdir -p -- "$TP_ROOT/$DATA_NAME"
    if [ -d "$TP_ROOT/$DATA_NAME" ] && [ -z "$(ls -A "$TP_ROOT/$DATA_NAME" 2>/dev/null || true)" ]; then
      EXTRA_MOUNTS+=(-v "$REAL_SUB:$VFS/ux0/radical-data/$DATA_NAME:ro")
    fi
  fi
fi
INNER_CMD="Xvfb :99 -screen 0 960x544x24 -nolisten tcp >/dev/null 2>&1 & for i in \$(seq 50); do xdpyinfo >/dev/null 2>&1 && break; sleep .1; done; ./Vita3K --frontend sdl -r $TITLE > /out/$RUN_NAME/vita3k.log 2>&1 & P=\$!; for i in \$(seq 3); do sleep \$(( $SECS / 3 )); kill -0 \$P 2>/dev/null || break; import -window root /out/$RUN_NAME/shot\$i.png; done; ps -o pcpu=,rss= -p \$P > /out/$RUN_NAME/cpu-rss.txt 2>/dev/null || true; kill \$P 2>/dev/null || true; wait \$P; echo exit=\$? >> /out/$RUN_NAME/vita3k.log; cp -r $VFS/ux0/data /out/$RUN_NAME/ux0-data 2>/dev/null || true; rm -rf /out/$RUN_NAME/ux0-data/shader_cache"
timeout $((SECS + 120)) docker run --rm --name "$NAME" --label "$RUN_LABEL" \
  -v /opt/vita3k/data:/root/.local/share/Vita3K \
  ${EXTRA_MOUNTS[@]+"${EXTRA_MOUNTS[@]}"} \
  -v "$I/config:/root/.config/Vita3K" \
  -v "$I/ux0-data:$VFS/ux0/data" \
  -v "$I/ux0-user:$VFS/ux0/user" \
  -v /opt/vita3k/apps:/apps \
  -v /opt/vita3k/out:/out \
  -v /opt/vita3k/fw:/fw:ro \
  --cap-add SYS_PTRACE --security-opt seccomp=unconfined \
  "$EMU_IMG" bash -c "$INNER_CMD" </dev/null 7>&- 8>&- 9>&- &
DPID=$!
DOCKER_RC=0
wait "$DPID" || DOCKER_RC=$?
DPID=""
docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
exec 7>&- 2>/dev/null || true
echo "== $RUN_DIR"
[ -f "$RUN_DIR/vita3k.log" ] && echo "== LOG PRESENT" || echo "== LOG ABSENT"
for sf in "$RUN_DIR"/shot*.png; do
  [ -f "$sf" ] && echo "== SHOT $(basename "$sf")"
done
if [ -d "$RUN_DIR/ux0-data/radical-engine" ] && [ -n "$(ls -A "$RUN_DIR/ux0-data/radical-engine" 2>/dev/null || true)" ]; then
  echo "== DATA PRESENT"
else
  echo "== DATA ABSENT"
fi
ls "$RUN_DIR" || true
[[ -s "$RUN_DIR/cpu-rss.txt" ]] && awk '\''{printf "cpu %s%%  rss %.0f MB\n", $1, $2/1024}'\'' "$RUN_DIR/cpu-rss.txt" || true
{ grep -E '\''\|[EC]\||Unhandled|Game started|exit='\'' "$RUN_DIR/vita3k.log" 2>/dev/null | sed -E '\''s/^\[[^]]*\] //'\'' | sort | uniq -c | sort -rn | head -15; } || true
exit "$DOCKER_RC"
'
QREMOTE="'${REMOTE_SCRIPT//\'/\'\\\'\'}'"
TAR_RC=0
SHOT_RC=0
SSH_IN_FLIGHT=1
set +e
tar -cf - -C "$VPK_DIR" -- "$VPK_BASE" |
  ssh green "bash -c $QREMOTE _ '$N' '$TITLE' '$SECS' '$KEEP_CACHE' '$DATA_NAME' '$OWNER_TAG' '$RUN_LABEL' '$LOCK_WAIT' '$MEMMAP' '$EMU_IMG' '$VPK_BASE' '$TP_ROOT' '$TP_LOCK'" > "$SHOT_FILE" 2>&1
PS=("${PIPESTATUS[@]}")
set -e
TAR_RC=${PS[0]}
SHOT_RC=${PS[1]}
SSH_IN_FLIGHT=0
SHOT=$(cat "$SHOT_FILE")
rm -f -- "$SHOT_FILE"
SHOT_FILE=

case "$SHOT_RC" in
  74|75|76)
    printf '%s\n' "$SHOT" >&2
    exit 3
    ;;
  77)
    printf '%s\n' "$SHOT" >&2
    exit 1
    ;;
esac

printf '%s\n' "$SHOT"
# Only this invocation's own results: the folder named by "== <folder>", never an older run's.
OUT=$(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== \(\/opt\/vita3k\/out\/.*\)/\1/p' | tail -1)
FETCH_ERR=""
if [[ "${OUT:-}" =~ ^/opt/vita3k/out/[0-9]{8}-[0-9]{6}-i$N$ ]]; then
  RUN=$(basename "$OUT")
  DEST="$WORK/emu/$RUN"
  mkdir -p "$DEST"
  HAS_LOG=$(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== LOG //p' | tail -1)
  HAS_DATA=$(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== DATA //p' | tail -1)
  if [ "${HAS_LOG:-PRESENT}" = "PRESENT" ]; then
    RC=0
    scp -q "green:$OUT/vita3k.log" "$DEST/" || RC=$?
    if [ "$RC" -ne 0 ]; then
      FETCH_ERR="fetching vita3k.log failed (scp exit $RC)"
      echo "ERROR: $FETCH_ERR" >&2
    fi
  fi
  while IFS= read -r sname; do
    [[ "$sname" =~ ^shot[0-9]+\.png$ ]] || continue
    RC=0
    scp -q "green:$OUT/$sname" "$DEST/" || RC=$?
    if [ "$RC" -ne 0 ]; then
      FETCH_ERR="${FETCH_ERR:+$FETCH_ERR; }fetching $sname failed (scp exit $RC)"
      echo "ERROR: fetching $sname failed (scp exit $RC)" >&2
    fi
  done < <(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== SHOT //p')
  if [ "${HAS_DATA:-ABSENT}" = "PRESENT" ]; then
    RC=0
    scp -q -r "green:$OUT/ux0-data/radical-engine/." "$DEST/" || RC=$?
    if [ "$RC" -ne 0 ]; then
      FETCH_ERR="${FETCH_ERR:+$FETCH_ERR; }fetching ux0:data/radical-engine failed (scp exit $RC)"
      echo "ERROR: fetching ux0:data/radical-engine failed (scp exit $RC)" >&2
    fi
  else
    echo "(no ux0:data/radical-engine output)"
  fi
  rm -rf "$DEST/shader-cache"
  echo "results: $DEST"
  grep -a "FAIL\|RESULT\|ERROR\|frames\]\|\[mem\]" "$DEST/log.txt" 2>/dev/null | tail -40 || true
elif [ "$SHOT_RC" -eq 0 ]; then
  echo "vita3k shot named no results folder for instance $N" >&2
  exit 1
fi

if [ "$SHOT_RC" -ne 0 ]; then
  echo "vita3k shot failed (exit $SHOT_RC)" >&2
  exit "$SHOT_RC"
fi
if [ "$TAR_RC" -ne 0 ]; then
  echo "VPK tar transfer failed (exit $TAR_RC)" >&2
  exit "$TAR_RC"
fi
if [ -n "$FETCH_ERR" ]; then
  echo "fetching run outputs from green failed: $FETCH_ERR" >&2
  exit 1
fi
