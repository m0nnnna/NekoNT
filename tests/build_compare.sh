#!/bin/bash
# The same tests under a chosen ntlayer binary, one comparable line each (run with two binaries and diff the output).
# usage: tests/build_compare.sh <ntlayer-binary> [nekovk-outdir]     ONLY="threads seh1" limits the list; BRIDGE=0 skips the GPU bridge list.
# Windows environment: tools/wowbench/build/testprefix (never the user's). Logs: tools/wowbench/build/compare-logs/<binary name>/.
R=$(cd "$(dirname "$0")/.." && pwd)
B=$R/tools/wowbench/build
BIN=$(readlink -f "$1") || exit 2
DLL=$(cd "${2:-$B/nekovk}" && pwd) || exit 2
PFX=$B/testprefix
LOG=$B/compare-logs/$(basename "$BIN")
[ -d "$PFX/c" ] || cp -a --reflink=auto "$HOME/.local/opt/nekont/share/nekont/runtime" "$PFX" || exit 2
mkdir -p "$LOG"
want() { [ -z "$ONLY" ] || [[ " $ONLY " == *" $1 "* ]]; }

# the committed executables, so that both sides run identical files
exe_of() { local f; for f in "$R/tests/w11/$1.exe" "$R/tests/$1.exe"; do [ -f "$f" ] && { echo "$f"; return; }; done; }

run() {   # name [args...]
  local name=$1; shift
  local src; src=$(exe_of "$name"); [ -n "$src" ] || { echo "$name|missing executable"; return 1; }
  rm -f "$PFX/c/$name.exe" "$PFX/c/res.txt"; cp "$src" "$PFX/c/$name.exe" || return 1
  (cd "$B" && env NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_GPU=1 NT_AUDIO=none NT_WATCHDOG=60 timeout 90 "$BIN" "$PFX" "C:\\$name.exe" "$@" >"$LOG/$name.out" 2>"$LOG/$name.err")
  RC=$?
  : >"$LOG/$name.res"; [ -f "$PFX/c/res.txt" ] && tr -d '\r' <"$PFX/c/res.txt" >"$LOG/$name.res"
  return 0
}

for t in w11_api threads fileops shellpaths hooks d2d1 gl1; do   # result file: argv[1]
  want $t || continue; run $t 'C:\res.txt' || continue
  echo "$t|rc=$RC pass=$(grep -c ' PASS ' "$LOG/$t.res") fail=$(grep -c ' FAIL ' "$LOG/$t.res") $(grep -aE ' FAIL |SUMMARY' "$LOG/$t.res" | tr '\n' ';' | sed -E 's/0x[0-9a-fA-F]+/X/g')"
done
for t in seh1 seh2 seh3 seh4; do
  want $t || continue; run $t || continue
  echo "$t|rc=$RC $(tr -d '\r' <"$LOG/$t.out" | sed -E 's/0x[0-9a-fA-F]+/X/g' | tr '\n' ';')"
done
want stkovf && run stkovf && echo "stkovf|rc=$RC $(tr -d '\r' <"$LOG/stkovf.out" | sed -nE 's/^(main|thread|fiber): (code=[^ ]+) .* ([A-Z]+)$/\1 \2 \3/p; s/^done$/done/p' | tr '\n' ';')"
for t in suspend; do
  want $t || continue; run $t || continue
  echo "$t|rc=$RC $(tr -d '\r' <"$LOG/$t.out" | grep -aE 'PASS|FAIL|SUMMARY|stkovf|suspend:' | sed -E 's/0x[0-9a-fA-F]+/X/g' | tr '\n' ';')"
done
[ "$BRIDGE" = 0 ] || NTLAYER="$BIN" "$R/tests/gpu_regress.sh" "$DLL" | sed -E 's/ privmb=[0-9]+//'   # privmb is a memory reading: it varies run to run
