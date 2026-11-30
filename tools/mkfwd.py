#!/usr/bin/env python3
"""mkfwd.py <32|64> <out.dll> <target-dll-base> <names-from.dll>

Build a pure export-forwarder PE: every export of <names-from.dll> is
forwarded to <target-dll-base>.<name> (or .#<ordinal>), keeping its ordinals.  Used to make a native mscoree.dll shim
that hands everything to Microsoft's real mscoreei.dll (no Wine/Mono)."""
import struct, sys


def exports(path):
    d = open(path, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    nsec = struct.unpack_from('<H', d, pe + 6)[0]
    opt = pe + 24
    magic = struct.unpack_from('<H', d, opt)[0]
    rva = struct.unpack_from('<I', d, opt + (96 if magic == 0x10b else 112))[0]
    st = opt + struct.unpack_from('<H', d, pe + 20)[0]
    secs = [struct.unpack_from('<IIII', d, st + i * 40 + 8) for i in range(nsec)]

    def off(r):
        for vs, va, rs, rp in secs:
            if va <= r < va + max(vs, rs):
                return r - va + rp
    e = off(rva)
    base, nf, nn, af, an, ao = struct.unpack_from('<IIIIII', d, e + 16)
    names = {}
    for i in range(nn):
        p = off(struct.unpack_from('<I', d, off(an) + 4 * i)[0])
        names[d[p:d.index(b'\0', p)].decode()] = struct.unpack_from('<H', d, off(ao) + 2 * i)[0]
    used = [struct.unpack_from('<I', d, off(af) + 4 * i)[0] != 0 for i in range(nf)]
    return base, used, names


SHIM_PRIVATE = (142,)


def build(bits, out, tgt, src):
    # Keep the source's ordinal layout (Base, slot per ordinal, unnamed
    # ordinal-only exports forwarded as tgt.#N): clr.dll imports
    # mscoree!#24 by ordinal, an alphabetical renumbering hands it the wrong
    # function (CorTickleSvc) and the CLR crashes on a NULL interface.
    base, used, byname = exports(src)
    # Ordinals that real mscoree.dll keeps private to the shim: mscoreei's
    # GetTrueOSVersion does GetProcAddress(mscoree, 142) and falls back to
    # kernel32 when it is absent.  In mscoreei #142 is _CorExeMain, so a
    # forwarder there makes mscoreei DllMain run _CorExeMain (AV, loader-lock
    # deadlock).  Leave those slots empty and move the named export to a new
    # ordinal past the end.
    for o in SHIM_PRIVATE:
        i = o - base
        if 0 <= i < len(used) and used[i]:
            used[i] = False
            for nm, j in byname.items():
                if j == i:
                    byname[nm] = len(used)
                    used.append(True)
    names = sorted(byname)
    nf, n = len(used), len(names)
    SEC = 0x1000
    eat = 40
    npt = eat + 4 * nf
    ot = npt + 4 * n
    strs = ot + 2 * n
    blob = bytearray()
    noffs = []
    for nm in names:
        noffs.append(strs + len(blob))
        blob += nm.encode() + b'\0'
    dnoff = strs + len(blob)
    blob += out.rsplit('/', 1)[-1].encode() + b'\0'
    fwd = {i: f'#{i + base}' for i in range(nf) if used[i]}
    fwd.update({byname[nm]: nm for nm in names})
    foffs = {}
    for i in sorted(fwd):
        foffs[i] = strs + len(blob)
        blob += f'{tgt}.{fwd[i]}'.encode() + b'\0'
    ed = bytearray(strs + len(blob))
    struct.pack_into('<IIHHIIIIIII', ed, 0, 0, 0, 0, 0, SEC + dnoff, base, nf, n,
                     SEC + eat, SEC + npt, SEC + ot)
    for i in foffs:
        struct.pack_into('<I', ed, eat + 4 * i, SEC + foffs[i])
    for j, nm in enumerate(names):
        struct.pack_into('<I', ed, npt + 4 * j, SEC + noffs[j])
        struct.pack_into('<H', ed, ot + 2 * j, byname[nm])
    ed[strs:] = blob
    raw = (len(ed) + 0x1ff) // 0x200 * 0x200
    vsz = (len(ed) + 0xfff) // 0x1000 * 0x1000
    x64 = bits == '64'
    optsz = 240 if x64 else 224
    dos = bytearray(0x80)
    dos[:2] = b'MZ'
    struct.pack_into('<I', dos, 0x3c, 0x80)
    coff = b'PE\0\0' + struct.pack('<HHIIIHH', 0x8664 if x64 else 0x14c, 1, 0, 0, 0, optsz,
                                    0x2022 if x64 else 0x2102)
    common = (struct.pack('<HBBIII', 0x20b if x64 else 0x10b, 14, 0, 0, 0, 0) +
              struct.pack('<I', 0))                       # AddressOfEntryPoint
    common += struct.pack('<I', 0)                        # BaseOfCode
    if x64:
        common += struct.pack('<Q', 0x180000000)
    else:
        common += struct.pack('<II', 0, 0x10000000)       # BaseOfData, ImageBase
    common += struct.pack('<IIHHHHHHIIIIHH', 0x1000, 0x200, 6, 0, 0, 0, 6, 0, 0,
                          SEC + vsz, 0x200, 0, 3, 0x140)
    if x64:
        common += struct.pack('<QQQQ', 0x100000, 0x1000, 0x100000, 0x1000)
    else:
        common += struct.pack('<IIII', 0x100000, 0x1000, 0x100000, 0x1000)
    common += struct.pack('<II', 0, 16)
    dirs = bytearray(16 * 8)
    struct.pack_into('<II', dirs, 0, SEC, len(ed))
    opthdr = common + bytes(dirs)
    assert len(opthdr) == optsz, (len(opthdr), optsz)
    sec = struct.pack('<8sIIIIIIHHI', b'.edata', len(ed), SEC, raw, 0x200, 0, 0, 0, 0, 0x40000040)
    hdrs = bytes(dos) + coff + opthdr + sec
    img = hdrs.ljust(0x200, b'\0') + bytes(ed).ljust(raw, b'\0')
    open(out, 'wb').write(img)
    print(f'{out}: {len(foffs)} forwarders ({n} named, base {base}) -> {tgt}.dll')


if __name__ == '__main__':
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    build(*sys.argv[1:5])
