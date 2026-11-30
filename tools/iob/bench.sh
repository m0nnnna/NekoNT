#!/bin/sh
# usage: bench.sh <runs> <binary>...  (interleaved, prints median ops/s)
cd "$(dirname "$0")/../.." || exit 1
export OUT=${IOB_OUT:-/tmp/iob}; mkdir -p "$OUT"
R=$1; shift; cp tests/iobench.exe sysroot/c/iobench.exe; : > "$OUT"/bench.raw
for i in $(seq $R); do for b in "$@"; do for sz in 512 4096; do for tc in 0 1 2; do
  NT_QUIET=1 NT_WATCHDOG=60 timeout 70 $b $PWD/sysroot 'C:\iobench.exe' 'C:' 2 $sz 0 0 $tc 2>/dev/null | tr -d '\r' | grep '^R ' | sed "s|^|$b |" >> "$OUT"/bench.raw
done; done; done; done
rm -f sysroot/c/iobench.exe sysroot/c/bio_*.bin
python3 -I - <<'P'
import collections,statistics,os
d=collections.defaultdict(list); bad=0
for l in open(os.environ['OUT']+'/bench.raw'):
    f=l.split(); d[(f[2],f[5],f[0])].append((float(f[6]),float(f[7]))); bad+=int(f[-1])
for k in sorted(d): v=d[k]; print(f"{k[0]:>5} {k[1]:6} {k[2].split('/')[-1]:16} {statistics.median(x[0] for x in v):>9.0f} ops/s  p99.9={statistics.median(x[1] for x in v):.0f}us n={len(v)}")
print("bad",bad)
P
