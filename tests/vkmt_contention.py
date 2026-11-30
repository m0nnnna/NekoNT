#!/usr/bin/env python3
"""How long vkmt's threads wait on the bridge lock: a long traced run, summarized.
usage: tests/vkmt_contention.py <nekovk-outdir> [--iters N] [--test vkmt|vkmt32] [NAME=VALUE ...]
Prints one line: cs_share (% of thread time in keyed waits on nekovk.dll!cs), cs_waits_per_s (per thread), cpu_cores, wall_ms, mismatches."""
import os, re, subprocess, sys
from pathlib import Path
R = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(R / "tools/wowbench")); sys.dont_write_bytecode = True
import bench

def main():
    args = sys.argv[1:]; dll_dir = Path(args.pop(0)).resolve(); iters, test = 20000, "vkmt"
    while args and args[0].startswith("--"):
        o = args.pop(0)
        if o == "--iters": iters = int(args.pop(0))
        elif o == "--test": test = args.pop(0)
    env = dict(os.environ, ONLY=test, VKMT_ITERS=str(iters))
    out = subprocess.run([str(R / "tests/gpu_regress.sh"), str(dll_dir), "NT_WAITSTAT=1", *args], env=env, capture_output=True, text=True).stdout
    logs = R / "tools/wowbench/build/regress-logs"
    text = (logs / f"{test}.err").read_text(errors="replace"); res = (logs / f"{test}.res").read_text(errors="replace")
    m = re.search(r"\[waitstat\] (\d+) \d+ main=1", text)
    if not m or "mismatches=" not in out:
        sys.exit(f"no wait data or no result: {out.strip()}  (a run under ~20 s reports nothing: raise --iters)")
    threads = bench.parse_waits(text, int(m.group(1)))
    busy = {t: v for t, v in threads.items() if len(v["intervals"]) >= 2}
    dll = dll_dir / ("i386" if test.endswith("32") else "x64") / "nekovk.dll"
    wall = cpu = us = n = 0
    for v in busy.values():
        for w, c, rows in v["intervals"][1:]:
            wall += w; cpu += c
            for r in rows:
                if r["key"] and not r["call"].startswith("(sampled)") and re.search(r"!cs\+0x0$|^nekovk\.dll!_?cs", bench.nekovk_symbol(r["key"], dll)):
                    us += r["us"]; n += r["n"]
    print("threads=%d cs_share=%.1f%% cs_waits_per_s=%.0f cpu_cores=%.2f wall_ms=%s %s" % (
        len(busy), us / 10 / wall, n * 1000 / wall, cpu / wall * len(busy), re.search(r"ms=(\d+)", res).group(1), re.search(r"mismatches=\d+", out).group(0)))

main()
