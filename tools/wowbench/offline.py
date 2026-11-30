#!/usr/bin/env python3
"""Offline D3D12 comparison (tests/d3d12mt.cpp): Proton-GE against nekoNT, no game and no player.

usage: offline.py [--reps N] [--draws N] [--work N] [--workers N] [--seconds N] [--sides proton,installed,new,direct] [--set NAME=VALUE]

  proton     Proton-GE through umu-run, in a Wine prefix of its own
  installed  the nekoNT test build (tools/wowbench/build) with today's GPU bridge DLL (gpu/out)
  new        the same with the test GPU bridge DLL (tools/wowbench/build/nekovk)
  direct     ntlayer-direct with the test DLL: the program calls the host driver itself (NT_DIRECT). A run whose log does not say it went
             direct is an error, never a result

The nekoNT sides use a Windows environment of their own (build/testprefix) with Proton-GE's dxgi and vkd3d-proton. Sides alternate within
each repetition. Frame rate comes from the program; CPU cores (its whole process tree) and GPU use are sampled over the same seconds."""
import argparse, json, os, re, shutil, statistics, subprocess, sys, time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import bench

ROOT = HERE.parent.parent
BUILD = HERE / "build"
PFX, PROTONPFX, OUT = BUILD / "testprefix", BUILD / "protonpfx", BUILD / "offline"
EXE = OUT / "d3d12mt.exe"
GE = bench.GE


def prepare():
    OUT.mkdir(parents=True, exist_ok=True)
    src = ROOT / "tests/d3d12mt.cpp"
    if not EXE.exists() or EXE.stat().st_mtime < src.stat().st_mtime:
        subprocess.run(["x86_64-w64-mingw32-g++", "-O2", "-static", "-mwindows", "-o", str(EXE), str(src)], check=True)
    if not (PFX / "c").exists():
        shutil.copytree(Path.home() / ".local/opt/nekont/share/nekont/runtime", PFX, symlinks=True)
    for dll in (PFX / "dxvk/x64").glob("*.dll"):
        for sub in ("dxvk", "vkd3d-proton"):
            same = GE / "files/lib/wine" / sub / "x86_64-windows" / dll.name
            if same.is_file() and same.read_bytes() != dll.read_bytes():
                dll.chmod(0o644)
                shutil.copyfile(same, dll)
    shutil.copy(EXE, PFX / "c/d3d12mt.exe")


def run_side(side, args, tag):
    params = [str(args.workers), str(args.draws), str(args.seconds), str(args.work)]
    unit = f"offline-{os.getpid()}-{tag}.scope"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NT_", "DXVK_", "VKD3D_", "MANGOHUD"))}
    if side == "proton":
        res = OUT / f"{tag}.txt"
        env.update(WINEPREFIX=str(PROTONPFX), PROTONPATH=str(GE), GAMEID="umu-nekobench")
        cmd, cwd = ["umu-run", str(EXE), "Z:" + str(res).replace("/", "\\"), *params], OUT
    else:
        dlls = ROOT / "gpu/out/nekovk.dll" if side == "installed" else BUILD / "nekovk/x64/nekovk.dll"
        target = PFX / "c/Windows/system32/nekovk.dll"
        target.unlink(missing_ok=True)
        shutil.copyfile(dlls, target)
        res = PFX / "c/offline.txt"
        env.update(NT_QUIET="1", NT_WIN32K="1", NT_W32K_SESSION="1", NT_GPU="1", NT_DXVK="1", NT_AUDIO="none", NT_WATCHDOG="150")
        binary = BUILD / ("ntlayer-direct" if side == "direct" else "ntlayer")
        if side == "direct":
            env["NT_DIRECT"] = "d3d12mt.exe"
        cmd, cwd = [str(binary), str(PFX), r"C:\d3d12mt.exe", r"C:\offline.txt", *params], BUILD
    env.update(x.split("=", 1) for x in args.set)
    res.unlink(missing_ok=True)
    sampler = bench.Sampler(unit, OUT / f"{tag}.samples")
    with open(OUT / f"{tag}.log", "w") as log:
        p = subprocess.Popen(["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit={unit}", "--", *cmd],
                             env=env, cwd=cwd, stdout=log, stderr=log, stdin=subprocess.DEVNULL, start_new_session=True)
        sampler.start()
        try:
            deadline = time.time() + 240
            while time.time() < deadline and not (res.exists() and res.read_text(errors="replace").endswith("\n")) and p.poll() is None:
                time.sleep(0.5)
            time.sleep(1)
        finally:
            sampler.done.set()
            sampler.join(timeout=10)
            subprocess.run(["systemctl", "--user", "stop", unit], capture_output=True)
            p.wait(timeout=30)
    if side == "direct" and "[gpu] route: direct driver" not in (OUT / f"{tag}.log").read_text(errors="replace"):
        return {"error": f"did not run direct; see {OUT / (tag + '.log')}"}
    text = res.read_text(errors="replace") if res.exists() else ""
    m = re.search(r"RESULT fps=([\d.]+) .*start_ms=(\d+) stop_ms=(\d+)", text)
    if not m:
        return {"error": text.strip() or f"no result; see {OUT / (tag + '.log')}"}
    t0, t1 = int(m.group(2)) / 1000, int(m.group(3)) / 1000
    rows = [json.loads(l) for l in (OUT / f"{tag}.samples").read_text().splitlines()]
    window = [r for r in rows if t0 + 1 <= r["t"] <= t1]
    mean = lambda k: statistics.fmean(r[k] for r in window if k in r) if window else float("nan")
    return {"fps": float(m.group(1)), "cpu": mean("cpu_cores"), "gpu": mean("gpu")}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--workers", type=int, default=6)
    ap.add_argument("--draws", type=int, default=1500, help="per worker per frame")
    ap.add_argument("--seconds", type=int, default=10)
    ap.add_argument("--work", type=int, default=0, help="the program's own CPU work per draw (loop iterations)")
    ap.add_argument("--sides", default="proton,installed,new")
    ap.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help="a variable for every side's run")
    a = ap.parse_args()
    prepare()
    sides = a.sides.split(",")
    got = {s: [] for s in sides}
    for rep in range(a.reps):
        for side in sides:
            r = run_side(side, a, f"{side}-{rep}")
            print(f"  run {rep + 1} {side:9} " + (f"{r['fps']:7.1f} fps  {r['cpu']:.2f} cpu cores  gpu {r['gpu']:.0f}%" if "fps" in r else r["error"]), flush=True)
            if "fps" in r:
                got[side].append(r)
    print(f"\n{a.workers} workers x {a.draws} draws, work={a.work}; medians")
    base = statistics.median(x["fps"] for x in got[sides[0]]) if got[sides[0]] else None
    for s in sides:
        if got[s]:
            med = {k: statistics.median(x[k] for x in got[s]) for k in ("fps", "cpu", "gpu")}
            print(f"  {s:9} {med['fps']:7.1f} fps   {med['cpu']:.2f} cores   {1000 * med['cpu'] / med['fps']:5.1f} cpu-ms/frame   gpu {med['gpu']:.0f}%"
                  + (f"   {base / med['fps']:.2f}x slower than {sides[0]}" if base and s != sides[0] and base >= med["fps"] else "")
                  + (f"   {med['fps'] / base:.2f}x faster than {sides[0]}" if base and s != sides[0] and base < med["fps"] else ""))


if __name__ == "__main__":
    main()
