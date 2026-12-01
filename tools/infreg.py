"""Registry entries from setupapi INF files, in ntlayer's registry.db format (see regcm.inc). Used by mksysroot.py (the image's
network setup file) and mkreg.py (a LiberNT source tree's hive INFs)."""
import os, re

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
ADDREG = ('AddReg', 'TCPIP_AddReg_Global.NT')

def load(path, allsecs=False, sections=ADDREG):
    """returns (addreg lines, strings dict) for [AddReg] and [Strings] sections"""
    sec, add, strs, cont = None, [], {}, ''
    with open(path, 'rb') as f:   # an installed Windows tree's INF files are UTF-16 with a byte order mark; LiberNT's sources are not
        data = f.read()
    text = data.decode('utf-16') if data[:2] in (b'\xff\xfe', b'\xfe\xff') else data.decode('utf-8-sig', errors='replace')
    for raw in text.split('\n'):
        line = raw.rstrip('\r\n')
        if cont: line = cont + line.lstrip(); cont = ''
        if line.endswith('\\') and not line.startswith(';') and (sec in sections or allsecs): cont = line[:-1]; continue
        m = re.match(r'\[(.+)\]', line.strip())
        if m: sec = m.group(1); continue
        st = line.strip()
        if not st or st.startswith(';'): continue
        if sec in sections: add.append(st)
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

def entries(path, allsecs=False, sections=ADDREG, hkr=None):
    """([(key path, value name or '-' for the key only, REG type, data)], lines skipped for an unknown root).
    hkr: the key that HKR stands for in these sections (a service's own key); without it HKR lines are skipped."""
    roots = dict(ROOT, HKR=hkr) if hkr else ROOT
    ents = []; nbad = 0
    add, strs = load(path, allsecs, sections)
    for line in add:
        f = split_csv_q(line)
        if len(f) < 3: continue
        root = f[0][0].upper()
        if root not in roots: nbad += 1; continue
        sub_key = sub(f[1][0], strs).strip('\\')
        path = roots[root] + ('\\' + sub_key if sub_key else '')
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
    return ents, nbad


def lines(ents):
    for path, name, typ, blob in ents:
        if name == '-': yield '%s\t-\t1\t\n' % path
        else: yield '%s\t=%s\t%d\t%s\n' % (path, name, typ, blob.hex())
