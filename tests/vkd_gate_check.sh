#!/bin/bash
# The direct graphics gate keeps no copy of xmm6-xmm15: every function behind it is a Windows-style one and keeps them itself. That holds only
# while the gate's C steps, vkd_enter, vkd_leave and vkd_leave_light, cannot overwrite them: no vector instruction of their own, and no call except to the
# vkd_slow_* functions (Windows-style too, so the compiler saves the registers in them).
# usage: tests/vkd_gate_check.sh <ntlayer-direct>
[ -x "$1" ] || { echo "usage: $0 <ntlayer-direct>" >&2; exit 2; }
rc=0
for f in vkd_enter vkd_leave vkd_leave_light; do
  d=$(objdump -d --no-show-raw-insn "$1" --disassemble=$f | grep -E '^ +[0-9a-f]+:')
  [ -n "$d" ] || { echo "$f|FAIL not found"; rc=1; continue; }
  v=$(grep -cE '%[xyz]mm' <<<"$d")
  c=$(grep -E $'\t(call|jmp|j[a-z]+) ' <<<"$d" | grep -oE '<[^>+]+(\+0x[0-9a-f]+)?>' | grep -vE "^<($f(\+0x[0-9a-f]+)?|vkd_slow_[a-z_]+)>$" | sort -u | tr '\n' ' ')
  i=$(grep -cE $'\t(call|jmp) +\*' <<<"$d")
  if [ "$v" = 0 ] && [ -z "$c" ] && [ "$i" = 0 ]; then echo "$f|PASS"; else echo "$f|FAIL vector=$v indirect=$i other-targets: $c"; rc=1; fi
done
exit $rc
