#!/bin/sh
# GPU bridge build (ours): generate the marshalling from the installed Khronos registry, build the host replayer ntgpu (next to ntlayer),
# the guest ICD nekovk.dll (64-bit in out/, 32-bit WoW64 in out32/) + its manifest. mksysroot.py links them into system32 and SysWOW64.
# NEKONT_TESTS=1 also builds the Windows test programs into tests/ (build.sh --tests).
set -e
cd "$(dirname "$0")"
python3 gen_vkbridge.py vkb_gen.h
gcc -O2 -g -rdynamic -Wall -o ../ntgpu ntgpu.c -lvulkan -lpthread
mkdir -p out/inc
ln -sfn /usr/include/vulkan out/inc/vulkan; ln -sfn /usr/include/vk_video out/inc/vk_video   # Vulkan headers only (not the glibc tree)
x86_64-w64-mingw32-gcc -O2 -Wall -shared -static-libgcc -Iout/inc -o out/nekovk.dll nekovk.c -lgdi32
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"C:\\\\windows\\\\system32\\\\nekovk.dll","api_version":"1.3.0"}}\n' > out/nekovk_icd.json
# 32-bit (WoW64) ICD: the same source with i686 MinGW-w64. --kill-at: the loader looks the exports up by their undecorated names.
# (Its int/pointer cast warnings are the driver's own surface and swapchain pointers kept in 64-bit handles and taken back out.)
CC32=i686-w64-mingw32-gcc
mkdir -p out32
$CC32 -O2 -Wall -shared -static-libgcc -Wl,--kill-at -Iout/inc -o out32/nekovk.dll nekovk.c -lgdi32 -luser32
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"C:\\\\windows\\\\SysWOW64\\\\nekovk.dll","api_version":"1.3.0"}}\n' > out32/nekovk_icd.json
echo "gpu: ntgpu, out/nekovk.dll, out32/nekovk.dll and their manifests"
[ "${NEKONT_TESTS:-}" = 1 ] || exit 0

x86_64-w64-mingw32-gcc -O2 -Iout/inc -o ../tests/vkfill.exe ../tests/vkfill.c
x86_64-w64-mingw32-gcc -O2 -Iout/inc -o ../tests/vkpresent.exe ../tests/vkpresent.c -lgdi32
x86_64-w64-mingw32-gcc -O2 -o ../tests/wasapi.exe ../tests/wasapi.c -lole32   # WASAPI render test (not GPU; lives here for the shared 32-bit toolchain)
x86_64-w64-mingw32-gcc -O2 -o ../tests/wsaev.exe ../tests/wsaev.c -lws2_32   # WSAEventSelect connect test (not GPU, same reason)
x86_64-w64-mingw32-gcc -O2 -o ../tests/connto.exe ../tests/connto.c -lws2_32   # connect to an unreachable host: select / wininet timeouts
x86_64-w64-mingw32-gcc -O1 -mwindows -o ../tests/mlook.exe ../tests/mlook.c -luser32 -lgdi32   # mouse-look test, run with NT_INJECT_SCRIPT=tests/mlook.scr (not GPU, same reason)
x86_64-w64-mingw32-gcc -O2 -o ../tests/d3dheavy.exe ../tests/d3dheavy.c -luser32 -lgdi32   # synthetic heavy D3D9 scene (bridge throughput under DXVK)
x86_64-w64-mingw32-gcc -O1 -mwindows -o ../tests/modes.exe ../tests/modes.c -luser32 -lgdi32 -ld3d9   # display modes: EnumDisplaySettings / D3D9 adapter modes / ChangeDisplaySettings round trip -> C:\modes.txt
x86_64-w64-mingw32-gcc -O2 -mwindows -o ../tests/d3d9.exe ../tests/w11/d3d9.c -luser32 -lgdi32 -ld3d9   # D3D9 basics (tests/gpu_regress.sh)
x86_64-w64-mingw32-gcc -O2 -mwindows -o ../tests/d3d11.exe ../tests/w11/d3d11.c -luser32 -lgdi32 -ld3d11 -ldxgi -luuid -ldxguid   # D3D11 under DXVK
x86_64-w64-mingw32-g++ -O2 -static -mwindows -o ../tests/d3d12.exe ../tests/w11/d3d12.cpp -luser32 -lgdi32   # D3D12 under vkd3d-proton: render, readback, swapchain -> argv[1]
# the 32-bit (WoW64) builds of the tests, same sources
$CC32 -O2 -Wall -Iout/inc -o ../tests/vkfill32.exe ../tests/vkfill.c
$CC32 -O2 -Wall -Iout/inc -o ../tests/vkpresent32.exe ../tests/vkpresent.c -lgdi32
$CC32 -O2 -mwindows -o ../tests/d3d9_32.exe ../tests/w11/d3d9.c -luser32 -lgdi32 -ld3d9
$CC32 -O2 -o ../tests/d3dheavy32.exe ../tests/d3dheavy.c -luser32 -lgdi32
$CC32 -O2 -o ../tests/wasapi32.exe ../tests/wasapi.c -lole32
$CC32 -O2 -o ../tests/wsaev32.exe ../tests/wsaev.c -lws2_32
$CC32 -O2 -o ../tests/connto32.exe ../tests/connto.c -lws2_32
echo "gpu: test programs in tests/"
