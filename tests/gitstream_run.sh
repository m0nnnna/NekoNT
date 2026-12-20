#!/bin/sh
# An interface marshaled between two apartments of one process (the GIT, CoMarshalInterThreadInterfaceInStream) can be unmarshaled and used,
# 64- and 32-bit. Needs combase with libernt-patches 0017. Needs MinGW-w64.
# usage: tests/gitstream_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
src=$(cd "$(dirname "$0")" && pwd)/gitstream.c
d=$(mktemp -d) || exit 1
for t in gitstream gitstream32; do
    cc=x86_64-w64-mingw32-gcc; [ $t = gitstream32 ] && cc=i686-w64-mingw32-gcc
    $cc -O1 -o "$d/$t.exe" "$src" -lole32 -lshlwapi -luuid -luser32 || exit 1
    cp "$d/$t.exe" "$ROOT/c/" || exit 1
    rm -f "$ROOT/c/$t.txt"
    # the STA side needs win32k (its apartment window); headless, as tests/gui_smoke_run.sh
    env -u WAYLAND_DISPLAY -u DISPLAY NT_QUIET=1 NT_WATCHDOG=40 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 \
        timeout 60 "$NT" "$ROOT" "C:\\$t.exe" "C:\\$t.txt" > "$d/$t.log" 2>&1
    if grep -q 'GITSTREAM OK' "$ROOT/c/$t.txt" 2>/dev/null; then echo "PASS $t"
    else echo "FAIL $t: $(tr -d '\r' < "$ROOT/c/$t.txt" 2>/dev/null | tr '\n' '|')"; fail=1; fi
    rm -f "$ROOT/c/$t.txt" "$ROOT/c/$t.exe"
done
rm -r "$d"
exit $fail
