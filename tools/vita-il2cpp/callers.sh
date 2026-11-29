#!/bin/bash
# Which functions of the Vita ELF call the given functions (direct bl/blx). Run on green in the vitasdk image:
#   bash callers.sh <elf> <function>...
set -euo pipefail
ELF=$1; shift
arm-vita-eabi-objdump -d --no-show-raw-insn "$ELF" > /tmp/radical_callers.txt
for f in "$@"; do
  echo "== callers of $f"
  awk -v t="<$f>" '/^[0-9a-f]+ <.*>:$/ {fn=$2} ($0 ~ /\tbl/ && index($0, t)) {print fn}' /tmp/radical_callers.txt | sort | uniq -c
done
