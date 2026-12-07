#!/bin/sh
# Session lifecycle: (1) the process that brought win32k up exits while a second one is running; (2) a second process exits while the first one goes
# on; (3) the process holding win32k's raw input thread exits and the one taking over must start its own, 64-bit and WoW64. Needs MinGW-w64.
# usage: tests/xlife_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/xlife.c
d=$(mktemp -d) || exit 1
x86_64-w64-mingw32-gcc -O1 -o "$d/xlife.exe" "$src" -luser32 || exit 1
cp "$d/xlife.exe" "$ROOT/c/xlife.exe" || exit 1
rm -f "$ROOT"/c/xlife_*.txt
run() { NT_WINLOG=1 NT_SESSION=1 NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_WATCHDOG=60 timeout 80 "$NT" "$ROOT" "$@" > "$d/run.log" 2>&1; sleep 6; }
run 'C:\xlife.exe'
if grep -q 'B OK' "$ROOT/c/xlife_b.txt" 2>/dev/null; then echo "PASS xlife second process after the first one exited"; else echo "FAIL xlife second process after the first one exited: $(tr -d '\r' < "$ROOT/c/xlife_b.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
if grep -q 'presenting the session from here' "$d/run.log"; then echo "PASS xlife presenter handover"; else echo "FAIL xlife presenter handover"; fail=1; fi
if sed -n '/presenting the session from here/,$p' "$d/run.log" | grep -q "'lifeLeader'"; then echo "FAIL xlife exited process's window is gone"; fail=1; else echo "PASS xlife exited process's window is gone"; fi
run 'C:\xlife.exe' A
if grep -q 'A OK' "$ROOT/c/xlife_a.txt" 2>/dev/null; then echo "PASS xlife first process after a second one exited"; else echo "FAIL xlife first process after a second one exited: $(tr -d '\r' < "$ROOT/c/xlife_a.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
run 'C:\xlife.exe' K
if grep -q 'K OK' "$ROOT/c/xlife_k.txt" 2>/dev/null; then echo "PASS xlife killed process's window is removed"; else echo "FAIL xlife killed process's window is removed: $(tr -d '\r' < "$ROOT/c/xlife_k.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
run 'C:\xlife.exe' S
if grep -q 'S OK' "$ROOT/c/xlife_s.txt" 2>/dev/null; then echo "PASS xlife killing busy processes"; else echo "FAIL xlife killing busy processes: $(tr -d '\r' < "$ROOT/c/xlife_s.txt" 2>/dev/null | tail -2 | tr '\n' '|')"; fail=1; fi
# a process killed inside its own win32k exit callout (TerminateProcess on an exiting CEF process): the presenter must not run that callout again
NT_TEST_KILL_IN_EXIT=1 run 'C:\xlife.exe' X
if grep -q 'X OK' "$ROOT/c/xlife_x.txt" 2>/dev/null && grep -q 'not running its process callout again' "$d/run.log" && ! grep -q '^\[fatal\]' "$d/run.log"; then echo "PASS xlife process killed in its exit callout"; else echo "FAIL xlife process killed in its exit callout: $(tr -d '\r' < "$ROOT/c/xlife_x.txt" 2>/dev/null | tr '\n' '|') $(grep -m1 '^\[fatal\]' "$d/run.log")"; fail=1; fi
# ... and when cleaning up after it does fail (the callout run again anyway), the presenter lives on
rm -f "$ROOT/c/xlife_x.txt"
NT_TEST_KILL_IN_EXIT=1 NT_TEST_REAP_NOSKIP=1 run 'C:\xlife.exe' X
if grep -q 'X OK' "$ROOT/c/xlife_x.txt" 2>/dev/null; then echo "PASS xlife presenter survives a failed cleanup ($(grep -c 'cleaning up after process .* failed' "$d/run.log") failed)"; else echo "FAIL xlife presenter survives a failed cleanup: $(tr -d '\r' < "$ROOT/c/xlife_x.txt" 2>/dev/null | tr '\n' '|') $(grep -m1 '^\[fatal\]' "$d/run.log")"; fail=1; fi
# input injected into whichever process presents (times count from its own first poll): Q presents by then
printf '5000 1 300 250 0\n5300 1 400 300 0\n5600 3 30 0 0\n5700 3 30 2 0\n6000 1 500 350 0\n6300 3 30 0 0\n6400 3 30 2 0\n' > "$d/inj.txt"
NT_INJECT_SCRIPT="$d/inj.txt" run 'C:\xlife.exe' R
i=0; while [ ! -f "$ROOT/c/xlife_q.txt" ] && [ $i -lt 20 ]; do sleep 1; i=$((i + 1)); done
if grep -q 'Q OK' "$ROOT/c/xlife_q.txt" 2>/dev/null; then echo "PASS xlife raw input after the presenter exited"; else echo "FAIL xlife raw input after the presenter exited: $(tr -d '\r' < "$ROOT/c/xlife_q.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
if grep -q 'raw input thread running' "$d/run.log"; then echo "PASS xlife raw input thread restarted"; else echo "FAIL xlife raw input thread restarted: $(grep 'raw input' "$d/run.log" | tail -1)"; fail=1; fi
# the same with a 32-bit (WoW64) process taking over, as Battle.net.exe does from its launcher: its raw input thread too is win32k's own
if [ -d "$ROOT/c/Windows/SysWOW64" ] && i686-w64-mingw32-gcc -O1 -o "$d/xlife32.exe" "$src" -luser32 2>/dev/null && cp "$d/xlife32.exe" "$ROOT/c/xlife32.exe"; then
    rm -f "$ROOT"/c/xlife_*.txt
    NT_INJECT_SCRIPT="$d/inj.txt" run 'C:\xlife.exe' R3
    i=0; while [ ! -f "$ROOT/c/xlife_q.txt" ] && [ $i -lt 20 ]; do sleep 1; i=$((i + 1)); done
    if grep -q 'Q OK' "$ROOT/c/xlife_q.txt" 2>/dev/null; then echo "PASS xlife raw input after the presenter exited, WoW64 survivor"; else echo "FAIL xlife raw input after the presenter exited, WoW64 survivor: $(tr -d '\r' < "$ROOT/c/xlife_q.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
    if grep -q 'raw input thread running' "$d/run.log"; then echo "PASS xlife raw input thread restarted, WoW64 survivor"; else echo "FAIL xlife raw input thread restarted, WoW64 survivor: $(grep 'raw input' "$d/run.log" | tail -1)"; fail=1; fi
else echo "SKIP xlife WoW64 survivor (needs i686-w64-mingw32-gcc and C:\Windows\SysWOW64)"; fi
rm -f "$ROOT"/c/xlife_*.txt "$ROOT/c/xlife.exe" "$ROOT/c/xlife32.exe"
rm -r "$d"
exit $fail
