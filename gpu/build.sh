#!/bin/sh
# GPU bridge build (ours): generate the marshalling from the installed Khronos registry, build the host replayer ntgpu (next to ntlayer),
# the guest ICD nekovk.dll + its manifest, and the test program tests/vkfill.exe + tests/vkpresent.exe. mksysroot.py links gpu/out/* into system32.
set -e
cd "$(dirname "$0")"
python3 gen_vkbridge.py vkb_gen.h
gcc -O2 -g -rdynamic -Wall -o ../ntgpu ntgpu.c -lvulkan -lpthread
mkdir -p out/inc
ln -sfn /usr/include/vulkan out/inc/vulkan; ln -sfn /usr/include/vk_video out/inc/vk_video   # Vulkan headers only (not the glibc tree)
x86_64-w64-mingw32-gcc -O2 -Wall -shared -static-libgcc -Iout/inc -o out/nekovk.dll nekovk.c -lgdi32
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"C:\\\\windows\\\\system32\\\\nekovk.dll","api_version":"1.3.0"}}\n' > out/nekovk_icd.json
x86_64-w64-mingw32-gcc -O2 -Iout/inc -o ../tests/vkfill.exe ../tests/vkfill.c
x86_64-w64-mingw32-gcc -O2 -Iout/inc -o ../tests/vkpresent.exe ../tests/vkpresent.c -lgdi32
x86_64-w64-mingw32-gcc -O2 -o ../tests/wasapi.exe ../tests/wasapi.c -lole32   # WASAPI render test (not GPU; lives here for the shared 32-bit toolchain)
x86_64-w64-mingw32-gcc -O2 -o ../tests/wsaev.exe ../tests/wsaev.c -lws2_32   # WSAEventSelect connect test (not GPU, same reason)
x86_64-w64-mingw32-gcc -O2 -o ../tests/connto.exe ../tests/connto.c -lws2_32   # connect to an unreachable host: select / wininet timeouts
x86_64-w64-mingw32-gcc -O1 -mwindows -o ../tests/mlook.exe ../tests/mlook.c -luser32 -lgdi32   # mouse-look test, run with NT_INJECT_SCRIPT=tests/mlook.scr (not GPU, same reason)
x86_64-w64-mingw32-gcc -O2 -o ../tests/d3dheavy.exe ../tests/d3dheavy.c -luser32 -lgdi32   # synthetic heavy D3D9 scene (bridge throughput under DXVK)
x86_64-w64-mingw32-gcc -O1 -mwindows -o ../tests/modes.exe ../tests/modes.c -luser32 -lgdi32 -ld3d9   # display modes: EnumDisplaySettings / D3D9 adapter modes / ChangeDisplaySettings round trip -> C:\modes.txt
x86_64-w64-mingw32-g++ -O2 -static -mwindows -o ../tests/d3d12.exe ../tests/w11/d3d12.cpp -luser32 -lgdi32   # D3D12 under vkd3d-proton: render, readback, swapchain -> argv[1]
# 32-bit (WoW64) ICD + tests: same sources, LiberNT's i686 ReactOS SDK toolchain (rosbe clang, flags from LiberNT
# submodules/reactos-sdk-flags.cmake, as payloads/mesa32/build-mesa.sh); no i686 mingw gcc on this host. Output out32/ -> SysWOW64.
CC32=/home/mino/.local/opt/rosbe/llvm/bin/clang; L=/home/mino/src/LiberNT; B=$L/output-Clang-amd64-debug/_wow64_i386
LIB32=$B/dll/opengl/mesa_gallium/mesa-source/reactos-sdk-lib; RT32=$B/i386-cxx-runtime/lib/windows/libclang_rt.builtins-i386.a
if [ -x $CC32 ] && [ -d $LIB32 ]; then
  RES=$($CC32 -print-resource-dir); I32="-isystem $RES/include"
  for d in $L/sdk/include/ucrt $L/sdk/include/vcruntime $L/sdk/include/crt $L/sdk/include/psdk $L/sdk/include $L/sdk/include/ddk \
           $L/sdk/include/reactos $B/sdk/include $B/sdk/include/psdk $B/sdk/include/ddk; do I32="$I32 -isystem $d"; done
  CF32="--target=i686-w64-mingw32 -O2 -Wall -fms-extensions -mlong-double-64 -nostdlibinc -D_DLL -D_UCRT -D__USE_CRTIMP -D__REACTOS__ \
        -D_CRT_DECLARE_NONSTDC_NAMES=1 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 $I32 -Iout/inc"
  LF32="-nostdlib -fuse-ld=lld -L$LIB32 -Wl,--disable-auto-import,--disable-stdcall-fixup"
  LL32="$RT32 $LIB32/libucrtbase.a $LIB32/libmsvcrtex.a $LIB32/libmsvcrt.a $LIB32/libkernel32.a $LIB32/libntdll.a $LIB32/ucrtoldnames.a $RT32"
  mkdir -p out32
  $CC32 $CF32 -shared -Wl,-entry,DllMainCRTStartup@12,--kill-at $LF32 -o out32/nekovk.dll nekovk.c -luser32 -lgdi32 $LL32
  printf '{"file_format_version":"1.0.0","ICD":{"library_path":"C:\\\\windows\\\\SysWOW64\\\\nekovk.dll","api_version":"1.3.0"}}\n' > out32/nekovk_icd.json
  $CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o ../tests/vkfill32.exe ../tests/vkfill.c $LL32
  $CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o ../tests/vkpresent32.exe ../tests/vkpresent.c -luser32 -lgdi32 $LL32
  $CC32 $CF32 -Wno-unused -Wl,-entry,WinMainCRTStartup,--subsystem,windows $LF32 -o ../tests/d3d9_32.exe ../tests/w11/d3d9.c -luser32 -lgdi32 $LL32   # 32-bit build of the w11 d3d9 test
  $CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o ../tests/d3dheavy32.exe ../tests/d3dheavy.c -luser32 -lgdi32 $LL32
  $CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o ../tests/wasapi32.exe ../tests/wasapi.c -lole32 $LL32
  $CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o ../tests/wsaev32.exe ../tests/wsaev.c -lws2_32 $LL32
  $CC32 $CF32 -Wl,-entry,mainCRTStartup $LF32 -o ../tests/connto32.exe ../tests/connto.c -lws2_32 $LL32
  echo "gpu: out32/nekovk.dll, out32/nekovk_icd.json, tests/vkfill32.exe, tests/vkpresent32.exe, tests/d3d9_32.exe, tests/d3dheavy32.exe, tests/wasapi32.exe, tests/wsaev32.exe, tests/connto32.exe"
fi
echo "gpu: ntgpu, out/nekovk.dll, out/nekovk_icd.json, tests/vkfill.exe, tests/vkpresent.exe, tests/d3dheavy.exe, tests/wasapi.exe"
