/* Notepad++ plugin that writes the main window's child tree (class, style, visibility, rects, update rect) to C:\wintree.txt on NPPN_READY and again 8 s later */
#include <windows.h>
typedef struct { HWND _nppHandle, _scintillaMainHandle, _scintillaSecondHandle; } NppData;
typedef struct { WCHAR _itemName[64]; void (*_pFunc)(void); int _cmdID; BOOL _init2Check; void *_pShKey; } FuncItem;
static NppData nd; static HANDLE outf; static int depth;
static void P(const char *f, ...) { char b[600]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(outf, b, n, &w, NULL); }
static void dump(HWND h, int d)
{
    for (HWND c = GetWindow(h, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        char cls[80] = ""; GetClassNameA(c, cls, sizeof cls); RECT r, u; GetWindowRect(c, &r); BOOL has = GetUpdateRect(c, &u, FALSE); LONG st = GetWindowLongA(c, GWL_STYLE), ex = GetWindowLongA(c, GWL_EXSTYLE);
        HDC dc = GetDC(c); RECT clip = { 0, 0, 0, 0 }; int cb = dc ? GetClipBox(dc, &clip) : -1; if (dc) ReleaseDC(c, dc);
        P("d%d hwnd=%08lx cls=%s vis=%d style=%08lx ex=%08lx rect=%ld,%ld-%ld,%ld update=%d(%ld,%ld-%ld,%ld) clipbox=%d(%ld,%ld-%ld,%ld)\r\n", d, (unsigned long)(ULONG_PTR)c, cls, IsWindowVisible(c), st, ex, r.left, r.top, r.right, r.bottom, has, u.left, u.top, u.right, u.bottom, cb, clip.left, clip.top, clip.right, clip.bottom);
        dump(c, d + 1); }
}
static void snapshot(const char *tag);
static VOID CALLBACK tp(HWND h, UINT m, UINT_PTR id, DWORD t) { KillTimer(NULL, id); snapshot("t+8s"); }
static void snapshot(const char *tag) { { POINT pt = { 500, 400 }; HWND w = WindowFromPoint(pt); HDC sd = GetDC(NULL); COLORREF px = GetPixel(sd, 500, 400); ReleaseDC(NULL, sd); P("point(500,400) window=%08lx pixel=%06lx\r\n", (unsigned long)(ULONG_PTR)w, (unsigned long)px); HWND sc = nd._scintillaMainHandle; RECT cr; GetClientRect(sc, &cr); P("sci tech=%ld buffered=%ld length=%ld back=%06lx fore=%06lx lines=%ld firstvisible=%ld wrap=%ld\r\n", (long)SendMessageA(sc, 2631, 0, 0), (long)SendMessageA(sc, 2034, 0, 0), (long)SendMessageA(sc, 2006, 0, 0), (unsigned long)SendMessageA(sc, 2482, 32, 0), (unsigned long)SendMessageA(sc, 2481, 32, 0), (long)SendMessageA(sc, 2154, 0, 0), (long)SendMessageA(sc, 2152, 0, 0), (long)SendMessageA(sc, 2269, 0, 0)); P("scintilla client=%ld,%ld-%ld,%ld enabled=%d iconic=%d parent=%08lx\r\n", cr.left, cr.top, cr.right, cr.bottom, IsWindowEnabled(sc), IsIconic(sc), (unsigned long)(ULONG_PTR)GetParent(sc)); } P("== %s main=%08lx scintilla1=%08lx scintilla2=%08lx\r\n", tag, (unsigned long)(ULONG_PTR)nd._nppHandle, (unsigned long)(ULONG_PTR)nd._scintillaMainHandle, (unsigned long)(ULONG_PTR)nd._scintillaSecondHandle); dump(nd._nppHandle, 1); FlushFileBuffers(outf); }
__declspec(dllexport) void setInfo(NppData d) { nd = d; outf = CreateFileA("C:\\wintree.txt", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); }
__declspec(dllexport) const WCHAR *getName(void) { return L"wintree"; }
static void menu_cmd(void) { snapshot("menu"); }
__declspec(dllexport) FuncItem *getFuncsArray(int *n) { static FuncItem f; lstrcpyW(f._itemName, L"Dump window tree"); f._pFunc = menu_cmd; *n = 1; return &f; }
__declspec(dllexport) BOOL isUnicode(void) { return TRUE; }
__declspec(dllexport) LRESULT messageProc(UINT m, WPARAM w, LPARAM l) { return TRUE; }
typedef struct { void *hwndFrom; UINT_PTR idFrom; UINT code; } NMH;
__declspec(dllexport) void beNotified(NMH *n)
{
    static int phase;  FlushFileBuffers(outf);
    if (n->code == 1001 /*NPPN_READY*/) { if (GetFileAttributesA("C:\\wintree.gdi") != INVALID_FILE_ATTRIBUTES) { SendMessageA(nd._scintillaMainHandle, 2630, 0, 0); SendMessageA(nd._scintillaSecondHandle, 2630, 0, 0); InvalidateRect(nd._scintillaMainHandle, NULL, TRUE); } snapshot("ready"); SetTimer(NULL, 0, 8000, tp); }
    (void)phase;
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID x) { return TRUE; }
