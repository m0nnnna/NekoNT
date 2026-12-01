"""Host tests for mksysroot.py's image mode, against a fake image tree."""
import os, re, subprocess, sys, tempfile, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from win32k_syms_test import FAKE_NET_INF, GOOD, make_pe

HIVES = ('system', 'software', 'default', 'sam', 'security')


def required():
    with open(os.path.join(REPO, 'third_party', 'sysroot-required.txt')) as f:
        return [l.strip() for l in f if l.strip() and not l.startswith('#')]


class ImageModeTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='mksysroot test ')
        self.addCleanup(tmp.cleanup)
        self.image = os.path.join(tmp.name, 'image')
        self.out = os.path.join(tmp.name, 'sysroot')
        for entry in required():
            if entry.startswith('c/'):
                self.put(entry[2:], b'')
        for h in HIVES:
            self.put('Windows/system32/config/' + h, b'hive ' + h.encode())
        self.put('Windows/system32/ntdll.dll', b'image ntdll')
        self.put('Windows/system32/win32k.sys', make_pe(GOOD))
        self.put('Windows/inf/nettcpip.inf', FAKE_NET_INF)
        os.makedirs(os.path.join(self.image, 'Windows', 'TEMP'))
        self.put('[SYSTEM]/metadata', b'x')

    def put(self, rel, data):
        p = os.path.join(self.image, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, 'wb') as f:
            f.write(data)

    def run_it(self, *extra):
        return subprocess.run([sys.executable, os.path.join(REPO, 'mksysroot.py'), '--image', self.image, '--out', self.out, *extra],
                              capture_output=True, text=True)

    def read(self, rel):
        with open(os.path.join(self.out, rel), 'rb') as f:
            return f.read()

    def test_image_mode_copies_files_and_hives(self):
        r = self.run_it()
        self.assertEqual(r.returncode, 0, r.stderr)
        ntdll = os.path.join(self.out, 'c/Windows/system32/ntdll.dll')
        self.assertFalse(os.path.islink(ntdll))
        self.assertEqual(self.read('c/Windows/system32/ntdll.dll'), b'image ntdll')
        self.assertEqual(self.read('hives/system'), b'hive system')
        self.assertTrue(os.path.isfile(os.path.join(self.out, 'win32k.syms')))
        self.assertFalse(os.path.exists(os.path.join(self.out, 'c/[SYSTEM]')))
        self.assertEqual([d for d in os.listdir(os.path.join(self.out, 'c/Windows')) if d.lower() == 'temp'], ['TEMP'])

    def test_missing_files_all_reported(self):
        os.remove(os.path.join(self.image, 'Windows/system32/user32.dll'))
        os.remove(os.path.join(self.image, 'Windows/SysWOW64/gdi32.dll'))
        r = self.run_it()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('c/Windows/system32/user32.dll', r.stderr)
        self.assertIn('c/Windows/SysWOW64/gdi32.dll', r.stderr)

    def test_missing_hive_fails(self):
        os.remove(os.path.join(self.image, 'Windows/system32/config/sam'))
        r = self.run_it()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('sam', r.stderr)

    def test_stamp_written(self):
        r = self.run_it('--stamp', 'abc none')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.read('.nekont-image'), b'abc none\n')

    def test_failed_run_leaves_no_stamp(self):
        self.assertEqual(self.run_it('--stamp', 'abc none').returncode, 0)
        os.remove(os.path.join(self.image, 'Windows/system32/user32.dll'))
        self.assertNotEqual(self.run_it('--stamp', 'abc none').returncode, 0)
        self.assertFalse(os.path.exists(os.path.join(self.out, '.nekont-image')))

    def test_verify_checks_an_existing_tree_without_changing_it(self):
        self.assertEqual(self.run_it().returncode, 0)
        keep = os.path.join(self.out, 'c', 'keep.txt')
        open(keep, 'w').close()
        verify = lambda: subprocess.run([sys.executable, os.path.join(REPO, 'mksysroot.py'), '--verify', '--out', self.out],
                                        capture_output=True, text=True)
        self.assertEqual(verify().returncode, 0)
        os.remove(os.path.join(self.out, 'c/Windows/system32/cmd.exe'))
        r = verify()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('c/Windows/system32/cmd.exe', r.stderr)
        self.assertTrue(os.path.exists(keep))

    def test_network_providers_come_from_the_images_inf(self):
        self.assertEqual(self.run_it().returncode, 0)
        lines = self.read('registry.db').decode().splitlines()
        base = '\\Registry\\Machine\\SYSTEM\\ControlSet001\\Services\\'
        self.assertIn(base + 'Winsock2\\Parameters\\Protocol_Catalog9\t=Num_Catalog_Entries\t4\t04000000', lines)
        self.assertIn(base + 'Winsock2\\Parameters\\Protocol_Catalog9\\Catalog_Entries\\000000000001\t=PackedCatalogItem\t3\t0102ff', lines)
        self.assertIn(base + 'Tcpip\\Parameters\\WinSock\t=HelperDllName\t1\t' + '%SystemRoot%\\System32\\wshtcpip.dll\0'.encode('utf-16-le').hex(), lines)
        # the TCP/IP service's own settings (HKR = its key): without DataBasePath ws2_32 builds the path of its databases from nothing
        self.assertIn(base + 'Tcpip\\Parameters\t=DataBasePath\t2\t' + '%SystemRoot%\\System32\\drivers\\etc\0'.encode('utf-16-le').hex(), lines)
        self.assertEqual(len(lines), 4)

    def test_missing_network_inf_fails(self):
        os.remove(os.path.join(self.image, 'Windows/inf/nettcpip.inf'))
        r = self.run_it()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('nettcpip.inf', r.stderr)

    def test_inf_without_a_provider_list_fails(self):
        self.put('Windows/inf/nettcpip.inf', '[TCPIP_AddReg_Global.NT]\r\nHKLM,"SOFTWARE\\x","y",0,"z"\r\n'.encode('utf-16'))
        r = self.run_it()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('Catalog_Entries', r.stderr)

    def test_inf_without_the_database_path_fails(self):
        self.put('Windows/inf/nettcpip.inf', FAKE_NET_INF.decode('utf-16').replace('DataBasePath', 'Other').encode('utf-16'))
        r = self.run_it()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('DataBasePath', r.stderr)

    def test_gpu_bridge_driver_is_registered_for_both_loaders(self):
        self.assertEqual(self.run_it().returncode, 0)
        lines = self.read('registry.d/05-nekovk.db').decode().splitlines()
        key = '\\Registry\\Machine\\SOFTWARE\\Khronos\\Vulkan\\Drivers'
        wow = '\\Registry\\Machine\\SOFTWARE\\Wow6432Node\\Khronos\\Vulkan\\Drivers'
        self.assertEqual(lines, [
            key + '\t-\t1\t', key + '\t=C:\\windows\\system32\\nekovk_icd.json\t4\t00000000',
            wow + '\t-\t1\t', wow + '\t=C:\\windows\\SysWOW64\\nekovk_icd.json\t4\t00000000'])


class CallersTest(unittest.TestCase):
    def test_no_script_calls_mksysroot_without_a_source(self):
        """Without --image, --verify or a build folder it only fails."""
        bad = []
        for d, _, files in os.walk(HERE):
            for f in files:
                if f.endswith('.sh'):
                    with open(os.path.join(d, f)) as script:
                        bad += [f'{f}: {l.strip()}' for l in script if re.search(r'mksysroot\.py\s*(>|&|;|\||$)', l.split('#')[0])]
        self.assertEqual(bad, [])


if __name__ == '__main__':
    unittest.main()
