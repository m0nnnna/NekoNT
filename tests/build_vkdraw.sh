#!/bin/bash
# Build the Vulkan draw benchmark for Linux (native) and Windows (nekoNT / Proton) from tests/vkdraw.c. Output: tools/wowbench/build/vkdraw/
set -e
cd "$(dirname "$0")"
out=../tools/wowbench/build/vkdraw; mkdir -p $out
gcc -O2 -o $out/vkdraw vkdraw.c -ldl -lpthread
x86_64-w64-mingw32-gcc -O2 -static -I ../gpu/out/inc -o $out/vkdraw.exe vkdraw.c
