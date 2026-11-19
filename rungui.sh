#!/bin/sh
# usage: rungui.sh <exe> [extra env assignments via environment]; GUI session with win32k, log to run.log
cd /home/mino/src/ntlayer-spike && NT_WIN32K=1 NT_W32K_SESSION=1 NT_QUIET=1 NT_WATCHDOG=${NT_WATCHDOG:-40} timeout ${TMO:-50} ./ntlayer $PWD/sysroot "C:\\windows\\system32\\$1" $2 > ${LOG:-run.log} 2>&1; echo exit=$?
