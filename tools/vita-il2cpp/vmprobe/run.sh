#!/bin/bash
# Runs the VM thread probe on a PS Vita and fetches its logs. Only inside the console's lock, with its host named:
#
#   cd <rubinite-vita> && VITA_DEVICE_LOCK=~/.t3/vita-device.lock \
#     uv run tools/downgrade/lock.py run vita-device "radical: vmprobe" --wait 1800 -- \
#     bash <radical>/tools/vita-il2cpp/vmprobe/run.sh --host 192.168.1.139 [--out DIR] [safe] [unsafe]
#
# Installs each variant (default: safe), launches it, waits for its DONE line (at most 10 minutes) and fetches
# ux0:data/radical-vmprobe/vmprobe_<variant>.txt to <out> (default work/vmprobe/logs). For the folder checks it puts
# ux0:radical-data/vmprobe/read.txt there first and removes it, and ux0:radical-data if it made it, afterwards.
set -u
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
HOST=
OUT=$ROOT/work/vmprobe/logs
VARIANTS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --host) HOST=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    safe|unsafe) VARIANTS+=("$1"); shift ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
[ ${#VARIANTS[@]} -gt 0 ] || VARIANTS=(safe)
[ -n "$HOST" ] || { echo "run.sh: give --host <ip> (there is no default)" >&2; exit 2; }
VC=(python -I "$ROOT/tools/vita-il2cpp/console.py" --host "$HOST")
"${VC[@]}" check || exit $?
mkdir -p "$OUT"

MADE_DIR=0
"${VC[@]}" ls ux0:radical-data >/dev/null 2>&1 || MADE_DIR=1
"${VC[@]}" mkdir ux0:radical-data >/dev/null || exit 1
"${VC[@]}" mkdir ux0:radical-data/vmprobe >/dev/null || exit 1
printf 'hello\n' > "$OUT/read.txt"
"${VC[@]}" put "$OUT/read.txt" ux0:radical-data/vmprobe/read.txt || exit 1

"${VC[@]}" cmd "quit all" 5 || exit 1
status=0
for v in "${VARIANTS[@]}"; do
  t=RDVM00001; [ "$v" = unsafe ] && t=RDVM00002
  "${VC[@]}" install "$ROOT/work/vmprobe/out/vmprobe_$v.vpk" || { echo "install $v failed"; status=1; break; }
  "${VC[@]}" rm "ux0:data/radical-vmprobe/vmprobe_$v.txt" >/dev/null
  "${VC[@]}" cmd "launch $t" 10 || { echo "launch $v failed"; status=1; break; }
  "${VC[@]}" wait "ux0:data/radical-vmprobe/vmprobe_$v.txt" "$OUT/vmprobe_$v.txt" DONE 600 || status=1
  "${VC[@]}" cmd "quit all" 5 || { echo "vitacompanion gone after $v"; status=2; break; }
  grep -a "RESULT\|SUMMARY" "$OUT/vmprobe_$v.txt" | cut -c1-240
  sleep 2
done

"${VC[@]}" rm ux0:radical-data/vmprobe/read.txt >/dev/null
"${VC[@]}" rmdir ux0:radical-data/vmprobe >/dev/null
[ "$MADE_DIR" = 1 ] && "${VC[@]}" rmdir ux0:radical-data >/dev/null
exit $status
