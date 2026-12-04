#!/bin/bash
# Builds the console agent (agent/agent.cpp, title RDCT00001, safe) on the Vita host in the vitasdk Docker image.
#
#   bash tools/vita-console/build.sh [--out work/vita-console]
#
# Copies the agent and runtime/core/sha256.* to the Vita host under <root>/radical/console-agent-<user> (outside any
# repo), builds there and streams the VPK back to <out>/radical_console_agent.vpk. The whole remote sequence (stale
# container cleanup, source sync, Docker build, VPK download) runs inside one flock over a single ssh session on
# the Vita host's <root>/radical/locks/console-agent-<user>.lock. The host is RADICAL_BUILD_HOST, else the local
# config's (docs/local-config.md: vita_host.ssh, or RADICAL_VITA_HOST); <root> is its vita_host.root (or
# RADICAL_VITA_ROOT). Without them the build refuses before ssh.
set -euo pipefail
LAUNCH_DIR=$PWD
OUT=
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
if [ -z "$OUT" ]; then
  OUT="$ROOT/work/vita-console"
else
  OUT=$(cygpath -u "$OUT" 2>/dev/null || echo "$OUT")
  case "$OUT" in
    /*) ;;
    *) OUT="$LAUNCH_DIR/$OUT" ;;
  esac
fi
cd "$ROOT"

USER_TAG=$(whoami | tr -c 'A-Za-z0-9_\n' _)
. "$ROOT/tools/vita_host.sh"
HOST="${RADICAL_BUILD_HOST:-}"
[ -n "$HOST" ] || HOST=$(vita_host_ssh) || exit 2
VROOT=
[ -n "${RADICAL_BUILD_REMOTE:-}" ] && [ -n "${RADICAL_BUILD_LOCK:-}" ] || VROOT=$(vita_host_root) || exit 2
REMOTE="${RADICAL_BUILD_REMOTE:-$VROOT/radical/console-agent-$USER_TAG}"
LOCK_PATH="${RADICAL_BUILD_LOCK:-$VROOT/radical/locks/console-agent-$USER_TAG.lock}"
LOCK_WAIT="${RADICAL_BUILD_LOCK_WAIT:-1800}"
LABEL="${RADICAL_BUILD_LABEL:-radical.console-agent-build=$USER_TAG}"
[[ "$REMOTE" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$REMOTE" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_BUILD_REMOTE: $REMOTE" >&2; exit 2; }
[ "$LOCK_PATH" != "/" ] && [[ "$LOCK_PATH" != */ ]] && [[ "$LOCK_PATH" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$LOCK_PATH" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_BUILD_LOCK: $LOCK_PATH" >&2; exit 2; }
[[ "$LOCK_WAIT" =~ ^[0-9]+$ ]] || { echo "bad RADICAL_BUILD_LOCK_WAIT: $LOCK_WAIT" >&2; exit 2; }
[[ "$LABEL" =~ ^[A-Za-z0-9_.-]+=[A-Za-z0-9_.-]+$ ]] || { echo "bad RADICAL_BUILD_LABEL: $LABEL" >&2; exit 2; }

CNAME="radical-console-agent-$USER_TAG-$$-$RANDOM"
mkdir -p "$OUT"
OUT_TMP=$(mktemp "$OUT/.radical_console_agent.vpk.tmp.XXXXXX")
SSH_IN_FLIGHT=0
CLEANED=0
cleanup() {
  [ "$CLEANED" = 1 ] && return
  CLEANED=1
  [ -z "$OUT_TMP" ] || rm -f -- "$OUT_TMP"
  if [ "$SSH_IN_FLIGHT" = 1 ]; then
    ssh "$HOST" "docker rm -f '$CNAME' >/dev/null 2>&1; true" || true
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

REMOTE_SCRIPT='
set -euo pipefail
REMOTE=$1
LABEL=$2
CNAME=$3
exec 3>&1 1>&2
cleanup_remote() {
  docker rm -f "$CNAME" >/dev/null 2>&1 || true
}
trap cleanup_remote EXIT
trap "exit 130" INT
trap "exit 143" TERM
trap "exit 129" HUP
docker ps -aq --filter "label=$LABEL" | xargs -r docker rm -f >/dev/null
rm -rf -- "$REMOTE" && mkdir -p -- "$REMOTE/src"
tar -C "$REMOTE/src" -xf -
docker run --rm --name "$CNAME" --label "$LABEL" -v "$REMOTE:/w" -w /w vitasdk/vitasdk bash -c '\''
  set -e
  cmake -S src/tools/vita-console/agent -B build -G Ninja > cmake.log 2>&1 || { tail -30 cmake.log; exit 1; }
  ninja -C build > build.log 2>&1 || { grep -E "error|warning|undefined" build.log | head -60; exit 1; }
  grep -E "warning" build.log | head -20 || true
'\''
cat -- "$REMOTE/build/radical_console_agent.vpk" >&3
'
QREMOTE="'${REMOTE_SCRIPT//\'/\'\\\'\'}'"
LOCK_DIR=$(dirname "$LOCK_PATH")
SSH_IN_FLIGHT=1
RC=0
tar -cf - tools/vita-console/agent/CMakeLists.txt tools/vita-console/agent/agent.cpp runtime/core/sha256.h \
    runtime/core/sha256.cpp |
  ssh "$HOST" "mkdir -p '$LOCK_DIR' && exec flock -E 75 -w $LOCK_WAIT '$LOCK_PATH' bash -c $QREMOTE _ '$REMOTE' '$LABEL' '$CNAME'" > "$OUT_TMP" || RC=$?
SSH_IN_FLIGHT=0
if [ "$RC" -eq 75 ]; then
  echo "$HOST:$LOCK_PATH stayed held (another console-agent build)" >&2
  exit 3
fi
if [ "$RC" -ne 0 ]; then
  exit "$RC"
fi
[ -s "$OUT_TMP" ] || { echo "remote build produced no VPK" >&2; exit 1; }
mv -f -- "$OUT_TMP" "$OUT/radical_console_agent.vpk"
OUT_TMP=
echo "VPK: $OUT/radical_console_agent.vpk"
