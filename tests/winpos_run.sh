#!/bin/sh
# Screen metrics and the first window's placement, 64- and 32-bit, and that only a program that draws starts a viewer. On NekoNT's
# virtual screen with a stand-in viewer: no host window. Needs MinGW-w64.
# usage: tests/winpos_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/winpos.c
d=$(mktemp -d) || exit 1
s32=$(ls -d "$ROOT"/c/[Ww]indows/system32 | head -n 1)
x86_64-w64-mingw32-gcc -O1 -o "$d/winpos.exe" "$src" -luser32 && i686-w64-mingw32-gcc -O1 -o "$d/winpos32.exe" "$src" -luser32 || exit 1
cp "$d/winpos.exe" "$d/winpos32.exe" "$s32/" || exit 1
for t in winpos winpos32; do
    rm -f "$ROOT/c/$t.txt"
    env -u WAYLAND_DISPLAY -u DISPLAY NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 NT_WATCHDOG=20 timeout 40 \
        "$NT" "$ROOT" "C:\\windows\\system32\\$t.exe" 1024 768 "C:\\$t.txt" > "$d/$t.log" 2>&1
    if grep -q 'WINPOS OK' "$ROOT/c/$t.txt" 2>/dev/null; then echo "PASS $t"
    else echo "FAIL $t: $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
done
# the viewer: a stand-in that only records that it was started
printf '#!/bin/sh\necho started >> "%s/viewer.log"\nsleep 8\n' "$d" > "$d/ntview"
cp "$d/ntview" "$d/ntview-wl"; chmod +x "$d/ntview" "$d/ntview-wl"
for mode in nodraw draw; do
    : > "$d/viewer.log"
    env -u WAYLAND_DISPLAY -u DISPLAY NT_PRESENT=1 NT_VIEWER="$d" NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 NT_WATCHDOG=20 \
        timeout 40 "$NT" "$ROOT" "C:\\windows\\system32\\winpos.exe" 1024 768 "C:\\winpos.txt" $mode > "$d/$mode.log" 2>&1
    started=$(grep -c started "$d/viewer.log")
    if [ $mode = nodraw ]; then want=0; else want=1; fi
    if grep -q 'WINPOS OK' "$ROOT/c/winpos.txt" && [ "$started" = $want ]; then echo "PASS viewer-$mode ($started started)"
    else echo "FAIL viewer-$mode: $started viewers started, expected $want"; fail=1; fi
    rm -f "$ROOT/c/winpos.txt"
done
rm -f "$s32/winpos.exe" "$s32/winpos32.exe"
rm -r "$d"
exit $fail
