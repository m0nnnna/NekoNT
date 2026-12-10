#!/usr/bin/env python3
"""Vulkan draw benchmark (tests/vkdraw.c): the same work natively on Linux, under Proton-GE and under nekoNT. No game, no player.

usage: vkbench.py [--reps N] [--seconds N] [--sides native,proton,direct,installed] [--scenes cpu,mixed,gpu]

  native     the Linux build, run directly (your desktop's own driver, no translation)
  proton     vkdraw.exe through umu-run (Wine passes Vulkan straight to the host driver)
  direct     nekoNT test build, ntlayer-direct (the program calls the host driver itself); the live install's route for 64-bit games
  installed  nekoNT test build over the GPU bridge

Scenes: cpu = 6 threads x 1500 tiny draws (submission cost); mixed = 4 x 600 mid-size draws with some shader work; gpu = 1 x 8 full-screen
passes with a long fragment loop (GPU bound). Sides alternate within each repetition. FPS comes from the program; CPU cores (the whole
process tree) and GPU use are sampled over the same seconds. Build first: tests/build_vkdraw.sh."""
import argparse, json, os, re, shutil, statistics, subprocess, sys, time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import bench

ROOT = HERE.parent.parent
BUILD = HERE / "build"
SRC = BUILD / "vkdraw"
PFX, PROTONPFX, OUT = BUILD / "testprefix", BUILD / "protonpfx", BUILD / "vkbench"
GE = bench.GE
SCENES = {  # workers draws iters scale
    "cpu": (6, 1500, 0, 0.02),
    "mixed": (4, 600, 20, 0.15),
    "gpu": (1, 8, 300, 1.0),
}


def run_side(side, scene, seconds, tag):
    w, d, it, sc = SCENES[scene]
    params = [str(w), str(d), str(seconds), str(it), str(sc)]
    unit = f"vkbench-{os.getpid()}-{tag}.scope"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NT_", "DXVK_", "VKD3D_", "MANGOHUD"))}
    OUT.mkdir(parents=True, exist_ok=True)
    if side == "native":
        res = OUT / f"{tag}.txt"
        cmd, cwd = [str(SRC / "vkdraw"), str(res), *params], OUT
    elif side == "proton":
        res = OUT / f"{tag}.txt"
        env.update(WINEPREFIX=str(PROTONPFX), PROTONPATH=str(GE), GAMEID="umu-nekobench")
        cmd, cwd = ["umu-run", str(SRC / "vkdraw.exe"), "Z:" + str(res).replace("/", "\\"), *params], OUT
    else:
        shutil.copy(SRC / "vkdraw.exe", PFX / "c/vkdraw.exe")
        dll = ROOT / "gpu/out/nekovk.dll" if side == "installed" else BUILD / "nekovk/x64/nekovk.dll"
        target = PFX / "c/Windows/system32/nekovk.dll"
        target.unlink(missing_ok=True)
        shutil.copyfile(dll, target)
        res = PFX / "c/vkdraw.txt"
        env.update(NT_QUIET="1", NT_WIN32K="1", NT_W32K_SESSION="1", NT_GPU="1", NT_DXVK="1", NT_AUDIO="none", NT_WATCHDOG="150")
        if side == "direct":
            env["NT_DIRECT"] = "vkdraw.exe"
        binary = BUILD / ("ntlayer-direct" if side == "direct" else "ntlayer")
        cmd, cwd = [str(binary), str(PFX), r"C:\vkdraw.exe", r"C:\vkdraw.txt", *params], BUILD
    res.unlink(missing_ok=True)
    sampler = bench.Sampler(unit, OUT / f"{tag}.samples")
    with open(OUT / f"{tag}.log", "w") as log:
        p = subprocess.Popen(["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit={unit}", "--", *cmd],
                             env=env, cwd=cwd, stdout=log, stderr=log, stdin=subprocess.DEVNULL, start_new_session=True)
        sampler.start()
        try:
            deadline = time.time() + 120 + seconds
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
    m = re.search(r"RESULT fps=([\d.]+) low1=([\d.]+) .*start_ms=(\d+) stop_ms=(\d+)", text)
    if not m:
        return {"error": text.strip() or f"no result; see {OUT / (tag + '.log')}"}
    t0, t1 = int(m.group(3)) / 1000, int(m.group(4)) / 1000
    rows = [json.loads(l) for l in (OUT / f"{tag}.samples").read_text().splitlines()]
    window = [r for r in rows if t0 + 1 <= r["t"] <= t1]
    mean = lambda k: statistics.fmean([r[k] for r in window if k in r] or [float("nan")])  # gpu is nan without an NVIDIA sampler
    return {"fps": float(m.group(1)), "low": float(m.group(2)), "cpu": mean("cpu_cores"), "gpu": mean("gpu")}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--seconds", type=int, default=10)
    ap.add_argument("--sides", default="native,proton,direct,installed")
    ap.add_argument("--scenes", default="cpu,mixed,gpu")
    a = ap.parse_args()
    sides, scenes = a.sides.split(","), a.scenes.split(",")
    for scene in scenes:
        got = {s: [] for s in sides}
        print(f"\n== {scene}: {SCENES[scene]} (workers, draws, iters, scale)", flush=True)
        for rep in range(a.reps):
            for side in sides:
                r = run_side(side, scene, a.seconds, f"{scene}-{side}-{rep}")
                print(f"  run {rep + 1} {side:9} " + (f"{r['fps']:8.1f} fps  low1 {r['low']:8.1f}  {r['cpu']:.2f} cores  gpu {r['gpu']:.0f}%" if "fps" in r else r["error"]), flush=True)
                if "fps" in r:
                    got[side].append(r)
        print(f"\n{scene} medians")
        base = statistics.median(x["fps"] for x in got[sides[0]]) if got[sides[0]] else None
        for s in sides:
            if got[s]:
                med = {k: statistics.median(x[k] for x in got[s]) for k in ("fps", "low", "cpu", "gpu")}
                rel = f"   {100 * med['fps'] / base:5.1f}% of {sides[0]}" if base else ""
                print(f"  {s:9} {med['fps']:8.1f} fps  low1 {med['low']:8.1f}  {med['cpu']:.2f} cores  gpu {med['gpu']:.0f}%{rel}")


if __name__ == "__main__":
    main()
