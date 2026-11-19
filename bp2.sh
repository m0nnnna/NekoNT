#!/bin/sh
# cursor-path tracer: ./bp2.sh exe
cd "$(dirname "$0")"
b() { printf 'win32k.sys:%x:%s,' $(( $1 - 0x10000 )) $2; }
export NT_BP="$(b 0x5b100 IntCreateCurIconHandle)$(b 0x5aec0 UserGetCurIconObject)$(b 0xe5ef0 UserReferenceObjectByHandle)$(b 0xe5b30 UserObjectInDestroy)$(b 0xe53a0 UserCreateObject)$(b 0xe4f90 UserGetObject)$(b 0x5d0a0 IntSetCursorData)$(b 0x5d350 NtUserSetCursorIconData)"
NT_QUIET=1 NT_WATCHDOG=8 NT_WIN32K=1 NT_W32K_SESSION=1 timeout 30 ./ntlayer $PWD/sysroot "C:\\windows\\system32\\$1" >bp2.log 2>&1
