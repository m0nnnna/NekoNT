#!/usr/bin/env python3
"""The same CPU- and memory-bound Windows program (tests/cpubench.cpp) under Proton-GE and nekoNT, alternating, in test environments of their
own (never the user's). usage: cpubench.py [--reps N] [--sides native,proton,direct,static]
  native  the same kernels as a Linux program (tests/cpubench.cpp, shimmed)   proton  Proton-GE through umu-run      direct  ntlayer-direct with NT_DIRECT, as WoW runs      static  ntlayer"""
import argparse, os, shutil, statistics, subprocess, sys, time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import offline

ROOT, BUILD, PFX = offline.ROOT, offline.BUILD, offline.PFX
OUT = BUILD / "cpubench"
EXE = OUT / "cpubench.exe"


def huge_pages_kb():
    """AnonHugePages and Anonymous of the running test program, from /proc."""
    for p in Path("/proc").iterdir():
        if p.name.isdigit():
            try:
                if b"cpubench.exe" not in (p / "cmdline").read_bytes():
                    continue
                v = dict(l.split(":", 1) for l in (p / "smaps_rollup").read_text().splitlines()[1:])
                got = int(v["Anonymous"].split()[0]), int(v["AnonHugePages"].split()[0])
                if got[0] > 200000:
                    return got
            except (OSError, KeyError):
                pass
    return None


def run(side, tag):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NT_", "DXVK_", "VKD3D_", "MANGOHUD"))}
    if side == "native":
        res = OUT / f"{tag}.txt"
        cmd, cwd = [str(OUT / "cpubench-linux"), str(res)], OUT
    elif side == "proton":
        res = OUT / f"{tag}.txt"
        env.update(WINEPREFIX=str(offline.PROTONPFX), PROTONPATH=str(offline.GE), GAMEID="umu-nekobench")
        cmd, cwd = ["umu-run", str(EXE), "Z:" + str(res).replace("/", "\\")], OUT
    else:
        res = PFX / "c/cpubench.txt"
        env.update(NT_QUIET="1", NT_WIN32K="1", NT_W32K_SESSION="1", NT_GPU="1", NT_AUDIO="none", NT_WATCHDOG="200", NT_VKPACE="0")
        binary = BUILD / ("ntlayer-direct" if side == "direct" else "ntlayer")
        if side == "direct":
            env["NT_DIRECT"] = "cpubench.exe"
        cmd, cwd = [str(binary), str(PFX), r"C:\cpubench.exe", r"C:\cpubench.txt"], BUILD
    res.write_text("")
    unit = f"cpubench-{os.getpid()}-{tag}.scope"
    pages = None
    with open(OUT / f"{tag}.log", "w") as log:
        p = subprocess.Popen(["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit={unit}", "--", *cmd],
                             env=env, cwd=cwd, stdout=log, stderr=log, stdin=subprocess.DEVNULL, start_new_session=True)
        try:
            deadline = time.time() + 180
            while time.time() < deadline and "\nDONE" not in res.read_text(errors="replace") and p.poll() is None:
                time.sleep(0.5)
                pages = huge_pages_kb() or pages
        finally:
            subprocess.run(["systemctl", "--user", "stop", unit], capture_output=True)
            p.wait(timeout=30)
    text = res.read_text(errors="replace")
    (OUT / f"{tag}.result").write_text(text)
    if "\nDONE" not in text:
        return None, None, None
    info = next((l[5:] for l in text.splitlines() if l.startswith("info ")), "")
    values = {l.split()[0]: float(l.split()[1]) for l in text.splitlines() if not l.startswith(("info", "DONE"))}
    return values, info, pages


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--sides", default="proton,direct,static")
    a = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    subprocess.run(["x86_64-w64-mingw32-g++", "-O2", "-static", "-o", str(EXE), str(ROOT / "tests/cpubench.cpp")], check=True)
    shutil.copyfile(EXE, PFX / "c/cpubench.exe")
    subprocess.run(["g++", "-O2", "-pthread", "-o", str(OUT / "cpubench-linux"), str(ROOT / "tests/cpubench.cpp")], check=True)
    sides = a.sides.split(",")
    got = {s: [] for s in sides}
    for rep in range(a.reps):
        for side in sides:
            values, info, pages = run(side, f"{side}-{rep}")
            print(f"  run {rep + 1} {side:7} " + ("ok" if values else f"FAILED, see {OUT}/{side}-{rep}.log")
                  + (f"  {info}" if values and not rep else "") + (f"  anon={pages[0]}kB huge={pages[1]}kB" if pages else ""), flush=True)
            if values:
                got[side].append(values)
    if not all(got.values()):
        sys.exit(1)
    print(f"\n{'kernel (ns per op, median of runs)':34}" + "".join(f"{s:>12}" for s in sides) + "".join(f"{s + '/' + sides[0]:>16}" for s in sides[1:]))
    for k in got[sides[0]][0]:
        med = {s: statistics.median(r[k] for r in got[s]) for s in sides}
        spread = max((max(r[k] for r in got[s]) - min(r[k] for r in got[s])) / med[s] for s in sides)
        print(f"{k:34}" + "".join(f"{med[s]:12.3f}" for s in sides) + "".join(f"{med[s] / med[sides[0]]:16.3f}" for s in sides[1:]) + f"   spread {100 * spread:.0f}%")


if __name__ == "__main__":
    main()
