#!/bin/sh
# Nothing reads an ended thread's ETHREAD after it has been freed, and it does get freed, 64- and 32-bit: threads that exit in a
# crowd while win32k still holds references to them, and threads that own a window and are terminated or just return.
# NT_ETGUARD makes a freed ETHREAD inaccessible, at an address starting 0x6e000. On NekoNT's virtual screen. Needs MinGW-w64.
# usage: tests/thread_gone_run.sh <ntlayer> <sysroot>      REPEAT=<n> runs each case n times; KEEP=<dir> keeps the logs
[ $# = 2 ] || { sed -n 2,5p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/thread_gone.c
d=$(mktemp -d) || exit 1
s32=$(ls -d "$ROOT"/c/[Ww]indows/system32 | head -n 1)
x86_64-w64-mingw32-gcc -O1 -o "$d/thread_gone.exe" "$src" -luser32 -lgdi32 && i686-w64-mingw32-gcc -O1 -o "$d/thread_gone32.exe" "$src" -luser32 -lgdi32 || exit 1
cp "$d/thread_gone.exe" "$d/thread_gone32.exe" "$s32/" || exit 1

for t in thread_gone thread_gone32; do
    for scenario in crowd killed killedpump returned; do
        # threads the scenario runs; all but a few of their records must have been freed by the end
        if [ $scenario = crowd ]; then threads=300; else threads=40; fi
        rep=0
        while [ $rep -lt "${REPEAT:-1}" ]; do
            rep=$((rep + 1))
            rm -f "$ROOT/c/thread_gone.txt"
            env -u WAYLAND_DISPLAY -u DISPLAY NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 NT_WATCHDOG=90 NT_ETGUARD=1 NT_EXC32ALL=1 \
                "$NT" "$ROOT" "C:\\windows\\system32\\$t.exe" $scenario 'C:\thread_gone.txt' > "$d/log" 2>&1 < /dev/null
            rc=$?
            result=$(tr -d '\r' < "$ROOT/c/thread_gone.txt" 2>/dev/null)
            stale=$(grep -a -c 'addr=0x6e000' "$d/log")
            freed=$(grep -a -c '^\[ethread\] freed' "$d/log")
            what="exit $rc, ${result:-no result}, $stale accesses to freed records, $freed of $threads freed"
            if [ "$result" = "GONE OK" ] && [ $rc = 0 ] && [ "$stale" = 0 ] && [ "$freed" -ge $((threads - 4)) ]; then echo "PASS $t $scenario ($what)"
            else echo "FAIL $t $scenario: $what"; fail=1; fi
            if [ -n "$KEEP" ]; then cp "$d/log" "$KEEP/$t.$scenario.$rep.log"; fi
        done
    done
done
rm -f "$s32/thread_gone.exe" "$s32/thread_gone32.exe" "$ROOT/c/thread_gone.txt"
rm -r "$d"
exit $fail
