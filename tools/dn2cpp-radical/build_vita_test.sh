#!/bin/bash
# Cross-compile Radical's clean-room dn2cpp + upstream bdwgc runtime and the UnityBridgeTest
# harness into a safe PS Vita VPK on green (vitasdk/vitasdk Docker image).
#
#   bash tools/dn2cpp-radical/build_vita_test.sh --dn2cpp <dn2cpp root> --gen <generated C++ dir>
#                                                [--work work/vita-dn2cpp-test] [--jobs 12]
#
# Runs completely free of Unity's libil2cpp / il2cpp.exe. Output VPK lands at <work>/out/radical_il2cpp_test.vpk;
# run it in Vita3K with Radical's one runner (its log is ux0:data/radical-il2cpp-test/log.txt):
#   bash tools/recovered/vita_emu.sh --probes --results radical-il2cpp-test \
#        --vpk <work>/out/radical_il2cpp_test.vpk --out <work>/emu
set -euo pipefail

DN2CPP_ROOT=""
GEN_DIR=""
WORK="work/vita-dn2cpp-test"
JOBS=12
REMOTE="/opt/vita3k/radical/dn2cpp-vita"
HOST="green"

while [ $# -gt 0 ]; do
  case "$1" in
    --dn2cpp) DN2CPP_ROOT="$2"; shift 2 ;;
    --gen) GEN_DIR="$2"; shift 2 ;;
    --work) WORK="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

[ -n "$DN2CPP_ROOT" ] || { echo "pass --dn2cpp <dn2cpp repo root>" >&2; exit 2; }
[ -n "$GEN_DIR" ] || { echo "pass --gen <dn2cpp generated C++ dir>" >&2; exit 2; }

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"

DN2CPP_U=$(cygpath -u "$DN2CPP_ROOT" 2>/dev/null || echo "$DN2CPP_ROOT")
GEN_U=$(cygpath -u "$GEN_DIR" 2>/dev/null || echo "$GEN_DIR")

sync_dir() {
  local src="$1" dst="$2"
  local sum
  sum=$(cd "$src" && find . -type f -print0 | sort -z | xargs -0 sha1sum | sha1sum | cut -c1-40)
  if [ "$(ssh "$HOST" "cat $dst/.sha1 2>/dev/null || true")" != "$sum" ]; then
    echo "syncing $src -> $HOST:$dst"
    (cd "$src" && tar -cf - .) | ssh "$HOST" "rm -rf $dst && mkdir -p $dst && cd $dst && tar xf - && echo $sum > .sha1"
  fi
}

sync_dir "$DN2CPP_U/runtime/core" "$REMOTE/dn2cpp/runtime/core"
sync_dir "$DN2CPP_U/third_party/bdwgc-upstream" "$REMOTE/dn2cpp/third_party/bdwgc-upstream"
sync_dir "$ROOT/runtime/dn2cpp" "$REMOTE/src/runtime_dn2cpp"  # with its gc/ platform layer
sync_dir "$ROOT/tests/dn2cpp/vita_host" "$REMOTE/src/vita_host"
sync_dir "$GEN_U" "$REMOTE/gen"

echo "building on $HOST (vitasdk/vitasdk)"
ssh "$HOST" "docker run --rm --name radical-dn2cpp-vitasdk -v $REMOTE:/w -w /w vitasdk/vitasdk bash -c '
  set -e
  cmake -S /w/src/vita_host -B /w/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DDN2CPP_ROOT=/w/dn2cpp \
    -DDN2CPP_VITA_CMAKE=/w/src/runtime_dn2cpp/dn2cpp_vita.cmake \
    -DVITA_GC_DIR=/w/src/runtime_dn2cpp/gc \
    -DGENERATED=/w/gen > /w/cmake.log 2>&1 || { tail -40 /w/cmake.log; exit 1; }
  ninja -C /w/build -k 20 -j$JOBS > /w/build.log 2>&1 || { grep -E \"error:|undefined reference|FAILED\" /w/build.log | head -80; exit 1; }
  arm-vita-eabi-size -A /w/build/radical_il2cpp_test > /w/build/size.txt
  ls -la /w/build/radical_il2cpp_test.vpk /w/build/eboot.bin
'"

mkdir -p "$WORK/out"
scp -q "$HOST:$REMOTE/build/radical_il2cpp_test.vpk" "$HOST:$REMOTE/build/size.txt" "$WORK/out/"
echo "VPK: $WORK/out/radical_il2cpp_test.vpk"
