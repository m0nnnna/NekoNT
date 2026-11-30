#!/bin/sh
# Test for gpu/build.sh with the real MinGW-w64 compilers, run on a copy of the sources: both drivers are built, test programs only
# with NEKONT_TESTS=1, and a failing 32-bit compile fails the script.
cd "$(dirname "$0")/.." || exit 1
R=$(pwd)
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
fails=0
ok()  { echo "PASS $1"; }
bad() { echo "FAIL $1"; grep -v 'warning\|note:\|^ ' "$T/log" 2>/dev/null | tail -6 | sed 's/^/    /'; fails=1; }

C="$T/copy of repo"
mkdir -p "$C/gpu" "$C/tests/w11"
cp "$R"/gpu/*.c "$R"/gpu/*.h "$R"/gpu/*.inc "$R"/gpu/*.py "$R"/gpu/*.sh "$C/gpu/" 2>/dev/null
rm -f "$C/gpu/vkb_gen.h"
cp "$R"/tests/*.c "$R"/tests/*.cpp "$R"/tests/*.comp "$C/tests/"
cp "$R"/tests/w11/*.c "$R"/tests/w11/*.cpp "$C/tests/w11/"
build() { sh "$C/gpu/build.sh" > "$T/log" 2>&1; }
exports() { "$1-objdump" -p "$2" | awk '/\[Ordinal\/Name Pointer\] Table/ { f = 1; getline; next } f && NF == 0 { exit } f { print $NF }' | sort; }

if build && [ -x "$C/ntgpu" ] && [ -s "$C/gpu/out/nekovk.dll" ] && [ -s "$C/gpu/out32/nekovk.dll" ] &&
   grep -q 'SysWOW64' "$C/gpu/out32/nekovk_icd.json" && grep -q 'system32' "$C/gpu/out/nekovk_icd.json"; then ok both-drivers-built; else bad both-drivers-built; fi
if [ -z "$(ls "$C/tests"/*.exe 2>/dev/null)" ]; then ok no-test-programs-by-default; else bad no-test-programs-by-default; fi
if i686-w64-mingw32-objdump -f "$C/gpu/out32/nekovk.dll" 2>/dev/null | grep -q 'pei-i386'; then ok driver32-is-32-bit; else bad driver32-is-32-bit; fi
exports i686-w64-mingw32 "$C/gpu/out32/nekovk.dll" > "$T/e32" 2>/dev/null
exports x86_64-w64-mingw32 "$C/gpu/out/nekovk.dll" > "$T/e64" 2>/dev/null
if [ -s "$T/e32" ] && cmp -s "$T/e32" "$T/e64" && ! grep -q '@' "$T/e32"; then ok exports-match-undecorated; else bad exports-match-undecorated; fi

# the C++ D3D12 test needs g++-mingw-w64 (check-deps.sh --tests asks for it); without it, a stand-in lets the rest be checked
mkdir "$T/bin"
if ! command -v x86_64-w64-mingw32-g++ >/dev/null; then
    printf '#!/bin/sh\nexit 0\n' > "$T/bin/x86_64-w64-mingw32-g++"; chmod +x "$T/bin/x86_64-w64-mingw32-g++"
    echo "note: no x86_64-w64-mingw32-g++: tests/d3d12.exe is not checked"
fi
if (PATH="$T/bin:$PATH" NEKONT_TESTS=1 sh "$C/gpu/build.sh") > "$T/log" 2>&1; then
    missing=
    for e in vkfill vkpresent wasapi wsaev connto d3dheavy vkfill32 vkpresent32 d3d9_32 d3dheavy32 wasapi32 wsaev32 connto32 mlook modes; do
        [ -s "$C/tests/$e.exe" ] || missing="$missing $e"
    done
    if [ -z "$missing" ]; then ok test-programs-on-request; else echo "missing:$missing" >> "$T/log"; bad test-programs-on-request; fi
else bad test-programs-on-request; fi

printf '#!/bin/sh\necho "stand-in: compile failed" >&2\nexit 1\n' > "$T/bin/i686-w64-mingw32-gcc"; chmod +x "$T/bin/i686-w64-mingw32-gcc"
if ! (PATH="$T/bin:$PATH" sh "$C/gpu/build.sh") > "$T/log" 2>&1; then ok failing-32-bit-compile-fails-build; else bad failing-32-bit-compile-fails-build; fi

exit $fails
