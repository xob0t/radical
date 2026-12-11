#!/bin/bash
# Builds Radical's engine for the PS Vita on the Vita host, in the open vitasdk Docker image (vitasdk/vitasdk, GCC
# 15.2).
#
#   bash tools/vita-engine/build.sh [--work work/vita-engine] [--jobs N] [--type Release|RelWithDebInfo] [--cg <folder>]
#                                   [--data <ux0:radical-data/...>] [--full-cg] [--gpu-bench] [--submit-bench]
#                                   [-- cmake args]
#
# Copies the worktree's sources (git's tracked files and untracked ones that aren't ignored) to the Vita host under
# <root>/radical/engine (outside any repo), configures with vitasdk's toolchain file and builds with Ninja.
# The whole remote sequence (stale container cleanup, source sync, Docker build, output download) runs inside one
# flock over a single ssh session on the Vita host's <root>/radical/locks/engine.lock. The host is RADICAL_BUILD_HOST,
# else the local config's (docs/local-config.md: vita_host.ssh, or RADICAL_VITA_HOST); <root> is its vita_host.root
# (or RADICAL_VITA_ROOT). Without them the build refuses before ssh.
# The VPK, the unstripped ELF and the link map come back to <work>/out. Nothing from Sony's SDK is used.
# --cg names a game port's Cg program folder (its cg-programs.txt and the files beside it; docs/vita-shaders.md): it is
# sent with the sources and packed into the VPK as app0:cg/, which the probes load before the game's shaders. Without
# it the probe VPK has Radical's built-in programs only.
# --data names a game's _Data folder staged inside ux0:radical-data/ for the probes that need shaders and clips from it
# (hosts/vita/main.cpp); without it the probes check the device alone. --full-cg compiles every built-in Cg program
# under every keyword set instead of a representative few: minutes of the console's compiler, so it is off by default.
# --gpu-bench builds the GXM fill benchmark (hosts/vita/gpu_bench.cpp) in place of the probes, --submit-bench the GXM
# submission benchmark (hosts/vita/submit_bench.cpp).
set -euo pipefail
LAUNCH_DIR=$PWD
WORK=
JOBS=12
TYPE=Release
EXTRA=()
CG=
DATA=
FULL_CG=OFF
GPU_BENCH=OFF
SUBMIT_BENCH=OFF
while [ $# -gt 0 ]; do
  case "$1" in
    --work) WORK="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --type) TYPE="$2"; shift 2 ;;
    --cg) CG="$2"; shift 2 ;;
    --data) DATA="$2"; shift 2 ;;
    --full-cg) FULL_CG=ON; shift ;;
    --gpu-bench) GPU_BENCH=ON; shift ;;
    --submit-bench) SUBMIT_BENCH=ON; shift ;;
    --) shift; EXTRA=("$@"); break ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
[[ "$JOBS" =~ ^[0-9]+$ ]] && [ "$JOBS" -ge 1 ] || { echo "bad --jobs: $JOBS" >&2; exit 2; }
[[ "$TYPE" =~ ^[A-Za-z0-9_.-]+$ ]] || { echo "bad --type: $TYPE" >&2; exit 2; }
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
if [ -n "$CG" ]; then
  CG=$(cygpath -u "$CG" 2>/dev/null || echo "$CG")
  case "$CG" in
    /*) ;;
    *) CG="$LAUNCH_DIR/$CG" ;;
  esac
  [ -f "$CG/cg-programs.txt" ] || { echo "--cg $CG has no cg-programs.txt" >&2; exit 2; }
  # The sources' tree gets the folder as .radical-cg (not a git path), and CMake packs it (hosts/vita/vita.cmake).
  EXTRA=("-DRADICAL_VITA_CG_PROGRAMS=/w/src/.radical-cg" "${EXTRA[@]}")
else
  # Set every time: the build folder's CMake cache keeps the last --cg build's value, whose .radical-cg the next
  # source sync without --cg removes.
  EXTRA=("-DRADICAL_VITA_CG_PROGRAMS=" "${EXTRA[@]}")
fi
if [ -n "$DATA" ]; then
  [[ "$DATA" =~ ^ux0:radical-data/[A-Za-z0-9_./-]+$ ]] && [[ ! "$DATA" =~ \.\. ]] ||
    { echo "--data $DATA is not a folder inside ux0:radical-data/" >&2; exit 2; }
fi
# Set every time, as --cg: the build folder's CMake cache would keep the last build's values.
EXTRA=("-DRADICAL_VITA_PROBE_DATA=$DATA" "-DRADICAL_VITA_PROBE_FULL_CG=$FULL_CG" "-DRADICAL_VITA_GPU_BENCH=$GPU_BENCH"
       "-DRADICAL_VITA_SUBMIT_BENCH=$SUBMIT_BENCH" "${EXTRA[@]}")
cd "$ROOT"

. "$ROOT/tools/vita_host.sh"
HOST="${RADICAL_BUILD_HOST:-}"
[ -n "$HOST" ] || HOST=$(vita_host_ssh) || exit 2
VROOT=
[ -n "${RADICAL_BUILD_REMOTE:-}" ] && [ -n "${RADICAL_BUILD_LOCK:-}" ] || VROOT=$(vita_host_root) || exit 2
REMOTE="${RADICAL_BUILD_REMOTE:-$VROOT/radical/engine}"
LOCK_PATH="${RADICAL_BUILD_LOCK:-$VROOT/radical/locks/engine.lock}"
LOCK_WAIT="${RADICAL_BUILD_LOCK_WAIT:-3600}"
LABEL="${RADICAL_BUILD_LABEL:-radical.engine-build=1}"
[[ "$REMOTE" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$REMOTE" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_BUILD_REMOTE: $REMOTE" >&2; exit 2; }
[ "$LOCK_PATH" != "/" ] && [[ "$LOCK_PATH" != */ ]] && [[ "$LOCK_PATH" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$LOCK_PATH" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_BUILD_LOCK: $LOCK_PATH" >&2; exit 2; }
[[ "$LOCK_WAIT" =~ ^[0-9]+$ ]] || { echo "bad RADICAL_BUILD_LOCK_WAIT: $LOCK_WAIT" >&2; exit 2; }
[[ "$LABEL" =~ ^[A-Za-z0-9_.-]+=[A-Za-z0-9_.-]+$ ]] || { echo "bad RADICAL_BUILD_LABEL: $LABEL" >&2; exit 2; }

CNAME="radical-engine-build-$$-$RANDOM"
SSH_IN_FLIGHT=0
LIST=
OUT_TAR=
CLEANED=0
cleanup() {
  [ "$CLEANED" = 1 ] && return
  CLEANED=1
  [ -z "$LIST" ] || rm -f -- "$LIST"
  [ -z "$OUT_TAR" ] || rm -f -- "$OUT_TAR"
  if [ "$SSH_IN_FLIGHT" = 1 ]; then
    ssh "$HOST" "docker rm -f '$CNAME' >/dev/null 2>&1; true" || true
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# Sources: only what git would see (no work/, no build/), synced when their content hash changes. tar restores each
# file's own time, so after a branch switch a changed file older than its object in the shared build-$TYPE folder
# wasn't rebuilt. The new tree goes to src.new, tools/recovered/retime.py (from that tree) gives every file that
# differs from the old tree's the time of the sync and keeps the old time on the rest, and then it replaces src.
LIST=$(mktemp)
OUT_TAR=$(mktemp)
git ls-files -co --exclude-standard -z | grep -zv '^work/' > "$LIST" || true
SUM=$(xargs -0 sha1sum < "$LIST" | sha1sum | cut -c1-40)
CG_TAR=()
if [ -n "$CG" ]; then
  # Every regular file of the folder, named .radical-cg/<path>; its content goes into the sync's hash.
  CG_SUM=$(cd "$CG" && find . -type f -print0 | sort -z | xargs -0 sha1sum | sha1sum | cut -c1-40)
  SUM=$(printf "%s %s\n" "$SUM" "$CG_SUM" | sha1sum | cut -c1-40)
  CG_TAR=(-C "$CG" --transform "s,^\./,.radical-cg/," .)
fi

sq() { printf "'%s'" "${1//\'/\'\\\'\'}"; }
QEXTRA=""
for arg in "${EXTRA[@]}"; do
  QEXTRA+=" $(sq "$arg")"
done

REMOTE_SCRIPT='
set -euo pipefail
REMOTE=$1
SUM=$2
LABEL=$3
CNAME=$4
TYPE=$5
JOBS=$6
shift 6
exec 3>&1 1>&2
cleanup_remote() {
  docker rm -f "$CNAME" >/dev/null 2>&1 || true
}
trap cleanup_remote EXIT
trap "exit 130" INT
trap "exit 143" TERM
trap "exit 129" HUP
docker ps -aq --filter "label=$LABEL" | xargs -r docker rm -f >/dev/null
mkdir -p -- "$REMOTE"
if [ "$(cat "$REMOTE/src/.sha1" 2>/dev/null || true)" != "$SUM" ]; then
  echo "syncing sources -> $REMOTE/src"
  rm -rf -- "$REMOTE/src.new" && mkdir -p -- "$REMOTE/src.new"
  tar -C "$REMOTE/src.new" -xzf -
  python3 "$REMOTE/src.new/tools/recovered/retime.py" "$REMOTE/src" "$REMOTE/src.new"
  printf "%s\n" "$SUM" > "$REMOTE/src.new/.sha1"
  rm -rf -- "$REMOTE/src.old"
  if [ -e "$REMOTE/src" ]; then mv -T -- "$REMOTE/src" "$REMOTE/src.old"; fi
  mv -T -- "$REMOTE/src.new" "$REMOTE/src"
  rm -rf -- "$REMOTE/src.old"
else
  cat >/dev/null
fi
echo "building (vitasdk/vitasdk, $TYPE)"
docker run --rm --name "$CNAME" --label "$LABEL" -v "$REMOTE:/w" -w /w vitasdk/vitasdk bash -c '\''
  set -e
  type=$1
  jobs=$2
  shift 2
  cmake -S /w/src -B "build-$type" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE="$type" "$@" > "build-$type.cmake.log" 2>&1 || { tail -30 "build-$type.cmake.log"; exit 1; }
  ninja -C "build-$type" -k 0 "-j$jobs" > "build-$type.log" 2>&1 || { grep -E "error|warning|undefined reference|FAILED" "build-$type.log" | head -200; exit 1; }
  echo "warnings: $(grep -c "warning:" "build-$type.log" || true)"
  ls -la "build-$type"/*.vpk 2>/dev/null || true
'\'' _ "$TYPE" "$JOBS" "$@"
out_args=()
for f in radical_vita.vpk radical_vita radical_vita.map; do
  [ -f "$REMOTE/build-$TYPE/$f" ] && out_args+=(-C "$REMOTE/build-$TYPE" "$f")
done
[ -f "$REMOTE/build-$TYPE.log" ] && out_args+=(-C "$REMOTE" "build-$TYPE.log")
if [ ${#out_args[@]} -gt 0 ]; then
  tar -cf - "${out_args[@]}" >&3
fi
'
QREMOTE="'${REMOTE_SCRIPT//\'/\'\\\'\'}'"
LOCK_DIR=$(dirname "$LOCK_PATH")
SSH_IN_FLIGHT=1
RC=0
tar -czf - --null -T "$LIST" ${CG_TAR[@]+"${CG_TAR[@]}"} |
  ssh "$HOST" "mkdir -p '$LOCK_DIR' && exec flock -E 75 -w $LOCK_WAIT '$LOCK_PATH' bash -c $QREMOTE _ '$REMOTE' '$SUM' '$LABEL' '$CNAME' '$TYPE' '$JOBS'$QEXTRA" > "$OUT_TAR" || RC=$?
SSH_IN_FLIGHT=0
rm -f -- "$LIST"
LIST=
if [ "$RC" -eq 75 ]; then
  echo "$HOST:$LOCK_PATH stayed held (another engine build)" >&2
  exit 3
fi
if [ "$RC" -ne 0 ]; then
  exit "$RC"
fi
mkdir -p -- "$WORK/out"
if [ -s "$OUT_TAR" ]; then
  tar -C "$WORK/out" -xf "$OUT_TAR"
  [ ! -f "$WORK/out/build-$TYPE.log" ] || mv -f -- "$WORK/out/build-$TYPE.log" "$WORK/out/build.log"
fi
rm -f -- "$OUT_TAR"
OUT_TAR=
ls -la "$WORK/out" 2>/dev/null || true
