#!/bin/sh
# Builds the vendored LiberNT hive engine as one object, cmlib.o in the ntlayer-spike root (or $1).
# Separate compile: the engine needs a 2-byte wchar_t (-fshort-wchar), ntlayer.c does not. Every global except the
# rk_* glue API is then made local, so engine names (RtlInitUnicodeString, RegOpenKeyW, ...) cannot clash with ntlayer.c.
T=$(cd "$(dirname "$0")" && pwd); OUT=${1:-$T/../../cmlib.o}
gcc -O1 -g -w -fshort-wchar -DTARGET_amd64 -D_NTSYSTEM_ -DNASSERT -D__NO_CTYPE_INLINES -DCMLIB_HOST -DMKHIVE_HOST \
    -I"$T/shim" -I"$T/include" -I"$T/cmlib" -I"$T/mkhive" -I"$T/rtl" -I"$T" -c "$T/cmlib_all.c" -o "$OUT.tmp" &&
objcopy -w --keep-global-symbol='rk_*' "$OUT.tmp" "$OUT" && rm -f "$OUT.tmp"
