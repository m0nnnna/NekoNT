#!/usr/bin/env python3
"""mkreg.py - build sysroot/registry.db from LiberNT's own hive INF files (boot/bootdata/hive*.inf, the same data ReactOS/LiberNT's setup puts in
its registry hives). One line per entry, tab separated:  <canonical key path> TAB <value name or '-' for key only> TAB <REG type> TAB <hex data>
Rules follow setupapi AddReg: flags 0x0 SZ, 0x1 BINARY, 0x10000 MULTI_SZ, 0x20000 EXPAND_SZ, 0x10001 DWORD, 0x20001 NONE, 0x10 KEYONLY, 0x4 DELVAL.
HKLM -> \\Registry\\Machine, HKCU -> \\Registry\\User\\.Default (default user), HKCR -> \\Registry\\Machine\\Software\\Classes, HKU -> \\Registry\\User.
CurrentControlSet is written as ControlSet001 (ntlayer aliases the two at run time).  usage: mkreg.py [bootdata dir] [out file]"""
import re, sys, os
bd = sys.argv[1] if len(sys.argv) > 1 else '/home/mino/src/LiberNT/boot/bootdata'
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), 'sysroot', 'registry.db')
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'tools'))
import infreg
from infreg import u16
ents = []; nbad = 0
for fn in ['hivesys.inf', 'hivesys_amd64.inf', 'hivesft.inf', 'hivecls.inf', 'hivedef.inf', 'hivent10.inf', 'comreg_code.inf', '/home/mino/src/LiberNT/media/inf/nettcpip.inf']:
    p = os.path.join(bd, fn)
    if not os.path.exists(p): continue
    more, bad = infreg.entries(p, fn == 'comreg_code.inf')
    ents += more; nbad += bad
os.makedirs(os.path.dirname(out), exist_ok=True)
with open(out, 'w') as o:
    o.writelines(infreg.lines(ents))
print('%d entries (%d with unknown root skipped) -> %s' % (len(ents), nbad, out))

# registrations that the software GL/Vulkan payload's installer would write (submodules/mesa-llvmpipe.inf, with the LLVMpipe ICD DLL name)
os.makedirs(os.path.join(os.path.dirname(out), 'registry.d'), exist_ok=True)
with open(os.path.join(os.path.dirname(out), 'registry.d', '10-mesa.db'), 'w') as o:
    # the 32-bit opengl32 (WoW64) reads the redirected Wow6432Node view; without it it falls back to the GL 1.1 "Mesa ReactOS SW" path and wined3d
    # refuses it (no ARB_fragment_shader). SysWOW64/mesa_llvmpipe.dll is the 32-bit LLVMpipe mesa_gallium built by payloads/mesa32/build-mesa.sh (linked by mksysroot.py).
    for gl in ('\\Registry\\Machine\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\OpenGLDrivers\\MSOGL',
               '\\Registry\\Machine\\SOFTWARE\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\OpenGLDrivers\\MSOGL'):
        o.write('%s\t-\t1\t\n' % gl)
        o.write('%s\t=DLL\t1\t%s\n' % (gl, u16('mesa_llvmpipe.dll').hex() + '0000'))
        for n, v in (('Version', 2), ('DriverVersion', 1), ('Flags', 1)): o.write('%s\t=%s\t4\t%s\n' % (gl, n, v.to_bytes(4, 'little').hex()))
    vk = '\\Registry\\Machine\\SOFTWARE\\Khronos\\Vulkan\\Drivers'
    o.write('%s\t-\t1\t\n%s\t=C:\\windows\\system32\\lvp_icd.json\t4\t00000000\n' % (vk, vk))

# GPU bridge ICD (gpu/nekovk.dll): see tools/nekovk_reg.py (mksysroot.py writes the same file)
import nekovk_reg
nekovk_reg.write(os.path.dirname(out))

# fonts: Windows lists installed fonts as values of HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts ("<full name> (TrueType)" = file name); DirectWrite and GDI+
# enumerate them from there. Built from the font files LiberNT installs (Windows/Fonts in its image list).
try:
    from fontTools.ttLib import TTFont
    fk = '\\Registry\\Machine\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts'
    lst = os.path.join('/home/mino/src/LiberNT/output-Clang-amd64-debug', 'boot', 'bootcd.effective.lst'); n = 0
    with open(os.path.join(os.path.dirname(out), 'registry.d', '12-fonts.db'), 'w') as o:
        o.write('%s\t-\t1\t\n' % fk)
        for line in open(lst):
            dest, _, src = line.rstrip('\n').partition('=')
            if not dest.lower().startswith('windows/fonts/') or not os.path.isfile(src) or not src.lower().endswith(('.ttf', '.otf', '.ttc')): continue
            try:
                tt = TTFont(src, fontNumber=0, lazy=True); nm = tt['name']; full = (nm.getDebugName(4) or nm.getDebugName(1) or os.path.basename(src)); kind = 'OpenType' if src.lower().endswith('.otf') else 'TrueType'
            except Exception: continue
            o.write('%s\t=%s\t1\t%s\n' % (fk, '%s (%s)' % (full, kind), (u16(os.path.basename(dest)) + b'\0\0').hex())); n += 1
    print('%d fonts registered' % n)
except ImportError: print('fontTools missing: fonts key not populated')
