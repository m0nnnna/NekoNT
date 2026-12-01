"""The registry entries that point the Vulkan loaders at NekoNT's GPU bridge driver (gpu/nekovk.c), written to a system tree's
registry.d by mksysroot.py and mkreg.py. Without NT_GPU the driver refuses to negotiate, so Vulkan programs are unaffected."""
import os

DRIVERS = (('\\Registry\\Machine\\SOFTWARE\\Khronos\\Vulkan\\Drivers', 'C:\\windows\\system32\\nekovk_icd.json'),
           # the 32-bit loader sees the redirected WoW64 view
           ('\\Registry\\Machine\\SOFTWARE\\Wow6432Node\\Khronos\\Vulkan\\Drivers', 'C:\\windows\\SysWOW64\\nekovk_icd.json'))


def write(tree):
    """Write <tree>/registry.d/05-nekovk.db (05: listed before the other files there)."""
    d = os.path.join(tree, 'registry.d')
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, '05-nekovk.db'), 'w') as o:
        for key, manifest in DRIVERS:
            o.write('%s\t-\t1\t\n%s\t=%s\t4\t00000000\n' % (key, key, manifest))
