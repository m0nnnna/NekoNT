#!/bin/sh
# usage: sh tools/iob/regress.sh <ntlayer binary, absolute or relative to the repo> > out; diff tools/iob/reg.base out
cd "$(dirname "$0")/../.." || exit 1
BIN=${1:?ntlayer binary}; case $BIN in */*) ;; *) BIN=./$BIN ;; esac
OUT=${IOB_OUT:-/tmp/iob}; mkdir -p "$OUT"
for t in threads fileops npipe_xproc mutex_xproc dupflood exitwait32 reg1 regp seh1 seh2 seh3 seh4 srwcont barorder yield0 bigalloc heapseg stkovf shellpaths osver64; do
  made=0; [ -e sysroot/c/$t.exe ] || { cp tests/$t.exe sysroot/c/$t.exe; made=1; }
  NT_QUIET=1 NT_WATCHDOG=40 timeout 50 $BIN $PWD/sysroot "C:\\$t.exe" >"$OUT"/t.out 2>&1; rc=$?
  echo "$t rc=$rc lines=$(wc -l <"$OUT"/t.out) fail=$(grep -aciE 'fail' "$OUT"/t.out)"
  [ $made = 1 ] && rm -f sysroot/c/$t.exe
done
