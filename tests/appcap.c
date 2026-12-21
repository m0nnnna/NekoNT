/* WinRT Windows.Security.Authorization.AppCapabilityAccess.AppCapability: "microphone" and "webcam" report Allowed through
   CheckAccess and RequestAccessAsync (Teams' calling engine asks; with the class missing it listed no devices). */
#include <windows.h>
#include <stdio.h>

typedef struct HSTRING__ *HSTRING;
typedef HRESULT (WINAPI *pRoGetActivationFactory)(HSTRING, REFIID, void **);
typedef HRESULT (WINAPI *pWindowsCreateString)(const WCHAR *, UINT32, HSTRING *);
typedef const WCHAR *(WINAPI *pWindowsGetStringRawBuffer)(HSTRING, UINT32 *);
typedef HRESULT (WINAPI *pcall)(void *, void *);
typedef HRESULT (WINAPI *pcreate)(void *, HSTRING, void **);
static const GUID IID_IAppCapabilityStatics = {0x7c353e2a, 0x46ee, 0x44e5, {0xaf, 0x3d, 0x6a, 0xd3, 0xfc, 0x49, 0xbd, 0x22}};
#define SLOT(o, n) ((*(void ***)(o))[n])

int wmain(int argc, wchar_t **argv)
{
    FILE *o = argc > 1 ? _wfopen(argv[1], L"w") : stdout;
    HMODULE cb = LoadLibraryW(L"combase.dll");
    pRoGetActivationFactory get_factory = (void *)GetProcAddress(cb, "RoGetActivationFactory");
    pWindowsCreateString create = (void *)GetProcAddress(cb, "WindowsCreateString");
    pWindowsGetStringRawBuffer raw = (void *)GetProcAddress(cb, "WindowsGetStringRawBuffer");
    static const WCHAR name[] = L"Windows.Security.Authorization.AppCapabilityAccess.AppCapability";
    static const WCHAR *caps[] = { L"microphone", L"webcam" };
    void *statics = NULL;
    HSTRING cls;
    HRESULT hr;
    int bad = 0;

    if (!o) return 1;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    create(name, ARRAYSIZE(name) - 1, &cls);
    if (FAILED(hr = get_factory(cls, &IID_IAppCapabilityStatics, &statics))) { fprintf(o, "FAIL factory %08lx\n", hr); return 1; }
    for (int i = 0; i < 2; i++)
    {
        HSTRING n, got = NULL; void *cap = NULL, *op = NULL; int st = -1, ast = -1;
        create(caps[i], wcslen(caps[i]), &n);
        if (FAILED(hr = ((pcreate)SLOT(statics, 8))(statics, n, &cap))) { fprintf(o, "FAIL Create %ls %08lx\n", caps[i], hr); bad = 1; continue; }
        ((pcall)SLOT(cap, 6))(cap, &got);
        ((pcall)SLOT(cap, 9))(cap, &st);
        if (SUCCEEDED(((pcall)SLOT(cap, 8))(cap, &op)) && op) ((pcall)SLOT(op, 8))(op, &ast);
        fprintf(o, "%ls: name=%ls CheckAccess=%d RequestAccessAsync=%d\n", caps[i], got ? raw(got, NULL) : L"(null)", st, ast);
        if (st != 4 || ast != 4 || !got || wcscmp(raw(got, NULL), caps[i])) bad = 1;
    }
    fprintf(o, bad ? "APPCAP FAIL\n" : "APPCAP OK\n");
    fclose(o);
    return bad;
}
