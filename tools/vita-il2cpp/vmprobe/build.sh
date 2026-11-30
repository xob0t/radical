#!/bin/bash
# Builds the VM thread probe (vmprobe_safe.vpk and vmprobe_unsafe.vpk) on green in the vitasdk Docker image.
#
#   bash tools/vita-il2cpp/vmprobe/build.sh [--out work/vmprobe/out]
#
# Runs from the repo root. Copies the probe and il2cpp-vita/gc/vita_core_fence.h to green under
# /opt/vita3k/radical/vmprobe-<user> (outside any repo), builds there and copies the VPKs back.
set -euo pipefail

OUT=work/vmprobe/out
HOST=green
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
REMOTE=/opt/vita3k/radical/vmprobe-$(whoami | tr -c 'A-Za-z0-9_\n' _)

tar -cf - tools/vita-il2cpp/vmprobe/CMakeLists.txt tools/vita-il2cpp/vmprobe/vmprobe.c tools/vita-il2cpp/vmprobe/regs.S \
    il2cpp-vita/gc/vita_core_fence.h |
  ssh "$HOST" "rm -rf $REMOTE && mkdir -p $REMOTE/src && cd $REMOTE/src && tar xf -"
ssh "$HOST" "docker run --rm -v $REMOTE:/w -w /w vitasdk/vitasdk bash -c '
  set -e
  cmake -S src/tools/vita-il2cpp/vmprobe -B build -G Ninja > cmake.log 2>&1 || { tail -30 cmake.log; exit 1; }
  ninja -C build > build.log 2>&1 || { grep -E \"error|warning|undefined\" build.log | head -60; exit 1; }
  grep -E \"warning\" build.log | head -20 || true
  ls -la build/*.vpk
'"
mkdir -p "$OUT"
scp -q "$HOST:$REMOTE/build/vmprobe_safe.vpk" "$HOST:$REMOTE/build/vmprobe_unsafe.vpk" "$OUT/"
echo "VPKs: $OUT/vmprobe_safe.vpk $OUT/vmprobe_unsafe.vpk"
