#!/usr/bin/env python3
"""WoW Forever: Proton-GE against nekoNT on one shared install.

  bench.py install        copy the FrameBench addon into the game
  bench.py run proton     start Battle.net under Proton-GE and record the session
  bench.py run nekont     the same under nekoNT
  bench.py run nekont --set NT_FWSPIN=0
                          nekoNT with one of its settings changed; reported in its own column
  bench.py run nekont --bridge installed
                          nekoNT with today's GPU bridge DLL instead of the test build; its own column
  bench.py run nekont --direct [--nvapi]
  bench.py run proton --profile      and      bench.py run nekont --direct --profile --light      (then compare.py)
                          profile runs record where the CPU time goes by themselves: play as usual and /bench 30 at the spot; each
                          capture gets a sampleN folder with that window's profile
                          WoW makes its Vulkan calls itself (ntlayer-direct, NT_DIRECT=Wow.exe); its own column. A run in which WoW did
                          not go direct is kept aside and left out of the report
  bench.py report         compare every recorded capture
  bench.py waits          what WoW's main thread waited on in the last profile run's samples
  bench.py restore        put settings back if a run was killed before it could

A run sets the same frame-limit settings for both sides and restores every file it changes.
"""
import argparse, hashlib, json, os, re, select, shutil, signal, statistics, subprocess, sys, threading, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
HOME = Path.home()
GAME = Path(os.environ.get("WOW_DIR", "/run/media/mino/paizuri/Games/World of Warcraft/_forever_"))
RESULTS = Path(os.environ.get("WOWBENCH_RESULTS", HERE / "results"))
CONFIG = GAME / "WTF/Config.wtf"
NK_DATA = HOME / ".local/share/nekont"
LIBRARY = NK_DATA / "library.json"
NK_DXVK = NK_DATA / "prefix/dxvk/x64"
NTDLL_PLACE = NK_DATA / "prefix/c/Windows/system32/ntdll.dll"
SYSTEM32 = NK_DATA / "prefix/c/Windows/system32"
GE = HOME / ".steam/steam/compatibilitytools.d/Proton-GE Latest"
PENDING = RESULTS / "pending-restore.json"

# a test build of the GPU bridge DLL (gpu/build-nekovk.sh); used by nekoNT runs when it exists
NVAPI = GE / "files/lib/wine/nvapi/x86_64-windows/nvapi64.dll"
NEKOVK = HERE / "build/nekovk"
NEKOVK_PLACES = (("x64", "system32"), ("i386", "SysWOW64"))

# no vsync, no frame cap, no dynamic resolution; identical for both sides
BENCH_CVARS = {"GxApi": "d3d12", "vsync": "0", "useMaxFPS": "0", "useMaxFPSBk": "0", "useTargetFPS": "0"}

# a separate build in build/ (ntlayer, ntgpu, ntview-wl, nekont) is tested instead of the installed nekoNT when it exists
NK_BIN = Path(os.environ.get("NEKONT_BIN") or (HERE / "build" if (HERE / "build/ntlayer").exists() else HOME / ".local/bin"))
LAUNCH = {
    "proton": [str(HOME / "Games/battlenet/battlenet.sh")],
    "nekont": [str(NK_BIN / "nekont"), "-d", r"C:\Program Files (x86)\Battle.net",
               r"C:\Program Files (x86)\Battle.net\Battle.net Launcher.exe"],
}


# ---------------------------------------------------------------- files we change
def backup(path, saved):
    """Keep a copy of path and note it in the pending list before anything changes it."""
    copy = RESULTS / "backup" / f"{len(saved)}-{path.name}"
    copy.parent.mkdir(parents=True, exist_ok=True)
    if copy.exists():
        copy.chmod(0o644)
        copy.unlink()
    shutil.copy2(path, copy)
    saved.append([str(path), str(copy)])
    PENDING.write_text(json.dumps(saved))


def replace(path, source=None, text=None):
    """Replace a file atomically (works on read-only files), keeping its mode."""
    mode = path.stat().st_mode
    tmp = path.with_name(path.name + ".wowbench-tmp")
    if source is None:
        tmp.write_text(text, newline="")
    else:
        shutil.copyfile(source, tmp)
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def add_file(dest, source, saved):
    """Put a file in place for one run; restore() brings back what was there, or removes it if nothing was."""
    if dest.exists():
        backup(dest, saved)
        replace(dest, source=source)
        return
    saved.append([str(dest), None])
    PENDING.parent.mkdir(parents=True, exist_ok=True)
    PENDING.write_text(json.dumps(saved))
    shutil.copyfile(source, dest)


def restore():
    if not PENDING.exists():
        return
    for target, copy in json.loads(PENDING.read_text()):
        tmp = Path(target + ".wowbench-tmp")
        if tmp.exists():
            tmp.unlink()
        if copy is None:
            Path(target).unlink(missing_ok=True)
            continue
        shutil.copy2(copy, tmp)
        os.replace(tmp, target)
    PENDING.unlink()
    print("restored your settings and DLLs.")


def set_cvars(text, values):
    eol = "\r\n" if "\r\n" in text else "\n"
    lines = text.splitlines()
    for key, value in values.items():
        pat = re.compile(r"^SET\s+%s\s" % re.escape(key), re.I)
        lines = [l for l in lines if not pat.match(l)]
        lines.append(f'SET {key} "{value}"')
    return eol.join(lines) + eol


def prepare(side, saved):
    backup(CONFIG, saved)
    replace(CONFIG, text=set_cvars(CONFIG.read_bytes().decode(), BENCH_CVARS))
    if side != "nekont":
        return
    backup(LIBRARY, saved)
    lib = json.loads(LIBRARY.read_text())
    # debug off: it turns on NT_SLOWCALL tracing. dxvk off leaves NT_DXVK unset, so ntlayer decides per program: games get
    # DXVK/vkd3d-proton, Battle.net and its Agent do not. Forcing NT_DXVK=1 hangs the Agent, and Play never launches.
    lib.setdefault("settings", {}).update(debug=False, gpu=True, dxvk=False)
    replace(LIBRARY, text=json.dumps(lib, indent=4) + "\n")
    if (NEKOVK / "x64/nekovk.dll").exists():
        for arch, folder in NEKOVK_PLACES:
            dll = NK_DATA / "prefix/c/Windows" / folder / "nekovk.dll"
            backup(dll, saved)
            replace(dll, source=NEKOVK / arch / "nekovk.dll")
    # same DXVK/vkd3d builds as the Proton-GE in use
    for dll in sorted(NK_DXVK.glob("*.dll")):
        for sub in ("dxvk", "vkd3d-proton"):
            src = GE / "files/lib/wine" / sub / "x86_64-windows" / dll.name
            if src.is_file() and src.read_bytes() != dll.read_bytes():
                backup(dll, saved)
                replace(dll, source=src)


# ---------------------------------------------------------------- sampling
def running_blockers():
    """Processes that would share the machine, the prefix or the settings files with a run."""
    bad = []
    pat = re.compile(r"(Wow\.exe|Battle\.net[^/]*\.exe|Agent\.exe|wineserver|nekont-manager|/ntlayer |/ntgpu\b)")
    for p in Path("/proc").iterdir():
        if not p.name.isdigit() or int(p.name) == os.getpid():
            continue
        try:
            argv = (p / "cmdline").read_bytes().split(b"\0")
        except OSError:
            continue
        # shells that merely mention these names are not the programs
        if not argv[0] or os.path.basename(argv[0]) in (b"bash", b"sh", b"zsh"):
            continue
        line = b" ".join(argv).decode(errors="replace")
        if pat.search(line):
            bad.append(f"{p.name}  {line[:110]}")
    return bad


def read_kv(path):
    try:
        return {k: int(v) for k, v in (l.split()[:2] for l in path.read_text().splitlines())}
    except (OSError, ValueError):
        return {}


def host_busy():
    v = [int(x) for x in Path("/proc/stat").read_text().split("\n", 1)[0].split()[1:9]]
    return (sum(v) - v[3] - v[4]) / os.sysconf("SC_CLK_TCK")


def gpu_sample():
    try:
        out = subprocess.run(["nvidia-smi", "--query-gpu=utilization.gpu,power.draw,memory.used,clocks.sm",
                              "--format=csv,noheader,nounits"], capture_output=True, text=True, timeout=5).stdout
        util, power, vram, clock = (float(x) for x in out.splitlines()[0].split(","))
        return {"gpu": util, "watts": power, "vram_mb": vram, "sm_mhz": clock}
    except (OSError, ValueError, IndexError, subprocess.TimeoutExpired):
        return {}


class Sampler(threading.Thread):
    """One sample a second: the game's whole cgroup (every helper process counts), plus host and GPU."""

    def __init__(self, unit, out):
        super().__init__(daemon=True)
        self.unit, self.out, self.done = unit, out, threading.Event()
        self.cgroup, self.seen = None, set()

    def find_cgroup(self):
        r = subprocess.run(["systemctl", "--user", "show", "-p", "ControlGroup", "--value", self.unit],
                           capture_output=True, text=True)
        path = r.stdout.strip()
        return Path("/sys/fs/cgroup" + path) if path else None

    def run(self):
        prev = None
        with open(self.out, "w") as f:
            while not self.done.wait(1.0):
                self.cgroup = self.cgroup or self.find_cgroup()
                if not self.cgroup:
                    continue
                cpu = read_kv(self.cgroup / "cpu.stat").get("usage_usec")
                if cpu is None:
                    continue
                cur = (time.monotonic(), cpu / 1e6, host_busy())
                mem = read_kv(self.cgroup / "memory.stat")
                procs = 0
                for pid_file in self.cgroup.rglob("cgroup.procs"):
                    try:
                        for pid in pid_file.read_text().split():
                            procs += 1
                            self.seen.add(Path(f"/proc/{pid}/comm").read_text().strip())
                    except OSError:
                        pass
                if prev:
                    dt = cur[0] - prev[0]
                    row = {"t": time.time(), "cpu_cores": (cur[1] - prev[1]) / dt,
                           "host_cores": (cur[2] - prev[2]) / dt, "procs": procs,
                           "ram_mb": (mem.get("anon", 0) + mem.get("shmem", 0)) / 2**20, **gpu_sample()}
                    f.write(json.dumps(row) + "\n")
                    f.flush()
                prev = cur


# the game itself, under either side; not WowVoiceProxy, and the path as Wine or nekoNT prints it
GAME_CMDLINE = re.compile(rb"_forever_[\\/]Wow\.exe", re.I)


def game_running(cgroup):
    if not cgroup:
        return False
    for pid_file in cgroup.rglob("cgroup.procs"):
        try:
            pids = pid_file.read_text().split()
        except OSError:
            continue
        for pid in pids:
            try:
                if GAME_CMDLINE.search(Path(f"/proc/{pid}/cmdline").read_bytes()):
                    return True
            except OSError:
                pass
    return False


def wait_for_finish(is_running, stream, commands=None):
    """Return on Enter, but not while WoW is open: stopping the run would kill it before it wrote the captures."""
    while True:
        select.select([stream], [], [])
        line = stream.readline()
        word = line.strip().lower()
        if commands and word in commands:
            commands[word]()
            continue
        if not line or word == "force" or not is_running():
            return
        print("WoW is still running, and ending now would lose its unsaved captures. In game type /reload, quit WoW,\n"
              "then press Enter again. (If WoW is stuck, type force and press Enter.)", flush=True)


# ---------------------------------------------------------------- profiling
# nekoNT's own counters, on only for --profile runs: DLL load addresses, system calls, GPU bridge round trips, viewer commits
PROFILE_ENV = {"NT_WAITSTAT": "1", "NT_MODMAP": "1", "NT_SCSTAT": "1", "NTENV_NEKOVK_STATS": "1", "NT_VIEWSTATS": "1"}
TERMINAL_LOG = HOME / ".local/state/nekont/logs/terminal.log"


def profile_env(side, light):
    """The variables a --profile run adds. Proton: none. nekoNT: its own counters, or with --light only the DLL load addresses (needed to name
    code in a sample), so its tracing does not add CPU time to a sample that is compared with Proton's."""
    if side != "nekont":
        return {}
    return {"NT_MODMAP": PROFILE_ENV["NT_MODMAP"]} if light else dict(PROFILE_ENV)


def cgroup_pids(cgroup):
    pids = []
    for f in cgroup.rglob("cgroup.procs"):
        try:
            pids += [int(x) for x in f.read_text().split()]
        except OSError:
            pass
    return pids


def thread_times(pids):
    """{(pid, tid): (CPU seconds, name)} from /proc."""
    out, tick = {}, os.sysconf("SC_CLK_TCK")
    for pid in pids:
        for task in Path(f"/proc/{pid}/task").glob("*"):
            try:
                raw = (task / "stat").read_text()
            except OSError:
                continue
            name = raw[raw.index("(") + 1:raw.rindex(")")]
            f = raw[raw.rindex(")") + 2:].split()
            out[(pid, int(task.name))] = ((int(f[11]) + int(f[12])) / tick, name)
    return out


def cmdline(pid):
    try:
        return Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace").strip()
    except OSError:
        return ""


def log_size():
    return TERMINAL_LOG.stat().st_size if TERMINAL_LOG.exists() else 0


def perf_problem(returncode, data):
    """Why a perf recording cannot be used, or None. A recording perf did not finish has a data size of 0 in its header (offset 48)."""
    if returncode != 0:
        return f"perf ended with status {returncode}"
    try:
        head = data.read_bytes()[:56]
    except OSError:
        return "perf wrote no file"
    if len(head) < 56 or head[:8] != b"PERFILE2" or int.from_bytes(head[48:56], "little") == 0:
        return "perf's file holds no data (the recording was not finished)"
    return None


def next_sample_number(out):
    """1 + the highest sampleN folder (not samples.jsonl, which a glob for sample* also matched)."""
    return 1 + max((int(m.group(1)) for p in out.iterdir() if p.is_dir() and (m := re.fullmatch(r"sample(\d+)", p.name))), default=0)


def sample(cgroup, out, seconds=30):
    """Where the CPU time goes for `seconds`: per thread from /proc, and per function with perf where the kernel allows it."""
    if not cgroup or not game_running(cgroup):
        print("WoW is not running yet.", flush=True)
        return
    d = out / f"sample{next_sample_number(out)}"
    d.mkdir()
    pids = cgroup_pids(cgroup)
    procs = {pid: cmdline(pid) for pid in pids}
    for pid in pids:
        try:
            (d / f"maps.{pid}").write_text(Path(f"/proc/{pid}/maps").read_text())
        except OSError:
            pass
    paranoid = int(Path("/proc/sys/kernel/perf_event_paranoid").read_text())
    perf = None
    if paranoid <= 1:
        perf = subprocess.Popen(["perf", "record", "-F", "499", "-g", "-o", str(d / "perf.data"), "-p", ",".join(map(str, pids)),
                                 "--", "sleep", str(seconds)], stdout=subprocess.DEVNULL, stderr=(d / "perf.log").open("w"))
    else:
        print(f"perf is blocked (kernel.perf_event_paranoid={paranoid}); recording thread times and nekoNT counters only.")
    print(f"sampling for {seconds} s, keep playing...", flush=True)
    log_from, t0, before = log_size(), time.time(), thread_times(pids)
    time.sleep(seconds)
    after, t1 = thread_times(pids), time.time()
    problem = None
    if perf:
        perf.wait()
        problem = perf_problem(perf.returncode, d / "perf.data")
        with (d / "perf.log").open("a") as f:
            f.write(f"perf exit status {perf.returncode}\n")
    threads = [{"pid": k[0], "tid": k[1], "name": after[k][1], "cores": (after[k][0] - before.get(k, (0,))[0]) / (t1 - t0)} for k in after]
    threads.sort(key=lambda x: -x["cores"])
    (d / "sample.json").write_text(json.dumps({"start": t0, "stop": t1, "log_from": log_from, "log_to": log_size(),
                                               "procs": procs, "threads": threads}))
    if problem:
        print(f"SAMPLE FAILED: {problem}. WoW can stay open: go back to the spot and type  sample  again. (details: {d / 'perf.log'})", flush=True)
        return
    got = "perf and " if perf else ""
    print(f"done: {got}thread times saved in {d}. Type sample again for another, or quit WoW and press Enter.", flush=True)


class AutoProfile(threading.Thread):
    """--profile without typing anything during play: perf on the game for its whole life (249 Hz, the same on both sides, so the pair stays
    fair) and every thread's CPU time every 2 s. After the run, cut() turns the window of each /bench capture into a sampleN folder as
    sample() makes it (sample.json, maps.<pid>, perf.txt), which compare.py reads."""

    def __init__(self, sampler, out):
        super().__init__(daemon=True)
        self.sampler, self.out, self.done = sampler, out, threading.Event()
        self.pid, self.sessions, self.snaps, self.procs = None, [], [], {}   # sessions: (pid, data file, perf process, started at, monotonic)
        self.offset = time.time() - time.monotonic()                         # wall clock (WoW's capture times) minus perf's -k mono clock
        self.perf_ok = int(Path("/proc/sys/kernel/perf_event_paranoid").read_text()) <= 1

    def find_game(self):
        for pid in cgroup_pids(self.sampler.cgroup):
            try:
                if GAME_CMDLINE.search(Path(f"/proc/{pid}/cmdline").read_bytes()):
                    return pid
            except OSError:
                pass
        return None

    def start_perf(self, pid):
        self.pid = pid
        if not self.perf_ok:
            return
        data = self.out / f"session{len(self.sessions) + 1}.data"
        with (self.out / "perf.log").open("a") as log:
            p = subprocess.Popen(["perf", "record", "-F", "249", "-g", "-k", "mono", "-o", str(data), "-p", str(pid)],
                                 stdout=subprocess.DEVNULL, stderr=log)
        self.sessions.append((pid, data, p, time.monotonic()))
        print(f"profiling WoW (pid {pid}) for the whole session.", flush=True)

    def run(self):
        maps_at = 0
        while not self.done.wait(2.0):
            if not self.sampler.cgroup:
                continue
            if self.pid is None or not Path(f"/proc/{self.pid}").exists():
                pid = self.find_game()
                if pid and pid != self.pid:
                    self.start_perf(pid)
            if self.pid is None:
                continue
            pids = cgroup_pids(self.sampler.cgroup)
            for p in pids:
                if p not in self.procs:
                    self.procs[p] = cmdline(p)
            self.snaps.append((time.monotonic(), thread_times(pids)))
            if time.monotonic() - maps_at > 20:
                try:
                    (self.out / f"maps.{self.pid}").write_text(Path(f"/proc/{self.pid}/maps").read_text())
                    maps_at = time.monotonic()
                except OSError:
                    pass

    def stop(self):
        self.done.set()
        self.join(timeout=10)
        for _, _, p, _ in self.sessions:
            if p.poll() is None:
                p.send_signal(signal.SIGINT)   # perf writes its header on SIGINT; it also stops by itself when WoW exits
            try:
                p.wait(timeout=60)
            except subprocess.TimeoutExpired:
                p.kill()

    def cut(self, captures):
        if not self.perf_ok:
            print("perf was blocked (kernel.perf_event_paranoid > 1): no profile, frame rates only.")
            return
        for c in captures:
            w1 = c["stop"] - self.offset                     # WoW's stop time is whole seconds, rounded down: the window stays inside the capture
            w0 = w1 - c["elapsed"] + 1
            sess = [s for s in self.sessions if s[3] <= w0]
            before = [s for s in self.snaps if s[0] <= w0]
            after = [s for s in self.snaps if s[0] >= w1]
            if not sess or not before or not after:
                print(f"no profile for capture {c['label']}: WoW was not being recorded for all of it")
                continue
            pid, data, p, _ = sess[-1]
            problem = perf_problem(0 if p.returncode in (None, 0, -signal.SIGINT) else p.returncode, data)   # perf re-raises the SIGINT that ends it
            if problem:
                print(f"no profile for capture {c['label']}: {problem} (details: {self.out / 'perf.log'})")
                continue
            (t0, a), (t1, b) = before[-1], after[0]
            threads = [{"pid": k[0], "tid": k[1], "name": b[k][1], "cores": (b[k][0] - a.get(k, (0,))[0]) / (t1 - t0)} for k in b]
            threads.sort(key=lambda x: -x["cores"])
            d = self.out / f"sample{next_sample_number(self.out)}"
            d.mkdir()
            if (self.out / f"maps.{pid}").exists():
                shutil.copyfile(self.out / f"maps.{pid}", d / f"maps.{pid}")
            with open(d / "perf.txt", "w") as f:
                r = subprocess.run(["perf", "script", "-i", str(data), "--time", f"{w0:.6f},{w1:.6f}", "-F", "pid,tid,ip,sym,dso"],
                                   stdout=f, stderr=subprocess.PIPE, text=True)
            (d / "sample.json").write_text(json.dumps({"start": w0 + self.offset, "stop": w1 + self.offset, "label": c["label"],
                                                       "procs": {str(k): v for k, v in self.procs.items()}, "threads": threads}))
            lines = sum(1 for line in open(d / "perf.txt", errors="replace") if line and not line.startswith(("\t", "\n")))
            print(f"profile of capture {c['label']}: {lines} samples over {w1 - w0:.0f} s -> {d}" + (f" (perf script: {r.stderr.strip()[:200]})" if r.returncode else ""))
        for _, data, _, _ in self.sessions:   # the whole-session recordings are large; the cut windows are what is kept
            if any(self.out.glob("sample[0-9]*/perf.txt")):
                data.unlink(missing_ok=True)


# ---------------------------------------------------------------- waits
def parse_waits(text, pid):
    """{tid: {"main": bool, "intervals": [(wall ms, cpu ms, [rows])]}} from the [waitstat] lines of one process."""
    threads, open_rows = {}, {}
    for line in text.splitlines():
        # other stderr writers can share a line, so the tags are searched for, not anchored
        m = re.search(r"\[waitstat\] (\d+) (\d+) main=(\d) interval_ms=(\d+) cpu_ms=(\d+)", line)
        if m and m.group(1) == str(pid):
            t = threads.setdefault(int(m.group(2)), {"main": m.group(3) == "1", "intervals": []})
            rows = []
            t["intervals"].append((int(m.group(4)), int(m.group(5)), rows))
            open_rows[int(m.group(2))] = rows
            continue
        m = re.search(r"\[ws\] (\d+) (\d+) total_us=(\d+) n=(\d+) max_us=(\d+) waker=(\d+) call=(.+?) site=(\S*)(?: key=(\S+))?", line)
        if m and m.group(1) == str(pid) and int(m.group(2)) in open_rows:
            open_rows[int(m.group(2))].append({"us": int(m.group(3)), "n": int(m.group(4)), "max": int(m.group(5)),
                                               "waker": int(m.group(6)), "call": m.group(7), "site": m.group(8), "key": m.group(9) or ""})
    return threads


def summarize_thread(t, top=10):
    # a thread's first report in the sampled slice reaches back before the sample began
    use = t["intervals"][1:] or t["intervals"]
    wall, cpu = sum(i[0] for i in use), sum(i[1] for i in use)
    rows = {}
    for _, _, rr in use:
        for r in rr:
            if r["key"]:
                continue   # listed per lock by lock_summary
            k = (r["call"], r["waker"], r["site"])
            a = rows.setdefault(k, [0, 0, 0])
            a[0] += r["us"]; a[1] += r["n"]; a[2] = max(a[2], r["max"])
    lines = [f"  measured {wall / 1000:.1f} s; on a CPU {100 * cpu / wall:.0f}% of it"]
    lines.append("  % of time   calls/s   longest ms  call [woken by thread]   called from")
    for (call, waker, site), (us, n, mx) in sorted(rows.items(), key=lambda x: -x[1][0])[:top]:
        lines.append(f"  {us / 10 / wall:8.1f}%  {n * 1000 / wall:8.0f}  {mx / 1000:10.1f}  {call}{f' [{waker}]' if waker else ''}   {site}")
    return lines, rows


def waits(directory=None):
    d = Path(directory) if directory else max(RESULTS.glob("*-profile"), default=None)
    if not d or not list(d.glob("sample*/sample.json")):
        sys.exit("no profile sample found. Run: bench.py run nekont --profile, then type sample during play.")
    log = (d / "terminal.log").read_bytes()
    for sf in sorted(d.glob("sample*/sample.json")):
        r = json.loads(sf.read_text())
        pid = next((int(p) for p, c in r["procs"].items() if GAME_CMDLINE.search(c.encode())), None)
        threads = parse_waits(log[r["log_from"]:r["log_to"]].decode(errors="replace"), pid)
        main = next((tid for tid, t in threads.items() if t["main"]), None)
        out = [f"== {d.name}/{sf.parent.name}: WoW pid {pid}"]
        if main is None:
            out.append("no wait data for WoW's main thread in this sample")
        else:
            lines, rows = summarize_thread(threads[main], 14)
            out += [f"main thread {main}", *lines]
            woke = {}
            for (call, waker, site), (us, n, mx) in rows.items():
                if waker and waker != main:
                    woke[waker] = woke.get(waker, 0) + us
            workers = [w for w, _ in sorted(woke.items(), key=lambda x: -x[1])[:6] if w in threads]
            for title, group in (("main thread", [main]), ("threads that woke it", workers)):
                if group:
                    loaded = d / "nekovk.dll" if (d / "nekovk.dll").exists() else HERE.parent.parent / "gpu/out/nekovk.dll"
                    out += [f"\nlocks, {title}:", *lock_summary(threads, group, lambda a: nekovk_symbol(a, loaded))]
            for waker, us in sorted(woke.items(), key=lambda x: -x[1])[:3]:
                if waker in threads:
                    out += [f"\nthread {waker}, which woke the main thread out of {us / 1e6:.1f} s of waiting", *summarize_thread(threads[waker], 6)[0]]
        text = "\n".join(out)
        (sf.parent / "waits.txt").write_text(text + "\n")
        print(text)


def lock_summary(threads, tids, symbol=lambda x: x):
    """Short and long keyed-event waits of these threads grouped by lock address, and the sampled callers of the short ones."""
    keys, callers, wall = {}, {}, 0
    for tid in tids:
        use = threads[tid]["intervals"][1:] or threads[tid]["intervals"]
        wall += sum(i[0] for i in use)
        for _, _, rr in use:
            for r in rr:
                if not r["key"]:
                    continue
                if r["call"].startswith("(sampled)"):
                    c = callers.setdefault((r["key"], r["site"]), 0)
                    callers[(r["key"], r["site"])] = c + r["n"]
                else:
                    a = keys.setdefault(r["key"], [0, 0])
                    a[0] += r["us"]; a[1] += r["n"]
    total_n = sum(v[1] for v in keys.values()) or 1
    lines = [f"  keyed-event waits of {len(tids)} threads, by lock address:", "  share of waits   % of thread time   waits/s per thread   lock"]
    for key, (us, n) in sorted(keys.items(), key=lambda x: -x[1][1])[:6]:
        lines.append(f"  {100 * n / total_n:13.1f}%  {us / 10 / wall:16.1f}%  {n * 1000 / wall:18.0f}   {symbol(key)}")
    total_c = sum(callers.values()) or 1
    lines.append(f"  sampled callers ({sum(callers.values())} samples, nearest caller first):")
    for (key, site), n in sorted(callers.items(), key=lambda x: -x[1])[:6]:
        lines.append(f"  {100 * n / total_c:6.1f}%  lock {symbol(key)}  from {' < '.join(symbol(a) for a in site.split('<') if a)}")
    return lines


def nekovk_symbol(text, dll=HERE.parent.parent / "gpu/out/nekovk.dll"):
    """Name an address inside our bridge DLL (module+0xoff) from its symbol table; anything else unchanged."""
    m = re.fullmatch(r"nekovk\.dll\+0x([0-9a-f]+)", text)
    if not m or not dll.exists():
        return text
    tables = nekovk_symbol.__dict__.setdefault("tables", {})
    if dll not in tables:
        data = dll.read_bytes()
        pref = int.from_bytes(data[int.from_bytes(data[0x3c:0x40], "little") + 48:][:8], "little")
        out = subprocess.run(["x86_64-w64-mingw32-nm", "-n", str(dll)], capture_output=True, text=True).stdout
        tables[dll] = [(int(p[0], 16) - pref, p[2]) for p in (l.split(None, 2) for l in out.splitlines()) if len(p) == 3 and not p[2].startswith(".")]
    off = int(m.group(1), 16)
    best = max((t for t in tables[dll] if t[0] <= off), default=None)
    return f"nekovk.dll!{best[1]}+{off - best[0]:#x}" if best else text


# ---------------------------------------------------------------- captures
def parse_captures(text):
    runs = []
    for blob in re.findall(r'"(FB1\|[^"]*)"', text):
        r = dict(field.split("=", 1) for field in blob.split("|")[1:])
        r["frames"] = [int(x) for x in r["frames"].split(",")]
        r["start"], r["stop"], r["elapsed"] = int(r["start"]), int(r["stop"]), float(r["elapsed"])
        runs.append(r)
    return runs


def collect(since, until):
    found = []
    for f in GAME.glob("WTF/Account/*/SavedVariables/FrameBench.lua"):
        found += [r for r in parse_captures(f.read_text(errors="replace")) if since <= r["start"] <= until]
    return found


def went_direct(logs):
    """True when one of the log texts holds the line ntlayer-direct prints once WoW itself has the direct driver."""
    return any(re.search(r"\[gpu\] route: direct driver \[\d+ wow\.exe\]", text, re.I) for text in logs)


def ntdll_label(path):
    return "ntdll=" + hashlib.sha256(path.read_bytes()).hexdigest()[:8]


def ntdll_took(wanted, installed, logs):
    """Why a --ntdll run did not test that file, or None. Checked before restore(): the prefix's file at the end of the run must still be the
    one asked for, and nekoNT must have reported the user-mode timer it exists for."""
    if not installed.is_file() or installed.read_bytes() != wanted.read_bytes():
        return "the prefix's ntdll.dll was replaced during the run"
    if not any(re.search(r"\[qpc\] \d+ user-mode timer on", text) for text in logs):
        return "nekoNT never reported the user-mode timer on"
    return None


def trace_env():
    """--trace (Proton): Wine records the registry, device list and kernel graphics requests of every process. Proton keeps a WINEDEBUG it
    is given. The log is large and local; it is never a benchmark result."""
    return {"WINEDEBUG": "+pid,+reg,+setupapi,+d3dkmt,+loaddll"}


def add_system32(paths, saved):
    """Other test DLLs for one run: each replaces the same-named file in the environment's system32; restore() brings the old one back."""
    for path in paths:
        dest = SYSTEM32 / path.name
        if not dest.is_file():
            restore()
            sys.exit(f"--system32: the environment has no {path.name} to replace")
        add_file(dest, path, saved)


def system32_took(paths):
    """Why a --system32 run did not test those files, or None. Checked before restore()."""
    gone = [p.name for p in paths if not (SYSTEM32 / p.name).is_file() or (SYSTEM32 / p.name).read_bytes() != p.read_bytes()]
    return "replaced during the run: " + ", ".join(gone) if gone else None


def judge_profile(wanted, installed, logs, out):
    """The --ntdll check for a profile run, which has no captures to set aside: a failed one is said and marked in the run's folder."""
    why = ntdll_took(wanted, installed, logs)
    if why:
        print(f"INVALID RUN: {why}. Do not use this profile.")
        (out / "INVALID.txt").write_text(why + "\n")
    return not why


def run(side, profile=False, settings=(), bridge=None, direct=False, nvapi=False, light=False, ntdll=None, system32=(), trace=False):
    global NEKOVK
    if bridge == "installed":   # the nekovk.dll already in the environment: nothing is swapped in
        NEKOVK = Path("/nonexistent")
    if PENDING.exists():
        sys.exit("a previous run was not restored. First run: bench.py restore")
    bad = running_blockers()
    if bad:
        sys.exit("close these first, so both sides start from the same state:\n  " + "\n  ".join(bad[:15]))
    for need in (CONFIG, Path(LAUNCH[side][0]), GAME / "Interface/AddOns/FrameBench/FrameBench.lua"):
        if not need.exists():
            sys.exit(f"missing: {need}" + ("  (run: bench.py install)" if need.suffix == ".lua" else ""))

    out = RESULTS / f"{time.strftime('%Y%m%d-%H%M%S')}-{side}" if not profile else RESULTS / f"{time.strftime('%Y%m%d-%H%M%S')}-{'profile' if side == 'nekont' else 'protonprofile'}"
    out.mkdir(parents=True)
    unit = f"wowbench-{out.name}.scope"
    if side == "nekont":
        binary = (NK_BIN / "nekont").resolve().parent / "ntlayer"
        info = f"{binary} {hashlib.sha256(binary.read_bytes()).hexdigest()}"
        if (NEKOVK / "x64/nekovk.dll").exists():
            for arch, _ in NEKOVK_PLACES:
                dll = NEKOVK / arch / "nekovk.dll"
                info += f"\n{dll} {hashlib.sha256(dll.read_bytes()).hexdigest()}"
            shutil.copyfile(NEKOVK / "x64/nekovk.dll", out / "nekovk.dll")   # names lock addresses from this run later
            print(f"testing GPU bridge DLL: {NEKOVK}")
        if direct:
            other = binary.with_name("ntlayer-direct")
            if not other.exists() or not (NEKOVK / "x64/nekovk.dll").exists():
                sys.exit(f"--direct needs {other} (tools/wowbench/build-nekont.sh) and the test DLL (gpu/build-nekovk.sh)")
            info += f"\n{other} {hashlib.sha256(other.read_bytes()).hexdigest()}"
        if nvapi:
            if not NVAPI.is_file():
                sys.exit(f"--nvapi needs {NVAPI}")
            info += f"\n{NVAPI} {hashlib.sha256(NVAPI.read_bytes()).hexdigest()}"
        if ntdll:
            info += f"\n{ntdll} {hashlib.sha256(ntdll.read_bytes()).hexdigest()}"
        for p in system32:
            info += f"\n{p} {hashlib.sha256(p.read_bytes()).hexdigest()}"
        (out / "nekont-build.txt").write_text(info + "\n")
        print(f"testing nekoNT build: {binary}")
    since, saved, sampler, autoprof = int(time.time()), [], None, None
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NT_", "DXVK_", "VKD3D_", "MANGOHUD"))}
    if side == "nekont":
        env["NT_VKPACE"] = "0"   # otherwise a visible window is paced to about the refresh rate
    if direct:
        env["NT_DIRECT"] = "Wow.exe"
        print("WoW will make its Vulkan calls itself (NT_DIRECT=Wow.exe)")
    env.update(x.split("=", 1) for x in settings)
    if trace:
        env.update(trace_env())
        print("recording the Windows requests (a large local log in this run's folder): only start WoW to character selection, then quit")
    column = " ".join([side, *(["direct"] if direct else []), *(["nvapi"] if nvapi else []), *sorted(settings), *([f"bridge={bridge}"] if bridge else []), *([ntdll_label(ntdll)] if ntdll else []), *(f"{p.name}={hashlib.sha256(p.read_bytes()).hexdigest()[:8]}" for p in system32), *(["trace"] if trace else []), *(["profile-run"] if profile else [])])   # a changed setting is never averaged with the plain runs
    if settings:
        print("with " + " ".join(sorted(settings)))
    if profile:
        env.update(profile_env(side, light))
    try:
        prepare(side, saved)
        if nvapi:   # Proton-GE's NVIDIA API library, which nekoNT does not ship
            add_file(NK_DXVK / "nvapi64.dll", NVAPI, saved)
            print("WoW can load Proton-GE's nvapi64.dll in this run")
        if ntdll:
            add_file(NTDLL_PLACE, ntdll, saved)
            print(f"testing ntdll.dll: {ntdll}")
        add_system32(system32, saved)
        for p in system32:
            print(f"testing {p.name}: {p}")
        sampler = Sampler(unit, out / "samples.jsonl")
        sampler.start()
        if profile:
            autoprof = AutoProfile(sampler, out)
            autoprof.start()
            if not autoprof.perf_ok:
                print("perf is blocked (kernel.perf_event_paranoid > 1): this profile run will record frame rates and thread times only.")
        with open(out / "launch.log", "w") as log:
            subprocess.Popen(["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit={unit}", "--"]
                             + LAUNCH[side], env=env, stdout=log, stderr=log, stdin=subprocess.DEVNULL,
                             start_new_session=True)
        print(f"\nBattle.net is starting under {side}. Press Play and load your character.")
        print("Then in game chat:\n"
              f"  /bench {30 if profile else 120} <scene name>      then /reload when it says done\n"
              "When you have finished every scene, quit WoW, then press Enter here.\n"
              + ("(Profile run: where the CPU time goes is recorded by itself for each /bench; nothing to type here.)\n" if profile else ""), flush=True)
        wait_for_finish(lambda: game_running(sampler.cgroup), sys.stdin)
    finally:
        # a second Ctrl+C must not cut off the cleanup and leave your files changed
        old_sigint = signal.signal(signal.SIGINT, signal.SIG_IGN)
        if autoprof:
            autoprof.stop()
        if sampler:
            sampler.done.set()
            sampler.join(timeout=10)
            (out / "processes.txt").write_text("\n".join(sorted(sampler.seen)) + "\n")
        subprocess.run(["systemctl", "--user", "stop", unit], capture_output=True)   # Battle.net stays up otherwise
        time.sleep(2)
        for name in ("Logs/gx.log", "WTF/Config.wtf"):
            src = GAME / name
            if src.exists() and src.stat().st_mtime >= since:
                text = src.read_text(errors="replace")
                (out / Path(name).name).write_text(re.sub(r"(?m)^SET account.*\n?", "", text))
                if name.endswith("gx.log"):
                    for line in re.findall(r"(GpuInfo: .*|Using shader family \w+|NVIDIA driver_version.*)", text):
                        print(f"  WoW reported: {line}")
        captures = collect(since, int(time.time()))
        if profile:   # perf ran for the whole session on both sides: the captures go in a "profile-run" column of their own
            autoprof.cut(captures)
            if TERMINAL_LOG.exists():
                shutil.copyfile(TERMINAL_LOG, out / "terminal.log")
            if ntdll:   # before restore(): the file in the prefix is what is judged
                judge_profile(ntdll, NTDLL_PLACE, [p.read_text(errors="replace") for p in (out / "launch.log", TERMINAL_LOG)
                                                   if p.exists() and p.stat().st_mtime >= since], out)
        name = "captures.json"
        if direct or ntdll:   # the launcher sends nekoNT's messages to its terminal log, so look there as well as in what we captured
            logs = [p.read_text(errors="replace") for p in (out / "launch.log", TERMINAL_LOG)
                    if p.exists() and p.stat().st_mtime >= since]
            if TERMINAL_LOG.exists():
                shutil.copyfile(TERMINAL_LOG, out / "terminal.log")
            why_ntdll = ntdll_took(ntdll, NTDLL_PLACE, logs) if ntdll else None
            why_ntdll = why_ntdll or system32_took(system32)
            if why_ntdll:
                name = "captures-invalid.json"
                print(f"INVALID RUN: {why_ntdll}, so these captures are left out of the report.")
            if direct and not went_direct(logs):
                name = "captures-invalid.json"   # report() does not read it
                print("INVALID RUN: WoW did not report the direct driver, so these captures are left out of the report. "
                      f"See the route lines in {out / 'terminal.log'}")
        (out / name).write_text(json.dumps({"side": column, "captures": captures}))
        restore()
        signal.signal(signal.SIGINT, old_sigint)
    if profile:
        print(f"profile data: {out}")
    elif not captures:
        print(f"no captures found. Did you /bench and then /reload? ({out})")
    for c in captures:
        print(f"  {c['label']}: {len(c['frames'])} frames in {c['elapsed']:.0f} s -> {out}")


# ---------------------------------------------------------------- report
# what WoW itself detected at startup (Logs/gx.log); the addon cannot see these
GX_FACTS = {"system memory": r"([\d.]+ GB) System Memory", "GPU vendor id": r"Adapter 0: .*?vendor:(0x\w+)",
            "shader family": r"Using shader family (\w+)", "main monitor refresh": r"Monitor 0 .*?Refresh Rate\((\w+)\)"}


def gx_facts(text):
    return {name: m.group(1) for name, pat in GX_FACTS.items() if (m := re.search(pat, text))}


def pct(ordered, q):
    return ordered[min(len(ordered) - 1, int(q * len(ordered)))]


def low_fps(ordered, share):
    """Average FPS over the slowest `share` of frames."""
    worst = ordered[-max(1, int(len(ordered) * share)):]
    return 1e6 * len(worst) / sum(worst)


def stats(c):
    o = sorted(c["frames"])
    med = pct(o, 0.5)
    return {"seconds recorded": sum(o) / 1e6,   # shorter than asked when /reload or quitting cut a capture off
            "avg fps":1e6 * len(o) / sum(o), "1% low fps": low_fps(o, 0.01), "0.1% low fps": low_fps(o, 0.001),
            "median ms": med / 1000, "p99 ms": pct(o, 0.99) / 1000, "worst ms": o[-1] / 1000,
            "hitches/min": sum(1 for x in o if x > max(2 * med, 25000)) * 60e6 / sum(o)}


def host_stats(samples, c):
    window = [s for s in samples if c["start"] + 1 <= s["t"] <= c["stop"]]
    names = {"cpu_cores": "CPU cores (game tree)", "host_cores": "CPU cores (whole host)", "gpu": "GPU %",
             "watts": "GPU watts", "sm_mhz": "GPU MHz", "vram_mb": "VRAM MB (whole GPU)", "ram_mb": "RAM MB (game tree)"}
    out = {}
    for key, name in names.items():
        values = [s[key] for s in window if key in s]
        if values:
            out[name] = statistics.fmean(values)
    return out


def report():
    rows = []
    for d in sorted(RESULTS.glob("*/captures.json")):
        data = json.loads(d.read_text())
        sf = d.parent / "samples.jsonl"
        samples = [json.loads(l) for l in sf.read_text().splitlines()] if sf.exists() else []
        for c in data["captures"]:
            gx = d.parent / "gx.log"
            rows.append({"side": data["side"], "dir": d.parent.name, "c": c,
                         "gx": gx_facts(gx.read_text(errors="replace")) if gx.exists() else {},
             "m": {**stats(c), **host_stats(samples, c)}})
    if not rows:
        sys.exit("no captures yet.")
    lines = ["# WoW Forever: Proton-GE vs nekoNT", ""]
    for label in sorted({r["c"]["label"] for r in rows}):
        group = [r for r in rows if r["c"]["label"] == label]
        lines += [f"## {label}", ""]
        # anything that differs between captures of one scene makes them less comparable
        keys = sorted({k for r in group for k in r["c"] if k.startswith("cvar_")} | {"screen", "build", "zone"})
        for k in keys:
            if len({r["c"].get(k) for r in group}) > 1:
                lines.append("- WARNING `%s` differs: %s" % (k, ", ".join(f"{r['side']}={r['c'].get(k)}" for r in group)))
        for name in GX_FACTS:
            if len({r["gx"].get(name) for r in group}) > 1:
                lines.append("- WARNING WoW detected a different %s: %s" % (name, ", ".join(f"{r['side']}={r['gx'].get(name)}" for r in group)))
        for r in group:
            skew = (r["c"]["stop"] - r["c"]["start"]) - r["c"]["elapsed"]
            if abs(skew) > 2:   # both are guest clocks, but one is wall time and one the performance counter
                lines.append(f"- WARNING {r['dir']}: game timer and wall clock differ by {skew:.1f} s")
        lines.append("")
        order = {"proton": 0, "nekont": 1}
        sides = sorted({r["side"] for r in group}, key=lambda s: (order.get(s, 2), s))
        base, others = sides[0], sides[1:]
        lines.append("| Metric (median of runs) | " + " | ".join(
            [f"{s} (n={sum(r['side'] == s for r in group)})" for s in sides] + [f"{s} vs {base}" for s in others]) + " |")
        lines.append("|---" * (len(sides) + len(others) + 1) + "|")
        for metric in dict.fromkeys(k for r in group for k in r["m"]):
            med = {}
            for s in sides:
                v = [r["m"][metric] for r in group if r["side"] == s and metric in r["m"]]
                med[s] = statistics.median(v) if v else None
            cells = ["-" if med[s] is None else f"{med[s]:.1f}" for s in sides]
            for s in others:
                a, b = med[base], med[s]
                cells.append(f"{(b - a) / a * 100:+.1f}%" if a and b is not None else "-")
            lines.append(f"| {metric} | " + " | ".join(cells) + " |")
        lines += ["", "Each run (average / 1% low fps):"]
        lines += [f"- {r['dir']}: {r['m']['avg fps']:.1f} / {r['m']['1% low fps']:.1f}" for r in group]
        lines.append("")
    text = "\n".join(lines)
    (RESULTS / "report.md").write_text(text)
    print(text)


def install():
    dest = GAME / "Interface/AddOns/FrameBench"
    shutil.copytree(HERE / "FrameBench", dest, dirs_exist_ok=True)
    print(f"installed {dest}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["install", "run", "report", "restore", "waits"])
    ap.add_argument("side", nargs="?", choices=["proton", "nekont"])
    ap.add_argument("--profile", action="store_true", help="also record where CPU time goes, for each /bench capture (nothing to type during the run)")
    ap.add_argument("--light", action="store_true", help="with --profile on nekont: leave nekoNT's own tracing off, to compare with a Proton sample")
    ap.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help="a variable for this run: NT_... for nekont, VKD3D_... for proton")
    ap.add_argument("--bridge", choices=["installed"], help="nekont only: keep the environment's own nekovk.dll instead of the test build")
    ap.add_argument("--direct", action="store_true", help="nekont only: WoW calls the graphics driver itself (ntlayer-direct)")
    ap.add_argument("--nvapi", action="store_true", help="nekont only: add Proton-GE's nvapi64.dll for this run")
    ap.add_argument("--ntdll", type=Path, help="nekont only: use this ntdll.dll for this run (tools/wowbench/build-ntdll.sh)")
    ap.add_argument("--trace", action="store_true", help="proton only: record the registry, device and graphics requests (large log)")
    ap.add_argument("--system32", type=Path, action="append", default=[], metavar="DLL", help="nekont only: swap in this system32 DLL for this run")
    a = ap.parse_args()
    if a.command == "run":
        if not a.side:
            ap.error("run needs a side: proton or nekont")
        if a.light and not (a.profile and a.side == "nekont"):
            ap.error("--light goes with --profile on nekont")
        want = r"NT(ENV)?_\w+=.*" if a.side == "nekont" else r"VKD3D_\w+=.*"   # each side takes only its own layer's variables
        if a.set and not all(re.fullmatch(want, x) for x in a.set):
            ap.error("--set takes NT_NAME=VALUE for nekont, VKD3D_NAME=VALUE for proton")
        if a.bridge and a.side != "nekont":
            ap.error("--bridge is for nekont")
        if a.direct and (a.side != "nekont" or a.bridge):
            ap.error("--direct is for nekont, with the test DLL (not --bridge installed)")
        if a.nvapi and a.side != "nekont":
            ap.error("--nvapi is for nekont")
        if a.ntdll and (a.side != "nekont" or not a.ntdll.is_file()):
            ap.error("--ntdll is for nekont and needs an existing file")
        if a.system32 and (a.side != "nekont" or a.profile or not all(p.is_file() for p in a.system32)):
            ap.error("--system32 is for a nekont benchmark run and needs existing files")
        if a.trace and (a.side != "proton" or a.profile):
            ap.error("--trace is for a proton run")
        run(a.side, a.profile, a.set, a.bridge, a.direct, a.nvapi, light=a.light, ntdll=a.ntdll.resolve() if a.ntdll else None,
            system32=[p.resolve() for p in a.system32], trace=a.trace)
    else:
        {"install": install, "report": report, "restore": restore, "waits": waits}[a.command]()


if __name__ == "__main__":
    main()
