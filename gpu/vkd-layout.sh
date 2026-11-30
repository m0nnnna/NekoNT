#!/bin/sh
# Direct calls pass Vulkan structs from Windows code to the Linux driver unconverted. Compare size and member offsets of every carried struct and
# union between the host compiler and the Windows compiler; any difference fails the build.
# usage: gpu/vkd-layout.sh <dir with vkd_layout_gen.c> <dir with vulkan/ and vk_video/ headers for the Windows compiler>
set -e
D=$1; INC=$2
gcc -O0 -w -o "$D/vkd_layout_gen" "$D/vkd_layout_gen.c"
"$D/vkd_layout_gen" > "$D/vkd_layout_check.c"
x86_64-w64-mingw32-gcc -fsyntax-only -w -I"$INC" "$D/vkd_layout_check.c"
echo "vkd layout: $(grep -c 'sizeof(' "$D/vkd_layout_check.c") structs and unions, $(grep -c 'offsetof(' "$D/vkd_layout_check.c") member offsets match"
