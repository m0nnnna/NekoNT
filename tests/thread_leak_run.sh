#!/bin/sh
# Exited threads give their memory back, 64- and 32-bit: after 200 more threads have come and gone in thread_leak.exe, the process
# has no more memory, mappings, open files or reserved address space than after 20 (small slack). Threads that just return, and
# threads that make a window first. thread_exit.exe then ends threads in the less usual ways and the process must still work.
# On NekoNT's virtual screen. Needs MinGW-w64. KEEP=<dir> keeps each run's smaps and log there.
# usage: tests/thread_leak_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,5p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
# reserved address space may grow by one more of glibc's 64 MB heap areas, which appears at no fixed thread count (a thread that starts while the
# last one is still freeing on its way out gets a new one), 8 MB for a cached thread stack, and up to 4 MB of heap and small blocks besides
VSLACK_KB=$((65536 + 8192 + 4096))
src=$(cd "$(dirname "$0")" && pwd)/thread_leak.c
d=$(mktemp -d) || exit 1
s32=$(ls -d "$ROOT"/c/[Ww]indows/system32 | head -n 1)
x86_64-w64-mingw32-gcc -O1 -o "$d/thread_leak.exe" "$src" -luser32 -lgdi32 && i686-w64-mingw32-gcc -O1 -o "$d/thread_leak32.exe" "$src" -luser32 -lgdi32 || exit 1
cp "$d/thread_leak.exe" "$d/thread_leak32.exe" "$s32/" || exit 1

# program, threads, kind: sets result, maps, files, kb and vkb (reserved address space)
measure() {
    rm -f "$ROOT/c/thread_leak.txt"
    # no wrapper between the shell and ntlayer, so $! is the process to measure; NT_WATCHDOG bounds it
    env -u WAYLAND_DISPLAY -u DISPLAY NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 NT_WATCHDOG=120 \
        "$NT" "$ROOT" "C:\\windows\\system32\\$1.exe" "$2" "$3" 'C:\thread_leak.txt' > "$d/$1.$3.$2.log" 2>&1 < /dev/null &
    pid=$!
    waited=0
    while [ ! -s "$ROOT/c/thread_leak.txt" ] && [ $waited -lt 600 ] && kill -0 $pid 2>/dev/null; do sleep 0.2; waited=$((waited + 1)); done
    sleep 1
    result=$(tr -d '\r' < "$ROOT/c/thread_leak.txt" 2>/dev/null)
    maps=$(grep -c . "/proc/$pid/maps" 2>/dev/null)
    files=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)
    vkb=$(awk '$1 == "VmSize:" { print $2 }' "/proc/$pid/status" 2>/dev/null)
    kb=$(awk '$1 == "Pss:" { s += $2 } END { print s + 0 }' "/proc/$pid/smaps" 2>/dev/null)
    if [ -n "$KEEP" ]; then cp "/proc/$pid/smaps" "$KEEP/$1.$3.$2.smaps"; fi
    wait $pid
    if [ -n "$KEEP" ]; then cp "$d/$1.$3.$2.log" "$KEEP/"; fi
}

for t in thread_leak thread_leak32; do
    for kind in plain window; do
        measure $t 20 $kind; r0=$result; m0=${maps:-0}; k0=${kb:-0}; f0=$files; v0=${vkb:-0}
        measure $t 220 $kind; r1=$result; m1=${maps:-0}; k1=${kb:-0}; f1=$files; v1=${vkb:-0}
        what="after 20 threads $m0 mappings, $f0 files, $k0 kB, $((v0 / 1024)) MB reserved; after 220: $m1, $f1, $k1 kB, $((v1 / 1024)) MB"
        if [ "$r0" != "THREADS OK" ] || [ "$r1" != "THREADS OK" ]; then echo "FAIL $t $kind threads: '${r0:-no result}' / '${r1:-no result}'"; fail=1
        elif [ "$k0" = 0 ] || [ "$k1" = 0 ] || [ "$m0" = 0 ]; then echo "FAIL $t $kind: the process could not be measured"; fail=1
        elif [ $((m1 - m0)) -le 8 ] && [ $((f1 - f0)) -le 8 ] && [ $((k1 - k0)) -le 2048 ] && [ $((v1 - v0)) -le $VSLACK_KB ]; then echo "PASS $t $kind ($what)"
        else echo "FAIL $t $kind grows: $what"; fail=1; fi
    done
done
src2=$(dirname "$src")/thread_exit.c
x86_64-w64-mingw32-gcc -O1 -o "$d/thread_exit.exe" "$src2" -luser32 && i686-w64-mingw32-gcc -O1 -o "$d/thread_exit32.exe" "$src2" -luser32 && cp "$d/thread_exit.exe" "$d/thread_exit32.exe" "$s32/" || exit 1
for t in thread_exit thread_exit32; do
    rm -f "$ROOT/c/thread_leak.txt"
    env -u WAYLAND_DISPLAY -u DISPLAY NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 NT_WATCHDOG=60 \
        "$NT" "$ROOT" "C:\\windows\\system32\\$t.exe" 'C:\thread_leak.txt' > "$d/$t.log" 2>&1 < /dev/null
    rc=$?
    result=$(tr -d '\r' < "$ROOT/c/thread_leak.txt" 2>/dev/null)
    if [ "$result" = "EXIT OK" ] && [ $rc = 0 ]; then echo "PASS $t"; else echo "FAIL $t: '${result:-no result}', exit code $rc"; fail=1; fi
    if [ -n "$KEEP" ]; then cp "$d/$t.log" "$KEEP/"; fi
done
rm -f "$s32/thread_exit.exe" "$s32/thread_exit32.exe" "$s32/thread_leak.exe" "$s32/thread_leak32.exe" "$ROOT/c/thread_leak.txt"
rm -r "$d"
exit $fail
