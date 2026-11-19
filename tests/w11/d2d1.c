/* Windows 11 comparison test: Direct2D + DirectWrite on an HWND render target. CHECK <id> <PASS|FAIL> expect=.. actual=..  (same exe on Windows 11 and ntlayer).
   Loads everything dynamically. Draws a red rectangle and black text on white and verifies the pixels in the window afterwards. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <d2d1.h>
#include <dwrite.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
typedef HRESULT (WINAPI *pD2D1CreateFactory)(D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS *, void **);
typedef HRESULT (WINAPI *pDWriteCreateFactory)(DWRITE_FACTORY_TYPE, REFIID, IUnknown **);
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char rp[MAX_PATH] = "d2d1_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) rp[i++] = *cmd++; rp[i] = 0; }
      outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(rp, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); P("# d2d1 start\n"); }
    HMODULE hd2 = LoadLibraryA("d2d1.dll"), hdw = LoadLibraryA("dwrite.dll"); check_true("load.d2d1", hd2 != NULL, 0); check_true("load.dwrite", hdw != NULL, 0); if (!hd2 || !hdw) return 1;
    pD2D1CreateFactory CF = (void *)GetProcAddress(hd2, "D2D1CreateFactory"); pDWriteCreateFactory DF = (void *)GetProcAddress(hdw, "DWriteCreateFactory");
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = hi; wc.lpszClassName = "d2dcls"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(0, "d2dcls", "d2d", WS_POPUP | WS_VISIBLE, 0, 0, 300, 200, NULL, NULL, hi, NULL); MSG m; DWORD t0 = GetTickCount(); while (GetTickCount() - t0 < 200) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(5); }
    ID2D1Factory *f = NULL; HRESULT hr = CF(D2D1_FACTORY_TYPE_SINGLE_THREADED, &IID_ID2D1Factory, NULL, (void **)&f); check("d2d.CreateFactory", 0, hr);
    IDWriteFactory *dw = NULL; hr = DF(DWRITE_FACTORY_TYPE_SHARED, &IID_IDWriteFactory, (IUnknown **)&dw); check("dwrite.CreateFactory", 0, hr);
    /* font collection / face (isolates failures below the text layout) */
    IDWriteFontCollection *fc = NULL; hr = IDWriteFactory_GetSystemFontCollection(dw, &fc, FALSE); check("dwrite.GetSystemFontCollection", 0, hr);
    if (fc) { UINT n = IDWriteFontCollection_GetFontFamilyCount(fc); check_true("dwrite.fontfamilies_ge_1", n >= 1, n); UINT idx = 99999; BOOL ex = FALSE; hr = IDWriteFontCollection_FindFamilyName(fc, L"Arial", &idx, &ex); check("dwrite.FindFamilyName.Arial.hr", 0, hr); check("dwrite.FindFamilyName.Arial.exists", 1, ex);
        if (ex) { IDWriteFontFamily *fam = NULL; hr = IDWriteFontCollection_GetFontFamily(fc, idx, &fam); check("dwrite.GetFontFamily", 0, hr); if (fam) { IDWriteFont *fnt = NULL; hr = IDWriteFontFamily_GetFirstMatchingFont(fam, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &fnt); check("dwrite.GetFirstMatchingFont", 0, hr);
            if (fnt) { IDWriteFontFace *face = NULL; hr = IDWriteFont_CreateFontFace(fnt, &face); check("dwrite.CreateFontFace", 0, hr); if (face) { DWRITE_FONT_METRICS fm; IDWriteFontFace_GetMetrics(face, &fm); check("dwrite.font.unitsPerEm", 2048, fm.designUnitsPerEm); UINT32 cp = 'H', gi = 0; hr = IDWriteFontFace_GetGlyphIndices(face, &cp, 1, (UINT16 *)&gi); check_true("dwrite.GetGlyphIndices", SUCCEEDED(hr) && (UINT16)gi != 0, hr); } } } } }
    /* DirectWrite metrics */
    IDWriteTextFormat *fmt = NULL; hr = IDWriteFactory_CreateTextFormat(dw, L"Arial", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 24.0f, L"en-us", &fmt); check("dwrite.CreateTextFormat", 0, hr);
    IDWriteTextLayout *lay = NULL; hr = IDWriteFactory_CreateTextLayout(dw, L"Hello world", 11, fmt, 280.0f, 100.0f, &lay); check("dwrite.CreateTextLayout", 0, hr);
    DWRITE_TEXT_METRICS tm; hr = IDWriteTextLayout_GetMetrics(lay, &tm); check("dwrite.GetMetrics", 0, hr); check_true("dwrite.metrics.width_sane", tm.width > 60.0f && tm.width < 280.0f, (long long)tm.width); check_true("dwrite.metrics.height_sane", tm.height > 20.0f && tm.height < 50.0f, (long long)tm.height); check("dwrite.metrics.lineCount", 1, tm.lineCount);
    /* HWND render target */
    D2D1_RENDER_TARGET_PROPERTIES rtp = { D2D1_RENDER_TARGET_TYPE_DEFAULT, { DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN }, 0.0f, 0.0f, D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT };
    D2D1_HWND_RENDER_TARGET_PROPERTIES hrp = { w, { 300, 200 }, D2D1_PRESENT_OPTIONS_NONE }; ID2D1HwndRenderTarget *rt = NULL; hr = ID2D1Factory_CreateHwndRenderTarget(f, &rtp, &hrp, &rt); check("d2d.CreateHwndRenderTarget", 0, hr);
    if (rt) { ID2D1SolidColorBrush *red = NULL, *blk = NULL; D2D1_COLOR_F cred = { 1, 0, 0, 1 }, cblk = { 0, 0, 0, 1 }, cwht = { 1, 1, 1, 1 };
        hr = ID2D1HwndRenderTarget_CreateSolidColorBrush(rt, &cred, NULL, &red); check("d2d.CreateBrush.red", 0, hr); hr = ID2D1HwndRenderTarget_CreateSolidColorBrush(rt, &cblk, NULL, &blk); check("d2d.CreateBrush.black", 0, hr);
        ID2D1HwndRenderTarget_BeginDraw(rt); ID2D1HwndRenderTarget_Clear(rt, &cwht); D2D1_RECT_F r1 = { 10, 10, 90, 60 }; ID2D1HwndRenderTarget_FillRectangle(rt, &r1, (ID2D1Brush *)red);
        D2D1_POINT_2F org = { 10, 90 }; ID2D1HwndRenderTarget_DrawTextLayout(rt, org, lay, (ID2D1Brush *)blk, D2D1_DRAW_TEXT_OPTIONS_NONE); hr = ID2D1HwndRenderTarget_EndDraw(rt, NULL, NULL); check("d2d.EndDraw", 0, hr);
        t0 = GetTickCount(); { HDC pd = GetDC(w); while (GetTickCount() - t0 < 8000) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(5); if (GetTickCount() - t0 > 300 && (GetPixel(pd, 50, 30) & 0xFFFFFF) == 0x0000FF) break; } ReleaseDC(w, pd); }   /* presentation can be asynchronous (command stream thread): wait for it */
        HDC dc = GetDC(w); COLORREF c = GetPixel(dc, 50, 30); check("d2d.pixel.red_fill", 0x0000FF, c & 0xFFFFFF); COLORREF bg = GetPixel(dc, 200, 30); check("d2d.pixel.white_clear", 0xFFFFFF, bg & 0xFFFFFF);
        int dark = 0; for (int y = 85; y < 125; y++) for (int x = 10; x < 160; x++) { COLORREF p = GetPixel(dc, x, y) & 0xFFFFFF; if ((p & 0xFF) < 100 && ((p >> 8) & 0xFF) < 100 && ((p >> 16) & 0xFF) < 100) dark++; }
        ReleaseDC(w, dc); check_true("d2d.text.drawn", dark > 150, dark); P("INFO text dark pixels=%d\n", dark); }
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0;
}
