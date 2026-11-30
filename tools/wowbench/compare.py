#!/usr/bin/env python3
"""Where WoW's CPU time goes in profile samples, one column per sample (Proton and nekoNT side by side).

usage: compare.py SAMPLE_DIR [SAMPLE_DIR ...] [--fps N ...]
  SAMPLE_DIR  a sample folder inside a bench.py --profile run (results/...-profile/sample1)
  --fps       one frame rate per sample, measured without profiling: shares are then also shown as CPU ms per frame

Windows modules are named the same way on both sides: nekoNT's own load list ([modmap] lines) where there is one, otherwise the image
file mapped at a module's base and the size in its PE header (Wine maps most of a module as anonymous memory)."""
import argparse, bisect, collections, json, os, re, struct, subprocess, sys
from pathlib import Path

GAME = re.compile(r"_forever_[\\/]Wow\.exe", re.I)
D3D = ("d3d12core.dll", "d3d12.dll", "dxgi.dll", "d3d11.dll", "nekovk.dll", "winevulkan.dll", "winevulkan.so", "vulkan-1.dll", "libvulkan.so")


def image_size(path):
    """SizeOfImage of a PE file, 0 when it is not one."""
    try:
        with open(path, "rb") as f:
            head = f.read(4096)
        pe = struct.unpack_from("<I", head, 0x3c)[0]
        if head[:2] != b"MZ" or head[pe:pe + 4] != b"PE\0\0":
            return 0
        return struct.unpack_from("<I", head, pe + 24 + 56)[0]
    except (OSError, struct.error):
        return 0


def read_maps(path):
    out = []
    for line in Path(path).read_text(errors="replace").splitlines():
        p = line.split(None, 5)
        a, b = (int(x, 16) for x in p[0].split("-"))
        out.append((a, b, int(p[2], 16), p[5].strip() if len(p) > 5 else ""))
    return sorted(out)


def pe_modules(maps, size_of=image_size):
    """(base, size, name) of every PE image whose first page is mapped from its file."""
    out = []
    for a, _, off, name in maps:
        if off == 0 and re.search(r"\.(exe|dll|drv|sys)$", name, re.I):
            size = size_of(name)
            if size:
                out.append((a, size, os.path.basename(name)))
    return out


class Namer:
    def __init__(self, maps, modmap=()):
        self.maps, self.starts = maps, [m[0] for m in maps]
        self.mods = list(modmap) or pe_modules(maps)

    def __call__(self, ip, dso):
        if ip >= 0xffff800000000000:
            return "Linux kernel"
        base = os.path.basename(dso)
        if base.startswith("ntlayer"):
            return "ntlayer"
        if ".so" in base:
            return base
        for start, size, name in reversed(self.mods):   # latest load wins
            if start <= ip < start + size:
                return name
        i = bisect.bisect_right(self.starts, ip) - 1
        if i >= 0 and self.maps[i][0] <= ip < self.maps[i][1]:
            n = os.path.basename(self.maps[i][3].replace(" (deleted)", ""))
            return n if n and "ntsection" not in n else "unnamed code"
        return "unnamed code"


def category(module, side):
    m = module.lower()
    if module == "Linux kernel":
        return "Linux kernel"
    if m == "wow.exe":
        return "WoW's own code"
    if m.startswith(("libnvidia", "nvapi")):
        return "NVIDIA driver"
    if m.startswith(D3D):
        return "Direct3D/Vulkan layers"
    if module == "unnamed code" or m.startswith("wow_loader"):
        return "unnamed / loader code"
    if m in ("libc.so.6", "libm.so.6", "[vdso]") or m.startswith(("libpthread", "ld-linux")):
        return "Linux C library"
    return "compatibility layer (nekoNT / Wine)"


def load(sample):
    sample = Path(sample)
    run, info = sample.parent, json.loads((sample / "sample.json").read_text())
    cores = collections.Counter()
    for t in info["threads"]:
        cores[t["pid"]] += t["cores"]
    wow = max((int(p) for p, c in info["procs"].items() if GAME.search(str(c))), key=lambda p: cores[p], default=None)
    if wow is None:
        sys.exit(f"{sample}: no WoW process in this sample")
    threads = sorted((t for t in info["threads"] if t["pid"] == wow), key=lambda t: -t["cores"])
    main = wow
    workers = {t["tid"] for t in [t for t in threads if t["tid"] != main][:6]}
    group_of = lambda tid: "main thread" if tid == main else "six busiest others" if tid in workers else "remaining threads"
    group_cores = collections.Counter()
    for t in threads:
        group_cores[group_of(t["tid"])] += t["cores"]
    modmap = []
    log = run / "terminal.log"
    if log.exists():
        for m in re.finditer(r"\[modmap\] (\d+) ([0-9a-f]+) ([0-9a-f]+) (.*)", log.read_text(errors="replace")):
            if int(m.group(1)) == wow:
                modmap.append((int(m.group(2), 16), int(m.group(3), 16), os.path.basename(m.group(4).strip())))
    side = "nekoNT" if run.name.endswith("-profile") else "Proton"
    name = Namer(read_maps(sample / f"maps.{wow}"), modmap)
    text = sample / "perf.txt"
    if not text.exists():
        with open(text, "w") as f:
            subprocess.run(["perf", "script", "-i", str(sample / "perf.data"), "-F", "pid,tid,ip,sym,dso"], stdout=f, stderr=subprocess.DEVNULL, check=True)
    counts = collections.defaultdict(collections.Counter)
    modules = collections.defaultdict(collections.Counter)
    head, first = None, False
    for line in open(text, errors="replace"):
        if not line.startswith("\t"):
            parts = line.split()
            if parts:
                head = tuple(int(x) for x in (parts[0].split("/") if "/" in parts[0] else parts[:2]))
                first = True
            continue
        if first and head[0] == wow:
            m = re.match(r"\s+([0-9a-f]+) (.*?) \((.*)\)\s*$", line)
            if m:
                module = name(int(m.group(1), 16), m.group(3))
                group = group_of(head[1])
                counts[group][category(module, side)] += 1
                modules[group][module] += 1
        first = False
    # cores per (group, category): the group's measured CPU time, split in proportion to its samples
    use = {g: {c: group_cores[g] * n / sum(v.values()) for c, n in v.items()} for g, v in counts.items()}
    procs = []
    for pid, c in cores.most_common(5):
        cmd = str(info["procs"].get(str(pid), ""))
        names = re.findall(r"[\w.\- ]+\.exe|wineserver|ntview-wl|ntgpu|pw-cat", cmd)
        procs.append(("WoW" if pid == wow else (names[-1] if names else cmd[-40:]), c))
    return {"name": f"{side} {run.name.split('-')[1]}", "wow": sum(group_cores.values()), "all": sum(cores.values()),
            "groups": group_cores, "use": use, "modules": modules, "procs": procs}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("samples", nargs="+")
    ap.add_argument("--fps", nargs="*", type=float, default=[])
    a = ap.parse_args()
    if a.fps and len(a.fps) != len(a.samples):
        ap.error("--fps needs one value per sample")
    data = [load(s) for s in a.samples]
    cell = lambda i, cores: f"{cores:6.2f} cores" + (f" {1000 * cores / a.fps[i]:6.2f} ms/f" if a.fps else "")
    width = len(cell(0, 0)) + 4
    row = lambda title, values: print(f"{title:40}" + "".join(f"{cell(i, v):>{width}}" for i, v in enumerate(values)))
    print(f"{'':40}" + "".join(f"{d['name']:>{width}}" for d in data))
    row("all sampled processes", [d["all"] for d in data])
    row("WoW", [d["wow"] for d in data])
    for g in ("main thread", "six busiest others", "remaining threads"):
        print()
        row(g, [d["groups"][g] for d in data])
        cats = sorted({c for d in data for c in d["use"].get(g, {})}, key=lambda c: -max(d["use"].get(g, {}).get(c, 0) for d in data))
        for c in cats:
            row("  " + c, [d["use"].get(g, {}).get(c, 0) for d in data])
    for d in data:
        print(f"\n{d['name']}: busiest processes " + ", ".join(f"{n} {c:.2f}" for n, c in d["procs"]))
        for g in ("main thread", "six busiest others", "remaining threads"):
            total = sum(d["modules"][g].values()) or 1
            print(f"  {g}: " + ", ".join(f"{m} {100 * n / total:.0f}%" for m, n in d["modules"][g].most_common(7)))


if __name__ == "__main__":
    main()
