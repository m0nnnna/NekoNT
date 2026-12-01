"""Host tests for tools/win32k_syms.py. They build their own tiny PE, so they need no LiberNT download."""
import hashlib, lzma, os, struct, sys, tempfile, unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
from win32k_syms import SymsError, read_symbols, write_syms

NAMES = ['SynchronizeDriver', 'UserEnterShared', 'UserEnterExclusive', 'UserLeave', 'ProcessTimers', 'co_IntGraphicsCheck', 'MasterTimer']
GOOD = [(0x2000 + 0x100 * i, n) for i, n in enumerate(NAMES)]


# a cut-down stand-in for the image's Windows/inf/nettcpip.inf, which is UTF-16 with a byte order mark
FAKE_NET_INF = '\r\n'.join([
    '; comment', '[Version]', 'Signature="$Windows NT$"', '[TCPIP_AddReg_Global.NT]',
    'HKLM,"SYSTEM\\CurrentControlSet\\Services\\Winsock2\\Parameters\\Protocol_Catalog9","Num_Catalog_Entries",0x00010001,0x00000004',
    'HKLM,"SYSTEM\\CurrentControlSet\\Services\\Winsock2\\Parameters\\Protocol_Catalog9\\Catalog_Entries\\000000000001","PackedCatalogItem",0x00000001,\\',
    '  01,02,\\', '  ff',
    'HKLM,"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\WinSock","HelperDllName",0x00000000,"%SystemRoot%\\System32\\wshtcpip.dll"',
    '[tcpip_Service_Inst]', 'DisplayName="not a registry line"',
    '[tcpip_AddReg]', 'HKR,"Parameters","DataBasePath",0x00020000,"%SystemRoot%\\System32\\drivers\\etc"',
    '[Strings]', 'MS_TCPIP="x"', '']).encode('utf-16')


def _leb(v):
    out = bytearray()
    while True:
        b, v = v & 127, v >> 7
        out.append(b | (128 if v else 0))
        if not v:
            return bytes(out)


def make_pe(symbols, section=b'.symz'):
    """A minimal PE whose one section holds a version 2 .symz table with these (rva, name) pairs."""
    symbols = sorted(symbols)
    first = symbols[0][0]
    raw, prev = bytearray(), first
    for rva, name in symbols:
        raw += _leb(rva - prev) + name.encode() + b'\0'
        prev = rva
    packed = lzma.compress(bytes(raw), format=lzma.FORMAT_RAW,
                           filters=[{'id': lzma.FILTER_LZMA1, 'lc': 3, 'lp': 0, 'pb': 0, 'dict_size': 1 << 17}])
    header = struct.pack('<IHH7I', 0x5A4D5953, 2, 44, 1, 0, 0, len(symbols), 0, 0, len(raw))
    header += struct.pack('<BI', 3, 1 << 17) + b'\0\0\0'
    table = header + struct.pack('<IIII', first, 60, len(packed), len(raw)) + packed
    dos = bytearray(0x40)
    dos[0:2] = b'MZ'
    struct.pack_into('<I', dos, 0x3c, 0x40)
    coff = b'PE\0\0' + struct.pack('<HHIIIHH', 0x8664, 1, 0, 0, 0, 0, 0)
    sec = struct.pack('<8sIIII', section, len(table), 0x1000, len(table), 0x200) + b'\0' * 16
    head = bytes(dos) + coff + sec
    return head + b'\0' * (0x200 - len(head)) + table


class SymsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.out = os.path.join(self.tmp.name, 'win32k.syms')

    def pe(self, data):
        p = os.path.join(self.tmp.name, 'win32k.sys')
        with open(p, 'wb') as f:
            f.write(data)
        return p

    def test_reads_symbols(self):
        p = self.pe(make_pe([(0x1090, 'SynchronizeDriver'), (0x1000, 'A')]))
        self.assertEqual(read_symbols(p), [(0x1000, 'A'), (0x1090, 'SynchronizeDriver')])

    def test_writes_six_names_and_hash(self):
        data = make_pe(GOOD + [(0x1000, 'Other')])
        write_syms(self.pe(data), self.out)
        with open(self.out) as f:
            lines = f.read().splitlines()
        self.assertEqual(lines, ['sha256 ' + hashlib.sha256(data).hexdigest()] + [f'{n} {r:#x}' for r, n in GOOD])

    def test_missing_name_fails(self):
        p = self.pe(make_pe([s for s in GOOD if s[1] != 'UserLeave']))
        with self.assertRaisesRegex(SymsError, 'UserLeave'):
            write_syms(p, self.out)
        self.assertFalse(os.path.exists(self.out))

    def test_repeated_name_fails(self):
        p = self.pe(make_pe(GOOD + [(0x9000, 'UserLeave')]))
        with self.assertRaisesRegex(SymsError, 'UserLeave'):
            write_syms(p, self.out)

    def test_no_symz_section(self):
        p = self.pe(make_pe(GOOD, section=b'.text'))
        with self.assertRaisesRegex(SymsError, r'\.symz'):
            read_symbols(p)


if __name__ == '__main__':
    unittest.main()
