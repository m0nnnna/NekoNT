#!/bin/sh
# GPU bridge build (ours): generate the marshalling from the installed Khronos registry, build the host replayer ntgpu (next to ntlayer),
# the guest ICD nekovk.dll + its manifest, and the test program tests/vkfill.exe + tests/vkpresent.exe. mksysroot.py links gpu/out/* into system32.
set -e
cd "$(dirname "$0")"
python3 gen_vkbridge.py vkb_gen.h
gcc -O2 -Wall -o ../ntgpu ntgpu.c -lvulkan
mkdir -p out/inc
ln -sfn /usr/include/vulkan out/inc/vulkan; ln -sfn /usr/include/vk_video out/inc/vk_video   # Vulkan headers only (not the glibc tree)
x86_64-w64-mingw32-gcc -O2 -Wall -shared -static-libgcc -Iout/inc -o out/nekovk.dll nekovk.c -lgdi32
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"C:\\\\windows\\\\system32\\\\nekovk.dll","api_version":"1.3.0"}}\n' > out/nekovk_icd.json
x86_64-w64-mingw32-gcc -O2 -Iout/inc -o ../tests/vkfill.exe ../tests/vkfill.c
x86_64-w64-mingw32-gcc -O2 -Iout/inc -o ../tests/vkpresent.exe ../tests/vkpresent.c -lgdi32
echo "gpu: ntgpu, out/nekovk.dll, out/nekovk_icd.json, tests/vkfill.exe, tests/vkpresent.exe"
