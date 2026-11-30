#!/bin/bash
# tests/gpuid.cpp in test environments of their own (never the user's), with DXVK as a game gets it.
# usage: tests/gpuid_run.sh nekont <ntlayer> [direct] | tests/gpuid_run.sh proton        (Proton-GE is the reference)
# nekoNT runs use build/testprefix with the test build of nekovk.dll (gpu/build-nekovk.sh), through the bridge or, with "direct", ntlayer-direct.
R=$(cd "$(dirname "$0")/.." && pwd)
B=$R/tools/wowbench/build
O=$B/gpuid
mkdir -p "$O"
x86_64-w64-mingw32-g++ -O2 -static -Wall -o "$O/gpuid.exe" "$R/tests/gpuid.cpp" -ldxgi -ldxguid -lsetupapi -ladvapi32 || exit 2
if [ "$1" = proton ]; then
    res=$O/proton.txt; : >"$res"
    (cd "$O" && env WINEPREFIX="$B/protonpfx" PROTONPATH="$HOME/.steam/steam/compatibilitytools.d/Proton-GE Latest" GAMEID=umu-nekobench \
        timeout 150 umu-run "$O/gpuid.exe" "Z:$(echo "$res" | tr / '\\')" >"$O/proton.log" 2>&1)
else
    bin=$(readlink -m "$2"); PFX=$B/testprefix; res=$PFX/c/res.txt; extra=()
    if [ "$3" = direct ]; then bin=$(dirname "$bin")/ntlayer-direct; extra=(NT_DIRECT=gpuid.exe); fi
    [ -x "$bin" ] || { echo "no nekoNT build at $2" >&2; exit 2; }
    : >"$res"
    cp "$O/gpuid.exe" "$PFX/c/gpuid.exe" && cp "$B/nekovk/x64/nekovk.dll" "$PFX/c/Windows/system32/nekovk.dll" || exit 2
    (cd "$B" && env NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_GPU=1 NT_DXVK=1 NT_AUDIO=none NT_WATCHDOG=60 "${extra[@]}" \
        timeout 90 "$bin" "$PFX" 'C:\gpuid.exe' 'C:\res.txt' >"$O/nekont.log" 2>&1)
fi
s=$(tr -d '\r' <"$res" | grep -a '^SUMMARY'); echo "gpuid|${s:-no result}"
tr -d '\r' <"$res" | grep -aE '^(FAIL|adapter|display|driver version|device list)'
[[ $s == *" fail=0" ]]
