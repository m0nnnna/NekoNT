#!/bin/sh
# 32-bit (WoW64) programs get an environment: run directly, and started by a 64-bit and by a 32-bit parent.
# usage: tests/wow64_env_run.sh <ntlayer> <sysroot>      (needs a system tree; runs LiberNT's cmd.exe)
[ $# = 2 ] || { sed -n 2,3p "$0"; exit 2; }
NT=$1; ROOT=$2; fail=0
log=$(mktemp) || exit 1
check() {   # name, expected output line, cmd.exe directory, /c command
    out=$(NEKO_T=inherited NT_QUIET=1 timeout 60 "$NT" "$ROOT" "C:\\windows\\$3\\cmd.exe" /c "$4" 2>"$log" | tr -d '\r')
    if printf '%s\n' "$out" | grep -qx -- "$2"; then echo "PASS $1"
    else echo "FAIL $1: no line '$2'; got: $(printf '%s' "$out" | tr '\n' '|' | head -c 300)"; fail=1; fi
}
check wow64-direct   'PROCESSOR_ARCHITECTURE=x86'   SysWOW64 'set PROCESSOR_ARCHITECTURE'
check wow64-native   'PROCESSOR_ARCHITEW6432=AMD64' SysWOW64 'set PROCESSOR_ARCHITEW6432'
check x64-direct     'PROCESSOR_ARCHITECTURE=AMD64' system32 'set PROCESSOR_ARCHITECTURE'
check child-64to32   'NEKO_CHILD=from64'            system32 'set NEKO_CHILD=from64&& C:\windows\SysWOW64\cmd.exe /c set NEKO_CHILD'
check child-32to32   'NEKO_CHILD=from32'            SysWOW64 'set NEKO_CHILD=from32&& C:\windows\SysWOW64\cmd.exe /c set NEKO_CHILD'
rm -f "$log"
exit $fail
