#!/bin/sh
# Build nekoNT into a folder of its own: ntlayer (static, as today), ntlayer-direct (the same sources, dynamically linked, -DNT_VKD) and ntgpu.
# usage: tools/wowbench/build-nekont.sh [outdir]      default tools/wowbench/build
# Never writes the repository's own ntlayer / ntgpu / gpu/out. The installed nekoNT is not touched.
set -e
R=$(cd "$(dirname "$0")/../.." && pwd)
O=${1:-$R/tools/wowbench/build}
mkdir -p "$O/ntgpu-src/inc"
O=$(cd "$O" && pwd)
cd "$R"
"$R/third_party/libernt-cmlib/build.sh" "$O/cmlib.o"
# direct driver calls: generated functions for ntlayer-direct, and the check that the structs they pass have one layout on both sides
mkdir -p "$O/vkd" "$O/inc"
ln -sfn /usr/include/vulkan "$O/inc/vulkan"; ln -sfn /usr/include/vk_video "$O/inc/vk_video"
rm -f "$O/vkd/vkd_layout_gen.c" "$O/vkd/vkd_gen.h"
python3 gpu/gen_vkbridge.py "$O/vkd/vkb_gen.h" "$O/vkd"
gpu/vkd-layout.sh "$O/vkd" "$O/inc"
# ntgpu from copies of its sources beside a fresh vkb_gen.h (as gpu/build-nekovk.sh does), with gpu/build.sh's flags
python3 gpu/gen_vkbridge.py "$O/ntgpu-src/vkb_gen.h"
cp gpu/ntgpu.c gpu/vkb_wire.h "$O/ntgpu-src/"
for f in gpu/vk_dmabuf.inc; do [ -f "$f" ] && cp "$f" "$O/ntgpu-src/"; done
gcc -O2 -g -rdynamic -Wall -o "$O/ntgpu.tmp" "$O/ntgpu-src/ntgpu.c" -lvulkan -lpthread
mv "$O/ntgpu.tmp" "$O/ntgpu"
# the binaries are written under a new name and renamed: a running one keeps its file
gcc -O1 -g -w -static -no-pie -Wl,-Ttext-segment=0x7b000000 -o "$O/ntlayer.tmp" ntlayer.c "$O/cmlib.o"
mv "$O/ntlayer.tmp" "$O/ntlayer"
gcc -O1 -g -w -no-pie -Wl,-Ttext-segment=0x7b000000 -rdynamic -DNT_VKD -Igpu -I"$O/vkd" -o "$O/ntlayer-direct.tmp" ntlayer.c "$O/cmlib.o" -ldl -lpthread
tests/vkd_gate_check.sh "$O/ntlayer-direct.tmp"   # the gate saves no xmm6-xmm15, so vkd_enter and vkd_leave must not touch them
mv "$O/ntlayer-direct.tmp" "$O/ntlayer-direct"
echo "built in $O: ntlayer, ntlayer-direct, ntgpu"
