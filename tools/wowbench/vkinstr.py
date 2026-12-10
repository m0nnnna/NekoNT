#!/usr/bin/env python3
"""User-mode steady-state instructions and cycles per frame (long run minus short run) of the Vulkan submission scene (tests/vkdraw.c), native against nekoNT's direct driver.

Frame rate on a laptop drifts by tens of percent between runs (boost, temperature); instructions per frame hardly move, so this is the
measure for changes of a few percent. Needs perf_event_paranoid <= 2. Build first: tests/build_vkdraw.sh, tools/wowbench/build-nekont.sh,
gpu/build-nekovk.sh, and tools/wowbench/build/testprefix (see vkbench.py).

usage: vkinstr.py [--reps N] [--seconds N] [--sides native,direct] [--scene cpu|mixed] [--binary PATH]   (--binary: another ntlayer-direct)"""
import argparse, os, re, shutil, statistics, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
BUILD = HERE / "build"
PFX = BUILD / "testprefix"
SCENES = {"cpu": ("6", "1500", "0", "0.02"), "mixed": ("4", "600", "20", "0.15")}


def run(side, scene, seconds, binary, tmp):
    w, d, it, sc = SCENES[scene]
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NT_", "DXVK_", "VKD3D_", "MANGOHUD"))}
    stat = tmp / "stat.txt"
    if side == "native":
        res = tmp / "res.txt"
        cmd = [str(BUILD / "vkdraw/vkdraw"), str(res), w, d, str(seconds), it, sc]
    else:
        shutil.copy(BUILD / "vkdraw/vkdraw.exe", PFX / "c/vkdraw.exe")
        shutil.copyfile(BUILD / "nekovk/x64/nekovk.dll", PFX / "c/Windows/system32/nekovk.dll")
        res = PFX / "c/vkdraw.txt"
        env.update(NT_QUIET="1", NT_WIN32K="1", NT_W32K_SESSION="1", NT_GPU="1", NT_DXVK="1", NT_AUDIO="none", NT_WATCHDOG="150", NT_DIRECT="vkdraw.exe")
        cmd = [str(binary), str(PFX), r"C:\vkdraw.exe", r"C:\vkdraw.txt", w, d, str(seconds), it, sc]
    res.unlink(missing_ok=True)
    subprocess.run(["nice", "-n", "10", "perf", "stat", "-x,", "-e", "instructions:u,cycles:u", "-o", str(stat), "--", "timeout", "90", *cmd],
                   env=env, cwd=BUILD, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    m = re.search(r"frames=(\d+)", res.read_text(errors="replace")) if res.exists() else None
    if not m:
        return None
    vals = {}   # a hybrid CPU reports each event once per core type (cpu_core/instructions/u, cpu_atom/...): the total is their sum
    for line in stat.read_text().splitlines():
        f = line.split(",")
        if len(f) > 2 and f[0].isdigit():
            k = "instructions" if "instructions" in f[2] else "cycles"
            vals[k] = vals.get(k, 0) + int(f[0])
    return int(m.group(1)), vals["instructions"], vals["cycles"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--seconds", type=int, default=6)
    ap.add_argument("--sides", default="native,direct")
    ap.add_argument("--scene", default="cpu", choices=SCENES)
    ap.add_argument("--binary", default=str(BUILD / "ntlayer-direct"), type=lambda p: str(Path(p).resolve()))
    a = ap.parse_args()
    got = {s: [] for s in a.sides.split(",")}
    with tempfile.TemporaryDirectory(dir=HERE.parent.parent / ".cache") as t:
        for _ in range(a.reps):
            for s in got:   # a short and a long run: the slope is the steady state, without start-up (nekoNT's is long: win32k, session, registry)
                r1, r2 = run(s, a.scene, a.seconds, a.binary, Path(t)), run(s, a.scene, 3 * a.seconds, a.binary, Path(t))
                if r1 and r2 and r2[0] > r1[0]:
                    got[s].append(((r2[1] - r1[1]) / (r2[0] - r1[0]), (r2[2] - r1[2]) / (r2[0] - r1[0])))
    base = None
    for s, rows in got.items():
        if not rows:
            print(f"{s:8} no result")
            continue
        i, c = (statistics.median(x[k] for x in rows) for k in (0, 1))
        base = base or (i, c)
        print(f"{s:8} {i / 1e6:8.3f} M instr/frame  {c / 1e6:8.3f} M cycles/frame   {100 * i / base[0]:6.1f}% instr  {100 * c / base[1]:6.1f}% cycles  (n={len(rows)})")


if __name__ == "__main__":
    main()
