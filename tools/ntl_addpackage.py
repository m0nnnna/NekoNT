#!/usr/bin/env python3
"""ntl_addpackage: minimal native stand-in for `dism /online /add-package` on nekoNT.

LiberNT has no WinSxS/CBS.  A Windows servicing .cab, however, carries complete
files in per-component directories next to <component>.manifest files that say
where each file goes and which registry values to write.  This tool does
exactly that into a nekoNT prefix: copy files, write a registry overlay.

usage: ntl_addpackage.py <prefix> <package.cab> [--name 30-pkg]
"""
import os, re, shutil, subprocess, sys, tempfile
import xml.etree.ElementTree as ET

VARS = {  # $(runtime.X) -> (64-bit dir, 32-bit dir) relative to c/
    "windows": ("Windows", "Windows"),
    "system32": ("Windows/system32", "Windows/SysWOW64"),
    "inf": ("Windows/inf", "Windows/inf"),
    "wbem": ("Windows/system32/wbem", "Windows/SysWOW64/wbem"),
    "programFiles": ("Program Files", "Program Files (x86)"),
    "programData": ("ProgramData", "ProgramData"),
}
HIVES = {"HKEY_LOCAL_MACHINE": "\\Registry\\Machine",
         "HKEY_CLASSES_ROOT": "\\Registry\\Machine\\SOFTWARE\\Classes",
         "HKEY_CURRENT_USER": "\\Registry\\User\\.Default",
         "HKEY_USERS": "\\Registry\\User"}
TYPES = {"REG_SZ": 1, "REG_EXPAND_SZ": 2, "REG_BINARY": 3, "REG_DWORD": 4, "REG_MULTI_SZ": 7}


def local(t): return t.rsplit("}", 1)[-1]


def find_ci(d, name):
    """case-insensitive path lookup; returns real path or None."""
    cur = d
    for part in name.replace("\\", "/").split("/"):
        if not part: continue
        try: ents = os.listdir(cur)
        except OSError: return None
        m = next((e for e in ents if e.lower() == part.lower()), None)
        if m is None: return None
        cur = os.path.join(cur, m)
    return cur


def mkdir_ci(base, rel):
    cur = base
    for part in rel.replace("\\", "/").split("/"):
        if not part: continue
        m = None
        if os.path.isdir(cur):
            m = next((e for e in os.listdir(cur) if e.lower() == part.lower()), None)
        cur = os.path.join(cur, m or part)
        os.makedirs(cur, exist_ok=True)
    return cur


def expand(path, x86):
    def rep(m):
        v = VARS.get(m.group(1))
        return v[1 if x86 else 0] if v else m.group(0)
    return re.sub(r"\$\(runtime\.(\w+)\)", rep, path).replace("\\", "/")


def regexpand(v, x86):
    """Manifest variables inside registry names/values: $(runtime.X) becomes
    the absolute Windows path (C:\\Windows\\...), $(assembly.empty) nothing.
    Left unexpanded, WPF loads "$(runtime.windows)\\Microsoft.NET\\...\\
    wpfgfx_v0400.dll" and every WPF app dies in its module initializer."""
    if not v: return v
    def rep(m):
        if m.group(1) == "assembly.empty": return ""
        d = VARS.get(m.group(1)[len("runtime."):])
        return "C:\\" + d[1 if x86 else 0].replace("/", "\\") if d else m.group(0)
    return re.sub(r"\$\((runtime\.\w+|assembly\.empty)\)", rep, v)


def regval(t, v):
    v = v or ""
    if t == "REG_DWORD":
        n = int(v, 0) if v else 0
        return n.to_bytes(4, "little").hex()
    if t in ("REG_SZ", "REG_EXPAND_SZ"):
        return (v.encode("utf-16-le") + b"\0\0").hex()
    if t == "REG_MULTI_SZ":
        return (v.replace("\\0", "\0").encode("utf-16-le") + b"\0\0\0\0").hex()
    return re.sub(r"[^0-9a-fA-F]", "", v or "")


def keypath(k, x86):
    hive, _, rest = k.partition("\\")
    root = HIVES.get(hive.upper())
    if root is None: return None
    if x86 and rest.upper().startswith("SOFTWARE\\") and not rest.upper().startswith("SOFTWARE\\CLASSES"):
        rest = "SOFTWARE\\Wow6432Node\\" + rest[len("SOFTWARE\\"):]
    elif x86 and hive.upper() == "HKEY_CLASSES_ROOT" and rest.split("\\")[0].upper() == "CLSID":
        rest = "Wow6432Node\\" + rest
    return root + "\\" + rest


def main():
    a = [x for x in sys.argv[1:] if not x.startswith("--")]
    name = sys.argv[sys.argv.index("--name") + 1] if "--name" in sys.argv else "30-package"
    if "--name" in sys.argv: a.remove(name)
    if len(a) != 2: sys.exit(__doc__)
    prefix, cab = a
    c = os.path.join(prefix, "c")
    work = tempfile.mkdtemp(prefix="ntl-pkg-", dir=os.environ.get("TMPDIR", "/tmp"))
    try:
        subprocess.run(["cabextract", "-q", "-d", work, cab], check=False)
        nfiles = nkeys = 0
        lines = []
        for mf in sorted(os.listdir(work)):
            if not mf.endswith(".manifest"): continue
            comp = mf[:-len(".manifest")]
            cdir = os.path.join(work, comp)
            root = ET.parse(os.path.join(work, mf)).getroot()
            ident = next((e for e in root if local(e.tag) == "assemblyIdentity"), None)
            arch = (ident.get("processorArchitecture") if ident is not None else "") or ""
            x86 = arch.lower() in ("x86", "wow64")
            for f in root:
                if local(f.tag) != "file": continue
                fn, dp = f.get("name"), f.get("destinationPath")
                src = find_ci(cdir, fn) if os.path.isdir(cdir) else None
                if not dp or src is None: continue
                dst = mkdir_ci(c, expand(dp, x86))
                shutil.copyfile(src, os.path.join(dst, os.path.basename(fn)))
                nfiles += 1
            for rk in root.iter():
                if local(rk.tag) != "registryKey": continue
                kp = keypath(rk.get("keyName", ""), x86)
                if kp is None: continue
                lines.append(f"{kp}\t-\t1\t")
                for rv in rk:
                    if local(rv.tag) != "registryValue": continue
                    t = TYPES.get(rv.get("valueType"), 1)
                    vn = regexpand(rv.get("name") or "", x86)
                    vv = rv.get("value")
                    if t in (1, 2, 7): vv = regexpand(vv, x86)
                    lines.append(f"{kp}\t={vn}\t{t}\t{regval(rv.get('valueType'), vv)}")
                    nkeys += 1
        out = os.path.join(prefix, "registry.d", name + ".db")
        os.makedirs(os.path.dirname(out), exist_ok=True)
        open(out, "w").write("\n".join(lines) + "\n")
        print(f"installed {nfiles} files, {nkeys} registry values -> {out}")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
