#!/bin/sh
# 32-bit (i686 PE) Mesa gallium WGL ICD with llvmpipe for SysWOW64.
# Inputs: src/mesa = copy of LiberNT submodules/mesa with the i386 llvmpipe guard relaxed
#         llvm-install = LLVM 22.1.8 static, i686-w64-mingw32, X86 only (see llvm-build/CMakeCache.txt)
# Output: out/mesa_llvmpipe.dll (SysWOW64/mesa_llvmpipe.dll links here)
# SP=1: same source/flags with llvmpipe off -> out/mesa_softpipe.dll (benchmark baseline only)
# Local mesa patches: CMakeLists.txt i386 allowed for LLVMpipe; hud_context.c setvbuf _IONBF on _WIN32 (ucrt fast-fails on _IOLBF size 0)
set -e
if [ -n "$SP" ]; then BD=mesa-build-sp LP=OFF OUT=mesa_softpipe.dll; else BD=mesa-build LP=ON OUT=mesa_llvmpipe.dll; fi
D=$(cd "$(dirname "$0")" && pwd)
B=/home/mino/src/LiberNT/output-Clang-amd64-debug/_wow64_i386
cmake -G Ninja -S "$D/src/mesa" -B "$D/$BD" \
  -DCMAKE_TOOLCHAIN_FILE=/home/mino/src/LiberNT/submodules/reactos-sdk.cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DREACTOS_CLANG_LLVM_MINGW_ROOT=/home/mino/.local/opt/rosbe/llvm \
  -DREACTOS_SDK_ARCH=i386 -DREACTOS_SDK_TRIPLE=i686-w64-mingw32 -DREACTOS_SDK_ARCH_FLAGS=-mlong-double-64 \
  -DREACTOS_SDK_BUILD_DIR=$B -DREACTOS_SDK_SOURCE_DIR=/home/mino/src/LiberNT \
  -DREACTOS_SDK_CXX_RUNTIME=$B/i386-cxx-runtime \
  -DREACTOS_SDK_LIBDIR=$B/dll/opengl/mesa_gallium/mesa-source/reactos-sdk-lib \
  -DMESA_REACTOS_SDK=ON -DMESA_REACTOS_BUILD_DIR=$B -DMESA_REACTOS_SOURCE_DIR=/home/mino/src/LiberNT \
  -DMESA_ARCH=i386 -DMESA_ASSERTIONS=OFF -DMESA_WGL_DLL_NAME=mesa_gallium \
  -DMESA_LLVMPIPE=$LP -DMESA_LLVM_ROOT="$D/llvm-install" -DMESA_LAVAPIPE=OFF \
  -DMESA_CROCUS=OFF -DMESA_V3D=OFF -DMESA_D3D12=OFF -DMESA_ZINK=OFF -DMESA_IMAGINATION=OFF \
  -DPython3_EXECUTABLE=/usr/bin/python3 -DBISON_EXECUTABLE=/usr/bin/bison -DFLEX_EXECUTABLE=/usr/bin/flex
CCACHE_DISABLE=1 ninja -C "$D/$BD" mesa_gallium
mkdir -p "$D/out"
cp "$D/$BD/src/gallium/targets/wgl/mesa_gallium.dll" "$D/out/$OUT"
