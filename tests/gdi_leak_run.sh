#!/bin/sh
# Memory behind deleted bitmaps and desktop repaints is given back, 64- and 32-bit: after 30 more rounds of gdi_leak.exe, the
# process has no more section mappings, section files or memory than after 2 (small slack). The drawing must also still be right.
# On NekoNT's virtual screen. Needs MinGW-w64.
# usage: tests/gdi_leak_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,5p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/gdi_leak.c
d=$(mktemp -d) || exit 1
s32=$(ls -d "$ROOT"/c/[Ww]indows/system32 | head -n 1)
x86_64-w64-mingw32-gcc -O1 -o "$d/gdi_leak.exe" "$src" -luser32 -lgdi32 && i686-w64-mingw32-gcc -O1 -o "$d/gdi_leak32.exe" "$src" -luser32 -lgdi32 || exit 1
cp "$d/gdi_leak.exe" "$d/gdi_leak32.exe" "$s32/" || exit 1

# program, rounds: sets result, maps, files and kb
measure() {
    rm -f "$ROOT/c/gdi_leak.txt"
    # no wrapper between the shell and ntlayer, so $! is the process to measure; NT_WATCHDOG bounds it
    env -u WAYLAND_DISPLAY -u DISPLAY NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 NT_WATCHDOG=60 \
        "$NT" "$ROOT" "C:\\windows\\system32\\$1.exe" "$2" 'C:\gdi_leak.txt' > "$d/$1.$2.log" 2>&1 < /dev/null &
    pid=$!
    waited=0
    while [ ! -s "$ROOT/c/gdi_leak.txt" ] && [ $waited -lt 300 ] && kill -0 $pid 2>/dev/null; do sleep 0.2; waited=$((waited + 1)); done
    sleep 1
    result=$(tr -d '\r' < "$ROOT/c/gdi_leak.txt" 2>/dev/null)
    maps=$(grep -c 'memfd:ntsec' "/proc/$pid/maps" 2>/dev/null)
    files=$(ls -l "/proc/$pid/fd" 2>/dev/null | grep -c 'memfd:ntsec')
    kb=$(awk '$1 == "Pss:" { s += $2 } END { print s + 0 }' "/proc/$pid/smaps" 2>/dev/null)
    wait $pid
}

for t in gdi_leak gdi_leak32; do
    measure $t 2; r0=$result; m0=${maps:-0}; f0=${files:-0}; k0=${kb:-0}
    measure $t 32; r1=$result; m1=${maps:-0}; f1=${files:-0}; k1=${kb:-0}
    what="after 2 rounds $m0 mappings, $f0 files, $((k0 / 1024)) MB; after 32: $m1 mappings, $f1 files, $((k1 / 1024)) MB"
    if [ "$r0" != "GDI OK" ] || [ "$r1" != "GDI OK" ]; then echo "FAIL $t drawing: '${r0:-no result}' / '${r1:-no result}'"; fail=1
    elif [ "$k0" = 0 ] || [ "$k1" = 0 ] || [ "$m0" = 0 ]; then echo "FAIL $t: the process could not be measured"; fail=1
    elif [ $((m1 - m0)) -le 3 ] && [ $((f1 - f0)) -le 3 ] && [ $((k1 - k0)) -le 8192 ]; then echo "PASS $t ($what)"
    else echo "FAIL $t grows: $what"; fail=1; fi
done
rm -f "$s32/gdi_leak.exe" "$s32/gdi_leak32.exe" "$ROOT/c/gdi_leak.txt"
rm -r "$d"
exit $fail
