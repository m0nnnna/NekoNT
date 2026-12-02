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

# 32-bit (WoW64): i686 MinGW-w64, with gpu/build.sh's flags
CC32=i686-w64-mingw32-gcc
$CC32 -O2 -Wall -shared -static-libgcc -Wl,--kill-at -I"$OUT/inc" -o "$OUT/i386/nekovk.dll" "$OUT/src/nekovk.c" -lgdi32 -luser32

# the multithreaded bridge test (tests/vkmt.c), 64- and 32-bit, with the flags gpu/build.sh uses for vkfill and vkfill32
if [ -f "$G/../tests/vkmt.c" ]; then
  glslangValidator -V --quiet --vn vkmt_spv -o "$OUT/tests/vkmt_spv.h" "$G/../tests/vkmt.comp"
  x86_64-w64-mingw32-gcc -O2 -Wall -I"$OUT/inc" -I"$OUT/tests" -o "$OUT/tests/vkmt.exe" "$G/../tests/vkmt.c"
  $CC32 -O2 -Wall -I"$OUT/inc" -I"$OUT/tests" -o "$OUT/tests/vkmt32.exe" "$G/../tests/vkmt.c"
fi
# direct driver call tests (tests/vkd_*.c), 64-bit
for t in vkd_threads vkd_mem; do x86_64-w64-mingw32-gcc -O2 -Wall -Wno-unused-parameter -I"$OUT/inc" -o "$OUT/tests/$t.exe" "$G/../tests/$t.c"; done
x86_64-w64-mingw32-gcc -O2 -Wall -I"$OUT/inc" -o "$OUT/tests/vkd_queue.exe" "$G/../tests/vkd_queue.c" -lgdi32
x86_64-w64-mingw32-gcc -O2 -Wall -Wno-unused-parameter -I"$OUT/inc" -o "$OUT/tests/vkd_accel.exe" "$G/../tests/vkd_accel.c"
x86_64-w64-mingw32-gcc -O2 -I"$OUT/inc" -o "$OUT/tests/vkpresent.exe" "$G/../tests/vkpresent.c" -lgdi32
x86_64-w64-mingw32-gcc -O2 -I"$OUT/inc" -o "$OUT/tests/vkd_child.exe" "$G/../tests/vkd_child.c"
$CC32 -O2 -I"$OUT/inc" -o "$OUT/tests/vkd_child32.exe" "$G/../tests/vkd_child.c"
# the performance counter test (tests/qpc.c, tests/qpc_run.sh), 64- and 32-bit
x86_64-w64-mingw32-gcc -O2 -Wall -o "$OUT/tests/qpc.exe" "$G/../tests/qpc.c"
$CC32 -O2 -Wall -o "$OUT/tests/qpc32.exe" "$G/../tests/qpc.c"
echo "nekovk built in $OUT"
