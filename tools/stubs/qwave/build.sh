#!/bin/sh
# builds qwave.dll (x64 and x86) into ./out; install by copying into the prefix's system32 / SysWOW64
cd "$(dirname "$0")"; mkdir -p out/x64 out/x86
x86_64-w64-mingw32-gcc -shared -O1 -nostdlib -o out/x64/qwave.dll qwave.c qwave.def -lkernel32 -Wl,--enable-stdcall-fixup -Wl,-e,DllMain
i686-w64-mingw32-gcc -shared -O1 -nostdlib -o out/x86/qwave.dll qwave.c qwave.def -lkernel32 -Wl,--enable-stdcall-fixup -Wl,-e,_DllMain@12 2>/dev/null || echo "no 32-bit mingw; x86 skipped"
