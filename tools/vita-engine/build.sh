#!/bin/bash
# Builds Radical's engine for the PS Vita on green, in the open vitasdk Docker image (vitasdk/vitasdk, GCC 15.2).
#
#   bash tools/vita-engine/build.sh [--work work/vita-engine] [--jobs N] [--type Release|RelWithDebInfo] [-- cmake args]
#
# Copies the worktree's sources (git's tracked files and untracked ones that aren't ignored) to green under
# /opt/vita3k/radical/engine (outside any repo), configures with vitasdk's toolchain file and builds with Ninja.
# The VPK, the unstripped ELF and the link map come back to <work>/out. Nothing from Sony's SDK is used.
set -euo pipefail
WORK=work/vita-engine
JOBS=12
TYPE=Release
HOST=green
REMOTE=/opt/vita3k/radical/engine
EXTRA=()
while [ $# -gt 0 ]; do
  case "$1" in
    --work) WORK="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --type) TYPE="$2"; shift 2 ;;
    --) shift; EXTRA=("$@"); break ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"

# Sources: only what git would see (no work/, no build/), synced when their content hash changes. tar restores each
# file's own time, so after a branch switch a changed file older than its object in the shared build-$TYPE folder
# wasn't rebuilt. The new tree goes to src.new, tools/recovered/retime.py (from that tree) gives every file that
# differs from the old tree's the time of the sync and keeps the old time on the rest, and then it replaces src.
LIST=$(mktemp)
git ls-files -co --exclude-standard -z | grep -zv '^work/' > "$LIST" || true
SUM=$(xargs -0 sha1sum < "$LIST" | sha1sum | cut -c1-40)
if [ "$(ssh "$HOST" "cat $REMOTE/src/.sha1 2>/dev/null || true")" != "$SUM" ]; then
  echo "syncing sources -> $HOST:$REMOTE/src"
  tar -cf - --null -T "$LIST" | ssh "$HOST" "set -e; rm -rf $REMOTE/src.new && mkdir -p $REMOTE/src.new &&     tar xf - -C $REMOTE/src.new && python3 $REMOTE/src.new/tools/recovered/retime.py $REMOTE/src $REMOTE/src.new &&     echo $SUM > $REMOTE/src.new/.sha1 && rm -rf $REMOTE/src && mv -T $REMOTE/src.new $REMOTE/src"
fi
rm -f "$LIST"

echo "building on $HOST (vitasdk/vitasdk, $TYPE)"
ssh "$HOST" "docker run --rm --name radical-engine-build -v $REMOTE:/w -w /w vitasdk/vitasdk bash -c '
  set -e
  cmake -S /w/src -B build-$TYPE -G Ninja -DCMAKE_TOOLCHAIN_FILE=\$VITASDK/share/vita.toolchain.cmake \
    -DCMAKE_BUILD_TYPE=$TYPE ${EXTRA[*]:-} > build-$TYPE.cmake.log 2>&1 || { tail -30 build-$TYPE.cmake.log; exit 1; }
  ninja -C build-$TYPE -k 0 -j$JOBS > build-$TYPE.log 2>&1 || { grep -E \"error|warning|undefined reference|FAILED\" build-$TYPE.log | head -200; exit 1; }
  echo \"warnings: \$(grep -c \"warning:\" build-$TYPE.log || true)\"
  ls -la build-$TYPE/*.vpk 2>/dev/null || true
'"
mkdir -p "$WORK/out"
for f in radical_vita.vpk radical_vita radical_vita.map; do
  scp -q "$HOST:$REMOTE/build-$TYPE/$f" "$WORK/out/" 2>/dev/null || true
done
scp -q "$HOST:$REMOTE/build-$TYPE.log" "$WORK/out/build.log" 2>/dev/null || true
ls -la "$WORK/out" 2>/dev/null || true
