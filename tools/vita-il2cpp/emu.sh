#!/bin/bash
# Run the Vita gate 1 test VPK headless in Vita3K on green and fetch its log. Every mode goes through here, so every
# mode holds the instance's lock and the remote instance + title locks.
#
#   bash tools/vita-il2cpp/emu.sh [--work work/vita-il2cpp] [--instance 40] [--seconds 120] [--variant NAME]
#                                 [--title RDCL00001] [--scenario NAME]
#   bash tools/vita-il2cpp/emu.sh --gdb 'break __wrap_abort' [--gdb 'more gdb commands' ...]
#   bash tools/vita-il2cpp/emu.sh --hostgdb
#
# --scenario NAME runs a fault scenario instead of the test (gc-context-abort, sema-invalid-abort: each must end the
# app with a clear abort). --gdb starts the app under Vita3K's guest GDB stub and runs arm-vita-eabi-gdb with the
# given commands, then `continue`, `bt 40`, `info registers` and kill (output: <work>/emu/gdb-<time>.txt).
# --hostgdb runs Vita3K itself under host gdb and prints every host thread's backtrace when it crashes, or after
# --seconds for a hang (output: <work>/emu/hostgdb-<time>.txt).
#
# Shared emulator rules, matching tools/vita-engine/emu.sh and tools/recovered/vita_emu.sh:
# - --instance must be >= 1 (instance 0 uses the shared default config and container name 'vita3k').
# - The client holds rubinite-vita's vita3k-<n> lock through the fetch, and a single ssh session on green holds both
#   the remote instance lock (/opt/vita3k/radical/locks/vita3k-inst-<n>.lock) and the remote title lock
#   (/opt/vita3k/radical/locks/app-<TITLE>.lock) across foreign-owner checks, VPK upload/install, container run, and
#   label-based cleanup. These remote locks coordinate Radical's own tools; foreign sessions are checked via
#   `docker ps -a` and owner.txt.
# - Cleanup removes only containers carrying this run's unique label (both Vita3K and gdb containers).
# - Result fetch safety: in shot mode, fetching from /opt/vita3k/out/<YYYYMMDD-HHMMSS>-i<n> after the remote locks
#   release is safe because each run creates a unique directory (mkdir retrying only on EEXIST), populates it before
#   exiting, and later runs never overwrite or remove it (while the client still holds vita3k-<n>). In --gdb mode,
#   vnc-i<n>.log is read inside the locked session before releasing the lock. scp errors are never swallowed.
# Results: <work>/emu/<run>/ (vita3k.log, log.txt from ux0:data/radical-il2cpp-test, screenshot).
set -euo pipefail
LAUNCH_DIR=$PWD
WORK=
N=40
SECS=120
GDB=()
HOSTGDB=
VARIANT=
SCENARIO=
TITLE=RDCL00001
LOCKS="${RUBINITE_VITA:-$HOME/.t3/projects/rubinite-vita}"
LOCK_WAIT="${RADICAL_EMU_LOCK_WAIT:-1800}"
EMU_IMG="${EMU_IMG:-vita3k-headless-rw}"
OWNER_TAG='radical il2cpp-vita gate 1'
ARGV=("$@")
while [ $# -gt 0 ]; do
  case "$1" in
    --work) WORK="$2"; shift 2 ;;
    --instance) N="$2"; shift 2 ;;
    --seconds) SECS="$2"; shift 2 ;;
    --variant) VARIANT="$2"; shift 2 ;;
    --title) TITLE="$2"; shift 2 ;;
    --scenario) SCENARIO="$2"; shift 2 ;;
    --gdb) GDB+=("$2"); shift 2 ;;
    --hostgdb) HOSTGDB=1; shift ;;
    --inner) INNER=1; shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
[[ "$N" =~ ^[1-9][0-9]*$ ]] ||
  { echo "--instance must be a positive integer >= 1 (instance 0 uses the shared default Vita3K config and container name 'vita3k')" >&2; exit 2; }
[[ "$SECS" =~ ^[1-9][0-9]*$ ]] || { echo "--seconds takes a positive number" >&2; exit 2; }
[[ "$TITLE" =~ ^[A-Z]{4}[0-9]{5}$ ]] || { echo "--title takes four capital letters and five digits, not $TITLE" >&2; exit 2; }
[[ "$LOCK_WAIT" =~ ^[0-9]+$ ]] || { echo "bad RADICAL_EMU_LOCK_WAIT: $LOCK_WAIT" >&2; exit 2; }
[[ "$EMU_IMG" =~ ^[A-Za-z0-9_.:/-]+$ ]] || { echo "bad EMU_IMG: $EMU_IMG" >&2; exit 2; }
if [ -n "$VARIANT" ]; then
  [[ "$VARIANT" =~ ^[A-Za-z0-9_.-]+$ ]] || { echo "--variant takes a plain token, not $VARIANT" >&2; exit 2; }
fi
if [ -n "$SCENARIO" ]; then
  [[ "$SCENARIO" =~ ^[A-Za-z0-9_.-]+$ ]] || { echo "--scenario takes a plain token, not $SCENARIO" >&2; exit 2; }
fi
if [ -n "$HOSTGDB" ] && [ ${#GDB[@]} -gt 0 ]; then
  echo "--hostgdb and --gdb cannot be combined" >&2
  exit 2
fi

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
if [ -z "$WORK" ]; then
  WORK="$ROOT/work/vita-il2cpp"
else
  WORK=$(cygpath -u "$WORK" 2>/dev/null || echo "$WORK")
  case "$WORK" in
    /*) ;;
    *) WORK="$LAUNCH_DIR/$WORK" ;;
  esac
fi
cd "$ROOT"
VPK="$WORK/out${VARIANT:+-$VARIANT}/radical_il2cpp_test.vpk"
[ -f "$VPK" ] || { echo "no $VPK; run build.sh" >&2; exit 1; }

if [ -z "${INNER:-}" ]; then
  LOCKDIR=$(cygpath -u "$LOCKS" 2>/dev/null || echo "$LOCKS")
  [ -f "$LOCKDIR/tools/downgrade/lock.py" ] || { echo "no rubinite-vita lock.py at $LOCKDIR (set RUBINITE_VITA)" >&2; exit 1; }
  cd "$LOCKDIR"
  exec uv run tools/downgrade/lock.py run vita3k-$N "radical-il2cpp: gate 1 run" --wait "$LOCK_WAIT" -- \
    bash "$ROOT/tools/vita-il2cpp/emu.sh" --inner "${ARGV[@]}" --work "$WORK"
fi

# ---- From here on we hold client lock vita3k-$N; remote session holds instance + title locks ----
RUN_HEX=$(python -I -c "import secrets; print(secrets.token_hex(6))" | tr -d '\r')
RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-$RUN_HEX"
RUN_LABEL="radical.emu-run=$RUN_ID"
MODE=shot
[ -n "$HOSTGDB" ] && MODE=hostgdb
[ ${#GDB[@]} -gt 0 ] && MODE=gdb

STAGE_LOCAL=
SHOT_FILE=
SSH_IN_FLIGHT=0
CLEANED=0
cleanup() {
  [ "$CLEANED" = 1 ] && return
  CLEANED=1
  [ -z "$STAGE_LOCAL" ] || rm -rf -- "$STAGE_LOCAL"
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
WORK_BASE=$(basename "$WORK")
STAGE_LOCAL=$(mktemp -d)
mkdir -p "$STAGE_LOCAL/meta"
if [ "$MODE" = hostgdb ]; then
  cp -- "$ROOT/tools/vita-il2cpp/emu_hostgdb_remote.sh" "$STAGE_LOCAL/meta/emu_hostgdb_remote.sh"
fi
SHOT_FILE=$(mktemp)

sq() { printf "'%s'" "${1//\'/\'\\\'\'}"; }
QWORK_BASE=$(sq "$WORK_BASE")
QGDB=""
for g in "${GDB[@]}"; do
  QGDB+=" $(sq "$g")"
done

REMOTE_SCRIPT='
set -euo pipefail
N=$1
TITLE=$2
SECS=$3
SCENARIO=$4
OWNER_TAG=$5
RUN_LABEL=$6
LOCK_WAIT=$7
EMU_IMG=$8
VPK_BASE=$9
MODE=${10}
WORK_BASE=${11}
VARIANT=${12}
RUN_HEX=${13}
shift 13
NAME="vita3k-$N"
GDBNAME="radical-gdb-$N-$RUN_HEX"
APP="/opt/vita3k/data/Vita3K/ux0/app/$TITLE"
DATA="/opt/vita3k/inst/$N/ux0-data/radical-il2cpp-test"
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

rm -rf -- "$DATA" && mkdir -p -- "$DATA"
if [ -n "$SCENARIO" ]; then
  printf "%s\n" "$SCENARIO" > "$DATA/scenario.txt"
fi

I="/opt/vita3k/inst/$N"
CFG="$I/config/config.yml"
VFS=/root/.local/share/Vita3K/Vita3K
mkdir -p "$I/ux0-data" "$I/ux0-user" "$I/config"
[ -f "$CFG" ] || cp /opt/vita3k/config/config.yml "$CFG"

if [ "$MODE" = hostgdb ]; then
  HOSTGDB_RC=0
  bash "$RSTAGE/meta/emu_hostgdb_remote.sh" "$N" "$SECS" "$EMU_IMG" "$TITLE" "$RUN_LABEL" || HOSTGDB_RC=$?
  rm -rf -- "$RSTAGE"
  RSTAGE=""
  exit "$HOSTGDB_RC"
fi

rm -rf -- "$RSTAGE"
RSTAGE=""

if [ "$MODE" = gdb ]; then
  sed -i "s/^gdbstub: .*/gdbstub: true/" "$CFG"
  rm -f -- "/opt/vita3k/out/vnc-i$N.log"
  VNC=$((5900 + N))
  GDB_PORT=$((2159 + N))
  VNC_CMD="Xvfb :99 -screen 0 960x544x24 -nolisten tcp >/dev/null 2>&1 & for i in \$(seq 50); do xdpyinfo >/dev/null 2>&1 && break; sleep .1; done; x11vnc -display :99 -forever -shared -nopw -quiet -rfbport 5900 >/dev/null 2>&1 & ./Vita3K --frontend sdl -r $TITLE 2>&1 | tee /out/vnc-i$N.log"
  docker run -d --rm --name "$NAME" --label "$RUN_LABEL" \
    -p "127.0.0.1:$VNC:5900" -p "127.0.0.1:$GDB_PORT:2159" \
    -v /opt/vita3k/data:/root/.local/share/Vita3K \
    -v "$I/config:/root/.config/Vita3K" \
    -v "$I/ux0-data:$VFS/ux0/data" \
    -v "$I/ux0-user:$VFS/ux0/user" \
    -v /opt/vita3k/apps:/apps \
    -v /opt/vita3k/out:/out \
    -v /opt/vita3k/fw:/fw:ro \
    --cap-add SYS_PTRACE --security-opt seccomp=unconfined \
    "$EMU_IMG" bash -c "$VNC_CMD" </dev/null >/dev/null 8>&- 9>&-
  sleep 4
  GDB_ARGS=()
  for g in "$@"; do
    GDB_ARGS+=(-ex "$g")
  done
  BUILD_DIR="/opt/vita3k/radical/$WORK_BASE/build${VARIANT:+-$VARIANT}"
  timeout "$SECS" docker run --rm --name "$GDBNAME" --label "$RUN_LABEL" --network host \
    -v "$BUILD_DIR:/s" -w /s vitasdk/vitasdk \
    arm-vita-eabi-gdb -q -batch radical_il2cpp_test \
    -ex "set pagination off" -ex "target remote 127.0.0.1:$GDB_PORT" \
    "${GDB_ARGS[@]}" -ex continue -ex "bt 40" -ex "info registers" -ex kill </dev/null 8>&- 9>&- &
  DPID=$!
  GDB_RC=0
  wait "$DPID" || GDB_RC=$?
  DPID=""
  docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
  grep -a "radical\|HOST" "/opt/vita3k/out/vnc-i$N.log" 2>/dev/null | tail -30 || true
  exit "$GDB_RC"
fi

sed -i "s/^gdbstub: .*/gdbstub: false/" "$CFG"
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

INNER_CMD="Xvfb :99 -screen 0 960x544x24 -nolisten tcp >/dev/null 2>&1 & for i in \$(seq 50); do xdpyinfo >/dev/null 2>&1 && break; sleep .1; done; ./Vita3K --frontend sdl -r $TITLE > /out/$RUN_NAME/vita3k.log 2>&1 & P=\$!; sleep $SECS; if kill -0 \$P 2>/dev/null; then import -window root /out/$RUN_NAME/shot1.png; fi; ps -o pcpu=,rss= -p \$P > /out/$RUN_NAME/cpu-rss.txt 2>/dev/null || true; kill \$P 2>/dev/null || true; wait \$P; echo exit=\$? >> /out/$RUN_NAME/vita3k.log; cp -r $VFS/ux0/data /out/$RUN_NAME/ux0-data 2>/dev/null || true; rm -rf /out/$RUN_NAME/ux0-data/shader_cache"
timeout $((SECS + 120)) docker run --rm --name "$NAME" --label "$RUN_LABEL" \
  -v /opt/vita3k/data:/root/.local/share/Vita3K \
  -v "$I/config:/root/.config/Vita3K" \
  -v "$I/ux0-data:$VFS/ux0/data" \
  -v "$I/ux0-user:$VFS/ux0/user" \
  -v /opt/vita3k/apps:/apps \
  -v /opt/vita3k/out:/out \
  -v /opt/vita3k/fw:/fw:ro \
  --cap-add SYS_PTRACE --security-opt seccomp=unconfined \
  "$EMU_IMG" bash -c "$INNER_CMD" </dev/null 8>&- 9>&- &
DPID=$!
DOCKER_RC=0
wait "$DPID" || DOCKER_RC=$?
DPID=""
docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
echo "== $RUN_DIR"
[ -f "$RUN_DIR/vita3k.log" ] && echo "== LOG PRESENT" || echo "== LOG ABSENT"
for sf in "$RUN_DIR"/shot*.png; do
  [ -f "$sf" ] && echo "== SHOT $(basename "$sf")"
done
[ -f "$RUN_DIR/ux0-data/radical-il2cpp-test/log.txt" ] && echo "== DATA PRESENT" || echo "== DATA ABSENT"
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
tar -cf - -C "$STAGE_LOCAL" meta -C "$VPK_DIR" -- "$VPK_BASE" |
  ssh green "bash -c $QREMOTE _ '$N' '$TITLE' '$SECS' '$SCENARIO' '$OWNER_TAG' '$RUN_LABEL' '$LOCK_WAIT' '$EMU_IMG' '$VPK_BASE' '$MODE' $QWORK_BASE '$VARIANT' '$RUN_HEX'$QGDB" > "$SHOT_FILE" 2>&1
PS=("${PIPESTATUS[@]}")
set -e
TAR_RC=${PS[0]}
SHOT_RC=${PS[1]}
SSH_IN_FLIGHT=0
rm -rf -- "$STAGE_LOCAL"
STAGE_LOCAL=

case "$SHOT_RC" in
  74|75|76)
    cat "$SHOT_FILE" >&2
    rm -f -- "$SHOT_FILE"
    SHOT_FILE=
    exit 3
    ;;
esac

mkdir -p "$WORK/emu"
if [ "$MODE" = hostgdb ]; then
  OUTF="$WORK/emu/hostgdb-$(date +%Y%m%d-%H%M%S).txt"
  mv -f -- "$SHOT_FILE" "$OUTF"
  SHOT_FILE=
  grep -n "received signal\|Unhandled\|^#[0-9]" "$OUTF" | head -40 || true
  echo "output: $OUTF"
  [ "$SHOT_RC" -eq 0 ] || exit "$SHOT_RC"
  [ "$TAR_RC" -eq 0 ] || { echo "VPK tar transfer failed (exit $TAR_RC)" >&2; exit "$TAR_RC"; }
  exit 0
fi

if [ "$MODE" = gdb ]; then
  OUTF="$WORK/emu/gdb-$(date +%Y%m%d-%H%M%S).txt"
  mv -f -- "$SHOT_FILE" "$OUTF"
  SHOT_FILE=
  cat "$OUTF"
  [ "$SHOT_RC" -eq 0 ] || exit "$SHOT_RC"
  [ "$TAR_RC" -eq 0 ] || { echo "VPK tar transfer failed (exit $TAR_RC)" >&2; exit "$TAR_RC"; }
  exit 0
fi

SHOT=$(cat "$SHOT_FILE")
rm -f -- "$SHOT_FILE"
SHOT_FILE=
printf '%s\n' "$SHOT"

# Only this invocation's own results: the folder named by "== <folder>", never an older run's.
OUT=$(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== \(\/opt\/vita3k\/out\/.*\)/\1/p' | tail -1)
FETCH_ERR=""
if [[ "${OUT:-}" =~ ^/opt/vita3k/out/[0-9]{8}-[0-9]{6}-i$N$ ]]; then
  RUN=$(basename "$OUT")${VARIANT:+-$VARIANT}${SCENARIO:+-$SCENARIO}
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
  if [ "${HAS_DATA:-ABSENT}" = "PRESENT" ]; then
    RC=0
    scp -q "green:$OUT/ux0-data/radical-il2cpp-test/log.txt" "$DEST/" || RC=$?
    if [ "$RC" -ne 0 ]; then
      FETCH_ERR="${FETCH_ERR:+$FETCH_ERR; }fetching ux0:data/radical-il2cpp-test/log.txt failed (scp exit $RC)"
      echo "ERROR: fetching ux0:data/radical-il2cpp-test/log.txt failed (scp exit $RC)" >&2
    fi
  else
    echo "(no ux0:data log)"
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
  echo "results: $DEST"
  grep -a "radical\|HOST\|PASS\|FAIL\|RESULT" "$DEST/vita3k.log" 2>/dev/null | tail -40 || true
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
