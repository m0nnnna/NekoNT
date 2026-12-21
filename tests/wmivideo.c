/* WMI SELECT * FROM Win32_VideoController lists the display adapter (Teams' calling engine asks before it sets up audio and
   video devices; on a system with no display device it got no rows). Prints each row's Name and PNPDeviceID. */
#define COBJMACROS
#include <windows.h>
#include <wbemcli.h>
#include <stdio.h>

int wmain(int argc, wchar_t **argv)
{
    FILE *o = argc > 1 ? _wfopen(argv[1], L"w") : stdout;
    IWbemLocator *loc = NULL; IWbemServices *svc = NULL; IEnumWbemClassObject *en = NULL;
    BSTR ns = SysAllocString(L"ROOT\\CIMV2"), lang = SysAllocString(L"WQL"), q = SysAllocString(L"SELECT * FROM Win32_VideoController");
    HRESULT hr; int rows = 0;
    if (!o) return 1;
    { DISPLAY_DEVICEW dd = { sizeof(dd) }; EnumDisplayDevicesW(NULL, 0, &dd, 0); }   /* a GUI process, as Teams' engine is */
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr = CoCreateInstance(&CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER, &IID_IWbemLocator, (void **)&loc))) { fprintf(o, "FAIL locator %08lx\n", hr); return 1; }
    if (FAILED(hr = IWbemLocator_ConnectServer(loc, ns, NULL, NULL, NULL, 0, NULL, NULL, &svc))) { fprintf(o, "FAIL connect %08lx\n", hr); return 1; }
    if (FAILED(hr = IWbemServices_ExecQuery(svc, lang, q, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &en))) { fprintf(o, "FAIL query %08lx\n", hr); return 1; }
    for (;;)
    {
        IWbemClassObject *obj = NULL; ULONG n = 0; VARIANT name, pnp, ram;
        if (IEnumWbemClassObject_Next(en, 3000, 1, &obj, &n) != S_OK || !n) break;
        VariantInit(&name); VariantInit(&pnp); VariantInit(&ram);
        IWbemClassObject_Get(obj, L"Name", 0, &name, NULL, NULL);
        IWbemClassObject_Get(obj, L"PNPDeviceID", 0, &pnp, NULL, NULL);
        IWbemClassObject_Get(obj, L"AdapterRAM", 0, &ram, NULL, NULL);
        fprintf(o, "row: Name=%ls PNPDeviceID=%ls AdapterRAM=%lu\n", V_VT(&name) == VT_BSTR ? V_BSTR(&name) : L"(none)",
                V_VT(&pnp) == VT_BSTR ? V_BSTR(&pnp) : L"(none)", V_VT(&ram) == VT_I4 || V_VT(&ram) == VT_UI4 ? (unsigned long)V_UI4(&ram) : 0ul);
        rows++;
        IWbemClassObject_Release(obj);
    }
    fprintf(o, rows ? "WMIVIDEO OK %d\n" : "WMIVIDEO FAIL no rows\n", rows);
    fclose(o);
    return !rows;
}
