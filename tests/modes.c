/* ntlayer-only (ours): display mode test. EnumDisplaySettings lists the miniport's modes (ntk.inc ntk_modes_init), the current mode is the
   NT_SCREEN size at the first NT_REFRESH rate, ChangeDisplaySettings switches to 800x600 at its last enumerated rate and back (GetSystemMetrics follows), and
   D3D9 (DXVK under NT_DXVK=1, else the default d3d9) reports the same adapter modes. Writes C:\modes.txt; last line SUMMARY PASS/FAIL. */
#include <windows.h>
#include <d3d9.h>
static HANDLE outf; static int fails;
static void P(const char *f, ...) { char b[400]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); }
static void C(int ok, const char *name, const char *f, ...) { char b[300]; va_list a; va_start(a, f); wvsprintfA(b, f, a); va_end(a); fails += !ok; P("modes.%s %s (%s)\n", name, ok ? "PASS" : "FAIL", b); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    outf = CreateFileA("C:\\modes.txt", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DEVMODEA dm; int n = 0, has800 = 0, hz[8] = { 0 }, nhz = 0; DWORD lastw = 0;
    for (;; n++) { memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm; if (!EnumDisplaySettingsA(NULL, n, &dm)) break;
        if (n < 8 || dm.dmPelsWidth != lastw) P("  mode %d: %lux%lu %lu bpp %lu Hz\n", n, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel, dm.dmDisplayFrequency);
        lastw = dm.dmPelsWidth; if (dm.dmPelsWidth == 800 && dm.dmPelsHeight == 600) { has800 = 1; if (nhz < 8) hz[nhz++] = dm.dmDisplayFrequency; } }
    C(n >= 6 && has800, "enum", "%d modes, 800x600 at %d rates", n, nhz);
    memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm; EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm);
    int W = GetSystemMetrics(SM_CXSCREEN), H = GetSystemMetrics(SM_CYSCREEN); DWORD hz0 = dm.dmDisplayFrequency;
    C(dm.dmPelsWidth == (DWORD)W && dm.dmPelsHeight == (DWORD)H && hz0 > 0, "current", "%lux%lu %lu Hz, metrics %dx%d", dm.dmPelsWidth, dm.dmPelsHeight, hz0, W, H);
    IDirect3D9 *d3 = Direct3DCreate9(D3D_SDK_VERSION);
    if (d3) { UINT c = IDirect3D9_GetAdapterModeCount(d3, 0, D3DFMT_X8R8G8B8), k800 = 0; D3DDISPLAYMODE m;
        for (UINT i = 0; i < c; i++) if (SUCCEEDED(IDirect3D9_EnumAdapterModes(d3, 0, D3DFMT_X8R8G8B8, i, &m)) && m.Width == 800 && m.Height == 600) k800++;
        IDirect3D9_GetAdapterDisplayMode(d3, 0, &m);
        C(c >= 6 && k800 >= 1 && m.Width == (UINT)W && m.RefreshRate == hz0, "d3d9", "%u adapter modes, 800x600 x%u, current %ux%u %u Hz", c, k800, m.Width, m.Height, m.RefreshRate);
        IDirect3D9_Release(d3); }
    else C(0, "d3d9", "Direct3DCreate9 failed");
    memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm; dm.dmPelsWidth = 800; dm.dmPelsHeight = 600; DWORD hzs = nhz ? hz[nhz - 1] : 60; dm.dmDisplayFrequency = hzs; dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    LONG r = ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN);
    memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm; EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm);
    C(r == DISP_CHANGE_SUCCESSFUL && GetSystemMetrics(SM_CXSCREEN) == 800 && GetSystemMetrics(SM_CYSCREEN) == 600 && dm.dmDisplayFrequency == hzs, "switch",
      "rc %ld, metrics %dx%d, current %lux%lu %lu Hz", r, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
    HWND w = CreateWindowExA(0, "STATIC", "x", WS_POPUP | WS_VISIBLE, 0, 0, 800, 600, NULL, NULL, hi, NULL); HDC dc = GetDC(w);
    RECT rc = { 0, 0, 800, 600 }; HBRUSH br = CreateSolidBrush(RGB(0, 200, 0)); FillRect(dc, &rc, br); GdiFlush(); Sleep(200);
    COLORREF px = GetPixel(dc, 790, 590); ReleaseDC(w, dc); DestroyWindow(w);
    C(px == RGB(0, 200, 0), "draw", "pixel %06lx", (unsigned long)px);
    r = ChangeDisplaySettingsA(NULL, 0);
    memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm; EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm);
    C(r == DISP_CHANGE_SUCCESSFUL && GetSystemMetrics(SM_CXSCREEN) == W && dm.dmDisplayFrequency == hz0, "restore",
      "rc %ld, metrics %dx%d, current %lux%lu %lu Hz", r, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
    P("SUMMARY %s\n", fails ? "FAIL" : "PASS");
    return 0;
}
