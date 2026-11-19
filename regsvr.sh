#!/bin/sh
# Register COM servers the way setup would (regsvr32 /s <dll>) under ntlayer and keep the registry additions in sysroot/registry.d/regsvr.db,
# which the registry loads after registry.db. usage: regsvr.sh dll [dll...]   (dlls are looked up in C:\windows\system32)
cd "$(dirname "$0")" && mkdir -p sysroot/registry.d && rm -f sysroot/registry.d/regsvr.db
args=""; for d in "$@"; do args="$args C:\\windows\\system32\\$d"; done
NT_WIN32K=1 NT_W32K_SESSION=1 NT_QUIET=1 NT_REG_SAVE=$PWD/sysroot/registry.d/regsvr.db timeout 120 ./ntlayer $PWD/sysroot 'C:\windows\system32\regsvr32.exe' /s $args >regsvr.log 2>&1
echo "exit=$? entries: $(wc -l < sysroot/registry.d/regsvr.db 2>/dev/null)"
