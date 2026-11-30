#!/bin/bash
# Vita gate 1, step 2 of 2: build the VPK on green in the vitasdk Docker image.
#
#   bash tools/vita-il2cpp/build.sh --unity <Unity root> [--work work/vita-il2cpp] [--jobs N] [--variant NAME]
#                                   [-- extra cmake args]
#
# --variant NAME builds in build-NAME on green and writes <work>/out-NAME, so variants (for example
# `--variant inc -- -DRADICAL_GC_INCREMENTAL=ON` or `--variant os -- -DRADICAL_OPT=-Os`) don't rebuild each other.
#
# --unity is the extracted Unity 6000.0.60f1 (the folder holding Editor/), or RADICAL_UNITY; there is no default.
#
# Runs from the repo root on the PC, after tools/vita-il2cpp/convert.py. It copies to green, under
# /opt/vita3k/radical (outside any repo): Unity's libil2cpp and external/ sources (once; a read-only reference copy
# from the local Unity extraction), our il2cpp-vita sources, the generated C++ and the metadata. It builds there with
# vitasdk/vitasdk's GCC and copies the VPK, ELF and map back to <work>/out.
set -euo pipefail

UNITY="${RADICAL_UNITY:-}"
WORK=work/vita-il2cpp
JOBS=12
REMOTE=/opt/vita3k/radical
HOST=green
EXTRA=()
VARIANT=
while [ $# -gt 0 ]; do
  case "$1" in
    --unity) UNITY="$2"; shift 2 ;;
    --work) WORK="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --variant) VARIANT="$2"; shift 2 ;;
    --) shift; EXTRA=("$@"); break ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done

[ -n "$UNITY" ] || { echo "give --unity <Unity 6000.0.60f1 root> (or RADICAL_UNITY)" >&2; exit 2; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
[ -f "$WORK/data/Metadata/global-metadata.dat" ] || { echo "run tools/vita-il2cpp/convert.py first" >&2; exit 1; }
IL2CPP_DIR="$(cygpath -u "$UNITY" 2>/dev/null || echo "$UNITY")/Editor/Data/il2cpp"
UNITY_REMOTE=$REMOTE/unity-6000.0.60f1-il2cpp
BUILD_NAME=$(basename "$WORK")
BDIR=build${VARIANT:+-$VARIANT}
ODIR=$WORK/out${VARIANT:+-$VARIANT}

# Unity's sources: copied once (they don't change for a given Unity version).
if ! ssh "$HOST" "test -d $UNITY_REMOTE/external/google"; then
  echo "copying Unity's libil2cpp sources to $HOST:$UNITY_REMOTE"
  (cd "$IL2CPP_DIR" && tar -cf - libil2cpp external/bdwgc external/baselib external/xxHash external/zlib external/google) |
    ssh "$HOST" "chmod -R u+w $UNITY_REMOTE 2>/dev/null; rm -rf $UNITY_REMOTE && mkdir -p $UNITY_REMOTE && cd $UNITY_REMOTE && tar xf - && chmod -R a-w ."
fi

# Our sources and this build's generated code (rsync-like: only when changed, by content hash).
sync_dir() { # local dir, remote dir
  local sum; sum=$(cd "$1" && find . -type f -print0 | sort -z | xargs -0 sha1sum | sha1sum | cut -c1-40)
  if [ "$(ssh "$HOST" "cat $2/.sha1 2>/dev/null || true")" != "$sum" ]; then
    echo "syncing $1 -> $HOST:$2"
    (cd "$1" && tar -cf - .) | ssh "$HOST" "rm -rf $2 && mkdir -p $2 && cd $2 && tar xf - && echo $sum > .sha1"
  fi
}
sync_dir il2cpp-vita "$REMOTE/src/il2cpp-vita"
sync_dir "$WORK/cpp" "$REMOTE/$BUILD_NAME/cpp"
sync_dir "$WORK/data" "$REMOTE/$BUILD_NAME/data"

echo "building on $HOST (vitasdk/vitasdk)"
ssh "$HOST" "docker run --rm --name radical-vitasdk-build -v $REMOTE:/w -w /w/$BUILD_NAME vitasdk/vitasdk bash -c '
  set -e
  cmake -S /w/src/il2cpp-vita -B $BDIR -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DUNITY_IL2CPP=/w/unity-6000.0.60f1-il2cpp -DGENERATED=/w/$BUILD_NAME/cpp \
    -DDATA=/w/$BUILD_NAME/data ${EXTRA[*]:-} > $BDIR.cmake.log 2>&1 || { tail -30 $BDIR.cmake.log; exit 1; }
  ninja -C $BDIR -k 0 -j$JOBS > $BDIR.log 2>&1 || { grep -E \"error|undefined reference|FAILED\" $BDIR.log | head -80; exit 1; }
  arm-vita-eabi-size -A $BDIR/radical_il2cpp_test > $BDIR/size.txt
  ls -la $BDIR/*.vpk $BDIR/eboot.bin
'"
mkdir -p "$ODIR"
scp -q "$HOST:$REMOTE/$BUILD_NAME/$BDIR/radical_il2cpp_test.vpk" "$HOST:$REMOTE/$BUILD_NAME/$BDIR/size.txt" \
  "$HOST:$REMOTE/$BUILD_NAME/$BDIR/radical_il2cpp_test.map" "$ODIR/"
echo "VPK: $ODIR/radical_il2cpp_test.vpk"
