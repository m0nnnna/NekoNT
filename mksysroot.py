#!/usr/bin/env python3
"""Build a system tree (sysroot/).

usage: mksysroot.py --image <unpacked LiberNT image> [--out <sysroot>] [--stamp <text>]
       mksysroot.py <LiberNT build output folder> [--out <sysroot>] [--stamp <text>]
       mksysroot.py --verify [--out <sysroot>]

The image form copies the files of LiberNT's prebuilt image. The build form (for LiberNT development) links the files named in
the build's own image file list. Both erase <sysroot>/c first."""
import argparse, os, sys, shutil
repo = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(repo, 'tools'))
from win32k_syms import SymsError, write_syms
import nekovk_reg
import infreg

def ci_path(base, rel):
    """base/rel, reusing whatever spelling of each part already exists (the tree is looked up without regard to case)."""
    for part in rel.split('/'):
        if os.path.isdir(base):
            part = next((e for e in sorted(os.listdir(base)) if e.lower() == part.lower()), part)
        base = os.path.join(base, part)
    return base

def missing_files(tree):
    with open(os.path.join(repo, 'third_party', 'sysroot-required.txt')) as f:
        wanted = [l.strip() for l in f if l.strip() and not l.startswith('#')]
    return [w for w in wanted if not os.path.isfile(ci_path(tree, w))]

def report_missing(missing):
    print('missing from the system tree:\n  ' + '\n  '.join(missing), file=sys.stderr)

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('build', nargs='?')
ap.add_argument('--image')
ap.add_argument('--out', default=os.path.join(repo, 'sysroot'))
ap.add_argument('--stamp')
ap.add_argument('--release', action='store_true', help="a tree to ship: leave out this checkout's test programs, apps/ and seed/")
ap.add_argument('--overlay', help="a folder whose Windows/ files replace the image's (NekoNT's patched DLLs)")
ap.add_argument('--verify', action='store_true', help='only check that <out> has every required file')
args = ap.parse_args()
if args.verify:
    if args.build or args.image: ap.error('--verify checks an existing tree; give no source')
    missing = missing_files(os.path.abspath(args.out))
    if missing: report_missing(missing); sys.exit(1)
    sys.exit(0)
if bool(args.build) == bool(args.image):
    ap.error('give a LiberNT build folder or --image <dir>, not both')
out = os.path.abspath(args.out)
build, image = args.build, args.image
if image:
    hive_dir = os.path.join(image, 'Windows', 'system32', 'config')
    if not os.path.isdir(os.path.join(image, 'Windows', 'system32')):
        sys.exit(f'{image}: not an unpacked LiberNT image (no Windows/system32)')
else:
    hive_dir = os.path.join(build, 'boot', 'bootdata')
    if not os.path.isfile(os.path.join(build, 'boot', 'bootcd.effective.lst')):
        sys.exit(f'{build}: not a LiberNT build folder (no boot/bootcd.effective.lst)')

# the overlay is listed before anything is erased
overlay = []
if args.overlay:
    top = os.path.join(args.overlay, 'Windows')
    overlay = sorted(os.path.relpath(os.path.join(d, f), args.overlay) for d, _, files in os.walk(top) for f in files)
    if not overlay: sys.exit(f'{args.overlay}: the overlay has no files under Windows/')

# the stamp goes first and comes back last, so a run that fails never leaves a tree that looks complete
stamp = os.path.join(out, '.nekont-image')
if os.path.lexists(stamp): os.unlink(stamp)
root = os.path.join(out, 'c')
shutil.rmtree(root, ignore_errors=True)
n = 0
if image:
    for top in ('Windows', 'Program Files', 'ProgramData', 'Users'):
        src = os.path.join(image, top)
        if os.path.isdir(src):
            shutil.copytree(src, os.path.join(root, top), symlinks=True)
            n += sum(len(f) for _, _, f in os.walk(src))
else:
    for line in open(os.path.join(build, 'boot', 'bootcd.effective.lst')):
        line = line.rstrip('\n')
        if '=' not in line: continue
        dest, src = line.split('=', 1)
        if dest.split('/')[0].lower() in ('efi', 'loader', 'boot', 'bootmgr') or not os.path.isfile(src): continue
        p = os.path.join(root, dest.lstrip('/'))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        if not os.path.lexists(p): os.symlink(src, p); n += 1

# Patch 0022 adds a new DLL. All other overlay files must replace stock files.
appcap = "windows.security.authorization.appcapabilityaccess.dll"
additions = {f"Windows/{arch}/{appcap}" for arch in ("system32", "SysWOW64")}
unknown = [rel for rel in overlay if rel not in additions and not os.path.lexists(ci_path(root, rel))]
if unknown: sys.exit('overlay files with no counterpart in the system tree:\n  ' + '\n  '.join(unknown))
for rel in overlay:
    d = ci_path(root, rel)
    if os.path.lexists(d): os.unlink(d)   # in the build form this is a link into the build folder, which must not be written through
    shutil.copyfile(os.path.join(args.overlay, rel), d)
import glob
tdir = os.path.join(repo, 'tests')
sysd = ci_path(root, 'Windows/system32')
os.makedirs(sysd, exist_ok=True)
for f in [] if args.release else glob.glob(os.path.join(tdir, '*.exe')):
    shutil.copy(f, os.path.join(sysd, os.path.basename(f))); n += 1
print(n, 'files linked/copied into', root)

# user profile + common folders (a logged-on Windows has them; SHGetFolderPath fails with ERROR_FILE_NOT_FOUND for folders that do not exist, which
# makes programs such as Notepad++ fall back to relative paths)
for d in ['Users/Default/Desktop', 'Users/Default/Documents', 'Users/Default/Downloads', 'Users/Default/Music', 'Users/Default/Pictures', 'Users/Default/Videos', 'Users/Default/AppData/Roaming/Microsoft/Windows/Start Menu/Programs',
          'Users/Default/AppData/Roaming/Microsoft/Windows/Templates', 'Users/Default/AppData/Local/Temp', 'Users/Default/AppData/Local/Microsoft/Windows/INetCache', 'Users/Public/Desktop', 'Users/Public/Documents',
          'ProgramData/Microsoft/Windows/Start Menu/Programs', 'Program Files/Common Files', 'Windows/Temp',
          'Users/Default/AppData/LocalLow', 'Users/Default/Saved Games']:   # Unity's persistentDataPath is empty without LocalLow
    os.makedirs(ci_path(root, d), exist_ok=True)
# third-party test applications: every directory under apps/ is copied to C:\<name> (e.g. apps/npp -> C:\npp; downloaded, not part of this repo's sources)
apps = os.path.join(repo, 'apps')
if os.path.isdir(apps) and not args.release:
    for a in sorted(os.listdir(apps)):
        if os.path.isdir(os.path.join(apps, a)): shutil.copytree(os.path.join(apps, a), os.path.join(root, a), symlinks=True)
# files seeded into the image (per-app configuration the real program would have created or an installer would have written)
seed = os.path.join(repo, 'seed', 'c')
if os.path.isdir(seed) and not args.release: shutil.copytree(seed, root, dirs_exist_ok=True)

# software 3D: Mesa LLVMpipe (OpenGL ICD) and Lavapipe (Vulkan ICD) from LiberNT's pinned release payload (apps/mesa_x, see README); symlinked, read-only
mx = os.path.join(repo, 'payloads', 'mesa_x', 'system32')
if os.path.isdir(mx):
    for f in os.listdir(mx):
        d = os.path.join(root, 'Windows', 'system32', f)
        if not os.path.lexists(d): os.symlink(os.path.join(mx, f), d)
# GPU bridge (gpu/build.sh): the guest Vulkan ICD and its manifest, symlinked like the Mesa payload
gd = os.path.join(repo, 'gpu', 'out')
for f in ('nekovk.dll', 'nekovk_icd.json'):
    if os.path.isfile(os.path.join(gd, f)):
        d = os.path.join(root, 'Windows', 'system32', f)
        if not os.path.lexists(d): os.symlink(os.path.join(gd, f), d)
for f in ('nekovk.dll', 'nekovk_icd.json'):   # 32-bit build (gpu/out32) for SysWOW64
    if os.path.isfile(os.path.join(gd + '32', f)) and os.path.isdir(os.path.join(root, 'Windows', 'SysWOW64')):
        d = os.path.join(root, 'Windows', 'SysWOW64', f)
        if not os.path.lexists(d): os.symlink(os.path.join(gd + '32', f), d)
# 32-bit LLVMpipe ICD for SysWOW64 (Wow6432Node MSOGL -> mesa_llvmpipe.dll), built locally by payloads/mesa32/build-mesa.sh; replaces the softpipe-only fallback link
m32 = os.path.join(repo, 'payloads', 'mesa32', 'out', 'mesa_llvmpipe.dll')
if os.path.isfile(m32) and os.path.isdir(os.path.join(root, 'Windows', 'SysWOW64')):
    d = os.path.join(root, 'Windows', 'SysWOW64', 'mesa_llvmpipe.dll')
    if os.path.lexists(d): os.unlink(d)
    os.symlink(m32, d)

# DXVK + vkd3d-proton (opt-in, NT_DXVK=1, see dxvk_redirect in ntlayer.c): Proton-GE's DLLs symlinked into sysroot/dxvk/{x64,i386}, outside C:, so the
# wined3d DLLs in system32/SysWOW64 stay the default
# D3D12: vkd3d-proton (d3d12.dll loads d3d12core.dll) goes in the same directories; it presents through DXVK's dxgi
wl = os.path.expanduser('~/.steam/steam/compatibilitytools.d/Proton-GE Latest/files/lib/wine')
# Never collect third-party binaries from the packager’s Steam account for distribution.
if args.release: wl = None
dd = os.path.join(out, 'dxvk'); shutil.rmtree(dd, ignore_errors=True)
for a, s in (('x64', 'x86_64-windows'), ('i386', 'i386-windows')):
    if wl is None: break
    for pkg, files in (('dxvk', ('d3d9.dll', 'dxgi.dll', 'd3d11.dll', 'd3d10core.dll', 'd3d8.dll')), ('vkd3d-proton', ('d3d12.dll', 'd3d12core.dll'))):
        for f in files:
            src = os.path.join(wl, pkg, s, f)
            if os.path.isfile(src):
                os.makedirs(os.path.join(dd, a), exist_ok=True); os.symlink(os.path.realpath(src), os.path.join(dd, a, f))

# registry: LiberNT's hives (an image's system32/config, or a build's boot/bootdata) are mounted by the hive engine (regcm.inc); copied,
# so a rebuild of LiberNT does not change a running sysroot underneath. registry.db / registry.d/*.db are applied on top at start-up.
# Cross-apartment stream marshaling needs both IStream and IRundown proxies.
if 'Windows/system32/combase.dll' in overlay:
    proxy = '{00000320-0000-0000-C000-000000000046}'
    interfaces = ('{0000000C-0000-0000-C000-000000000046}', '{00000134-0000-0000-C000-000000000046}')
    entries = []
    for view in ('', 'Wow6432Node\\'):
        classes = '\\Registry\\Machine\\SOFTWARE\\Classes\\' + view
        server = classes + 'CLSID\\' + proxy + '\\InprocServer32'
        for iid in interfaces:
            key = classes + 'Interface\\' + iid + '\\ProxyStubClsid32'
            entries.append((key, '', 1, infreg.u16(proxy + '\0')))
        entries.append((server, '', 1, infreg.u16('ole32.dll\0')))
        entries.append((server, 'ThreadingModel', 1, infreg.u16('Both\0')))
    os.makedirs(os.path.join(out, 'registry.d'), exist_ok=True)
    with open(os.path.join(out, 'registry.d', '65-stream.db'), 'w') as reg:
        reg.writelines(infreg.lines(entries))

hd = os.path.join(out, 'hives'); os.makedirs(hd, exist_ok=True)
for h in ('system', 'software', 'default', 'sam', 'security'):
    s = ci_path(hive_dir, h)
    d = os.path.join(hd, h)
    if os.path.lexists(d): os.unlink(d)   # never leave an older tree's hive behind
    if os.path.isfile(s): shutil.copyfile(s, d)

if additions.intersection(overlay):
    entries = []
    for arch, view in (("system32", ""), ("SysWOW64", "Wow6432Node\\")):
        if f"Windows/{arch}/{appcap}" not in overlay:
            continue
        key = (r"\Registry\Machine\SOFTWARE" + "\\" + view +
               r"Microsoft\WindowsRuntime\ActivatableClassId\Windows.Security.Authorization.AppCapabilityAccess.AppCapability")
        entries.append((key, "DllPath", 1, infreg.u16(appcap + "\0")))
    os.makedirs(os.path.join(out, "registry.d"), exist_ok=True)
    with open(os.path.join(out, "registry.d", "66-appcap.db"), "w") as reg:
        reg.writelines(infreg.lines(entries))

nekovk_reg.write(out)   # registry entries for the GPU bridge driver

# networking: Windows' setup enters the Winsock providers from nettcpip.inf, which an unconfigured image has not done, so without them
# socket() fails. As mkreg.py did, they go in registry.db, which fills only what the hives lack. (A LiberNT build form tree gets
# registry.db from mkreg.py.)
if image:
    inf = ci_path(root, 'Windows/inf/nettcpip.inf')
    if not os.path.isfile(inf): sys.exit(f'{inf}: missing; networking cannot be set up without it')
    net, _ = infreg.entries(inf)
    if not any('\\Catalog_Entries\\' in e[0] for e in net): sys.exit(f'{inf}: no Winsock Catalog_Entries in it; its format may have changed')
    # and the settings installing the TCP/IP service writes under its own key (HKR): among them DataBasePath, without which ws2_32
    # builds the path of drivers\etc from uninitialised memory (no protocol or service names; no DNS query either)
    tcpip, _ = infreg.entries(inf, sections=('tcpip_AddReg',), hkr='\\Registry\\Machine\\SYSTEM\\ControlSet001\\Services\\Tcpip')
    if not any(e[1] == 'DataBasePath' for e in tcpip): sys.exit(f'{inf}: no DataBasePath in [tcpip_AddReg]; its format may have changed')
    net += tcpip
    with open(os.path.join(out, 'registry.db'), 'w') as f:
        f.writelines(infreg.lines(net))

# the win32k.sys addresses ntlayer calls directly, read from this tree's own copy (tools/win32k_syms.py)
syms = os.path.join(out, 'win32k.syms')
if os.path.lexists(syms): os.unlink(syms)
syms_error = None
try:
    write_syms(ci_path(root, 'Windows/system32/win32k.sys'), syms)
except (SymsError, OSError) as e:
    syms_error = str(e)

missing = missing_files(out)
if missing or syms_error:
    if syms_error: print(syms_error, file=sys.stderr)
    if missing: report_missing(missing)
    sys.exit(1)
if args.stamp is not None:
    with open(stamp, 'w') as f:
        f.write(args.stamp + '\n')
