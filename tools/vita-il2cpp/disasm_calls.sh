#!/bin/bash
# List the calls (and exclusive loads/stores) in functions of the Vita ELF on green, for checking which paths call
# into the kernel. Run on green: bash disasm_calls.sh <elf> <function>...
set -euo pipefail
ELF=$1; shift
arm-vita-eabi-objdump -d --no-show-raw-insn -C "$ELF" > /tmp/radical_disasm.txt
for f in "$@"; do
  echo "== $f"
  awk -v f="<$f>:" '$2==f{p=1;next} p&&/^$/{exit} p' /tmp/radical_disasm.txt | grep -E "\sbl|\sblx|ldrex|strex|\sb\s.*<" | head -40
done
