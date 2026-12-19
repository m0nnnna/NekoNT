#!/usr/bin/env python3
"""The job hand-off test (tests/forkjoin.cpp) native, under Proton-GE and nekoNT, alternating, in test environments of their own (never the
user's). Each value is microseconds a main thread loses per round of waking its workers and waiting for them, beyond the work itself; a
CPU-bound game's main thread does this many times a frame.
usage: forkjoin.py [--reps N] [--sides native,proton,direct,static] [--workers 6] [--set NT_X=Y ...]"""
import argparse, os, shutil, statistics, subprocess, sys, time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import offline

ROOT, BUILD, PFX = offline.ROOT, offline.BUILD, offline.PFX
OUT = BUILD / "forkjoin"
EXE = OUT / "forkjoin.exe"


def run(side, tag, workers, extra=()):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NT_", "DXVK_", "VKD3D_", "MANGOHUD"))}
    if side == "native":
        res = OUT / f"{tag}.txt"
        cmd, cwd = [str(OUT / "forkjoin-linux"), str(res), str(workers)], OUT
    elif side == "proton":
        res = OUT / f"{tag}.txt"
        env.update(WINEPREFIX=str(offline.PROTONPFX), PROTONPATH=str(offline.GE), GAMEID="umu-nekobench")
        cmd, cwd = ["umu-run", str(EXE), "Z:" + str(res).replace("/", "\\"), str(workers)], OUT
    else:
        res = PFX / "c/forkjoin.txt"
        env.update(NT_QUIET="1", NT_WIN32K="1", NT_W32K_SESSION="1", NT_GPU="1", NT_AUDIO="none", NT_WATCHDOG="200", NT_VKPACE="0")
        binary = BUILD / ("ntlayer-direct" if side == "direct" else "ntlayer")
        if side == "direct":
            env["NT_DIRECT"] = "forkjoin.exe"
        env.update(kv.split("=", 1) for kv in extra)
        cmd, cwd = [str(binary), str(PFX), r"C:\forkjoin.exe", r"C:\forkjoin.txt", str(workers)], BUILD
    res.write_text("")
    unit = f"forkjoin-{os.getpid()}-{tag}.scope"
    with open(OUT / f"{tag}.log", "w") as log:
        p = subprocess.Popen(["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit={unit}", "--", *cmd],
                             env=env, cwd=cwd, stdout=log, stderr=log, stdin=subprocess.DEVNULL, start_new_session=True)
        try:
            deadline = time.time() + 240
            while time.time() < deadline and "\nDONE" not in res.read_text(errors="replace") and p.poll() is None:
                time.sleep(0.5)
        finally:
            subprocess.run(["systemctl", "--user", "stop", unit], capture_output=True)
            p.wait(timeout=30)
    text = res.read_text(errors="replace")
    (OUT / f"{tag}.result").write_text(text)
    if "\nDONE" not in text:
        return None, None
    info = " ".join(l[5:] for l in text.splitlines() if l.startswith("info "))
    values = {l.split()[0]: float(l.split()[1]) for l in text.splitlines() if not l.startswith(("info", "DONE"))}
    return values, info


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--sides", default="native,proton,direct")
    ap.add_argument("--workers", type=int, default=6)
    ap.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help="extra environment for the nekoNT sides")
    a = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    subprocess.run(["x86_64-w64-mingw32-g++", "-O2", "-static", "-o", str(EXE), str(ROOT / "tests/forkjoin.cpp")], check=True)
    shutil.copyfile(EXE, PFX / "c/forkjoin.exe")
    subprocess.run(["g++", "-O2", "-pthread", "-o", str(OUT / "forkjoin-linux"), str(ROOT / "tests/forkjoin.cpp")], check=True)
    sides = a.sides.split(",")
    got = {s: [] for s in sides}
    for rep in range(a.reps):
        for side in sides:
            values, info = run(side, f"{side}-{rep}", a.workers, a.set)
            print(f"  run {rep + 1} {side:7} " + ("ok" if values else f"FAILED, see {OUT}/{side}-{rep}.log") + (f"  {info}" if values and not rep else ""), flush=True)
            if values:
                got[side].append(values)
    sides = [s for s in sides if got[s]]
    if not sides:
        sys.exit(1)
    keys = list(dict.fromkeys(k for s in sides for r in got[s] for k in r))
    print(f"\n{'case (us lost per round; *_ns in ns)':38}" + "".join(f"{s:>10}" for s in sides) + "".join(f"{s + '/' + sides[1 if len(sides) > 2 and s != sides[1] else 0]:>16}" for s in sides[1:]))
    for k in keys:
        med = {s: statistics.median(r[k] for r in got[s]) for s in sides if all(k in r for r in got[s])}
        cells = "".join(f"{med[s]:10.2f}" if s in med else f"{'-':>10}" for s in sides)
        ratios = ""
        for s in sides[1:]:
            ref = sides[1] if len(sides) > 2 and s != sides[1] else sides[0]   # nekoNT against Proton when both ran
            ratios += f"{med[s] / max(med[ref], 1e-9):16.2f}" if s in med and ref in med else f"{'-':>16}"
        print(f"{k:38}" + cells + ratios)

if __name__ == "__main__":
    main()
