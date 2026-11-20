#!/bin/sh
cd /home/mino/src/ntlayer-spike && ./third_party/libernt-cmlib/build.sh && gcc -O1 -g -w -static -no-pie -Wl,-Ttext-segment=0x7b000000 -o ntlayer ntlayer.c cmlib.o && timeout 20 stdbuf -o0 ./ntlayer $PWD/sysroot "$@" > run.log 2>&1; echo exit=$?; wc -l < run.log; tail -${TAILN:-25} run.log
