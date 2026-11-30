#!/bin/bash
# The performance counter tests (tests/qpc.c), in a Windows environment of their own (never the user's), with the in-memory shortcut off.
# usage: tests/qpc_run.sh <ntlayer> <ntdll.dll> [case ...]     prints "case|PASS" or "case|FAIL ..." per case; logs in build/qpc-logs/
# cases: cost order two rate rate32 match stale switch off load
R=$(cd "$(dirname "$0")/.." && pwd)
B=$R/tools/wowbench/build
BIN=$(readlink -f "$1") && NTDLL=$(readlink -f "$2") && [ -x "$BIN" ] && [ -f "$NTDLL" ] || { echo "usage: $0 <ntlayer> <ntdll.dll> [case ...]" >&2; exit 2; }
shift 2
CASES=${*:-cost order two rate rate32 match stale switch off load}
PFX=$(readlink -f "${NT_TEST_PREFIX:-$B/qpcprefix}")   # NT_TEST_PREFIX: another environment (a copy, never the user's)
LOG=$B/qpc-logs
mkdir -p "$LOG"
[ -d "$PFX/c" ] || cp -a --reflink=auto "$HOME/.local/opt/nekont/share/nekont/runtime" "$PFX" || exit 2
rm -f "$PFX/c/Windows/system32/ntdll.dll"; cp "$NTDLL" "$PFX/c/Windows/system32/ntdll.dll" || exit 2
for e in qpc qpc32; do rm -f "$PFX/c/$e.exe"; cp "$B/nekovk/tests/$e.exe" "$PFX/c/$e.exe" || exit 2; done
RC_ALL=0

guest() {   # name binary exe mode seconds [NAME=VALUE ...]
    local name=$1 bin=$2 exe=$3 mode=$4 secs=$5; shift 5
    rm -f "$PFX/c/res.txt"
    (cd "$(dirname "$bin")" && env NT_QUIET=1 NT_NODIRECT=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_AUDIO=none NT_WATCHDOG=150 "$@" \
        timeout 160 "$bin" "$PFX" "C:\\$exe.exe" 'C:\res.txt' "$mode" "$secs" >"$LOG/$name.out" 2>"$LOG/$name.err")
    RC=$?
    : >"$LOG/$name.res"; [ -f "$PFX/c/res.txt" ] && tr -d '\r' <"$PFX/c/res.txt" >"$LOG/$name.res"
}
verdict() {   # name [extra-problem]
    local name=$1 why=$2 s
    s=$(grep -a '^SUMMARY' "$LOG/$name.res" | tail -1)
    [[ $s == *" fail=0" && $RC == 0 ]] || why="$why rc=$RC ${s:-no summary}"
    local info; info=$(grep -aE '^(ns_per_call|backwards|worst_backward_ns|ratio|reads|suspends) ' "$LOG/$name.res" | tr '\n' ' ')
    if [ -z "$why" ]; then echo "$name|PASS $info"; else echo "$name|FAIL $why $info"; RC_ALL=1; fi
}
said() { grep -aq "$2" "$LOG/$1.err" "$LOG/$1.out"; }

for c in $CASES; do
    why=""
    case $c in
    cost)  guest cost "$BIN" qpc cost 0 ;;
    order) guest order "$BIN" qpc order 60 ;;
    two)   guest two "$BIN" qpc two 0 ;;
    rate)  guest rate "$BIN" qpc rate 0 ;;
    rate32) guest rate32 "${BIN%-direct}" qpc32 rate 0 ;;   # 32-bit programs run on the static build
    match) guest match "$BIN" qpc rate 0 NT_QPCCHECK=1
           # skip the first second's line; every later one under 2000 ns, and enough of them to mean something
           why=$(cat "$LOG/match.err" "$LOG/match.out" | grep -ao 'max_err_ns=[0-9]*' | cut -d= -f2 | awk 'NR>1{n++; if($1>m)m=$1} END{if(n<5) print "only", n+0, "error lines"; else if(m>=2000) print "max_err_ns", m}')
           echo "match: largest difference from the Linux clock after the first second: $(cat "$LOG/match.err" "$LOG/match.out" | grep -ao 'max_err_ns=[0-9]*' | cut -d= -f2 | tail -n +2 | sort -n | tail -1) ns" ;;
    stale) guest stale "$BIN" qpc order 5 NT_QPC_TEST_PAUSE=2000:1000
           said stale '\[qpc\] test pause' || why="the updater was never paused" ;;
    switch)
           echo tsc >"$PFX/clocksource"
           ( sleep 4; echo hpet >"$PFX/clocksource"; sleep 3; echo tsc >"$PFX/clocksource" ) &
           guest switch "$BIN" qpc order 10 "NT_QPC_CLOCKSOURCE_FILE=$PFX/clocksource"
           wait
           said switch 'user-mode timer off: clock source' || why="never turned off"
           [ "$(grep -ah 'user-mode timer on' "$LOG/switch.err" "$LOG/switch.out" | wc -l)" -ge 2 ] || why="$why did not turn back on" ;;
    off)   guest off "$BIN" qpc rate 0 NT_NOUSERQPC=1
           said off 'user-mode timer on' && why="turned on despite NT_NOUSERQPC" ;;
    load)  pids=(); for ((i = 0; i < $(nproc); i++)); do timeout 60 sh -c 'while :; do :; done' & pids+=($!); done
           guest load "$BIN" qpc order 20
           kill "${pids[@]}" 2>/dev/null; wait 2>/dev/null ;;
    *) echo "unknown case $c" >&2; exit 2 ;;
    esac
    verdict "$c" "$why"
done
exit $RC_ALL
