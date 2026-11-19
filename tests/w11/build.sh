#!/bin/sh
# builds w11_api.exe (copied to tests/ so mksysroot.py picks it up; copy the same exe to Windows 11 for the baseline)
cd "$(dirname "$0")" && x86_64-w64-mingw32-gcc -O1 -mconsole -o w11_api.exe w11_api.c -luser32 -lgdi32 -lkernel32 && cp w11_api.exe ../w11_api.exe
