#!/usr/bin/env python3
"""tools/wowbench/bench.py --ntdll: a test ntdll.dll for one run. Temporary folders only; never the user's files."""
import hashlib
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools/wowbench"))
import bench   # noqa: E402

bad = []
ON = "[qpc] 1234 user-mode timer on\n"
with tempfile.TemporaryDirectory() as t:
    t = Path(t)
    bench.RESULTS, bench.PENDING = t / "results", t / "results/pending-restore.json"
    wanted, installed = t / "new-ntdll.dll", t / "ntdll.dll"
    wanted.write_bytes(b"NEW"), installed.write_bytes(b"OLD")
    saved = []
    bench.add_file(installed, wanted, saved)
    if installed.read_bytes() != b"NEW":
        bad.append("not swapped in")
    if bench.ntdll_took(wanted, installed, ["noise\n", ON]) is not None:
        bad.append("a good run was refused")
    why = bench.ntdll_took(wanted, installed, ["noise\n[qpc] 1 user-mode timer off: NT_NOUSERQPC\n"])
    if not why or "timer" not in why:
        bad.append(f"no 'timer on' line was accepted: {why}")
    installed.write_bytes(b"OLD")   # a launcher put its own file back during the run
    why = bench.ntdll_took(wanted, installed, [ON])
    if not why or "replaced" not in why:
        bad.append(f"a replaced ntdll was accepted: {why}")
    installed.unlink()
    if not bench.ntdll_took(wanted, installed, [ON]):
        bad.append("a missing ntdll was accepted")
    bench.restore()
    if installed.read_bytes() != b"OLD":
        bad.append("old ntdll not restored")
    # a profile run that did not test the file is marked in its folder; a good one is not
    for logs, good in (([ON], True), (["nothing\n"], False)):
        out = t / ("good" if good else "bad")
        out.mkdir()
        installed.write_bytes(b"NEW")
        if bench.judge_profile(wanted, installed, logs, out) is not good or (out / "INVALID.txt").exists() is good:
            bad.append(f"judge_profile good={good}")
    installed.write_bytes(b"OLD")

    # --system32: other test DLLs for one run, each swapped in and checked at the end
    extra, place = t / "build/cfgmgr32.dll", t / "sys32"
    extra.parent.mkdir(); place.mkdir()
    extra.write_bytes(b"NEWCFG"); (place / "cfgmgr32.dll").write_bytes(b"OLDCFG")
    bench.SYSTEM32 = place
    saved = []
    bench.add_system32([extra], saved)
    if (place / "cfgmgr32.dll").read_bytes() != b"NEWCFG":
        bad.append("system32 dll not swapped in")
    if bench.system32_took([extra]) is not None:
        bad.append("a good system32 swap was refused")
    (place / "cfgmgr32.dll").write_bytes(b"OLDCFG")
    why = bench.system32_took([extra])
    if not why or "cfgmgr32.dll" not in why:
        bad.append(f"a replaced system32 dll was accepted: {why}")
    bench.restore()
    if (place / "cfgmgr32.dll").read_bytes() != b"OLDCFG":
        bad.append("old system32 dll not restored")
    unknown = t / "build/nothing-like-it.dll"; unknown.write_bytes(b"X")
    try:
        bench.add_system32([unknown], [])
        bad.append("a dll the environment does not have was added")
    except SystemExit:
        pass
    bench.restore()

    label = bench.ntdll_label(wanted)
    if label != "ntdll=" + hashlib.sha256(b"NEW").hexdigest()[:8]:
        bad.append(f"label {label}")

    for argv, ok in ((["run", "proton", "--ntdll", str(wanted)], False),
                     (["run", "nekont", "--bridge", "installed", "--ntdll", str(wanted)], True),
                     (["run", "nekont", "--ntdll", str(t / "nothing.dll")], False),
                     (["run", "nekont", "--direct", "--ntdll", str(wanted)], True),
                     (["run", "nekont", "--direct", "--profile", "--light", "--ntdll", str(wanted)], True),
                     (["run", "proton", "--profile", "--ntdll", str(wanted)], False),
                     (["run", "nekont", "--direct", "--system32", str(extra), "--ntdll", str(wanted)], True),
                     (["run", "proton", "--system32", str(extra)], False),
                     (["run", "nekont", "--system32", str(t / "absent.dll")], False),
                     (["run", "nekont", "--direct"], True)):
        sys.argv = ["bench.py", *argv]
        got = []
        bench.run = lambda *a, **k: got.append((a, k))
        try:
            bench.main()
            code = 0
        except SystemExit as e:
            code = e.code
        want_path = wanted if "--ntdll" in argv else None
        if ok and "--system32" in argv and got and got[0][1].get("system32") != [extra]:
            bad.append(f"{argv}: system32 {got[0][1].get('system32')}")
        if ok and (code or not got or got[0][1].get("ntdll") != want_path):
            bad.append(f"{argv}: exit {code}, call {got}")
        if not ok and (code != 2 or got):
            bad.append(f"{argv}: accepted")

# --trace: Proton only, records the Windows requests made at start-up (and is never a benchmark result)
for argv, ok in ((["run", "proton", "--trace"], True), (["run", "nekont", "--trace"], False), (["run", "proton"], True)):
    sys.argv = ["bench.py", *argv]
    got = []
    bench.run = lambda *a, **k: got.append((a, k))
    try:
        bench.main()
        code = 0
    except SystemExit as e:
        code = e.code
    if ok and (code or not got or got[0][1].get("trace") is not ("--trace" in argv)):
        bad.append(f"{argv}: exit {code}, call {got}")
    if not ok and (code != 2 or got):
        bad.append(f"{argv}: accepted")
env = bench.trace_env()
if not all(c in env.get("WINEDEBUG", "").split(",") for c in ("+pid", "+reg", "+setupapi", "+d3dkmt", "+loaddll")):
    bad.append(f"trace channels {env}")

# a perf recording that did not finish must be reported, not called saved
import struct
with tempfile.TemporaryDirectory() as t:
    data = Path(t) / "perf.data"
    def header(size):
        data.write_bytes(b"PERFILE2" + struct.pack("<QQQQQQ", 104, 136, 0, 0, 51976, size) + bytes(64))
    header(7000)
    if bench.perf_problem(0, data) is not None:
        bad.append("a good recording was refused")
    header(0)
    why = bench.perf_problem(0, data)
    if not why or "no data" not in why:
        bad.append(f"an unfinished recording was accepted: {why}")
    header(7000)
    why = bench.perf_problem(-11, data)
    if not why or "-11" not in why:
        bad.append(f"a crashed perf was accepted: {why}")
    data.unlink()
    if not bench.perf_problem(0, data):
        bad.append("a missing recording was accepted")

print("FAIL " + "; ".join(bad) if bad else "PASS")
sys.exit(bool(bad))
