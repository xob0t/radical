#!/bin/bash
# Build a full Radical PS Vita game VPK using the clean-room MIT dn2cpp + upstream bdwgc 8.2.8
# backend on the Vita host (vitasdk/vitasdk Docker image). Zero Unity libil2cpp / il2cpp.exe files used.
#
#   bash tools/dn2cpp-radical/build_vita_game.sh --dn2cpp <dn2cpp root> --cpp <generated C++ dir>
#                                                --game-cfg <radical-game.txt> --out <out dir>
#                                                [--heap-mb 0] [--opt -O2] [--jobs 12] [--host <ssh host>]
# The host is --host, else the local config's (docs/local-config.md: vita_host.ssh, or RADICAL_VITA_HOST); its folders are
# under vita_host.root (or RADICAL_VITA_ROOT). Without them the build refuses before ssh.
set -euo pipefail

DN2CPP_ROOT=""
CPP_DIR=""
GAME_CFG=""
OUT_DIR=""
HEAP_MB=0
OPT="-O2"
JOBS=12
HOST=""

while [ $# -gt 0 ]; do
  case "$1" in
    --dn2cpp) DN2CPP_ROOT="$2"; shift 2 ;;
    --cpp) CPP_DIR="$2"; shift 2 ;;
    --game-cfg) GAME_CFG="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --heap-mb) HEAP_MB="$2"; shift 2 ;;
    --opt) OPT="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --host) HOST="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

[ -n "$DN2CPP_ROOT" ] && [ -n "$CPP_DIR" ] && [ -n "$GAME_CFG" ] && [ -n "$OUT_DIR" ] || {
  echo "usage: $0 --dn2cpp <dir> --cpp <dir> --game-cfg <radical-game.txt> --out <dir>" >&2
  exit 2
}

[[ "$HEAP_MB" =~ ^[0-9]+$ ]] && { [ "$HEAP_MB" -eq 0 ] || { [ "$HEAP_MB" -ge 16 ] && [ "$HEAP_MB" -le 400 ]; }; } || {
  echo "invalid --heap-mb '$HEAP_MB': 0 (automatic) or between 16 and 400" >&2
  exit 2
}

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/vita_host.sh"
[ -n "$HOST" ] || HOST=$(vita_host_ssh) || exit 2
VROOT=$(vita_host_root) || exit 2
REMOTE="$VROOT/radical/dn2cpp-game"
DN2CPP_U=$(cygpath -u "$DN2CPP_ROOT" 2>/dev/null || echo "$DN2CPP_ROOT")
CPP_U=$(cygpath -u "$CPP_DIR" 2>/dev/null || echo "$CPP_DIR")
CFG_U=$(cygpath -u "$GAME_CFG" 2>/dev/null || echo "$GAME_CFG")
OUT_U=$(cygpath -u "$OUT_DIR" 2>/dev/null || echo "$OUT_DIR")

TITLE_ID=$(grep -E '^title_id ' "$CFG_U" | awk '{print $2}' | tr -d '\r')
[[ "$TITLE_ID" =~ ^[A-Z]{4}[0-9]{5}$ ]] || { echo "invalid title_id in $CFG_U: '$TITLE_ID'" >&2; exit 2; }
BASE="$REMOTE/$TITLE_ID"

sync_dir() {
  local src="$1" dst="$2"
  local sum
  sum=$(cd "$src" && find . -type f -print0 | sort -z | xargs -0 sha1sum | sha1sum | cut -c1-40)
  if [ "$(ssh "$HOST" "cat $dst/.sha1 2>/dev/null || true")" != "$sum" ]; then
    echo "syncing $src -> $HOST:$dst"
    (cd "$src" && tar -cf - .) | ssh "$HOST" "rm -rf $dst && mkdir -p $dst && cd $dst && tar xf - && echo $sum > .sha1"
  fi
}

sync_radical_src() {
  local dst="$1"
  local sum
  # Keep the digest and the archive on the same inputs as tools/recovered/vita.py.
  local -a sources=(CMakeLists.txt runtime hosts/vita tools/vita/relpack/relpack.py)
  sum=$(cd "$ROOT" && find "${sources[@]}" -type f -print0 | sort -z | xargs -0 sha1sum | sha1sum | cut -c1-40)
  if [ "$(ssh "$HOST" "cat $dst/.sha1 2>/dev/null || true")" != "$sum" ]; then
    echo "syncing Radical engine sources -> $HOST:$dst"
    (cd "$ROOT" && tar -cf - "${sources[@]}") | \
      ssh "$HOST" "rm -rf $dst && mkdir -p $dst && cd $dst && tar xf - && echo $sum > .sha1"
  fi
}

LOCK_DIR="$VROOT/radical/locks"
LOCK_FILE="$LOCK_DIR/game-${TITLE_ID}-dn2cpp.lock"
OWNER_FILE="$LOCK_DIR/game-${TITLE_ID}-dn2cpp.owner"
LOCK_TOKEN="$(date +%s)-$$-$RANDOM"
LOCK_TMP=$(mktemp -d)
LOCK_IN="$LOCK_TMP/in"
LOCK_OUT="$LOCK_TMP/out"
mkfifo "$LOCK_IN" "$LOCK_OUT"
LOCK_PID=""

cleanup() {
  if [ -n "$LOCK_PID" ]; then
    exec 3>&- 2>/dev/null || true
    wait "$LOCK_PID" 2>/dev/null || true
  fi
  rm -rf "$LOCK_TMP"
}
trap cleanup EXIT

verify_lock() {
  if [ -z "$LOCK_PID" ] || ! kill -0 "$LOCK_PID" 2>/dev/null; then
    echo "error: remote lock holder process exited; lost $LOCK_FILE" >&2
    exit 1
  fi
  local cur
  cur=$(ssh "$HOST" "if flock -n '$LOCK_FILE' true 2>/dev/null; then echo UNLOCKED; else cat '$OWNER_FILE' 2>/dev/null || true; fi")
  if [ "$cur" != "$LOCK_TOKEN" ]; then
    echo "error: lost remote build lock $LOCK_FILE (expected $LOCK_TOKEN, got '$cur')" >&2
    exit 1
  fi
}

echo "acquiring remote build lock $LOCK_FILE on $HOST..."
ssh "$HOST" "mkdir -p '$LOCK_DIR' && flock -x '$LOCK_FILE' bash -c 'trap \"rm -f -- \\\"\\\$1\\\"\" EXIT; printf \"%s\n\" \"\$2\" > \"\$1\"; echo ACQUIRED; read -r _' _ '$OWNER_FILE' '$LOCK_TOKEN'" < "$LOCK_IN" > "$LOCK_OUT" &
LOCK_PID=$!
exec 3>"$LOCK_IN"
read -r LOCK_STATUS < "$LOCK_OUT"
if [ "$LOCK_STATUS" != "ACQUIRED" ]; then
  echo "error: failed to acquire remote build lock $LOCK_FILE" >&2
  exit 1
fi

verify_lock
echo "building $TITLE_ID on $HOST (clean-room dn2cpp backend)"
sync_radical_src "$BASE/src"
sync_dir "$DN2CPP_U/runtime/core" "$BASE/dn2cpp/runtime/core"
sync_dir "$DN2CPP_U/third_party/bdwgc-upstream" "$BASE/dn2cpp/third_party/bdwgc-upstream"
sync_dir "$DN2CPP_U/third_party/zlib" "$BASE/dn2cpp/third_party/zlib"
sync_dir "$CPP_U" "$BASE/pkg/cpp"
scp -q "$CFG_U" "$HOST:$BASE/pkg/radical-game.txt"

verify_lock
ssh "$HOST" "set -e
  docker rm -f radical-dn2cpp-game-${TITLE_ID} >/dev/null 2>&1 || true
  docker run --rm --name radical-dn2cpp-game-${TITLE_ID} -v $BASE:/w -w /w vitasdk/vitasdk bash -c '
    set -e
    cmake -S /w/src -B /w/build -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=\$VITASDK/share/vita.toolchain.cmake \
      -DCMAKE_BUILD_TYPE=Release \
      -DRADICAL_VITA_GAME=/w/pkg \
      -DRADICAL_AOT_BACKEND=dn2cpp \
      -DDN2CPP_ROOT=/w/dn2cpp \
      -DRADICAL_VITA_HEAP_MB=${HEAP_MB} \
      -DRADICAL_DN2CPP_OPT=${OPT} > /w/cmake.log 2>&1 || { tail -40 /w/cmake.log; exit 1; }
    ninja -C /w/build -k 20 -j${JOBS} > /w/build.log 2>&1 || { grep -E \"error:|undefined reference|FAILED\" /w/build.log | head -100; exit 1; }
    arm-vita-eabi-size -A /w/build/radical_vita_game > /w/build/size.txt
    sha256sum /w/build/radical_vita_game.vpk | awk \"{print \\\$1}\" > /w/build/radical_vita_game.vpk.sha256
    ls -la /w/build/radical_vita_game.vpk /w/build/eboot.bin
  '
"

verify_lock
REMOTE_SHA=$(ssh "$HOST" "cat '$BASE/build/radical_vita_game.vpk.sha256'")
mkdir -p "$OUT_U"
scp -q "$HOST:$BASE/build/radical_vita_game.vpk" \
       "$HOST:$BASE/build/size.txt" \
       "$HOST:$BASE/build/radical_vita_game.map" \
       "$HOST:$BASE/build.log" "$OUT_U/"
LOCAL_SHA=$(sha256sum "$OUT_U/radical_vita_game.vpk" | awk '{print $1}')
if [ "$LOCAL_SHA" != "$REMOTE_SHA" ]; then
  echo "error: downloaded VPK sha256 mismatch (remote=$REMOTE_SHA local=$LOCAL_SHA)" >&2
  exit 1
fi
verify_lock
echo "VPK: $OUT_U/radical_vita_game.vpk (sha256=$LOCAL_SHA)"
