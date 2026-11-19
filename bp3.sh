#!/bin/sh
cd "$(dirname "$0")"
b() { printf 'win32k.sys:%x:%s,' $(( $1 - 0x10000 )) $2; }
export NT_BP="$(b 0x5d350 NtUserSetCursorIconData)$(b 0x5c9b0 UserSetCursorIconData)"
NT_BPDEREF=1 NT_QUIET=1 NT_WATCHDOG=8 NT_WIN32K=1 NT_W32K_SESSION=1 timeout 30 ./ntlayer $PWD/sysroot "C:\\windows\\system32\\$1" >bp3.log 2>&1
