#!/usr/bin/env python3
"""mkgac.py <prefix-c-drive>

Populate C:\\Windows\\Microsoft.NET\\assembly\\GAC_{32,64,MSIL} from the
strong-named assemblies in Framework{,64}\\v4.0.30319 (and its WPF dir), the
way the .NET 4.x installer lays it out:
    GAC_<arch>\\<Name>\\v4.0_<Version>_<Culture>_<PublicKeyToken>\\<Name>.dll
Fusion binds every non-mscorlib framework assembly (System.Core, System, ...)
only through these directories, so a prefix that has the Framework dirs but no
GAC fails managed apps with FileNotFoundException on System.Core.  Files are
hard-linked (copied if that fails); existing entries are left alone."""
import hashlib, os, shutil, struct, sys

CODED = {  # name: (tag bits, tables)
    'TDOR': (2, (0x02, 0x01, 0x1B)), 'HC': (2, (0x04, 0x08, 0x17)),
    'HCA': (5, (0x06, 0x04, 0x01, 0x02, 0x08, 0x09, 0x0A, 0x00, 0x0E, 0x17, 0x14,
                0x11, 0x1A, 0x1B, 0x20, 0x23, 0x26, 0x27, 0x28, 0x2A, 0x2C, 0x2B)),
    'HFM': (1, (0x04, 0x08)), 'HDS': (2, (0x02, 0x06, 0x20)),
    'MRP': (3, (0x02, 0x01, 0x1A, 0x06, 0x1B)), 'HS': (1, (0x14, 0x17)),
    'MDOR': (1, (0x06, 0x0A)), 'MF': (1, (0x04, 0x06)), 'CAT': (3, (0x06, 0x0A)),
    'RS': (2, (0x00, 0x1A, 0x23, 0x01)),
}
TABLES = [  # 0x00 .. 0x20 (Assembly)
    '2sggg', ['RS', 's', 's'], ['4', 's', 's', 'TDOR', 0x04, 0x06], [0x04],
    '2sb', [0x06], ['4', '2', '2', 's', 'b', 0x08], [0x08], '22s', [0x02, 'TDOR'],
    ['MRP', 's', 'b'], ['2', 'HC', 'b'], ['HCA', 'CAT', 'b'], ['HFM', 'b'],
    ['2', 'HDS', 'b'], ['2', '4', 0x02], ['4', 0x04], 'b', [0x02, 0x14], [0x14],
    ['2', 's', 'TDOR'], [0x02, 0x17], [0x17], '2sb', ['2', 0x06, 'HS'],
    [0x02, 'MDOR', 'MDOR'], 's', 'b', ['2', 'MF', 's', 0x1A], ['4', 0x04], '44', '4',
    '422224bss',
]


def assembly_identity(path):
    d = open(path, 'rb').read()
    if d[:2] != b'MZ':
        return None
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    if d[pe:pe + 4] != b'PE\0\0':
        return None
    machine, nsec = struct.unpack_from('<HH', d, pe + 4)
    opt = pe + 24
    pe32p = struct.unpack_from('<H', d, opt)[0] == 0x20b
    dd = opt + (112 if pe32p else 96)
    cli_rva = struct.unpack_from('<I', d, dd + 14 * 8)[0]
    if not cli_rva:
        return None
    st = opt + struct.unpack_from('<H', d, pe + 20)[0]
    secs = [struct.unpack_from('<IIII', d, st + i * 40 + 8) for i in range(nsec)]

    def off(r):
        for vs, va, rs, rp in secs:
            if va <= r < va + max(vs, rs):
                return r - va + rp
        raise ValueError(r)
    cli = off(cli_rva)
    md_rva, _, cflags = struct.unpack_from('<III', d, cli + 8)
    md = off(md_rva)
    vlen = struct.unpack_from('<I', d, md + 12)[0]
    p = md + 16 + vlen + 2
    streams = {}
    n, p = struct.unpack_from('<H', d, p)[0], p + 2
    for _ in range(n):
        so, sz = struct.unpack_from('<II', d, p)
        q = p + 8
        name = d[q:d.index(b'\0', q)].decode()
        streams[name] = md + so
        p = q + (len(name) + 4) // 4 * 4
    t = streams.get('#~', streams.get('#-'))
    heaps = d[t + 6]
    valid = struct.unpack_from('<Q', d, t + 8)[0]
    if not valid >> 0x20 & 1:
        return None
    rows, q = {}, t + 24
    for i in range(64):
        if valid >> i & 1:
            rows[i] = struct.unpack_from('<I', d, q)[0]
            q += 4
    if heaps & 0x40:
        q += 4
    hs = {'s': 4 if heaps & 1 else 2, 'g': 4 if heaps & 2 else 2, 'b': 4 if heaps & 4 else 2}

    def width(c):
        if isinstance(c, int):
            return 4 if rows.get(c, 0) > 0xffff else 2
        if c in hs:
            return hs[c]
        if c in CODED:
            bits, tabs = CODED[c]
            return 4 if max(rows.get(x, 0) for x in tabs) >= 1 << (16 - bits) else 2
        return int(c)
    for i in range(0x20):
        q += rows.get(i, 0) * sum(width(c) for c in TABLES[i])
    a = TABLES[0x20]
    vals, r = [], q
    for c in a:
        w = width(c)
        vals.append(struct.unpack_from('<I' if w == 4 else '<H', d, r)[0])
        r += w
    _, mj, mn, bd, rv, _, pk, nm, cu = vals

    def s(i):
        o = streams['#Strings'] + i
        return d[o:d.index(b'\0', o)].decode()

    def blob(i):
        o = streams['#Blob'] + i
        b0 = d[o]
        if b0 < 0x80:
            return d[o + 1:o + 1 + b0]
        if b0 < 0xc0:
            n = (b0 & 0x3f) << 8 | d[o + 1]
            return d[o + 2:o + 2 + n]
        n = (b0 & 0x1f) << 24 | d[o + 1] << 16 | d[o + 2] << 8 | d[o + 3]
        return d[o + 4:o + 4 + n]
    key = blob(pk)
    if not key:
        return None
    token = hashlib.sha1(key).digest()[-8:][::-1].hex()
    if pe32p:
        arch = 'GAC_64' if machine == 0x8664 else 'GAC_MSIL'
    elif cflags & 1 and not (cflags & 2):
        arch = 'GAC_MSIL'
    else:
        arch = 'GAC_32'
    return arch, s(nm), f'{mj}.{mn}.{bd}.{rv}', s(cu), token


def main(c):
    net = os.path.join(c, 'Windows', 'Microsoft.NET')
    gac = os.path.join(net, 'assembly')
    made = 0
    for fw in ('Framework', 'Framework64'):
        root = os.path.join(net, fw, 'v4.0.30319')
        for sub in ('', 'WPF'):
            dr = os.path.join(root, sub)
            if not os.path.isdir(dr):
                continue
            for fn in sorted(os.listdir(dr)):
                if not fn.lower().endswith(('.dll', '.exe')):
                    continue
                src = os.path.join(dr, fn)
                try:
                    ident = assembly_identity(src)
                except Exception:
                    ident = None
                if not ident:
                    continue
                arch, name, ver, cul, tok = ident
                if fw == 'Framework64' and arch != 'GAC_64':
                    continue  # MSIL/x86 come from the 32-bit Framework dir
                if fw == 'Framework' and arch == 'GAC_64':
                    continue
                dst_dir = os.path.join(gac, arch, name, f'v4.0_{ver}_{cul}_{tok}')
                dst = os.path.join(dst_dir, name + os.path.splitext(fn)[1].lower())
                if os.path.exists(dst):
                    continue
                os.makedirs(dst_dir, exist_ok=True)
                try:
                    os.link(src, dst)
                except OSError:
                    shutil.copy2(src, dst)
                made += 1
    print(f'{gac}: {made} assemblies added')


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(sys.argv[1])
