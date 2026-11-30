// gpuid.exe - does Windows describe one GPU the same way on every route? (ours). A game matches its Direct3D adapter to the display and
// kernel adapter to learn the driver; every answer here is one Proton-GE also gives (the reference run).
// usage: gpuid.exe <result-file>      Build and run: tests/gpuid_run.sh
#include <windows.h>
#include <dxgi1_6.h>
#include <setupapi.h>
#include <devpropdef.h>
#include <stdio.h>
#include <string.h>

static FILE *o;
static int pass, fail;
#define CHECK(what, ok, ...) do { if (ok) pass++; else { fail++; fprintf(o, "FAIL %s: ", what); fprintf(o, __VA_ARGS__); fprintf(o, "\n"); } } while (0)
struct kmt_adapter { UINT h; LUID luid; ULONG sources; BOOL precise; };
struct kmt_enum2 { ULONG n; kmt_adapter *a; };
struct kmt_luid { LUID luid; UINT h; };
struct kmt_query { UINT h; UINT type; void *data; UINT size; };
struct kmt_ids { UINT index, vendor, device, subvendor, subsystem, revision, bus; };

int main(int argc, char **argv)
{
    if (argc < 2 || !(o = fopen(argv[1], "w"))) return 2;
    IDXGIFactory1 *f = 0; IDXGIAdapter1 *a = 0; DXGI_ADAPTER_DESC1 d = {};
    bool got = SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&f)) && SUCCEEDED(f->EnumAdapters1(0, &a)) && SUCCEEDED(a->GetDesc1(&d));
    CHECK("a DXGI adapter", got, "none");
    char desc[256] = ""; WideCharToMultiByte(CP_ACP, 0, d.Description, -1, desc, sizeof desc, 0, 0);
    fprintf(o, "adapter '%s' %04x:%04x\n", desc, d.VendorId, d.DeviceId);

    HMODULE g = LoadLibraryA("gdi32.dll");
    auto en = (LONG (WINAPI *)(kmt_enum2 *))(void *)GetProcAddress(g, "D3DKMTEnumAdapters2");
    auto open = (LONG (WINAPI *)(kmt_luid *))(void *)GetProcAddress(g, "D3DKMTOpenAdapterFromLuid");
    auto query = (LONG (WINAPI *)(kmt_query *))(void *)GetProcAddress(g, "D3DKMTQueryAdapterInfo");
    kmt_adapter list[8] = {}; kmt_enum2 e = { 8, list }; LONG st = en(&e);
    int same = 0; for (ULONG i = 0; !st && i < e.n; i++) same += !memcmp(&list[i].luid, &d.AdapterLuid, sizeof(LUID));
    CHECK("the kernel lists an adapter with DXGI's identifier", same == 1, "st=%#lx, %lu adapters, %d match %08lx:%08lx", (unsigned long)st, (unsigned long)e.n, same, d.AdapterLuid.HighPart, d.AdapterLuid.LowPart);
    kmt_luid ol = {}; ol.luid = d.AdapterLuid; st = open(&ol);
    CHECK("opening the DXGI adapter by its identifier", !st, "st=%#lx", (unsigned long)st);
    if (!st) {
        kmt_ids ids = {}; kmt_query q = { ol.h, 31, &ids, sizeof ids }; st = query(&q);
        CHECK("the kernel adapter's hardware numbers, or not offered", st || (ids.vendor == d.VendorId && ids.device == d.DeviceId), "st=%#lx %04x:%04x", (unsigned long)st, ids.vendor, ids.device);
        UINT wddm = 0; q = { ol.h, 13, &wddm, 4 }; st = query(&q);
        CHECK("driver model 3.1 or later", !st && wddm >= 3100, "st=%#lx %u", (unsigned long)st, wddm);
        static WCHAR kd[4096]; q = { ol.h, 65, kd, sizeof kd }; st = query(&q);
        CHECK("the kernel description is the GPU's, or not offered", st || !wcscmp(kd, d.Description), "'%ls'", kd);
    }

    DISPLAY_DEVICEA dd = { sizeof dd };
    CHECK("a display adapter", EnumDisplayDevicesA(0, 0, &dd, 0), "none");
    fprintf(o, "display '%s' id '%s'\n", dd.DeviceString, dd.DeviceID);
    CHECK("the display is named after the GPU", !strcmp(dd.DeviceString, desc), "'%s'", dd.DeviceString);
    char want[64]; snprintf(want, sizeof want, "PCI\\VEN_%04X&DEV_%04X", d.VendorId, d.DeviceId);
    CHECK("the display's hardware ID names the same GPU", !_strnicmp(dd.DeviceID, want, strlen(want)), "'%s'", dd.DeviceID);
    const char *p = strstr(dd.DeviceKey, "\\System\\"); HKEY key; char v[128] = ""; DWORD n = sizeof v - 1; unsigned v1 = 0, v2 = 0, v3 = 0, v4 = 0;
    bool have = p && !RegOpenKeyExA(HKEY_LOCAL_MACHINE, p + 1, 0, KEY_READ, &key) && !RegQueryValueExA(key, "DriverVersion", 0, 0, (BYTE *)v, &n);
    CHECK("the display's driver version", have && sscanf(v, "%u.%u.%u.%u", &v1, &v2, &v3, &v4) == 4 && v1 >= 30, "'%s' (key '%s')", v, dd.DeviceKey);
    fprintf(o, "driver version '%s'\n", v);
    // the installed-device list (SetupAPI), where WoW takes the driver version and date from
    static const GUID display_class = { 0x4d36e968, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };
    HDEVINFO set = SetupDiGetClassDevsA(&display_class, 0, 0, DIGCF_PRESENT);
    int found = 0; SP_DEVINFO_DATA dev = { sizeof dev };
    for (int i = 0; set != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        char id[512] = "";
        if (!SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_HARDWAREID, 0, (BYTE *)id, sizeof id - 2, 0) || _strnicmp(id, want, strlen(want))) continue;
        found++;
        char s[256] = "";
        CHECK("the listed device is named after the GPU", SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_DEVICEDESC, 0, (BYTE *)s, sizeof s - 1, 0) && !strcmp(s, desc), "'%s'", s);
        HKEY dk = SetupDiOpenDevRegKey(set, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
        char dv[128] = "", date[64] = ""; DWORD a1 = sizeof dv - 1, a2 = sizeof date - 1; unsigned m = 0, dd2 = 0, y = 0;
        bool opened = dk != INVALID_HANDLE_VALUE;
        CHECK("its driver version is the display's", opened && !RegQueryValueExA(dk, "DriverVersion", 0, 0, (BYTE *)dv, &a1) && !strcmp(dv, v), "'%s' vs '%s'", dv, v);
        CHECK("its driver date", opened && !RegQueryValueExA(dk, "DriverDate", 0, 0, (BYTE *)date, &a2) && sscanf(date, "%u-%u-%u", &m, &dd2, &y) == 3 && y >= 2020, "'%s'", date);
        // the date's written form (two-digit month and day) and its binary form, a FILETIME of that day
        CHECK("the driver date is written MM-DD-YYYY", strlen(date) == 10 && date[2] == '-' && date[5] == '-', "'%s'", date);
        FILETIME ft = {}; DWORD a3 = sizeof ft, type = 0; SYSTEMTIME st2 = {};
        bool bin = opened && !RegQueryValueExA(dk, "DriverDateData", 0, &type, (BYTE *)&ft, &a3) && type == REG_BINARY && a3 == 8 && FileTimeToSystemTime(&ft, &st2);
        CHECK("its binary form is the same day", bin && st2.wMonth == m && st2.wDay == dd2 && st2.wYear == y, "%d: %u-%u-%u", bin, st2.wMonth, st2.wDay, st2.wYear);
        // device properties: DEVPKEY_Gpu_Luid names the Direct3D adapter this device is (WoW asks for it), and the bus number
        typedef BOOL (WINAPI *getprop_t)(HDEVINFO, SP_DEVINFO_DATA *, const DEVPROPKEY *, DEVPROPTYPE *, BYTE *, DWORD, DWORD *, DWORD);
        getprop_t gp = (getprop_t)(void *)GetProcAddress(LoadLibraryA("setupapi.dll"), "SetupDiGetDevicePropertyW");
        static const DEVPROPKEY gpu_luid = { { 0x60b193cb, 0x5276, 0x4d0f, { 0x96, 0xfc, 0xf1, 0x73, 0xab, 0xad, 0x3e, 0xc6 } }, 2 };
        static const DEVPROPKEY bus = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 23 };
        LUID l = {}; DEVPROPTYPE pt = 0; DWORD need = 0;
        BOOL gl = gp && gp(set, &dev, &gpu_luid, &pt, (BYTE *)&l, sizeof l, &need, 0);
        CHECK("the device names its Direct3D adapter", gl && pt == DEVPROP_TYPE_UINT64 && need == 8 && !memcmp(&l, &d.AdapterLuid, 8),
              "%d type %#lx %08lx:%08lx (adapter %08lx:%08lx) err %lu", gl, (unsigned long)pt, l.HighPart, l.LowPart, d.AdapterLuid.HighPart, d.AdapterLuid.LowPart, gl ? 0 : GetLastError());
        DWORD bn = 0xffffffff; pt = 0;
        BOOL gb = gp && gp(set, &dev, &bus, &pt, (BYTE *)&bn, sizeof bn, &need, 0);
        CHECK("the device has a bus number", gb && pt == DEVPROP_TYPE_UINT32 && need == 4, "%d type %#lx err %lu", gb, (unsigned long)pt, gb ? 0 : GetLastError());
        static const DEVPROPKEY removal = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 33 };
        DWORD rp = 0; pt = 0;
        BOOL gr = gp && gp(set, &dev, &removal, &pt, (BYTE *)&rp, sizeof rp, &need, 0);
        CHECK("the device is not one to be removed (DEVPKEY_Device_RemovalPolicy)", gr && pt == DEVPROP_TYPE_UINT32 && rp == 1, "%d type %#lx value %lu err %lu", gr, (unsigned long)pt, (unsigned long)rp, gr ? 0 : GetLastError());
        // the driver's details as device properties, the way WoW asks for them
        static const DEVPROPKEY drv_date = { { 0xa8b865dd, 0x2e3d, 0x4094, { 0xad, 0x97, 0xe5, 0x93, 0xa7, 0x0c, 0x75, 0xd6 } }, 2 };
        static const DEVPROPKEY drv_ver = { { 0xa8b865dd, 0x2e3d, 0x4094, { 0xad, 0x97, 0xe5, 0x93, 0xa7, 0x0c, 0x75, 0xd6 } }, 3 };
        FILETIME pf = {}; wchar_t pv[128] = L""; pt = 0;
        BOOL gd = gp && gp(set, &dev, &drv_date, &pt, (BYTE *)&pf, sizeof pf, &need, 0);
        CHECK("the driver date property is the registry's day", gd && pt == DEVPROP_TYPE_FILETIME && !memcmp(&pf, &ft, 8), "%d type %#lx", gd, (unsigned long)pt);
        BOOL gv = gp && gp(set, &dev, &drv_ver, &pt, (BYTE *)pv, sizeof pv - 2, &need, 0);
        char pva[128]; WideCharToMultiByte(CP_ACP, 0, pv, -1, pva, sizeof pva, 0, 0);
        CHECK("the driver version property is the registry's", gv && pt == DEVPROP_TYPE_STRING && !strcmp(pva, dv), "%d '%s'", gv, pva);
        fprintf(o, "device list: '%s' driver %s dated %s\n", s, dv, date);
    }
    CHECK("the installed-device list has this GPU once", found == 1, "%d", found);
    {   // the Windows update level games read beside the build number
        HKEY cv; DWORD ubr = 0, n4 = 4;
        bool ok = !RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &cv) && !RegQueryValueExA(cv, "UBR", 0, 0, (BYTE *)&ubr, &n4);
        CHECK("a serviced Windows update level", ok && ubr >= 1000, "%lu", (unsigned long)ubr);
        fprintf(o, "driver version is paired with update level %lu\n", (unsigned long)ubr);
    }
    DISPLAY_DEVICEA mon = { sizeof mon };   // the monitor on that adapter must not be given the GPU's hardware ID
    if (EnumDisplayDevicesA(dd.DeviceName, 0, &mon, 0)) {
        fprintf(o, "display monitor '%s' id '%s'\n", mon.DeviceString, mon.DeviceID);
        CHECK("the monitor is not described as the GPU", _strnicmp(mon.DeviceID, "PCI\\", 4) && strcmp(mon.DeviceString, desc), "'%s' '%s'", mon.DeviceString, mon.DeviceID);
    }
    fprintf(o, "SUMMARY pass=%d fail=%d\n", pass, fail);
    fclose(o);
    return fail != 0;
}
