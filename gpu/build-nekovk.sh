#!/bin/sh
# Build only the guest ICD (nekovk.dll, 64- and 32-bit), into a folder of its own: gpu/build.sh also rebuilds ntgpu and writes gpu/out.
# usage: gpu/build-nekovk.sh [outdir]      default tools/wowbench/build/nekovk
# The compiler flags are gpu/build.sh's. The sources are copied next to the freshly generated vkb_gen.h before compiling: nekovk.c includes
# it with quotes, which would otherwise pick up gpu/vkb_gen.h.
set -e
G=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$G/../tools/wowbench/build/nekovk}
mkdir -p "$OUT/x64" "$OUT/i386" "$OUT/src" "$OUT/tests" "$OUT/inc"
OUT=$(cd "$OUT" && pwd)
python3 "$G/gen_vkbridge.py" "$OUT/vkb_gen.h"
python3 "$G/gen_vkbridge.py" "$OUT/src/vkb_gen.h" "$OUT/src"   # direct calls: the struct layout check on the Windows compiler
ln -sfn /usr/include/vulkan "$OUT/inc/vulkan"; ln -sfn /usr/include/vk_video "$OUT/inc/vk_video"
"$G/vkd-layout.sh" "$OUT/src" "$OUT/inc"
cp "$G/vkd_wire.h" "$OUT/src/"
cp "$G/nekovk.c" "$G/vkb_wire.h" "$OUT/vkb_gen.h" "$OUT/src/"
x86_64-w64-mingw32-gcc -O2 -Wall -shared -static-libgcc -I"$OUT/inc" -o "$OUT/x64/nekovk.dll" "$OUT/src/nekovk.c" -lgdi32

# 32-bit (WoW64): the same i686 ReactOS SDK toolchain and flags as gpu/build.sh
CC32=/home/mino/.local/opt/rosbe/llvm/bin/clang; L=/home/mino/src/LiberNT; B=$L/output-Clang-amd64-debug/_wow64_i386
LIB32=$B/dll/opengl/mesa_gallium/mesa-source/reactos-sdk-lib; RT32=$B/i386-cxx-runtime/lib/windows/libclang_rt.builtins-i386.a
RES=$($CC32 -print-resource-dir); I32="-isystem $RES/include"
for d in $L/sdk/include/ucrt $L/sdk/include/vcruntime $L/sdk/include/crt $L/sdk/include/psdk $L/sdk/include $L/sdk/include/ddk \
         $L/sdk/include/reactos $B/sdk/include $B/sdk/include/psdk $B/sdk/include/ddk; do I32="$I32 -isystem $d"; done
CF32="--target=i686-w64-mingw32 -O2 -Wall -fms-extensions -mlong-double-64 -nostdlibinc -D_DLL -D_UCRT -D__USE_CRTIMP -D__REACTOS__ \
      -D_CRT_DECLARE_NONSTDC_NAMES=1 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 $I32 -I$OUT/inc"
LF32="-nostdlib -fuse-ld=lld -L$LIB32 -Wl,--disable-auto-import,--disable-stdcall-fixup"
LL32="$RT32 $LIB32/libucrtbase.a $LIB32/libmsvcrtex.a $LIB32/libmsvcrt.a $LIB32/libkernel32.a $LIB32/libntdll.a $LIB32/ucrtoldnames.a $RT32"
$CC32 $CF32 -shared -Wl,-entry,DllMainCRTStartup@12,--kill-at $LF32 -o "$OUT/i386/nekovk.dll" "$OUT/src/nekovk.c" -luser32 -lgdi32 $LL32

# the multithreaded bridge test (tests/vkmt.c), 64- and 32-bit, with the flags gpu/build.sh uses for vkfill and vkfill32
if [ -f "$G/../tests/vkmt.c" ]; then
  glslangValidator -V --quiet --vn vkmt_spv -o "$OUT/tests/vkmt_spv.h" "$G/../tests/vkmt.comp"
  x86_64-w64-mingw32-gcc -O2 -Wall -I"$OUT/inc" -I"$OUT/tests" -o "$OUT/tests/vkmt.exe" "$G/../tests/vkmt.c"
  $CC32 $CF32 -I"$OUT/tests" -Wl,-entry,mainCRTStartup $LF32 -o "$OUT/tests/vkmt32.exe" "$G/../tests/vkmt.c" $LL32
fi
# direct driver call tests (tests/vkd_*.c), 64-bit
for t in vkd_threads vkd_mem; do x86_64-w64-mingw32-gcc -O2 -Wall -Wno-unused-parameter -I"$OUT/inc" -o "$OUT/tests/$t.exe" "$G/../tests/$t.c"; done
x86_64-w64-mingw32-gcc -O2 -Wall -I"$OUT/inc" -o "$OUT/tests/vkd_queue.exe" "$G/../tests/vkd_queue.c" -lgdi32
x86_64-w64-mingw32-gcc -O2 -I"$OUT/inc" -o "$OUT/tests/vkpresent.exe" "$G/../tests/vkpresent.c" -lgdi32
x86_64-w64-mingw32-gcc -O2 -I"$OUT/inc" -o "$OUT/tests/vkd_child.exe" "$G/../tests/vkd_child.c"
$CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o "$OUT/tests/vkd_child32.exe" "$G/../tests/vkd_child.c" $LL32
# the performance counter test (tests/qpc.c, tests/qpc_run.sh), 64- and 32-bit
x86_64-w64-mingw32-gcc -O2 -Wall -o "$OUT/tests/qpc.exe" "$G/../tests/qpc.c"
$CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o "$OUT/tests/qpc32.exe" "$G/../tests/qpc.c" $LL32
echo "nekovk built in $OUT"
