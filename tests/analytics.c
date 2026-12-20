/* Windows.System.Profile.AnalyticsInfo activates through WinRT and reports a desktop device family
 * and the OS version packed as major.minor.build.revision, 16 bits each (Teams needs it once signed in). */
#include <windows.h>
#include <stdio.h>

typedef struct HSTRING__ *HSTRING;
typedef HRESULT (WINAPI *pRoGetActivationFactory)(HSTRING, REFIID, void **);
typedef HRESULT (WINAPI *pWindowsCreateString)(const WCHAR *, UINT32, HSTRING *);
typedef const WCHAR *(WINAPI *pWindowsGetStringRawBuffer)(HSTRING, UINT32 *);
typedef HRESULT (WINAPI *pget)(void *, void *);
static const GUID IID_IAnalyticsInfoStatics = {0x1d5ee066, 0x188d, 0x5ba9, {0x43, 0x87, 0xac, 0xae, 0xb0, 0xe7, 0xe3, 0x05}};
static const GUID IID_IAnalyticsInfoStatics2 = {0x101704ea, 0xa7f9, 0x46d2, {0xab, 0x94, 0x01, 0x68, 0x65, 0xaf, 0xdb, 0x25}};
static const GUID IID_IAsyncInfo = {0x00000036, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
#define SLOT(o, n) ((pget)((*(void ***)(o))[n]))

static pWindowsCreateString create;

/* A minimal IIterable<HSTRING> / IIterator<HSTRING> over a fixed list of names. */
static const WCHAR *names[] = { L"DeviceFamily", L"OSVersionFull", L"NoSuchProperty" };
struct it { void *vtbl; LONG ref; unsigned i; };
static HRESULT WINAPI it_qi(struct it *t, REFIID iid, void **out) { *out = t; t->ref++; return S_OK; }
static ULONG WINAPI it_addref(struct it *t) { return ++t->ref; }
static ULONG WINAPI it_release(struct it *t) { return --t->ref; }
static HRESULT WINAPI it_stub(void *t, void *a) { return E_NOTIMPL; }
static HRESULT WINAPI it_current(struct it *t, HSTRING *out) { return create(names[t->i], wcslen(names[t->i]), out); }
static HRESULT WINAPI it_has(struct it *t, BOOLEAN *out) { *out = t->i < ARRAYSIZE(names); return S_OK; }
static HRESULT WINAPI it_next(struct it *t, BOOLEAN *out) { t->i++; *out = t->i < ARRAYSIZE(names); return S_OK; }
static void *it_vtbl[] = { it_qi, it_addref, it_release, it_stub, it_stub, it_stub, it_current, it_has, it_next, it_stub };
static struct it iter = { it_vtbl, 1, 0 };
static HRESULT WINAPI able_first(void *t, void **out) { iter.i = 0; *out = &iter; iter.ref++; return S_OK; }
static void *able_vtbl[] = { it_qi, it_addref, it_release, it_stub, it_stub, it_stub, able_first };
static struct it iterable = { able_vtbl, 1, 0 };

int wmain(int argc, wchar_t **argv)
{
    FILE *o = argc > 1 ? _wfopen(argv[1], L"w") : stdout;
    HMODULE cb = LoadLibraryW(L"combase.dll");
    pRoGetActivationFactory get_factory = (void *)GetProcAddress(cb, "RoGetActivationFactory");
    void *statics2 = NULL, *op = NULL, *info = NULL, *map = NULL;
    HSTRING key, val = NULL;
    int status = 0, tries;
    unsigned int size = 0;
    pWindowsGetStringRawBuffer raw = (void *)GetProcAddress(cb, "WindowsGetStringRawBuffer");
    static const WCHAR name[] = L"Windows.System.Profile.AnalyticsInfo";
    void *statics = NULL, *ver = NULL;
    HSTRING cls, fam = NULL, fver = NULL, form = NULL;
    RTL_OSVERSIONINFOW os = { sizeof(os) };
    LONG (WINAPI *get_version)(RTL_OSVERSIONINFOW *) = (void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    unsigned long long v, want;
    HRESULT hr;
    int bad = 0;

    create = (void *)GetProcAddress(cb, "WindowsCreateString");
    if (!o) return 1;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    create(name, ARRAYSIZE(name) - 1, &cls);
    if (FAILED(hr = get_factory(cls, &IID_IAnalyticsInfoStatics, &statics))) { fprintf(o, "FAIL factory %08lx\n", hr); return 1; }
    if (FAILED(hr = SLOT(statics, 6)(statics, &ver))) { fprintf(o, "FAIL VersionInfo %08lx\n", hr); return 1; }
    SLOT(statics, 7)(statics, &form);
    SLOT(ver, 6)(ver, &fam);
    SLOT(ver, 7)(ver, &fver);
    fprintf(o, "family %ls version %ls form %ls\n", raw(fam, NULL), raw(fver, NULL), raw(form, NULL));
    if (wcscmp(raw(fam, NULL), L"Windows.Desktop")) { fprintf(o, "FAIL family\n"); bad = 1; }
    get_version(&os);   /* not GetVersionEx: without a manifest it reports 6.2, on Windows too */
    v = _wcstoui64(raw(fver, NULL), NULL, 10);
    want = ((unsigned long long)os.dwMajorVersion << 48) | ((unsigned long long)os.dwMinorVersion << 32) | ((unsigned long long)os.dwBuildNumber << 16);
    fprintf(o, "os %lu.%lu.%lu, packed %llu.%llu.%llu.%llu\n", os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber, v >> 48, (v >> 32) & 0xffff, (v >> 16) & 0xffff, v & 0xffff);
    if ((v & ~0xffffULL) != want || !(v >> 48)) { fprintf(o, "FAIL version\n"); bad = 1; }

    /* GetSystemPropertiesAsync: known names come back, unknown ones are left out */
    if (FAILED(hr = get_factory(cls, &IID_IAnalyticsInfoStatics2, &statics2))) { fprintf(o, "FAIL statics2 %08lx\n", hr); return 1; }
    if (FAILED(hr = ((HRESULT (WINAPI *)(void *, void *, void **))(*(void ***)statics2)[6])(statics2, &iterable, &op)))
    { fprintf(o, "FAIL GetSystemPropertiesAsync %08lx\n", hr); return 1; }
    ((HRESULT (WINAPI *)(void *, REFIID, void **))(*(void ***)op)[0])(op, &IID_IAsyncInfo, &info);
    for (tries = 0; tries < 500 && info && status == 0; tries++) { SLOT(info, 7)(info, &status); if (!status) Sleep(10); }
    if (status != 1) { fprintf(o, "FAIL async status %d\n", status); return 1; }
    if (FAILED(hr = SLOT(op, 8)(op, &map))) { fprintf(o, "FAIL GetResults %08lx\n", hr); return 1; }
    SLOT(map, 7)(map, &size);
    create(L"OSVersionFull", 13, &key);
    ((HRESULT (WINAPI *)(void *, HSTRING, HSTRING *))(*(void ***)map)[6])(map, key, &val);
    fprintf(o, "properties %u, OSVersionFull %ls\n", size, val ? raw(val, NULL) : L"(none)");
    if (size != 2 || !val || wcsncmp(raw(val, NULL), L"10.", 3)) { fprintf(o, "FAIL properties\n"); bad = 1; }
    if (!bad) fprintf(o, "ANALYTICS OK\n");
    fclose(o);
    return bad;
}
