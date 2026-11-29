#!/bin/bash
# Run the Vita gate 1 test VPK headless in Vita3K on green and fetch its log.
#
#   bash tools/vita-il2cpp/emu.sh [--work work/vita-il2cpp] [--instance 40] [--seconds 120] [--variant NAME]
#   bash tools/vita-il2cpp/emu.sh --gdb 'break __wrap_abort' [--gdb 'more gdb commands' ...]
#
# With --gdb the app starts under Vita3K's guest GDB stub and arm-vita-eabi-gdb runs the given commands after
# attaching, then `continue`, `bt 40`, `info registers` and kill; the output is <work>/emu/gdb-<time>.txt.
#
# Shared emulator rules (rubinite-vita docs/console-queue.md, the vita3k-debug skill): the instance is held with the
# lock `vita3k-<n>` (rubinite-vita's tools/downgrade/lock.py, whose lock files every port's agents share) for the
# whole run only, and /opt/vita3k/inst/<n>/owner.txt names us. The VPK is unpacked straight into
# ux0/app/<TITLE_ID> rather than installed through a Vita3K session, so other running instances are not disturbed.
# Results: <work>/emu/<run>/ (vita3k.log, log.txt from ux0:data/radical-il2cpp-test, screenshots).
set -euo pipefail
WORK=work/vita-il2cpp
N=40
SECS=120
GDB=()
VARIANT=
TITLE=RDCL00001
LOCKS='C:\Users\admin\.t3\projects\rubinite-vita'
while [ $# -gt 0 ]; do
  case "$1" in
    --work) WORK="$2"; shift 2 ;;
    --instance) N="$2"; shift 2 ;;
    --seconds) SECS="$2"; shift 2 ;;
    --variant) VARIANT="$2"; shift 2 ;;
    --title) TITLE="$2"; shift 2 ;;
    --gdb) GDB+=("$2"); shift 2 ;;
    --inner) INNER=1; shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
VPK="$WORK/out${VARIANT:+-$VARIANT}/radical_il2cpp_test.vpk"
[ -f "$VPK" ] || { echo "no $VPK; run build.sh" >&2; exit 1; }

if [ -z "${INNER:-}" ]; then
  # Hold the instance's lock for the run, however it ends.
  LOCKDIR=$(cygpath -u "$LOCKS" 2>/dev/null || echo "$LOCKS")
  ARGS=(--inner --work "$WORK" --instance "$N" --seconds "$SECS" --title "$TITLE" ${VARIANT:+--variant "$VARIANT"})
  for g in "${GDB[@]}"; do ARGS+=(--gdb "$g"); done
  cd "$LOCKDIR"
  exec uv run tools/downgrade/lock.py run vita3k-$N "radical-il2cpp: gate 1 test run" --wait 1800 -- bash "$ROOT/tools/vita-il2cpp/emu.sh" "${ARGS[@]}"
fi

APP=/opt/vita3k/data/Vita3K/ux0/app/$TITLE
scp -q "$VPK" green:/opt/vita3k/apps/radical-$TITLE.vpk
ssh green "set -e
  mkdir -p /opt/vita3k/inst/$N && printf '%s\nradical il2cpp-vita gate 1 ($TITLE)\n' \"\$(date)\" > /opt/vita3k/inst/$N/owner.txt
  rm -rf $APP.new && mkdir -p $APP.new && cd $APP.new && python3 -c 'import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(\".\")' /opt/vita3k/apps/radical-$TITLE.vpk
  rm -rf $APP && mv $APP.new $APP
  rm -rf /opt/vita3k/inst/$N/ux0-data/radical-il2cpp-test"
if [ ${#GDB[@]} -gt 0 ]; then
  CMDS=""
  for g in "${GDB[@]}"; do CMDS+=" -ex '$g'"; done
  OUTF="$WORK/emu/gdb-$(date +%Y%m%d-%H%M%S).txt"
  mkdir -p "$WORK/emu"
  ssh green "VITA3K_IMG=${EMU_IMG:-vita3k-headless-rw} vita3k -n $N vnc $TITLE --gdb >/dev/null; sleep 4
    cd /opt/vita3k/radical/$(basename "$WORK")/build${VARIANT:+-$VARIANT} && timeout $SECS docker run --rm --network host -v \$PWD:/s -w /s vitasdk/vitasdk       arm-vita-eabi-gdb -q -batch radical_il2cpp_test -ex 'set pagination off' -ex 'target remote 127.0.0.1:$((2159 + N))' $CMDS       -ex continue -ex 'bt 40' -ex 'info registers' -ex kill 2>&1; vita3k -n $N stop >/dev/null 2>&1; true" > "$OUTF"
  ssh green "grep -a 'radical\|HOST' /opt/vita3k/out/vnc-i$N.log | tail -30" >> "$OUTF" || true
  cat "$OUTF"
  exit 0
fi
# The wrapper can hang after the app has exited (vita3k-debug skill); bound it and find the run's folder anyway.
# vita3k-headless-rw: stock Vita3K reports every file read-only, and IL2CPP's File.Delete then throws (vita3k-debug).
SHOT=$(ssh green "VITA3K_IMG=${EMU_IMG:-vita3k-headless-rw} timeout $((SECS + 120)) vita3k -n $N shot $TITLE $SECS 1 2>&1" || true)
echo "$SHOT"
OUT=$(echo "$SHOT" | sed -n 's/^== //p')
[ -n "$OUT" ] || OUT=$(ssh green "ls -td /opt/vita3k/out/*-i$N | head -1")
RUN=$(basename "$OUT")
RUN=$RUN${VARIANT:+-$VARIANT}
mkdir -p "$WORK/emu/$RUN"
scp -q "green:$OUT/vita3k.log" "$WORK/emu/$RUN/" || true
scp -q "green:$OUT/ux0-data/radical-il2cpp-test/log.txt" "$WORK/emu/$RUN/" 2>/dev/null || echo "(no ux0:data log)"
scp -q "green:$OUT/shot1.png" "$WORK/emu/$RUN/" 2>/dev/null || true
echo "results: $WORK/emu/$RUN"
grep -a "radical\|HOST\|PASS\|FAIL\|RESULT" "$WORK/emu/$RUN/vita3k.log" | tail -40 || true
