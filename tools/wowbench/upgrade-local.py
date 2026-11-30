#!/usr/bin/env python3
"""A reversible upgrade of the nekoNT installed on this computer (docs/superpowers/specs/2026-11-29-local-upgrade-design.md).

usage: upgrade-local.py stage                     keep a copy of the benchmarked files, with their hashes
       upgrade-local.py install
       upgrade-local.py status                    per installed file: new, previous, other or missing
       upgrade-local.py rollback [--force]        put every file back; --force also overwrites files changed since the install

Without --install-root and --data-root this acts on ~/.local/opt/nekont and ~/.local/share/nekont (your Windows environment). Give both to
act on copies. Settings (library.json), installed programs, saves and the registry are never touched."""
import argparse
import hashlib
import json
import os
import shutil
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import bench

BUILD = HERE / "build"
SET_DIR = BUILD / "upgrade-set"
RECORD = HERE / "results/20261129-203214-nekont/nekont-build.txt"   # the last benchmark's own list of what it ran
INSTALL_ROOT = Path.home() / ".local/opt/nekont"
DATA_ROOT = Path.home() / ".local/share/nekont"
GRAPHICS = ("d3d8", "d3d9", "d3d10core", "d3d11", "d3d12", "d3d12core", "dxgi")
SYS = "c/Windows/system32/"
# ("bin", name): <install>/bin/name.  ("win", path): the same path under the install's runtime AND the existing environment.
SET = ([("bin", n) for n in ("ntlayer", "ntgpu", "ntlayer-direct")]
       + [("win", p) for p in (SYS + "ntdll.dll", SYS + "nekovk.dll", "c/Windows/SysWOW64/nekovk.dll")]
       + [("win", f"dxvk/x64/{n}.dll") for n in GRAPHICS])
ADDED = {"ntlayer-direct"}   # the only file that need not exist before


class Refused(Exception):
    """Something is not as the upgrade needs it. Raised before anything has been changed."""


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def default_sources():
    out = {n: BUILD / n for n in ("ntlayer", "ntgpu", "ntlayer-direct")}
    out[SYS + "ntdll.dll"] = BUILD / "ntdll/ntdll.dll"
    out[SYS + "nekovk.dll"] = BUILD / "nekovk/x64/nekovk.dll"
    out["c/Windows/SysWOW64/nekovk.dll"] = BUILD / "nekovk/i386/nekovk.dll"
    for n in GRAPHICS:   # Proton-GE's DXVK and vkd3d-proton, which every nekoNT benchmark swapped in
        rel = f"dxvk/x64/{n}.dll"
        found = [bench.GE / "files/lib/wine" / sub / "x86_64-windows" / f"{n}.dll" for sub in ("dxvk", "vkd3d-proton")]
        out[rel] = next((p for p in found if p.is_file()), found[0])
    return out


def stage(set_dir, sources, record):
    """Copy the set into set_dir with its hashes, after checking that what the last benchmark recorded has not changed."""
    absent = [rel for _, rel in SET if not Path(sources[rel]).is_file()]
    if absent:
        raise Refused("missing: " + ", ".join(str(sources[r]) for r in absent))
    by_path = {os.path.realpath(p): rel for rel, p in sources.items()}
    checked = 0
    for line in Path(record).read_text().splitlines():
        path, want = line.rsplit(" ", 1)
        rel = by_path.get(os.path.realpath(path))
        if rel is None:
            raise Refused(f"the benchmark ran {path}, which is not part of the set")
        if digest(sources[rel]) != want:
            raise Refused(f"{sources[rel]} is no longer the file the last benchmark ran")
        checked += 1
    if checked < 5:
        raise Refused(f"{record} names only {checked} of the 5 files the last benchmark recorded")
    set_dir = Path(set_dir)
    (set_dir / "manifest.json").unlink(missing_ok=True)
    files = []
    for kind, rel in SET:
        copy = set_dir / kind / rel
        copy.parent.mkdir(parents=True, exist_ok=True)
        copy.unlink(missing_ok=True)
        shutil.copyfile(sources[rel], copy)
        files.append({"kind": kind, "rel": rel, "sha256": digest(copy)})
    manifest = {"files": files}
    (set_dir / "manifest.json").write_text(json.dumps(manifest, indent=1) + "\n")
    print(f"staged {len(files)} files in {set_dir} ({checked} match the benchmark's record)")
    return manifest


def resolve(root, rel):
    """root/rel with each existing part found whatever its capitals (Windows folders are spelled differently in different environments).
    A folder that is a link leading out of root is refused: writing there would change files elsewhere."""
    cur = Path(root)
    for part in rel.split("/"):
        step = cur / part
        if not os.path.lexists(step) and cur.is_dir():
            same = [n for n in os.listdir(cur) if n.lower() == part.lower()]
            if len(same) > 1:
                raise Refused(f"two spellings of {part} in {cur}")
            if same:
                step = cur / same[0]
        cur = step
    if cur.parent.is_dir() and not Path(os.path.realpath(cur.parent)).is_relative_to(os.path.realpath(root)):
        raise Refused(f"{cur} is reached through a link that leaves {root}")
    return cur


def destinations(entry, install_root, data_root):
    if entry["kind"] == "bin":
        return [resolve(install_root, "bin/" + entry["rel"])]
    return [resolve(install_root, "share/nekont/runtime/" + entry["rel"]), resolve(data_root, "prefix/" + entry["rel"])]


NEKONT_PROGRAMS = {"ntlayer", "ntlayer-direct", "ntgpu", "ntview-wl", "nekont-manager", "nekont"}


def nekont_running(proc=Path("/proc")):
    """nekoNT's own running programs. Wine or Proton running something else uses none of the files the upgrade changes."""
    found = []
    for p in Path(proc).iterdir():
        if not p.name.isdigit() or int(p.name) == os.getpid():
            continue
        try:
            argv = (p / "cmdline").read_bytes().decode(errors="replace").split("\0")
        except OSError:
            continue
        if not argv[0]:
            continue
        names = {os.path.basename(argv[0])}
        if os.path.basename(argv[0]).startswith("python") and len(argv) > 1:   # the nekont launcher is a Python script
            if os.path.basename(argv[1]) == "nekont":
                names.add("nekont")
        try:
            names.add(os.path.basename(os.readlink(p / "exe")).removesuffix(" (deleted)"))
        except OSError:
            pass
        if names & NEKONT_PROGRAMS:
            found.append(f"{p.name}  {' '.join(argv).strip()[:110]}")
    return sorted(found)


def nobody_running(blockers):
    running = blockers()
    if running:
        raise Refused("close these first:\n  " + "\n  ".join(running[:15]))


def put(source, dest, mode, copy):
    """Replace dest atomically with a copy of source."""
    tmp = dest.with_name(dest.name + ".upgrade-tmp")
    tmp.unlink(missing_ok=True)
    copy(source, tmp)
    os.chmod(tmp, mode)
    os.replace(tmp, dest)


def write_pointer(current, name):
    """All or nothing: a half-written pointer would leave every later command stuck."""
    tmp = current.with_name(current.name + ".tmp")
    try:
        with open(tmp, "w") as f:
            f.write(name + "\n")
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, current)
    finally:
        tmp.unlink(missing_ok=True)
    fd = os.open(current.parent, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def open_record(data_root):
    """The record of the install that has not been rolled back, with its folder, or None."""
    current = Path(data_root) / "upgrade-backups/current"
    name = current.read_text().strip() if current.exists() else ""
    if not name:   # nothing, or a pointer cut off before it held a name: it is written before the first file is replaced
        return None
    folder = current.parent / name
    if not (folder / "record.json").is_file():
        raise Refused(f"{current} names a backup that is not there ({folder / 'record.json'}). If you removed that backup yourself, delete "
                      f"{current}; otherwise nothing should be changed until the backup is found")
    return folder, json.loads((folder / "record.json").read_text())


def install(set_dir, install_root, data_root, blockers, copy=shutil.copyfile):
    set_dir, data_root = Path(set_dir), Path(data_root)
    nobody_running(blockers)
    if open_record(data_root):
        raise Refused("an upgrade is already installed (or was interrupted): it must be rolled back first")
    if not (set_dir / "manifest.json").is_file():
        raise Refused(f"nothing staged in {set_dir}: run stage first")
    files = json.loads((set_dir / "manifest.json").read_text())["files"]
    if sorted((f["kind"], f["rel"]) for f in files) != sorted(SET):
        raise Refused("the staged manifest does not list the expected files: run stage again")
    plan = []
    for entry in files:
        staged = set_dir / entry["kind"] / entry["rel"]
        if not staged.is_file() or digest(staged) != entry["sha256"]:
            raise Refused(f"the staged {entry['rel']} is not the file that was staged")
        for dest in destinations(entry, install_root, data_root):
            if dest.is_symlink() or (os.path.lexists(dest) and not dest.is_file()):
                raise Refused(f"{dest} is not a regular file")
            if not dest.is_file() and entry["rel"] not in ADDED:
                raise Refused(f"{dest} does not exist")
            if not dest.parent.is_dir():
                raise Refused(f"{dest.parent} does not exist")
            plan.append((staged, dest, entry["sha256"]))
    folder = data_root / "upgrade-backups" / time.strftime("%Y%m%d-%H%M%S")
    n = 2
    while folder.exists():
        folder = folder.with_name(folder.name.split("_")[0] + f"_{n}")
        n += 1
    folder.mkdir(parents=True)
    record = {"install_root": str(Path(install_root).resolve()), "files": []}
    for i, (_, dest, new_sha) in enumerate(plan):   # every backup, checked, before the first change
        item = {"path": str(dest), "backup": None, "old_sha": None, "old_mode": None, "new_sha": new_sha}
        if dest.exists():
            saved = folder / f"{i:02d}-{dest.name}"
            copy(dest, saved)
            item.update(backup=str(saved), old_sha=digest(dest), old_mode=dest.stat().st_mode & 0o7777)
            if digest(saved) != item["old_sha"]:
                raise Refused(f"the backup of {dest} does not match it")
        record["files"].append(item)
    (folder / "record.json").write_text(json.dumps(record, indent=1) + "\n")
    os.sync()   # the backups and their record are on disk before anything points at them
    write_pointer(folder.parent / "current", folder.name)   # from here on, rollback repairs whatever happens
    for (staged, dest, _), item in zip(plan, record["files"]):
        put(staged, dest, item["old_mode"] if item["old_mode"] is not None else 0o755, copy)
    os.sync()
    return folder


def state(item):
    path = Path(item["path"])
    if path.is_symlink() or (os.path.lexists(path) and not path.is_file()):
        return "other"
    if not path.exists():
        return "previous" if item["old_sha"] is None else "missing"
    have = digest(path)
    return "new" if have == item["new_sha"] else "previous" if have == item["old_sha"] else "other"


def checked_record(install_root, data_root):
    found = open_record(data_root)
    if not found:
        raise Refused("no upgrade is installed")
    if found[1]["install_root"] != str(Path(install_root).resolve()):
        raise Refused(f"the installed upgrade was made into {found[1]['install_root']}, not {install_root}")
    return found


def status(install_root, data_root):
    _, record = checked_record(install_root, data_root)
    return [(Path(i["path"]), state(i)) for i in record["files"]]


def rollback(install_root, data_root, blockers, force=False, copy=shutil.copyfile):
    nobody_running(blockers)
    folder, record = checked_record(install_root, data_root)
    items = record["files"]
    states = [state(i) for i in items]
    changed = [f"{i['path']} ({s})" for i, s in zip(items, states) if s in ("other", "missing")]
    if changed and not force:
        raise Refused("changed since the upgrade, so nothing was restored (--force restores over them):\n  " + "\n  ".join(changed))
    for i in items:   # every backup must still be good before the first file is put back
        if i["backup"] and digest(i["backup"]) != i["old_sha"]:
            raise Refused(f"the backup {i['backup']} is damaged")
    done = []
    for item, was in zip(items, states):
        path = Path(item["path"])
        path.with_name(path.name + ".upgrade-tmp").unlink(missing_ok=True)
        if was == "previous":
            done.append(path)
            continue
        if not path.parent.is_dir():   # the environment was deleted since: nothing is recreated inside it
            print(f"not restored, its folder is gone: {path}")
            continue
        if item["backup"] is None:
            path.unlink(missing_ok=True)
        else:
            if path.is_symlink():
                path.unlink()
            put(item["backup"], path, item["old_mode"], copy)
        done.append(path)
    os.sync()
    (folder.parent / "current").unlink()
    return done


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["stage", "install", "status", "rollback"])
    ap.add_argument("--install-root", type=Path)
    ap.add_argument("--data-root", type=Path)
    ap.add_argument("--set-dir", type=Path, default=SET_DIR)
    ap.add_argument("--force", action="store_true", help="rollback only: also overwrite files changed since the install")
    a = ap.parse_args()
    if (a.install_root is None) != (a.data_root is None):
        ap.error("give both --install-root and --data-root, or neither")
    if a.force and a.command != "rollback":
        ap.error("--force is for rollback")
    install_root, data_root = a.install_root or INSTALL_ROOT, a.data_root or DATA_ROOT
    try:
        if a.command == "stage":
            stage(a.set_dir, default_sources(), RECORD)
        elif a.command == "install":
            folder = install(a.set_dir, install_root, data_root, nekont_running)
            print(f"installed. The previous files are in {folder}\nTo undo: python3 tools/wowbench/upgrade-local.py rollback")
        elif a.command == "status":
            rows = status(install_root, data_root)
            for path, s in rows:
                print(f"{s:9} {path}")
            print(f"{sum(s == 'new' for _, s in rows)} of {len(rows)} files are the new ones")
        else:
            done = rollback(install_root, data_root, nekont_running, force=a.force)
            print(f"restored {len(done)} files. The previous nekoNT is back.")
    except Refused as e:
        print(f"refused: {e}", file=sys.stderr)
        sys.exit(1)
    except OSError as e:
        print(f"failed part way: {e}\nIf an install was interrupted, run: python3 tools/wowbench/upgrade-local.py rollback", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
