#!/bin/bash
# tests/affinity.c, 64- and 32-bit, in test environments of their own (never the user's).
# usage: tests/affinity_run.sh nekont <ntlayer> | tests/affinity_run.sh proton        (Proton-GE is the reference)
R=$(cd "$(dirname "$0")/.." && pwd)
B=$R/tools/wowbench/build
O=$B/affinity
mkdir -p "$O"
x86_64-w64-mingw32-gcc -O2 -Wall -o "$O/affinity.exe" "$R/tests/affinity.c" || exit 2
# 32-bit: the i686 ReactOS toolchain, with gpu/build-nekovk.sh's flags
CC32=$HOME/.local/opt/rosbe/llvm/bin/clang; L=$HOME/src/LiberNT; W=$L/output-Clang-amd64-debug/_wow64_i386
LIB32=$W/dll/opengl/mesa_gallium/mesa-source/reactos-sdk-lib; RT32=$W/i386-cxx-runtime/lib/windows/libclang_rt.builtins-i386.a
I32="-isystem $($CC32 -print-resource-dir)/include"
for d in $L/sdk/include/ucrt $L/sdk/include/vcruntime $L/sdk/include/crt $L/sdk/include/psdk $L/sdk/include $L/sdk/include/ddk \
         $L/sdk/include/reactos $W/sdk/include $W/sdk/include/psdk $W/sdk/include/ddk; do I32="$I32 -isystem $d"; done
$CC32 --target=i686-w64-mingw32 -O2 -Wall -fms-extensions -mlong-double-64 -nostdlibinc -D_DLL -D_UCRT -D__USE_CRTIMP -D__REACTOS__ \
    -D_CRT_DECLARE_NONSTDC_NAMES=1 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 $I32 -Wl,-entry,mainCRTStartup -nostdlib -fuse-ld=lld -L$LIB32 \
    -Wl,--disable-auto-import,--disable-stdcall-fixup -o "$O/affinity32.exe" "$R/tests/affinity.c" \
    $RT32 $LIB32/libucrtbase.a $LIB32/libmsvcrtex.a $LIB32/libmsvcrt.a $LIB32/libkernel32.a $LIB32/libntdll.a $LIB32/ucrtoldnames.a $RT32 || exit 2
rc=0
for e in affinity affinity32; do
    if [ "$1" = proton ]; then
        res=$O/proton-$e.txt; : >"$res"
        (cd "$O" && env WINEPREFIX="$B/protonpfx" PROTONPATH="$HOME/.steam/steam/compatibilitytools.d/Proton-GE Latest" GAMEID=umu-nekobench \
            timeout 120 umu-run "$O/$e.exe" "Z:$(echo "$res" | tr / '\\')" >"$O/proton-$e.log" 2>&1)
    else
        bin=$(readlink -f "$2"); PFX=$(readlink -f "${NT_TEST_PREFIX:-$B/qpcprefix}"); res=$PFX/c/res.txt; : >"$res"
        cp "$O/$e.exe" "$PFX/c/$e.exe" || exit 2
        (cd "$(dirname "$bin")" && env NT_QUIET=1 NT_WIN32K=1 NT_W32K_SESSION=1 NT_AUDIO=none NT_WATCHDOG=60 \
            timeout 90 "$bin" "$PFX" "C:\\$e.exe" 'C:\res.txt' >"$O/nekont-$e.log" 2>&1)
    fi
    s=$(tr -d '\r' <"$res" | grep -a '^SUMMARY'); echo "$e|${s:-no result}"
    tr -d '\r' <"$res" | grep -aE '^(FAIL|processors)'
    [[ $s == *" fail=0" ]] || rc=1
done
exit $rc
