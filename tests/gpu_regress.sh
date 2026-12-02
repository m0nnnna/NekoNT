#!/bin/bash
# GPU bridge regressions with a given nekovk build, in a Windows environment of their own (never the user's).
# usage: tests/gpu_regress.sh <nekovk-outdir> [NAME=VALUE ...]     prints one "name|result" line per test
#   DIRECT=1: 64-bit tests run under ntlayer-direct with direct driver calls; one that did not go direct reports NOT DIRECT. 32-bit tests stay on the bridge.
#   ONLY="vkmt vkfill" limits the list.  NTLAYER=<binary> tests another ntlayer.  Logs are kept in tools/wowbench/build/regress-logs/.
R=$(cd "$(dirname "$0")/.." && pwd)
if [ -n "$NTLAYER" ]; then   # the tests run from the build folder. A path that is not there must not fall back to the default build.
  chosen=$NTLAYER; NTLAYER=$(readlink -m "$NTLAYER")
  [ -x "$NTLAYER" ] && { [ -z "$DIRECT" ] || [ -x "$(dirname "$NTLAYER")/ntlayer-direct" ]; } || { echo "no nekoNT build at $chosen" >&2; exit 2; }
fi
B=$R/tools/wowbench/build
DLL=$(cd "$1" && pwd) || exit 2
shift
EXTRA=("$@")
PFX=$(readlink -f "${NT_TEST_PREFIX:-$B/testprefix}")   # NT_TEST_PREFIX: another environment (a copy, never the user's)
LOG=$B/regress-logs
[ -d "$PFX/c" ] || cp -a --reflink=auto "$HOME/.local/opt/nekont/share/nekont/runtime" "$PFX" || exit 2
SYS=$PFX/c/Windows/system32; WOW=$PFX/c/Windows/SysWOW64
for pair in "x64:$SYS" "i386:$WOW"; do
  rm -f "${pair#*:}/nekovk.dll"; cp "$DLL/${pair%%:*}/nekovk.dll" "${pair#*:}/nekovk.dll" || exit 2
done
mkdir -p "$LOG"

run() {   # name exe args...   -> stdout in $LOG/name.out, the result file in $LOG/name.res, stderr in $LOG/name.err
  local name=$1 exe=$2; shift 2
  local src=$DLL/tests/$exe.exe; [ -f "$src" ] || src=$R/tests/$exe.exe
  rm -f "$PFX/c/$exe.exe" "$PFX/c/res.txt"; cp "$src" "$PFX/c/$exe.exe" || return
  local dx=(); case $name in d3d*) dx=(NT_DXVK=1);; esac
  local bin=${NTLAYER:-./ntlayer} direct=()
  if [ -n "$DIRECT" ] && [[ $name != *32 ]]; then bin=./ntlayer-direct; [ -n "$NTLAYER" ] && bin=$(dirname "$NTLAYER")/ntlayer-direct; direct=(NT_DIRECT="$exe.exe"); fi
  (cd "$B" && env NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_GPU=1 NT_AUDIO=none NT_WATCHDOG=60 "${dx[@]}" "${direct[@]}" "${EXTRA[@]}" \
      timeout 90 "$bin" "$PFX" "C:\\$exe.exe" "$@" >"$LOG/$name.out" 2>"$LOG/$name.err")
  RC=$?
  : >"$LOG/$name.res"; [ -f "$PFX/c/res.txt" ] && tr -d '\r' <"$PFX/c/res.txt" >"$LOG/$name.res"
  # a direct run that quietly used the bridge must not pass for a direct one
  if [ ${#direct[@]} != 0 ] && ! grep -aq 'route: direct driver' "$LOG/$name.err"; then echo "$name|NOT DIRECT"; return 1; fi
}
want() { [ -z "$ONLY" ] || [[ " $ONLY " == *" $1 "* ]]; }
summary() { grep -ahoE 'SUMMARY .*' "$LOG/$1.res" "$LOG/$1.out" 2>/dev/null | tail -1; }

for t in d3d9 d3d9_32 d3d11 d3d12; do
  want $t || continue; run $t $t 'C:\res.txt' || continue; s=$(summary $t); echo "$t|rc=$RC ${s:-no summary}"
done
for t in vkfill vkfill32; do
  want $t || continue; run $t $t || continue; s=$(grep -aoE 'GPU OK|MISMATCH' "$LOG/$t.out" | tail -1); echo "$t|rc=$RC ${s:-no result}"
done
for t in vkpresent vkpresent32; do
  want $t || continue; run $t $t || continue; s=$(grep -aohE 'PRESENT [A-Z]+' "$LOG/$t.out" "$LOG/$t.res" | tail -1); echo "$t|rc=$RC ${s:-no result}"
done
if [ -f "$DLL/tests/vkd_threads.exe" ] && want vkd_threads; then   # through the bridge it leaves out the calls made while a worker is paused
  mode=(); [ -n "$DIRECT" ] || mode=(bridge)
  if run vkd_threads vkd_threads 'C:\res.txt' "${mode[@]}"; then
    # the test writes its result and then calls ExitProcess with a thread in a 10 s wait: time from that write to the end of the process
    exit_ms=$(( ($(date +%s%N) - $(date -r "$PFX/c/res.txt" +%s%N)) / 1000000 ))
    s=$(summary vkd_threads); slow=""; [ "$exit_ms" -lt 5000 ] || slow=" SLOW-EXIT"
    n=$(grep -ac 'did not stop within' "$LOG/vkd_threads.err"); [ "$n" = 0 ] || slow="$slow SUSPEND-TIMEOUTS=$n"
    echo "vkd_threads|rc=$RC ${s:-no summary} exit_ms=$exit_ms$slow"
  fi
fi
if [ -n "$DIRECT" ] && [ -f "$DLL/tests/vkd_threads.exe" ] && want vkd_exitrace; then
  if run vkd_exitrace vkd_threads 'C:\res.txt' exitrace; then
    exit_ms=$(( ($(date +%s%N) - $(date -r "$PFX/c/res.txt" +%s%N)) / 1000000 )); slow=""; [ "$exit_ms" -lt 5000 ] || slow=" SLOW-EXIT"
    echo "vkd_exitrace|rc=$RC $(summary vkd_exitrace) exit_ms=$exit_ms$slow"
  fi
fi
# NT_VKD_QCHECK: ntlayer-direct reports two threads inside driver calls on one queue (a queue is externally synchronized)
if [ -n "$DIRECT" ] && [ -f "$DLL/tests/vkd_queue.exe" ] && want vkd_queue; then
  EXTRA+=(NT_VKD_QCHECK=1)
  if run vkd_queue vkd_queue 'C:\res.txt'; then s=$(summary vkd_queue); n=$(grep -ac 'concurrent queue use' "$LOG/vkd_queue.err"); [ "$n" = 0 ] && n="" || n=" CONCURRENT-QUEUE-USE"; echo "vkd_queue|rc=$RC ${s:-no summary}$n"; fi
  unset 'EXTRA[-1]'
fi
if [ -n "$DIRECT" ] && [ -f "$DLL/tests/vkd_mem.exe" ] && want vkd_mem; then   # direct only: through the bridge, mapped memory is ntlayer's own
  if run vkd_mem vkd_mem 'C:\res.txt'; then s=$(summary vkd_mem); echo "vkd_mem|rc=$RC ${s:-no summary}"; fi
fi
if [ -n "$DIRECT" ] && [ -f "$DLL/tests/vkd_accel.exe" ] && want vkd_accel; then   # direct only: the bridge cannot carry VK_KHR_acceleration_structure
  if run vkd_accel vkd_accel 'C:\res.txt'; then s=$(summary vkd_accel); echo "vkd_accel|rc=$RC ${s:-no summary}"; fi
fi
if [ -f "$DLL/tests/vkmt.exe" ]; then
  for t in vkmt vkmt32; do
    want $t || continue; run $t $t 'C:\res.txt' "${VKMT_THREADS:-8}" "${VKMT_ITERS:-200}" || continue; s=$(summary $t); echo "$t|rc=$RC ${s:-no summary}"
  done
  want vkmt-churn && { run vkmt-churn vkmt 'C:\res.txt' 8 40 churn && { s=$(summary vkmt-churn); echo "vkmt-churn|rc=$RC ${s:-no summary}"; }; }
fi
exit 0
