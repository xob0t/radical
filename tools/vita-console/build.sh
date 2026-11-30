#!/bin/bash
# Builds the console agent (agent/agent.cpp, title RDCT00001, safe) on green in the vitasdk Docker image.
#
#   bash tools/vita-console/build.sh [--out work/vita-console]
#
# Copies the agent and runtime/core/sha256.* to green under /opt/vita3k/radical/console-agent-<user> (outside any
# repo), builds there and copies the VPK back to <out>/radical_console_agent.vpk.
set -euo pipefail
OUT=work/vita-console
HOST=green
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
REMOTE=/opt/vita3k/radical/console-agent-$(whoami | tr -c 'A-Za-z0-9_\n' _)
tar -cf - tools/vita-console/agent/CMakeLists.txt tools/vita-console/agent/agent.cpp runtime/core/sha256.h \
    runtime/core/sha256.cpp | ssh "$HOST" "rm -rf $REMOTE && mkdir -p $REMOTE/src && cd $REMOTE/src && tar xf -"
ssh "$HOST" "docker run --rm -v $REMOTE:/w -w /w vitasdk/vitasdk bash -c '
  set -e
  cmake -S src/tools/vita-console/agent -B build -G Ninja > cmake.log 2>&1 || { tail -30 cmake.log; exit 1; }
  ninja -C build > build.log 2>&1 || { grep -E \"error|warning|undefined\" build.log | head -60; exit 1; }
  grep -E \"warning\" build.log | head -20 || true
'"
mkdir -p "$OUT"
scp -q "$HOST:$REMOTE/build/radical_console_agent.vpk" "$OUT/"
echo "VPK: $OUT/radical_console_agent.vpk"
