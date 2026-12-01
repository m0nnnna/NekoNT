#!/bin/sh
# A window program, 64- and 32-bit, starts, draws and takes keyboard input. No host window and no host input: notepad.exe runs on NekoNT's own
# virtual screen, keys come from an input script and the screen is dumped before and after them.
# usage: tests/gui_smoke_run.sh <ntlayer> <sysroot>
[ $# = 2 ] || { sed -n 2,4p "$0"; exit 2; }
NT=$1; ROOT=$2
one() {   # label, directory under C:\windows
d=$(mktemp -d) || exit 1
{
    echo "8000 9 1 0 0"                                   # dump the screen to fb.1
    t=9000
    for sc in 35 18 38 38 24; do                          # scancodes: h e l l o
        echo "$t 3 $sc 0 0"; echo "$((t + 60)) 3 $sc 2 0"; t=$((t + 200))
    done
    echo "13000 9 2 0 0"                                  # dump the screen to fb.2
} > "$d/type.scr"
env -u WAYLAND_DISPLAY -u DISPLAY NT_QUIET=1 NT_WATCHDOG=18 NT_WIN32K=1 NT_W32K_SESSION=1 NT_SCREEN=1024x768 \
    NT_INJECT_SCRIPT="$d/type.scr" NT_FBDUMP="$d/fb" timeout 25 "$NT" "$ROOT" "C:\\windows\\$2\\notepad.exe" > "$d/log" 2>&1
status=$?
fail=0
if grep -q '\[fatal\]' "$d/log"; then echo "FAIL crashed:"; grep -m4 '\[fatal\]\|dispatching exception' "$d/log" | cut -c1-200; fail=1; fi
if [ ! -f "$d/fb.1" ] || [ ! -f "$d/fb.2" ]; then
    echo "FAIL no screen dumps (exit $status)"; fail=1
else
    # a blinking caret changes a few dozen pixels; five typed letters and the title's modified mark change far more
    changed=$(python3 -I -c 'import sys; a, b = (open(p, "rb").read() for p in sys.argv[1:]); print(sum(a[i:i+4] != b[i:i+4] for i in range(0, len(a), 4)))' "$d/fb.1" "$d/fb.2")
    drawn=$(python3 -I -c 'import sys; a = open(sys.argv[1], "rb").read(); print(sum(a[i:i+3] == b"\xff\xff\xff" for i in range(0, len(a), 4)))' "$d/fb.1")
    [ "$drawn" -gt 100000 ] || { echo "FAIL no window drawn ($drawn white pixels)"; fail=1; }
    [ "$changed" -gt 150 ] || { echo "FAIL typing changed only $changed pixels"; fail=1; }
fi
if [ $fail = 0 ]; then echo "PASS gui smoke $1 ($drawn white pixels, $changed changed by typing)"; rm -r "$d"; else echo "$1: log and dumps in $d"; total=1; fi
}
total=0
one 64-bit system32
one 32-bit SysWOW64
exit $total
