#!/bin/sh
cd "$(dirname "$0")"
b() { printf 'win32k.sys:%x:%s,' $(( $1 - 0x10000 )) $2; }
export NT_BP="$(b $2 NtUserRegisterClassExWOW)"
NT_BPDEREF=1 NT_QUIET=1 NT_WATCHDOG=5 NT_WIN32K=1 NT_W32K_SESSION=1 timeout 30 ./ntlayer $PWD/sysroot "C:\\windows\\system32\\$1" >bp4.log 2>&1
