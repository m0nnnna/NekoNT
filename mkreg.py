#!/usr/bin/env python3
"""mkreg.py - build sysroot/registry.db from LiberNT's own hive INF files (boot/bootdata/hive*.inf, the same data ReactOS/LiberNT's setup puts in
its registry hives). One line per entry, tab separated:  <canonical key path> TAB <value name or '-' for key only> TAB <REG type> TAB <hex data>
Rules follow setupapi AddReg: flags 0x0 SZ, 0x1 BINARY, 0x10000 MULTI_SZ, 0x20000 EXPAND_SZ, 0x10001 DWORD, 0x20001 NONE, 0x10 KEYONLY, 0x4 DELVAL.
HKLM -> \\Registry\\Machine, HKCU -> \\Registry\\User\\.Default (default user), HKCR -> \\Registry\\Machine\\Software\\Classes, HKU -> \\Registry\\User.
CurrentControlSet is written as ControlSet001 (ntlayer aliases the two at run time).  usage: mkreg.py [bootdata dir] [out file]"""
import re, sys, os
bd = sys.argv[1] if len(sys.argv) > 1 else '/home/mino/src/LiberNT/boot/bootdata'
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), 'sysroot', 'registry.db')
ROOT = {'HKLM': '\\Registry\\Machine', 'HKEY_LOCAL_MACHINE': '\\Registry\\Machine', 'HKCU': '\\Registry\\User\\.Default', 'HKEY_CURRENT_USER': '\\Registry\\User\\.Default',
        'HKCR': '\\Registry\\Machine\\Software\\Classes', 'HKEY_CLASSES_ROOT': '\\Registry\\Machine\\Software\\Classes', 'HKU': '\\Registry\\User', 'HKEY_USERS': '\\Registry\\User'}
def split_csv(s):
    f, cur, q, i = [], '', False, 0
    while i < len(s):
        c = s[i]
        if q:
            if c == '"':
                if i + 1 < len(s) and s[i + 1] == '"': cur += '"'; i += 1
                else: q = False
            else: cur += c
        elif c == '"': q = True
        elif c == ',': f.append(cur); cur = ''
        elif c == ';' : break
        else: cur += c
        i += 1
    f.append(cur); return [x.strip() if not isinstance(x, tuple) else x for x in f]
def split_csv_q(s):
    """like split_csv but remembers whether a field was quoted: returns [(text, quoted)]"""
    f, cur, q, i, wasq = [], '', False, 0, False
    while i < len(s):
        c = s[i]
        if q:
            if c == '"':
                if i + 1 < len(s) and s[i + 1] == '"': cur += '"'; i += 1
                else: q = False
            else: cur += c
        elif c == '"': q = True; wasq = True
        elif c == ',': f.append((cur if wasq else cur.strip(), wasq)); cur = ''; wasq = False
        elif c == ';': break
        else: cur += c
        i += 1
    f.append((cur if wasq else cur.strip(), wasq)); return f
def load(path, allsecs=False):
    """returns (addreg lines, strings dict) for [AddReg] and [Strings] sections"""
    sec, add, strs, cont = None, [], {}, ''
    for raw in open(path, encoding='utf-8-sig', errors='replace'):
        line = raw.rstrip('\r\n')
        if cont: line = cont + line.lstrip(); cont = ''
        if line.endswith('\\') and not line.startswith(';') and (sec in ('AddReg', 'TCPIP_AddReg_Global.NT') or allsecs): cont = line[:-1]; continue
        m = re.match(r'\[(.+)\]', line.strip())
        if m: sec = m.group(1); continue
        st = line.strip()
        if not st or st.startswith(';'): continue
        if sec in ('AddReg', 'TCPIP_AddReg_Global.NT'): add.append(st)
        elif allsecs and sec not in ('Strings', 'Version'): add.append(st.replace('%MODULE%', sec))   # comreg_code.inf: [dll] sections, %MODULE% is that dll
        elif sec == 'Strings':
            m = re.match(r'(\S+)\s*=\s*"?(.*?)"?\s*$', st)
            if m: strs[m.group(1)] = m.group(2).replace('""', '"')
    return add, strs
def sub(s, strs): return re.sub(r'%([^%\s]+)%', lambda m: strs.get(m.group(1), m.group(0)), s)
def num(s):
    s = s.strip()
    try: return int(s, 0)
    except ValueError: return int(s, 16) if re.fullmatch(r'[0-9a-fA-F]+', s) else 0
def hexb(t):
    t = t.strip()
    try: return int(t, 16)
    except ValueError: return 0
def u16(s): return s.encode('utf-16-le')
ents = []; nbad = 0
for fn in ['hivesys.inf', 'hivesys_amd64.inf', 'hivesft.inf', 'hivecls.inf', 'hivedef.inf', 'hivent10.inf', 'comreg_code.inf', '/home/mino/src/LiberNT/media/inf/nettcpip.inf']:
    p = os.path.join(bd, fn)
    if not os.path.exists(p): continue
    add, strs = load(p, fn == 'comreg_code.inf')
    for line in add:
        f = split_csv_q(line)
        if len(f) < 3: continue
        root = f[0][0].upper()
        if root not in ROOT: nbad += 1; continue
        sub_key = sub(f[1][0], strs).strip('\\')
        path = ROOT[root] + ('\\' + sub_key if sub_key else '')
        path = re.sub(r'\\CurrentControlSet(\\|$)', r'\\ControlSet001\1', path, flags=re.I)
        name = sub(f[2][0], strs) if len(f) > 2 else ''
        flags = num(f[3][0]) if len(f) > 3 and f[3][0] != '' else 0
        if flags & 0x4: continue                              # DELVAL
        if (flags & 0x10) or len(f) <= 3:                     # KEYONLY or just a key
            ents.append((path, '-', 1, b'')); continue
        data = [(sub(t, strs) if q else t, q) for t, q in f[4:]]
        base = (flags & 0xFFFF0000) | (flags & 1)
        if base == 0x10001: typ = 4; blob = (num(data[0][0]) & 0xFFFFFFFF).to_bytes(4, 'little') if data else b'\0\0\0\0'
        elif base == 0x20001: typ = 0; blob = b''.join(bytes([hexb(t) & 0xff]) for t, q in data)
        elif base == 0x1: typ = 3; blob = b''.join(bytes([hexb(t) & 0xff]) for t, q in data)
        elif base == 0x10000: typ = 7; blob = b''.join(u16(t) + b'\0\0' for t, q in data if t != '' or q) + b'\0\0'
        elif base == 0x20000: typ = 2; blob = u16(data[0][0] if data else '') + b'\0\0'
        else: typ = 1; blob = u16(data[0][0] if data else '') + b'\0\0'
        ents.append((path, name if name else '', typ, blob))
        ents.append((path, '-', 1, b'')) if False else None
os.makedirs(os.path.dirname(out), exist_ok=True)
with open(out, 'w') as o:
    for path, name, typ, blob in ents:
        if name == '-': o.write('%s\t-\t1\t\n' % path)
        else: o.write('%s\t=%s\t%d\t%s\n' % (path, name, typ, blob.hex()))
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

# GPU bridge ICD (gpu/nekovk.dll): enumerated before lvp_icd.json (05 < 10; the loader uses the first ICD that negotiates). Without NT_GPU nekovk
# refuses to negotiate, so Vulkan apps get Lavapipe exactly as before.
with open(os.path.join(os.path.dirname(out), 'registry.d', '05-nekovk.db'), 'w') as o:
    vk = '\\Registry\\Machine\\SOFTWARE\\Khronos\\Vulkan\\Drivers'
    o.write('%s\t-\t1\t\n%s\t=C:\\windows\\system32\\nekovk_icd.json\t4\t00000000\n' % (vk, vk))
    vk = '\\Registry\\Machine\\SOFTWARE\\Wow6432Node\\Khronos\\Vulkan\\Drivers'   # 32-bit loader (WoW64 registry redirection)
    o.write('%s\t-\t1\t\n%s\t=C:\\windows\\SysWOW64\\nekovk_icd.json\t4\t00000000\n' % (vk, vk))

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
