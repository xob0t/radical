#!/bin/bash
# Radical's one Vita3K runner: runs a VPK headless in Vita3K on the Vita host and fetches what it wrote. Two kinds of VPK:
#
#   bash tools/recovered/vita_emu.sh --vpk <file> --out <dir> [--instance 44] [--seconds 120] [--frames N]
#                                    [--env NAME=VALUE]... [--arg VALUE]... [--input <script>] [--calls <file>]
#                                    [--system-language LANG | --no-system-language]
#                                    [--clear-saves] [--keep-cache]
#                                    [--shots 3] [--stage-request <ux0 file> --stage-lock <name>]
#   bash tools/recovered/vita_emu.sh --probes --vpk <file> --out <dir> [--instance 42] [--seconds 90] [--keep-cache]
#                                    [--data NAME] [--results NAME] [--shots 3]
#
# A game VPK (tools/recovered/build.py --arch armv7, stage vpk), the default: the run fetches radical.log,
# icall-report.txt and the screenshots RADICAL_RENDER_SHOT asked for, the game's saves, and the emulator's own log and
# screenshots. The title ID is read from the VPK's param.sfo (its TITLE_ID entry). --frames and --env go into
# ux0:data/radical-game/<ID>/run.txt, which the game host reads after app0:radical-game.txt
# (hosts/vita/game_main.cpp): for example --env RADICAL_RENDER_SHOT=60,300. --input copies an input script
# (runtime/input/script.cpp) beside it and sets RADICAL_INPUT_SCRIPT to it; --calls does the same with a test-calls file
# (RADICAL_TEST_CALLS, runtime/player/test_calls.h; the VPK must be built with --vita-test-controls, and the host saves
# in its sandbox). The game's data must already be staged
# where the VPK's radical-game.txt says (ux0:radical-data/..., by the game port's own tool, after its build identity check);
# the run refuses otherwise. The saves (ux0:data/radical/<product>, resolved by the host) stay on the instance
# from one run to the next, so a second run reads what the first wrote; --clear-saves writes `clear_saves 1` into
# run.txt so the host empties only this game's save folder before starting, and checks for its `saves cleared:` log
# line. --keep-cache keeps the previous run's GXP shader cache. Results: <out>/<run>/, this game's saves in
# <out>/<run>/saves/<product>/.
# RADICAL_DATA and RADICAL_SCHEMAS (--env) name the version folders a port's run tool holds; they win over
# radical-game.txt's data and schemas in the guest, pass the same checks (a trailing slash is dropped), and RADICAL_DATA
# must be its own real path on the Vita host: no link a publish can switch, in any spelling.
# --stage-request names a port's stage request on the Vita host, the one commit point of its staged versions: lines
# `data <ux0:radical-data/... folder>` and optionally `schemas <folder>` (# comments allowed). A port's stager writes it
# atomically under <root>/radical/locks/<--stage-lock>.lock once every folder it names is in place. The remote
# session takes that lock, reads the request once, takes a shared flock on each named folder's <folder>.hold, checks
# that the flock is on the .hold still in place and that the folder is still there (any failure stops the run), and
# lets the lock go; the session keeps the holds until the container ends, and the container takes and checks the same
# holds before Vita3K starts, so the emulator holds its data itself, however the session ends. The guest gets the held
# folders as RADICAL_DATA and RADICAL_SCHEMAS (in run.txt). A stager deletes a version only after an exclusive
# non-blocking flock on its .hold.
# The run passes (exit 0) only when this invocation's results came back and the guest's radical.log is this run's
# (it names the run ID this script put in run.txt) and ends with "RESULT exit 0". With --frames, the icall report must
# also say that many frames completed. Otherwise it exits 1 and says why (tools/recovered/vita_result.py decides).
#
# --probes: the engine probe VPK (tools/vita-engine/build.sh; tools/vita-engine/emu.sh runs this mode). The probes
# read a game's data from ux0:radical-data/<name>/Data and the schemas from ux0:radical-data/typetrees; --data NAME
# checks that ux0:radical-data/NAME/Data/globalgamemanagers is there first. They write ux0:data/radical-engine, which
# comes back to <out>/<run>/ (--results NAME fetches ux0:data/NAME instead, for another test VPK such as
# tools/dn2cpp-radical/build_vita_test.sh's, which logs to ux0:data/radical-il2cpp-test). Before Vita3K starts, the remote session briefly takes the texture-pack staging lock,
# reads texture-pack.request, holds a shared flock on `<version>.hold` for the whole container run (so
# tools/texture-pack/stage.sh's publishes, pruning or --clear can't delete the version in use), and snapshots the held
# request (or "none") into the instance's own ux0:data/radical-engine/texture-pack.request, which the guest reads.
# RADICAL_STAGE_ROOT and RADICAL_STAGE_LOCK move the staging root and its lock (tests). MEMMAP and EMU_IMG pick
# Vita3K's memory mapping (default double-buffer) and image (default: the local config's vita_host.vita3k_image) in
# both modes.
#
# The Vita host (an ssh destination) and its working folder <root> come from the local config (docs/local-config.md:
# vita_host.ssh and vita_host.root; RADICAL_VITA_HOST and RADICAL_VITA_ROOT override them). Without them the run
# refuses before anything reaches ssh. Under <root>: data/ (Vita3K's data folder, data/Vita3K/ux0 the emulated
# ux0:), config/config.yml (the template of each instance's config), fw/, apps/, inst/<n>/ (each instance's
# config and ux0 data), radical/locks/ and out/ (the runs).
#
# Shared emulator rules (every session running instances on the Vita host follows them):
# - --instance must be >= 1 (instance 0 uses the shared default config and container name 'vita3k').
# - The client holds the vita3k-<n> lock (tools/vita-console/lock.py, the same lock file the other sessions on the
#   Vita host take) through the fetch, and a single ssh session on the Vita host holds both the remote instance lock
#   (<root>/radical/locks/vita3k-inst-<n>.lock) and the remote title lock (<root>/radical/locks/app-<ID>.lock)
#   across foreign-owner checks, VPK upload/install, container run, and label-based cleanup. These remote locks
#   coordinate Radical's own tools; foreign sessions are checked via `docker ps -a` and owner.txt.
# - Result fetch safety: fetching from <root>/out/<YYYYMMDD-HHMMSS>-i<n> after the remote locks release is safe
#   because each run creates a unique directory (mkdir retrying only on EEXIST), populates it before exiting, and later
#   runs never overwrite or remove it (while the client still holds vita3k-<n>). scp errors are never swallowed.
# - The image needs a writable app folder, since the class libraries' File.Delete needs writable files.
set -euo pipefail
N=
SECS=
FRAMES=
SHOTS=3
VPK=
OUTDIR=
INPUT=
CALLS=
KEEP_CACHE=
CLEAR_SAVES=
PROBES=
DATA_NAME=
RESULTS=
CG_JOBS=
STAGE_REQ=
STAGE_LOCK=
SYSTEM_LANGUAGE="English"
NO_SYSTEM_LANGUAGE=
ENVS=()
GAME_ARGS=()
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
LOCK_PY="$ROOT/tools/vita-console/lock.py"
LOCK_WAIT="${RADICAL_EMU_LOCK_WAIT:-1800}"
MEMMAP="${MEMMAP:-double-buffer}"
EMU_IMG="${EMU_IMG:-}"
. "$ROOT/tools/vita_host.sh"  # vita_host_ssh, vita_host_root, local_config
# Git Bash must not turn the staging paths (of the Vita host) into Windows ones on their way through lock.py.
export MSYS2_ENV_CONV_EXCL="$MSYS2_ENV_CONV_EXCL;RADICAL_STAGE_ROOT;RADICAL_STAGE_LOCK"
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
    --arg) GAME_ARGS+=("$2"); shift 2 ;;
    --input) INPUT="$2"; shift 2 ;;
    --calls) CALLS="$2"; shift 2 ;;
    --system-language) SYSTEM_LANGUAGE="$2"; NO_SYSTEM_LANGUAGE=; shift 2 ;;
    --no-system-language) NO_SYSTEM_LANGUAGE=1; shift ;;
    --keep-cache) KEEP_CACHE=1; shift ;;
    --clear-saves) CLEAR_SAVES=1; shift ;;
    --probes) PROBES=1; shift ;;
    --data) DATA_NAME="$2"; shift 2 ;;
    --results) RESULTS="$2"; shift 2 ;;
    --cg-jobs) CG_JOBS="$2"; shift 2 ;;
    --stage-request) STAGE_REQ="$2"; shift 2 ;;
    --stage-lock) STAGE_LOCK="$2"; shift 2 ;;
    --inner) INNER=1; shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
if [ -n "$PROBES" ]; then
  N=${N:-42}; SECS=${SECS:-90}
  OWNER_TAG='radical vita-engine probes'
  HOLDER='radical: vita-engine probes'
  [ -z "$FRAMES$INPUT$CALLS$CLEAR_SAVES$STAGE_REQ$STAGE_LOCK$NO_SYSTEM_LANGUAGE" ] && [ ${#ENVS[@]} -eq 0 ] &&
    [ ${#GAME_ARGS[@]} -eq 0 ] && [ "$SYSTEM_LANGUAGE" = "English" ] ||
    { echo "--frames, --env, --arg, --input, --calls, --system-language, --clear-saves and --stage-request are for a game VPK, not --probes" >&2; exit 2; }
  [ -z "$DATA_NAME" ] || [[ "$DATA_NAME" =~ ^[A-Za-z0-9_-]+$ ]] || { echo "--data takes a plain name" >&2; exit 2; }
  [ -z "$RESULTS" ] || [[ "$RESULTS" =~ ^[A-Za-z0-9_-]+$ ]] || { echo "--results takes a plain name" >&2; exit 2; }
else
  N=${N:-44}; SECS=${SECS:-120}
  OWNER_TAG='radical vita game'
  HOLDER='radical: vita game run'
  [ -z "$DATA_NAME$RESULTS$CG_JOBS" ] ||
    { echo "--data, --results and --cg-jobs are for --probes (a game VPK names its data in radical-game.txt)" >&2; exit 2; }
fi
[[ "$N" =~ ^[1-9][0-9]*$ ]] ||
  { echo "--instance must be a positive integer >= 1 (instance 0 uses the shared default Vita3K config and container name 'vita3k')" >&2; exit 2; }
[ -n "$VPK" ] && [ -n "$OUTDIR" ] || { echo "give --vpk <file> and --out <dir>" >&2; exit 2; }
[ -f "$VPK" ] || { echo "no $VPK" >&2; exit 1; }
[ -z "$INPUT" ] || [ -f "$INPUT" ] || { echo "no $INPUT" >&2; exit 1; }
[ -z "$CALLS" ] || [ -f "$CALLS" ] || { echo "no $CALLS" >&2; exit 1; }
[ -z "$CG_JOBS" ] || [ -f "$CG_JOBS" ] || { echo "no $CG_JOBS" >&2; exit 1; }
[[ "$SECS" =~ ^[1-9][0-9]*$ ]] && [[ "$SHOTS" =~ ^[1-9][0-9]*$ ]] ||
  { echo "--seconds and --shots take positive numbers" >&2; exit 2; }
[ -z "$FRAMES" ] || [[ "$FRAMES" =~ ^[0-9]+$ ]] || { echo "--frames takes a non-negative number" >&2; exit 2; }
[[ "$LOCK_WAIT" =~ ^[0-9]+$ ]] || { echo "bad RADICAL_EMU_LOCK_WAIT: $LOCK_WAIT" >&2; exit 2; }
{ [ -z "$STAGE_REQ" ] && [ -z "$STAGE_LOCK" ]; } || { [ -n "$STAGE_REQ" ] && [ -n "$STAGE_LOCK" ]; } ||
  { echo "--stage-request and --stage-lock go together" >&2; exit 2; }
[ -z "$STAGE_LOCK" ] || [[ "$STAGE_LOCK" =~ ^stage-[A-Za-z0-9_.-]+$ ]] ||
  { echo "--stage-lock takes a lock name stage-<letters, digits, _.->, not $STAGE_LOCK" >&2; exit 2; }
# The Vita host, its working folder and the Vita3K image: the local config (docs/local-config.md), unless
# RADICAL_VITA_HOST, RADICAL_VITA_ROOT or EMU_IMG say otherwise. local_config.py names what is missing.
VHOST=$(vita_host_ssh) || exit 2
VROOT=$(vita_host_root) || exit 2
[ -n "$EMU_IMG" ] || EMU_IMG=$(local_config vita_host.vita3k_image) || exit 2
DEFAULT_TP_ROOT="$VROOT/data/Vita3K/ux0/radical-data"
TP_ROOT="${RADICAL_STAGE_ROOT:-$DEFAULT_TP_ROOT}"
while [ "$TP_ROOT" != "/" ] && [ "${TP_ROOT%/}" != "$TP_ROOT" ]; do
  TP_ROOT="${TP_ROOT%/}"
done
if [ -n "${RADICAL_STAGE_LOCK:-}" ]; then
  TP_LOCK="$RADICAL_STAGE_LOCK"
elif [ "$TP_ROOT" = "$DEFAULT_TP_ROOT" ]; then
  TP_LOCK="$VROOT/radical/locks/stage-texture-pack.lock"
else
  TP_LOCK="$TP_ROOT/.texture-pack.lock"
fi
[[ "$MEMMAP" =~ ^[A-Za-z0-9_-]+$ ]] || { echo "bad MEMMAP: $MEMMAP" >&2; exit 2; }
[[ "$EMU_IMG" =~ ^[A-Za-z0-9_.:/-]+$ ]] || { echo "bad EMU_IMG: $EMU_IMG" >&2; exit 2; }
[ "$TP_ROOT" != "/" ] && [[ "$TP_ROOT" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$TP_ROOT" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_STAGE_ROOT: $TP_ROOT" >&2; exit 2; }
[ "$TP_LOCK" != "/" ] && [[ "$TP_LOCK" != */ ]] && [[ "$TP_LOCK" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$TP_LOCK" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_STAGE_LOCK: $TP_LOCK" >&2; exit 2; }
for e in "${ENVS[@]}"; do
  [[ "$e" =~ ^RADICAL_[A-Z0-9_]+=[A-Za-z0-9_.,:/=+@-]*$ ]] ||
    { echo "--env takes RADICAL_NAME=value (letters, digits and _.,:/=+@- in the value), not $e" >&2; exit 2; }
  case "$e" in RADICAL_RUN_ID=*|RADICAL_INPUT_SCRIPT=*|RADICAL_TEST_CALLS=*)
    echo "--env ${e%%=*} is this script's (see --input and --calls)" >&2; exit 2 ;; esac
done
for a in "${GAME_ARGS[@]}"; do
  [[ "$a" != *$'\n'* && "$a" != *$'\r'* ]] || { echo "--arg cannot contain newlines" >&2; exit 2; }
done
if [ -z "$PROBES" ] && [ -z "$NO_SYSTEM_LANGUAGE" ]; then
  case "${SYSTEM_LANGUAGE,,}" in
    ""|none|system|off) SYSTEM_LANGUAGE="" ;;
    *) [[ "$SYSTEM_LANGUAGE" =~ ^[A-Za-z]+$ ]] ||
         { echo "--system-language takes a Unity SystemLanguage name (e.g. English) or none/system, not $SYSTEM_LANGUAGE" >&2; exit 2; } ;;
  esac
fi
VPK=$(cd "$(dirname "$VPK")" && pwd)/$(basename "$VPK")
[ -z "$INPUT" ] || INPUT=$(cd "$(dirname "$INPUT")" && pwd)/$(basename "$INPUT")
[ -z "$CALLS" ] || CALLS=$(cd "$(dirname "$CALLS")" && pwd)/$(basename "$CALLS")
mkdir -p "$OUTDIR"
OUTDIR=$(cd "$OUTDIR" && pwd)

# The inner run gets the VPK, the input and the output folder as absolute paths (given last, so they win over the
# relative ones in ARGV). MSYS2_ENV_CONV_EXCL (above) keeps the Vita host's paths as they are through lock.py.
if [ -z "${INNER:-}" ]; then
  [ -f "$LOCK_PY" ] || { echo "no $LOCK_PY" >&2; exit 1; }
  MORE=()
  [ -z "$INPUT" ] || MORE+=(--input "$INPUT")
  [ -z "$CALLS" ] || MORE+=(--calls "$CALLS")
  LOCK_PY_W=$(cygpath -m "$LOCK_PY" 2>/dev/null || echo "$LOCK_PY")
  exec python -I "$LOCK_PY_W" run vita3k-$N "$HOLDER" --wait "$LOCK_WAIT" -- \
    bash "$HERE/vita_emu.sh" --inner "${ARGV[@]}" --vpk "$VPK" --out "$OUTDIR" "${MORE[@]}"
fi

# The VPK's title ID (param.sfo's TITLE_ID entry, read by its key) and data folder (radical-game.txt; a probe VPK has
# none).
read -r TITLE DATA_DIR < <(python -I - "$(cygpath -w "$VPK" 2>/dev/null || echo "$VPK")" <<'EOF'
import struct, sys, zipfile
try:
    z = zipfile.ZipFile(sys.argv[1])
    sfo = z.read("sce_sys/param.sfo")
except (OSError, KeyError, zipfile.BadZipFile):
    print("- -")
    sys.exit(0)
tid = ""
if sfo[:4] == b"\0PSF":
    keys, data, count = struct.unpack_from("<III", sfo, 8)
    for i in range(count):
        koff, fmt, length, _, doff = struct.unpack_from("<HHIII", sfo, 20 + 16 * i)
        key = sfo[keys + koff:sfo.index(b"\0", keys + koff)]
        if key == b"TITLE_ID" and fmt == 0x0204:
            tid = sfo[data + doff:data + doff + length].rstrip(b"\0").decode("ascii", "replace")
try:
    game = z.read("radical-game.txt").decode()
except KeyError:
    game = ""
cfg = dict(l.split(None, 1) for l in game.splitlines() if l and not l.startswith("#") and " " in l)
print(tid or "-", cfg.get("data", "").strip() or "-")
EOF
)
DATA_DIR=${DATA_DIR%$'\r'}  # Windows Python ends its line with CR LF
[[ "$TITLE" =~ ^[A-Z]{4}[0-9]{5}$ ]] || { echo "$VPK's param.sfo has no TITLE_ID of four capital letters and five digits" >&2; exit 1; }
# Inside ux0:radical-data, as pack.py requires (a safe eboot can't open ux0:app; ux0:data is per instance here): no
# '.' or '..' part and no empty one. The guest checks the same (hosts/vita/game_main.cpp, staged_folder).
staged_folder() {
  [[ "$1" =~ ^ux0:radical-data/[A-Za-z0-9_.-]+(/[A-Za-z0-9_.-]+)*/?$ ]] && [[ ! "$1" =~ (^|/)\.\.?(/|$) ]]
}
DATA_HELD=0
SCHEMAS_DIR=
SCHEMAS_HOST=-
STAGE_REQ_HOST=-
if [ -n "$PROBES" ]; then
  OUT_REL=${RESULTS:-radical-engine}
  DATA_DIR=-
  DATA_HOST=
  if [ -n "$DATA_NAME" ]; then
    DATA_DIR="ux0:radical-data/$DATA_NAME/Data"
    DATA_HOST=$VROOT/data/Vita3K/ux0/radical-data/$DATA_NAME/Data
  fi
else
  OUT_REL="radical-game/$TITLE"
  staged_folder "$DATA_DIR" ||
    { echo "radical-game.txt's data '$DATA_DIR' is not a folder inside ux0:radical-data" >&2; exit 1; }
  # RADICAL_DATA and RADICAL_SCHEMAS (--env) win over radical-game.txt's data and schemas in the guest: a port's run
  # tool names the version folders it holds. They pass the same check, lose a trailing slash (here and in run.txt),
  # and the preflight on the Vita host looks at the folders the game will read.
  for i in "${!ENVS[@]}"; do
    e=${ENVS[$i]}
    case "$e" in
      RADICAL_DATA=*) DATA_DIR=${e#RADICAL_DATA=}; DATA_HELD=1
        staged_folder "$DATA_DIR" ||
          { echo "--env RADICAL_DATA '$DATA_DIR' is not a folder inside ux0:radical-data" >&2; exit 2; }
        DATA_DIR=${DATA_DIR%/}; ENVS[$i]=RADICAL_DATA=$DATA_DIR ;;
      RADICAL_SCHEMAS=*) SCHEMAS_DIR=${e#RADICAL_SCHEMAS=}
        staged_folder "$SCHEMAS_DIR" ||
          { echo "--env RADICAL_SCHEMAS '$SCHEMAS_DIR' is not a folder inside ux0:radical-data" >&2; exit 2; }
        SCHEMAS_DIR=${SCHEMAS_DIR%/}; ENVS[$i]=RADICAL_SCHEMAS=$SCHEMAS_DIR ;;
    esac
  done
  if [ -n "$STAGE_REQ" ]; then
    staged_folder "$STAGE_REQ" && [[ "$STAGE_REQ" != */ ]] ||
      { echo "--stage-request '$STAGE_REQ' is not a file inside ux0:radical-data" >&2; exit 2; }
    [ "$DATA_HELD" = 0 ] && [ -z "$SCHEMAS_DIR" ] ||
      { echo "--stage-request names the data and schemas folders; give no --env RADICAL_DATA or RADICAL_SCHEMAS" >&2; exit 2; }
    STAGE_REQ_HOST=$VROOT/data/Vita3K/ux0/${STAGE_REQ#ux0:}
  fi
  DATA_DIR=${DATA_DIR%/}
  DATA_HOST=$VROOT/data/Vita3K/ux0/${DATA_DIR#ux0:}
  [ -z "$SCHEMAS_DIR" ] || SCHEMAS_HOST=$VROOT/data/Vita3K/ux0/${SCHEMAS_DIR#ux0:}
  for e in "${ENVS[@]}"; do
    case "$e" in RADICAL_BENCH_ENTRY=?*) DATA_HOST= ;; esac  # a microbenchmark reads no game data
  done
fi

# ---- From here on we hold client lock vita3k-$N; remote session holds instance + title locks ----
RUN_HEX=$(python -I -c "import secrets; print(secrets.token_hex(6))" | tr -d '\r')
RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-$RUN_HEX"
RUN_LABEL="radical.emu-run=$RUN_ID"
STAGE_LOCAL=
SAVES_TMP=
SHOT_FILE=
SSH_IN_FLIGHT=0
CLEANED=0
cleanup() {
  [ "$CLEANED" = 1 ] && return
  CLEANED=1
  [ -z "$STAGE_LOCAL" ] || rm -rf -- "$STAGE_LOCAL"
  [ -z "$SAVES_TMP" ] || rm -rf -- "$SAVES_TMP"
  [ -z "$SHOT_FILE" ] || rm -f -- "$SHOT_FILE"
  if [ "$SSH_IN_FLIGHT" = 1 ]; then
    ssh "$VHOST" "docker ps -aq --filter 'label=$RUN_LABEL' | xargs -r docker rm -f >/dev/null 2>&1; true" || true
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

STAGE_LOCAL=$(mktemp -d)
mkdir -p "$STAGE_LOCAL/meta"
if [ -z "$PROBES" ]; then
  RUNCFG="# tools/recovered/vita_emu.sh, run $RUN_ID"$'\n'
  [ -n "$FRAMES" ] && RUNCFG+="frames $FRAMES"$'\n'
  [ -z "$CLEAR_SAVES" ] || RUNCFG+="clear_saves 1"$'\n'
  HAS_SYS_LANG=0
  for e in "${ENVS[@]}"; do
    case "$e" in RADICAL_SYSTEM_LANGUAGE=*) HAS_SYS_LANG=1 ;; esac
  done
  if [ "$HAS_SYS_LANG" = 0 ] && [ -z "$NO_SYSTEM_LANGUAGE" ] && [ -n "$SYSTEM_LANGUAGE" ]; then
    RUNCFG+="env RADICAL_SYSTEM_LANGUAGE=$SYSTEM_LANGUAGE"$'\n'
  fi
  for e in "${ENVS[@]}"; do
    RUNCFG+="env $e"$'\n'
  done
  for a in "${GAME_ARGS[@]}"; do
    RUNCFG+="arg $a"$'\n'
  done
  [ -z "$INPUT" ] || RUNCFG+="env RADICAL_INPUT_SCRIPT=ux0:data/radical-game/$TITLE/input.txt"$'\n'
  [ -z "$CALLS" ] || RUNCFG+="env RADICAL_TEST_CALLS=ux0:data/radical-game/$TITLE/calls.txt"$'\n'
  RUNCFG+="env RADICAL_RUN_ID=$RUN_ID"$'\n'
  printf '%s' "$RUNCFG" > "$STAGE_LOCAL/meta/run.txt"
  [ -z "$INPUT" ] || cp -- "$INPUT" "$STAGE_LOCAL/meta/input.txt"
  [ -z "$CALLS" ] || cp -- "$CALLS" "$STAGE_LOCAL/meta/calls.txt"
else
  [ -z "$CG_JOBS" ] || cp -- "$CG_JOBS" "$STAGE_LOCAL/meta/compile-jobs.bin"
fi
VPK_DIR=$(dirname "$VPK")
VPK_BASE=$(basename "$VPK")
printf '%s' "$VPK_BASE" > "$STAGE_LOCAL/meta/vpk.name"
SHOT_FILE=$(mktemp)

REMOTE_SCRIPT='
set -euo pipefail
N=$1
TITLE=$2
SECS=$3
SHOTS=$4
KEEP_CACHE=$5
OWNER_TAG=$6
RUN_LABEL=$7
LOCK_WAIT=$8
DATA_HOST=$9
DATA_DIR=${10}
PROBES=${11}
OUT_REL=${12}
MEMMAP=${13}
EMU_IMG=${14}
TP_ROOT=${15}
TP_LOCK=${16}
DATA_HELD=${17}
SCHEMAS_HOST=${18}
STAGE_REQ_HOST=${19}
STAGE_LOCK=${20}
VROOT=${21}
NAME="vita3k-$N"
APP="$VROOT/data/Vita3K/ux0/app/$TITLE"
OUT="$VROOT/inst/$N/ux0-data/$OUT_REL"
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

mkdir -p "$VROOT/radical/locks"
exec 8>"$VROOT/radical/locks/vita3k-inst-$N.lock"
flock -w "$LOCK_WAIT" 8 || { echo "instance $N stayed held on the Vita host (another run on this instance)" >&2; exit 74; }

if docker ps -a --format "{{.Names}}" | grep -qx "$NAME"; then
  echo "instance $N has an existing container that isn'\''t ours to stop; pick another --instance" >&2
  exit 76
fi
if [ -f "$VROOT/inst/$N/owner.txt" ] && ! grep -Fq "$OWNER_TAG" "$VROOT/inst/$N/owner.txt" && \
   [ $(( $(date +%s) - $(stat -c %Y "$VROOT/inst/$N/owner.txt") )) -lt 1200 ]; then
  echo "instance $N belongs to another session (owner.txt under 20 minutes old); pick another --instance" >&2
  exit 76
fi

exec 9>"$VROOT/radical/locks/app-$TITLE.lock"
flock -w "$LOCK_WAIT" 9 || { echo "the title $TITLE stayed held on the Vita host (another run of it)" >&2; exit 75; }

STAGE_ROOT=$VROOT/data/Vita3K/ux0/radical-data
under_stage_root() {
  local r
  r=$(realpath -e -- "$1" 2>/dev/null) || return 1
  case "$r" in "$STAGE_ROOT"/*) return 0 ;; *) return 1 ;; esac
}
# A port'\''s stage request: resolved once under its staging lock; each folder it names is held (a shared flock on
# <folder>.hold) by this session until the container ends, and by the container itself (CHOLDS). A hold counts only
# once its flock is taken on the <folder>.hold still in place and the folder is still there: a version pruned (or its
# hold file replaced) before the flock stops the run, here and in the container, and so does any lock error.
held_version() {
  local h=$1 fd=$2
  [ -d "$h" ] && [ ! -L "$h" ] && under_stage_root "$h" && [ -f "$h.hold" ] && [ ! -L "$h.hold" ] &&
    [ "/proc/self/fd/$fd" -ef "$h.hold" ]
}
CHECK_DATA=0
[ -z "$DATA_HOST" ] || CHECK_DATA=1  # a microbenchmark, or a probe run without --data, reads no game data
CHOLDS=""
REQ_DATA=""
REQ_SCHEMAS=""
if [ "$STAGE_REQ_HOST" != "-" ]; then
  exec 6>"$VROOT/radical/locks/$STAGE_LOCK.lock"
  flock -w "$LOCK_WAIT" 6 || { echo "the staging lock $STAGE_LOCK stayed held on the Vita host" >&2; exit 75; }
  if [ ! -f "$STAGE_REQ_HOST" ] || [ -L "$STAGE_REQ_HOST" ]; then
    echo "no stage request at $STAGE_REQ_HOST on the Vita host; stage the data with the game port'\''s tool" >&2
    exit 77
  fi
  while IFS= read -r line || [ -n "$line" ]; do
    line=$(printf %s "$line" | tr -d "\r")
    case "$line" in ""|"#"*) continue ;; esac
    case "$line" in
      "data "*) REQ_DATA=${line#data } ;;
      "schemas "*) REQ_SCHEMAS=${line#schemas } ;;
      *) echo "stage request $STAGE_REQ_HOST: unknown line: $line" >&2; exit 77 ;;
    esac
  done < "$STAGE_REQ_HOST"
  [ -n "$REQ_DATA" ] || { echo "stage request $STAGE_REQ_HOST names no data folder" >&2; exit 77; }
  n=3
  for v in $REQ_DATA $REQ_SCHEMAS; do
    if ! [[ "$v" =~ ^ux0:radical-data/[A-Za-z0-9_.-]+(/[A-Za-z0-9_.-]+)*$ ]] || [[ "$v" =~ (^|/)\.\.?(/|$) ]]; then
      echo "stage request $STAGE_REQ_HOST: $v is not a folder inside ux0:radical-data" >&2
      exit 77
    fi
    h=$VROOT/data/Vita3K/ux0/${v#ux0:}
    if [ ! -d "$h" ] || [ -L "$h" ] || ! under_stage_root "$h"; then
      echo "stage request $STAGE_REQ_HOST: $v is not a version folder on the Vita host" >&2
      exit 77
    fi
    if ! exec {hfd}>>"$h.hold" || ! flock -s "$hfd"; then
      echo "stage request $STAGE_REQ_HOST: could not hold $v ($h.hold)" >&2
      exit 77
    fi
    if ! held_version "$h" "$hfd"; then
      echo "stage request $STAGE_REQ_HOST: $v went away before it was held" >&2
      exit 77
    fi
    # The same file in the container: $VROOT/data on the host is mounted at /root/.local/share/Vita3K.
    ch=/root/.local/share/Vita3K/Vita3K/ux0/${v#ux0:}
    CHOLDS+="{ exec $n>>$ch.hold && flock -s $n && [ -d $ch ] && [ ! -L $ch ] && [ /proc/self/fd/$n -ef $ch.hold ]; } || { echo \"the container could not hold $v\" >&2; exit 77; }; "
    n=$((n + 1))
  done
  flock -u 6
  exec 6>&-
  DATA_DIR=$REQ_DATA
  DATA_HOST=$VROOT/data/Vita3K/ux0/${REQ_DATA#ux0:}
  DATA_HELD=1
  [ -z "$REQ_SCHEMAS" ] || SCHEMAS_HOST=$VROOT/data/Vita3K/ux0/${REQ_SCHEMAS#ux0:}
  echo "held stage request: data $REQ_DATA${REQ_SCHEMAS:+; schemas $REQ_SCHEMAS}" >&2
fi

# The folders the game will read, after the host links: a game'\''s are under the staging root, and a held RADICAL_DATA
# folder is its own real path (no link a publish can switch).
if [ "$CHECK_DATA" = 1 ]; then
  DATA_HOST=${DATA_HOST%/}
  if [ "$DATA_HELD" = "1" ] && [ "$(realpath -e -- "$DATA_HOST" 2>/dev/null)" != "$DATA_HOST" ]; then
    echo "RADICAL_DATA $DATA_DIR is a link on the Vita host, or is reached through one; name the version folder the run holds" >&2
    exit 77
  fi
  if { [ "$PROBES" != 1 ] && ! under_stage_root "$DATA_HOST"; } || { [ ! -f "$DATA_HOST/globalgamemanagers" ] && [ ! -f "$DATA_HOST/data.unity3d" ]; }; then
    echo "no game data at $DATA_DIR on the Vita host (or it leads outside ux0:radical-data); stage it with the game port'\''s tool" >&2
    exit 77
  fi
fi
if [ "$SCHEMAS_HOST" != "-" ] && { ! under_stage_root "$SCHEMAS_HOST" || [ ! -d "$SCHEMAS_HOST" ]; }; then
  echo "no schemas folder at $SCHEMAS_HOST on the Vita host (or it leads outside ux0:radical-data)" >&2
  exit 77
fi

# The engine probes: hold the active staged texture pack version (if any) with a shared flock on `<version>.hold` for
# the whole run, taken briefly under the texture-pack staging lock so pruning or --clear cannot delete it mid-run, and
# snapshot the held request (or "none") so the guest reads this private pinned file, not the mutable shared one.
TP_PIN="none"
if [ "$PROBES" = 1 ]; then
  mkdir -p -- "$(dirname "$TP_LOCK")"
  exec 6>"$TP_LOCK"
  flock -w "$LOCK_WAIT" 6 || { echo "texture-pack staging lock stayed held on the Vita host" >&2; exit 75; }
  TP_REQ="$TP_ROOT/texture-pack.request"
  TP_VER=""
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
fi

mkdir -p "$VROOT/apps"
RSTAGE=$(mktemp -d "$VROOT/apps/.radical-$TITLE.XXXXXX")
tar -C "$RSTAGE" -xf -
VPK_BASE=$(cat "$RSTAGE/meta/vpk.name")
mkdir -p "$VROOT/inst/$N" && printf "%s\n%s (%s)\n" "$(date)" "$OWNER_TAG" "$TITLE" > "$VROOT/inst/$N/owner.txt"
rm -rf -- "$APP.new" && mkdir -p -- "$APP.new"
(cd "$APP.new" && python3 -c "import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(\".\")" "$RSTAGE/$VPK_BASE")
rm -rf -- "$APP.old"
if [ -e "$APP" ]; then mv -T -- "$APP" "$APP.old"; fi
if ! mv -T -- "$APP.new" "$APP"; then
  if [ ! -e "$APP" ] && [ -d "$APP.old" ]; then mv -T -- "$APP.old" "$APP" || true; fi
  exit 1
fi
rm -rf -- "$APP.old"
mkdir -p -- "$OUT"
# Read-back (RADICAL_RENDER_SHOT, the probes'\'' PNGs) needs Vita3K to copy rendered surfaces back to guest memory, as
# the console'\''s GPU writes them (surface sync with double-buffer memory mapping), and draws must not be skipped
# while their pipelines compile (no asynchronous compilation), or the first frames'\'' read-backs are empty.
I="$VROOT/inst/$N"
CFG="$I/config/config.yml"
mkdir -p "$I/ux0-data" "$I/ux0-user" "$I/config"
[ -f "$CFG" ] || cp "$VROOT/config/config.yml" "$CFG"
sed -i "s/^gdbstub: .*/gdbstub: false/; s/^disable-surface-sync: .*/disable-surface-sync: false/; s/^memory-mapping: .*/memory-mapping: $MEMMAP/; s/^async-pipeline-compilation: .*/async-pipeline-compilation: false/" "$CFG"
if [ -n "$KEEP_CACHE" ]; then
  find "$OUT" -mindepth 1 -maxdepth 1 ! -name shader-cache ! -name source-cache.bin -exec rm -rf {} +
else
  rm -rf "$OUT"/*
fi
if [ -f "$RSTAGE/meta/run.txt" ]; then
  cp -- "$RSTAGE/meta/run.txt" "$OUT/run.txt"
fi
if [ -n "$REQ_DATA" ]; then
  printf "env RADICAL_DATA=%s\n" "$REQ_DATA" >> "$OUT/run.txt"
  [ -z "$REQ_SCHEMAS" ] || printf "env RADICAL_SCHEMAS=%s\n" "$REQ_SCHEMAS" >> "$OUT/run.txt"
fi
if [ -f "$RSTAGE/meta/input.txt" ]; then
  cp -- "$RSTAGE/meta/input.txt" "$OUT/input.txt"
fi
if [ -f "$RSTAGE/meta/calls.txt" ]; then
  cp -- "$RSTAGE/meta/calls.txt" "$OUT/calls.txt"
fi
if [ "$PROBES" = 1 ]; then
  printf "%s\n" "$TP_PIN" > "$OUT/texture-pack.request"
  echo "texture-pack pin: $TP_PIN"
  if [ -f "$RSTAGE/meta/compile-jobs.bin" ]; then
    cp -- "$RSTAGE/meta/compile-jobs.bin" "$OUT/compile-jobs.bin"
  fi
fi
rm -rf -- "$RSTAGE"
RSTAGE=""

RUN_DIR=$(python3 - "$N" "$VROOT/out" << "PYEOF"
import os, sys, time
n = sys.argv[1]
base = sys.argv[2]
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
EXTRA_MOUNTS=()
DEFAULT_TP_ROOT="$VROOT/data/Vita3K/ux0/radical-data"
if [ "$PROBES" = 1 ] && [ "$TP_ROOT" != "$DEFAULT_TP_ROOT" ]; then
  DATA_NAME=""
  [ "$DATA_DIR" = "-" ] || { DATA_NAME=${DATA_DIR#ux0:radical-data/}; DATA_NAME=${DATA_NAME%/Data}; }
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
INNER_CMD="${CHOLDS}Xvfb :99 -screen 0 960x544x24 -nolisten tcp >/dev/null 2>&1 & for i in \$(seq 50); do xdpyinfo >/dev/null 2>&1 && break; sleep .1; done; ./Vita3K --frontend sdl -r $TITLE > /out/$RUN_NAME/vita3k.log 2>&1 & P=\$!; STEP=\$(( $SECS / $SHOTS )); [ \$STEP -lt 1 ] && STEP=1; for i in \$(seq $SHOTS); do for _ in \$(seq \$STEP); do sleep 1; kill -0 \$P 2>/dev/null || break 2; [ \"\$(stat -c%s /out/$RUN_NAME/vita3k.log 2>/dev/null || echo 0)\" -gt 33554432 ] && break 2; done; import -window root /out/$RUN_NAME/shot\$i.png; done; ps -o pcpu=,rss= -p \$P > /out/$RUN_NAME/cpu-rss.txt 2>/dev/null || true; kill \$P 2>/dev/null || true; for _ in \$(seq 50); do kill -0 \$P 2>/dev/null || break; sleep .1; done; if kill -0 \$P 2>/dev/null; then kill -9 \$P 2>/dev/null || true; fi; RC=0; wait \$P || RC=\$?; echo exit=\$RC >> /out/$RUN_NAME/vita3k.log; cp -r $VFS/ux0/data /out/$RUN_NAME/ux0-data 2>/dev/null || true; rm -rf /out/$RUN_NAME/ux0-data/shader_cache"
timeout $((SECS + 120)) docker run --rm --name "$NAME" --label "$RUN_LABEL" \
  -v "$VROOT/data:/root/.local/share/Vita3K" \
  ${EXTRA_MOUNTS[@]+"${EXTRA_MOUNTS[@]}"} \
  -v "$I/config:/root/.config/Vita3K" \
  -v "$I/ux0-data:$VFS/ux0/data" \
  -v "$I/ux0-user:$VFS/ux0/user" \
  -v "$VROOT/apps:/apps" \
  -v "$VROOT/out:/out" \
  -v "$VROOT/fw:/fw:ro" \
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
if [ -d "$RUN_DIR/ux0-data/$OUT_REL" ] && [ -n "$(ls -A "$RUN_DIR/ux0-data/$OUT_REL" 2>/dev/null || true)" ]; then
  echo "== DATA PRESENT"
else
  echo "== DATA ABSENT"
fi
ls "$RUN_DIR" || true
[[ -s "$RUN_DIR/cpu-rss.txt" ]] && awk '\''{printf "cpu %s%%  rss %.0f MB\n", $1, $2/1024}'\'' "$RUN_DIR/cpu-rss.txt" || true
{ if [ "$(stat -c%s "$RUN_DIR/vita3k.log" 2>/dev/null || echo 0)" -gt 16777216 ]; then { head -c 16777216 "$RUN_DIR/vita3k.log"; tail -n 10 "$RUN_DIR/vita3k.log"; }; else cat "$RUN_DIR/vita3k.log"; fi 2>/dev/null | grep -E '\''\|[EC]\||Unhandled|Game started|exit='\'' | sed -E '\''s/^\[[^]]*\] //'\'' | sort | uniq -c | sort -rn | head -15; } || true
exit "$DOCKER_RC"
'
QREMOTE="'${REMOTE_SCRIPT//\'/\'\\\'\'}'"
TAR_RC=0
SHOT_RC=0
SSH_IN_FLIGHT=1
set +e
tar -cf - -C "$STAGE_LOCAL" meta -C "$VPK_DIR" -- "$VPK_BASE" |
  ssh "$VHOST" "bash -c $QREMOTE _ '$N' '$TITLE' '$SECS' '$SHOTS' '$KEEP_CACHE' '$OWNER_TAG' '$RUN_LABEL' '$LOCK_WAIT' '$DATA_HOST' '$DATA_DIR' '${PROBES:-0}' '$OUT_REL' '$MEMMAP' '$EMU_IMG' '$TP_ROOT' '$TP_LOCK' '$DATA_HELD' '$SCHEMAS_HOST' '$STAGE_REQ_HOST' '$STAGE_LOCK' '$VROOT'" > "$SHOT_FILE" 2>&1
PS=("${PIPESTATUS[@]}")
set -e
TAR_RC=${PS[0]}
SHOT_RC=${PS[1]}
SSH_IN_FLIGHT=0
rm -rf -- "$STAGE_LOCAL"
STAGE_LOCAL=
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
printf '%s\n' "$SHOT" | tr -d '\r' || true
# Only this invocation's own results: the folder named by "== <folder>", never an older one.
RUNOUT=$(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== \(\/.*\)/\1/p' | tail -1)
DEST="$OUTDIR/no-results-$RUN_ID"
RESULT_PY=$(cygpath -w "$HERE/vita_result.py" 2>/dev/null || echo "$HERE/vita_result.py")
SAVE_FETCH_ERR=
FETCH_ERR=
GOT=
if [[ "${RUNOUT:-}" == "$VROOT/out/"* ]] && [[ "${RUNOUT#"$VROOT/out/"}" =~ ^[0-9]{8}-[0-9]{6}-i$N$ ]]; then
  GOT=1
  DEST="$OUTDIR/$(basename "$RUNOUT")"
  mkdir -p "$DEST"
  HAS_LOG=$(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== LOG //p' | tail -1)
  HAS_DATA=$(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== DATA //p' | tail -1)
  if [ "${HAS_LOG:-PRESENT}" = "PRESENT" ]; then
    RC=0
    scp -q "$VHOST:$RUNOUT/vita3k.log" "$DEST/" || RC=$?
    if [ "$RC" -ne 0 ]; then
      FETCH_ERR="fetching vita3k.log failed (scp exit $RC)"
      echo "ERROR: $FETCH_ERR" >&2
    fi
  fi
  while IFS= read -r sname; do
    [[ "$sname" =~ ^shot[0-9]+\.png$ ]] || continue
    RC=0
    scp -q "$VHOST:$RUNOUT/$sname" "$DEST/" || RC=$?
    if [ "$RC" -ne 0 ]; then
      FETCH_ERR="${FETCH_ERR:+$FETCH_ERR; }fetching $sname failed (scp exit $RC)"
      echo "ERROR: fetching $sname failed (scp exit $RC)" >&2
    fi
  done < <(printf '%s\n' "$SHOT" | tr -d '\r' | sed -n 's/^== SHOT //p')
  if [ "${HAS_DATA:-PRESENT}" = "PRESENT" ]; then
    RC=0
    scp -q -r "$VHOST:$RUNOUT/ux0-data/$OUT_REL/." "$DEST/" || RC=$?
    if [ "$RC" -ne 0 ]; then
      FETCH_ERR="${FETCH_ERR:+$FETCH_ERR; }fetching ux0:data/$OUT_REL failed (scp exit $RC)"
      echo "ERROR: fetching ux0:data/$OUT_REL failed (scp exit $RC)" >&2
    fi
  else
    echo "(no ux0:data/$OUT_REL output)"
  fi
  [ -n "$CG_JOBS" ] || rm -rf "$DEST/shader-cache"
  if [ -n "$PROBES" ]; then
    echo "results: $DEST"
    grep -a "FAIL\|RESULT\|ERROR\|frames\]\|\[mem\]" "$DEST/log.txt" 2>/dev/null | tail -40 || true
  else
    SAVE_PRODUCT=$(python -I -X utf8 "$RESULT_PY" --saves-product "$(cygpath -w "$DEST/radical.log" 2>/dev/null || echo "$DEST/radical.log")" | tr -d '\r')
    if [ -n "$SAVE_PRODUCT" ]; then
      QRUNOUT="'${RUNOUT//\'/\'\\\'\'}'"
      SAVE_STATE_RC=0
      SAVE_STATE=$(printf '%s' "$SAVE_PRODUCT" | ssh "$VHOST" "sh -c 'p=\$(cat); if [ -d \"\$1/ux0-data/radical/\$p\" ]; then echo PRESENT; else echo ABSENT; fi' _ $QRUNOUT") || SAVE_STATE_RC=$?
      SAVE_STATE=${SAVE_STATE%$'\r'}
      if [ "$SAVE_STATE_RC" -ne 0 ] || { [ "$SAVE_STATE" != PRESENT ] && [ "$SAVE_STATE" != ABSENT ]; }; then
        SAVE_FETCH_ERR="checking saves for '$SAVE_PRODUCT' on the Vita host failed (ssh exit $SAVE_STATE_RC)"
        echo "ERROR: $SAVE_FETCH_ERR" >&2
      elif [ "$SAVE_STATE" = PRESENT ]; then
        SAVES_TMP=$(mktemp -d "$DEST/.saves.tmp.XXXXXX")
        TAR_SAVE_RC=0
        printf '%s' "$SAVE_PRODUCT" | ssh "$VHOST" "sh -c 'p=\$(cat); tar -C \"\$1/ux0-data/radical\" -cf - -- \"\$p\"' _ $QRUNOUT" | tar -C "$SAVES_TMP" -xf - || TAR_SAVE_RC=$?
        if [ "$TAR_SAVE_RC" -ne 0 ]; then
          rm -rf -- "$SAVES_TMP"
          SAVES_TMP=
          SAVE_FETCH_ERR="transferring saves for '$SAVE_PRODUCT' from the Vita host failed (exit $TAR_SAVE_RC)"
          echo "ERROR: $SAVE_FETCH_ERR" >&2
        else
          rm -rf -- "$DEST/saves"
          mv -T -- "$SAVES_TMP" "$DEST/saves"
          SAVES_TMP=
        fi
      fi
    fi
    echo "results: $DEST"
    grep -a "RESULT\|ERROR\|FAIL\|refus\|\[mem\]" "$DEST/radical.log" 2>/dev/null | tail -30 || true
  fi
fi

if [ -n "$PROBES" ]; then
  # The probes' own log says which checks passed; the run fails on a failed shot, transfer or fetch.
  if [ -z "$GOT" ] && [ "$SHOT_RC" -eq 0 ]; then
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
    echo "fetching run outputs from the Vita host failed: $FETCH_ERR" >&2
    exit 1
  fi
  exit 0
fi
if [ "$SHOT_RC" -eq 0 ] && [ "$TAR_RC" -ne 0 ]; then
  SHOT_RC="$TAR_RC"
fi
python -I -X utf8 "$RESULT_PY" \
  --results "$(cygpath -w "$DEST" 2>/dev/null || echo "$DEST")" --run-id "$RUN_ID" --instance "$N" --shot-rc "$SHOT_RC" \
  --run-folder "${RUNOUT:-}" ${FRAMES:+--frames "$FRAMES"} ${CLEAR_SAVES:+--clear-saves} \
  ${FETCH_ERR:+--fetch-error "$FETCH_ERR"} ${SAVE_FETCH_ERR:+--save-error "$SAVE_FETCH_ERR"}
