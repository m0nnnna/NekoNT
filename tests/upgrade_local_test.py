#!/usr/bin/env python3
"""tools/wowbench/upgrade-local.py: the reversible upgrade of the installed nekoNT. Temporary folders and small fake files only."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import shutil
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("upgrade_local", ROOT / "tools/wowbench/upgrade-local.py")
U = importlib.util.module_from_spec(spec)
spec.loader.exec_module(U)

fails = []
passed = 0


def check(name, ok, detail=""):
    global passed
    if ok:
        passed += 1
    else:
        fails.append(f"{name} {detail}".strip())


def sha(data):
    return hashlib.sha256(data).hexdigest()


def put(path, data, mode=0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    os.chmod(path, mode)


def tree(*roots):
    """Every file, link and folder under the roots, with hash and mode; the backups are not part of the user's trees."""
    out = {}
    for root in roots:
        for p in sorted(root.rglob("*")):
            if "upgrade-backups" in p.parts:
                continue
            key = str(p)
            if p.is_symlink():
                out[key] = ("link", os.readlink(p))
            elif p.is_dir():
                out[key] = ("dir",)
            else:
                out[key] = (sha(p.read_bytes()), p.stat().st_mode & 0o777)
    return out


def refused(fn):
    try:
        fn()
    except U.Refused as e:
        return str(e) or "refused"
    return None


def idle():
    return []


def busy():
    return ["4242  ntlayer prefix C:\\Battle.net.exe"]


class World:
    """An install folder, a data folder with a Windows environment, and build outputs to stage, all with spaces in their names."""

    def __init__(self, base):
        self.base = base
        self.install = base / "opt dir/nekont"
        self.data = base / "data dir/nekont"
        self.set = base / "upgrade set"
        self.src = base / "build out"
        for kind, rel in U.SET:
            put(self.src / rel, b"NEW " + rel.encode())
        for kind, rel in U.SET:
            if kind == "bin":
                if rel != "ntlayer-direct":
                    put(self.install / "bin" / rel, b"OLD " + rel.encode(), 0o755)
            else:
                put(self.install / "share/nekont/runtime" / rel, b"OLD runtime " + rel.encode(), 0o644)
                put(self.data / "prefix" / self.spelled(rel), b"OLD prefix " + rel.encode(), 0o664)
        put(self.install / "bin/nekont", b"launcher", 0o755)
        put(self.data / "library.json", b'{"settings": {"debug": true}}')
        put(self.data / "prefix/system.reg", b"registry")
        put(self.data / "prefix" / self.spelled("c/Windows/system32/other.dll"), b"another dll")
        self.record = base / "nekont-build.txt"
        lines = [f"{self.src / rel} {sha((self.src / rel).read_bytes())}" for rel in
                 ("ntlayer", "c/Windows/system32/nekovk.dll", "c/Windows/SysWOW64/nekovk.dll", "ntlayer-direct", "c/Windows/system32/ntdll.dll")]
        self.record.write_text("\n".join(lines) + "\n")
        self.sources = {rel: self.src / rel for _, rel in U.SET}

    @staticmethod
    def spelled(rel):
        """The user's environment spells the folders its own way."""
        return rel.replace("c/Windows/system32/", "c/windows/System32/").replace("c/Windows/SysWOW64/", "c/windows/SysWOW64/")

    def staged(self):
        U.stage(self.set, self.sources, self.record)
        return self

    def trees(self):
        return tree(self.install, self.data)

    def dests(self):
        for kind, rel in U.SET:
            if kind == "bin":
                yield self.install / "bin" / rel, rel
            else:
                yield self.install / "share/nekont/runtime" / rel, rel
                yield self.data / "prefix" / self.spelled(rel), rel

    def do_install(self, **kw):
        return U.install(self.set, self.install, self.data, kw.pop("blockers", idle), **kw)

    def do_rollback(self, **kw):
        return U.rollback(self.install, self.data, kw.pop("blockers", idle), **kw)


def failing_copy(nth):
    """shutil.copyfile that dies, half written, on its nth call: a full disk or a killed script."""
    count = [0]

    def copy(src, dst):
        count[0] += 1
        if count[0] == nth:
            Path(dst).write_bytes(b"half")
            raise OSError(28, "No space left on device")
        shutil.copyfile(src, dst)
    return copy


def dies(fn):
    try:
        fn()
    except OSError:
        return True
    return False


def leftovers(w):
    return [str(p) for p in w.base.rglob("*.upgrade-tmp")]


@contextlib.contextmanager
def world():
    with tempfile.TemporaryDirectory(prefix="upgrade test ") as t:
        yield World(Path(t))


with world() as w:   # stage_refuses_mismatch
    good = w.record.read_text()
    bad = good.replace(sha((w.src / "c/Windows/system32/ntdll.dll").read_bytes()), "0" * 64)
    w.record.write_text(bad)
    why = refused(lambda: U.stage(w.set, w.sources, w.record))
    check("stage_refuses_mismatch", why and "ntdll" in why and not (w.set / "manifest.json").exists(), why)
    w.record.write_text(good)
    m = U.stage(w.set, w.sources, w.record)
    check("stage_manifest", len(m["files"]) == 13 and sum(f["kind"] == "bin" for f in m["files"]) == 3, str(len(m["files"])))
    w.record.write_text("")
    check("stage_refuses_empty_record", refused(lambda: U.stage(w.set, w.sources, w.record)) is not None)

with world() as w:   # install_all and roundtrip
    w.staged()
    before = w.trees()
    modes = {p: p.stat().st_mode & 0o777 for p, _ in w.dests() if p.exists()}
    backup = w.do_install()
    wrong = [str(p) for p, rel in w.dests() if not p.is_file() or p.read_bytes() != b"NEW " + rel.encode()]
    check("install_all", not wrong and len(list(w.dests())) == 23, str(wrong))
    check("install_modes", all(p.stat().st_mode & 0o777 == m for p, m in modes.items()) and (w.install / "bin/ntlayer-direct").stat().st_mode & 0o777 == 0o755)
    check("install_untouched", (w.data / "library.json").read_bytes() == b'{"settings": {"debug": true}}'
          and (w.data / "prefix/system.reg").read_bytes() == b"registry" and (w.install / "bin/nekont").read_bytes() == b"launcher"
          and (w.data / "prefix/c/windows/System32/other.dll").read_bytes() == b"another dll")
    check("install_spelling", not (w.data / "prefix/c/Windows").exists() and not (w.data / "prefix/c/windows/system32").exists())
    check("install_record", json.loads((backup / "record.json").read_text())["files"].__len__() == 23)
    check("status_new", {s for _, s in U.status(w.install, w.data)} == {"new"})
    check("second_install", "rolled back" in (refused(w.do_install) or ""))
    done = w.do_rollback()
    check("roundtrip", w.trees() == before and len(done) == 23 and not (w.install / "bin/ntlayer-direct").exists() and not leftovers(w))
    check("nothing_installed", refused(w.do_rollback) is not None and w.trees() == before)
    check("status_nothing", refused(lambda: U.status(w.install, w.data)) is not None)
    w.do_install()
    check("install_again_after_rollback", {s for _, s in U.status(w.install, w.data)} == {"new"})

with world() as w:   # nothing_installed before any install
    before = w.trees()
    check("nothing_installed_fresh", refused(w.do_rollback) is not None and w.trees() == before)

for nth in (1, 6, 23):   # interrupted_install
    with world() as w:
        w.staged()
        before = w.trees()
        died = dies(lambda: w.do_install(copy=failing_copy(22 + nth)))   # 22 backup copies come first; then the nth replacement dies
        current = (w.data / "upgrade-backups/current")
        listed = current.exists() and len(json.loads((w.data / "upgrade-backups" / current.read_text().strip() / "record.json").read_text())["files"]) == 23
        check(f"interrupted_install_record[{nth}]", died and listed)
        w.do_rollback()
        check(f"interrupted_install[{nth}]", w.trees() == before and not leftovers(w))

with world() as w:   # a failure while still backing up changes nothing
    w.staged()
    before = w.trees()
    check("interrupted_backup", dies(lambda: w.do_install(copy=failing_copy(5))) and w.trees() == before)
    w.do_install()
    check("interrupted_backup_then_install", {s for _, s in U.status(w.install, w.data)} == {"new"})

with world() as w:   # pointer_empty: the disk filled, or the power failed, while the pointer to the backup was being written (nothing replaced yet)
    w.staged()
    before = w.trees()
    put(w.data / "upgrade-backups/current", b"")

    def tried(fn):
        try:
            fn()
        except U.Refused as e:
            return str(e)
        except Exception as e:   # anything else leaves the script unusable until the file is deleted by hand
            return "CRASH " + type(e).__name__
        return "done"
    check("pointer_empty_status", tried(lambda: U.status(w.install, w.data)) == "no upgrade is installed", tried(lambda: U.status(w.install, w.data)))
    check("pointer_empty_rollback", tried(w.do_rollback) == "no upgrade is installed" and w.trees() == before)
    got = tried(w.do_install)
    check("pointer_empty_install", got == "done", got)
    w.do_rollback() if got == "done" else None
    check("pointer_empty_roundtrip", w.trees() == before)
    put(w.data / "upgrade-backups/current", b"20000101-000000\n")   # names a backup that is not there: say so, never install over it
    for name, fn in (("install", w.do_install), ("rollback", w.do_rollback)):
        got = tried(fn)
        check(f"pointer_dangling_{name}", "current" in got and "CRASH" not in got and w.trees() == before, got)

with world() as w:   # pointer_write_fails: a full disk at the moment the pointer is written leaves nothing half-installed or stuck
    w.staged()
    before = w.trees()
    real = U.os.replace

    def no_space(src, dst):
        if Path(dst).name == "current":
            raise OSError(28, "No space left on device")
        real(src, dst)
    U.os.replace = no_space
    try:
        died = dies(w.do_install)
    finally:
        U.os.replace = real
    check("pointer_write_fails", died and w.trees() == before and not (w.data / "upgrade-backups/current").exists())
    got = refused(w.do_install)
    check("pointer_write_fails_then_install", got is None and {s for _, s in U.status(w.install, w.data)} == {"new"}, got or "")

with world() as w:   # interrupted_rollback
    w.staged()
    before = w.trees()
    w.do_install()
    died = dies(lambda: w.do_rollback(copy=failing_copy(7)))
    check("interrupted_rollback_dies", died and w.trees() != before)
    w.do_rollback()
    check("interrupted_rollback", w.trees() == before and not leftovers(w))

with world() as w:   # refuses
    w.staged()
    before = w.trees()
    staged = next(p for p in w.set.rglob("ntdll.dll"))
    original = staged.read_bytes()
    staged.write_bytes(b"tampered")
    check("refuses_tampered", "ntdll" in (refused(w.do_install) or "") and w.trees() == before)
    staged.write_bytes(original)
    why = refused(lambda: w.do_install(blockers=busy))
    check("refuses_busy_install", why and "4242" in why and w.trees() == before, why)
    target = w.data / "prefix/dxvk/x64/dxgi.dll"
    saved = target.read_bytes()
    target.unlink()
    check("refuses_missing", "dxgi" in (refused(w.do_install) or ""))
    target.symlink_to(w.data / "library.json")
    linked = w.trees()
    check("refuses_link", "dxgi" in (refused(w.do_install) or "") and w.trees() == linked)
    target.unlink()
    put(target, saved, 0o664)
    check("refuses_left_no_trace", w.trees() == before and not (w.data / "upgrade-backups/current").exists())
    shared = w.base / "somewhere else"   # a folder of the environment that is a link out of it, as the development sysroot's are
    (w.data / "prefix/dxvk").rename(shared)
    (w.data / "prefix/dxvk").symlink_to(shared)
    linked = tree(w.install, w.data, shared)
    check("refuses_linked_folder", "link" in (refused(w.do_install) or "") and tree(w.install, w.data, shared) == linked)
    (w.data / "prefix/dxvk").unlink()
    shared.rename(w.data / "prefix/dxvk")
    check("refuses_linked_folder_undone", w.trees() == before)
    w.do_install()
    installed = w.trees()
    why = refused(lambda: w.do_rollback(blockers=busy))
    check("refuses_busy_rollback", why and "4242" in why and w.trees() == installed, why)

with world() as w:   # changed_later
    w.staged()
    before = w.trees()
    w.do_install()
    changed = w.install / "bin/ntgpu"
    changed.write_bytes(b"a later manual update")
    states = dict((str(p), s) for p, s in U.status(w.install, w.data))
    check("changed_status", states[str(changed)] == "other" and sorted(states.values()).count("new") == 22)
    now = w.trees()
    why = refused(w.do_rollback)
    check("changed_refuses", why and "ntgpu" in why and w.trees() == now, why)
    w.do_rollback(force=True)
    check("changed_force", w.trees() == before)

with world() as w:   # reset_prefix: the manager deleted the environment after the install
    w.staged()
    before = tree(w.install)
    w.do_install()
    shutil.rmtree(w.data / "prefix")
    check("reset_status", sum(s == "missing" for _, s in U.status(w.install, w.data)) == 10)
    now = w.trees()
    check("reset_refuses", refused(w.do_rollback) is not None and w.trees() == now)
    w.do_rollback(force=True)
    check("reset_force", tree(w.install) == before and not (w.data / "prefix").exists())

with tempfile.TemporaryDirectory() as t:   # only nekoNT's own programs block an install: not other Wine, not a mention of the names
    proc = Path(t)
    cases = {"101": ["ntlayer", "/home/u/.local/share/nekont/prefix", "\\??\\C:\\Battle.net.exe"],
             "102": ["/home/u/.local/opt/nekont/bin/ntlayer-direct", "/p", "Wow.exe"],
             "103": ["/home/u/.local/opt/nekont/bin/ntgpu"], "104": ["ntview-wl", "3"],
             "105": ["/home/u/.local/opt/nekont/bin/nekont-manager"], "106": ["/usr/bin/python3", "/home/u/.local/bin/nekont", "-d", "x"],
             "201": ["/home/u/.steam/DW-Proton/files/bin/wineserver"], "202": ["C:\\Games\\Wow.exe"], "203": ["Z:\\Battle.net\\Agent.exe"],
             "204": ["/usr/bin/vim", "/home/u/src/ntlayer.c"], "205": ["/bin/bash", "-c", "ps | grep /ntlayer "],
             "206": ["/usr/bin/python3", "/home/u/src/tools/wowbench/upgrade-local.py", "install"],
             "207": ["/usr/bin/python3", "/home/u/nekont/notes.py"]}
    for pid, argv in cases.items():
        put(proc / pid / "cmdline", b"\0".join(a.encode() for a in argv) + b"\0")
    put(proc / "108" / "cmdline", b"")   # a finished process
    found = sorted(line.split()[0] for line in U.nekont_running(proc))
    check("only_nekont_blocks", found == ["101", "102", "103", "104", "105", "106"], str(found))

with world() as w:   # cli: both roots or neither
    argv = sys.argv
    for args in (["install", "--install-root", str(w.install)], ["rollback", "--data-root", str(w.data)]):
        sys.argv = ["upgrade-local.py", *args]
        code = 0
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                U.main()
        except SystemExit as e:
            code = e.code
        check(f"cli_one_root[{args[0]}]", code == 2, str(code))
    w.staged()
    sys.argv = ["upgrade-local.py", "rollback", "--install-root", str(w.install), "--data-root", str(w.data)]
    code, out = 0, io.StringIO()
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            U.main()
    except SystemExit as e:
        code = e.code
    check("cli_refused_exits_1", code == 1, f"{code} {out.getvalue()}")
    sys.argv = argv

print(f"FAIL ({len(fails)} of {passed + len(fails)}): " + "; ".join(fails) if fails else f"PASS ({passed} checks)")
sys.exit(bool(fails))
