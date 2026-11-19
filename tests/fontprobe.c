#include <windows.h>
static HANDLE outf;
static void P(const char *f, ...) { char b[400]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); }
static void probe(const char *tag, LOGFONTA *lf)
{
    HDC dc = CreateCompatibleDC(NULL); HBITMAP bm = CreateCompatibleBitmap(GetDC(NULL), 100, 40); SelectObject(dc, bm);
    RECT r = { 0, 0, 100, 40 }; FillRect(dc, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
    HFONT f = CreateFontIndirectA(lf); HFONT old = SelectObject(dc, f); char face[64] = ""; GetTextFaceA(dc, 64, face);
    SIZE sz = { 0, 0 }; GetTextExtentPoint32A(dc, "File", 4, &sz); TEXTMETRICA tm; GetTextMetricsA(dc, &tm);
    SetTextColor(dc, 0); SetBkMode(dc, TRANSPARENT); TextOutA(dc, 2, 2, "File", 4); GdiFlush();
    int dark = 0; for (int y = 0; y < 40; y++) for (int x = 0; x < 100; x++) if (GetPixel(dc, x, y) == 0) dark++;
    P("%s req='%s' h=%ld w=%ld -> face='%s' extent=%ldx%ld height=%ld dark=%d\n", tag, lf->lfFaceName, lf->lfHeight, lf->lfWeight, face, sz.cx, sz.cy, tm.tmHeight, dark);
    SelectObject(dc, old); DeleteObject(f); DeleteDC(dc); DeleteObject(bm);
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    outf = CreateFileA("C:\\fontprobe.txt", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    NONCLIENTMETRICSA m; m.cbSize = sizeof m; BOOL ok = SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0); P("SPI_GETNONCLIENTMETRICS ok=%d cbSize=%u\n", ok, m.cbSize);
    probe("caption", &m.lfCaptionFont); probe("menu", &m.lfMenuFont); probe("message", &m.lfMessageFont); probe("status", &m.lfStatusFont); probe("smcaption", &m.lfSmCaptionFont);
    LOGFONTA lf; ZeroMemory(&lf, sizeof lf); lf.lfHeight = -12; lf.lfWeight = 400; const char *faces[] = { "Tahoma", "MS Sans Serif", "Microsoft Sans Serif", "Segoe UI", "Arial", "MS Shell Dlg", "Courier New", "System", "" };
    for (int i = 0; i < 9; i++) { lstrcpyA(lf.lfFaceName, faces[i]); probe("face", &lf); }
    HFONT g = GetStockObject(DEFAULT_GUI_FONT); GetObjectA(g, sizeof lf, &lf); probe("DEFAULT_GUI_FONT", &lf);
    return 0;
}
