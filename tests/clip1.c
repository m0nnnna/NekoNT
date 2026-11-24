/* Shared-clipboard test. clip1 set <text> | clip1 delay <text> (delayed CF_UNICODETEXT via WM_RENDERFORMAT) | clip1 get | clip1 geta (CF_TEXT).
   Prints the result and writes it to C:\clipout.txt. */
#include <windows.h>
#include <stdio.h>
static wchar_t text[512]; static int mode;
static void out(const char *s) { printf("%s\n", s); fflush(stdout); FILE *f = fopen("C:\\clipout.txt", "wb"); if (f) { fputs(s, f); fclose(f); } }
static HGLOBAL mk(void) { size_t n = (wcslen(text) + 1) * 2; HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n); memcpy(GlobalLock(g), text, n); GlobalUnlock(g); return g; }
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_RENDERFORMAT && w == CF_UNICODETEXT) { SetClipboardData(CF_UNICODETEXT, mk()); printf("rendered\n"); fflush(stdout); return 0; }
    if (m == WM_TIMER) { DestroyWindow(h); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}
int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    if (argc > 2) MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, text, 512);
    WNDCLASSW wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleW(0); wc.lpszClassName = L"clip1"; RegisterClassW(&wc);
    HWND h = CreateWindowW(L"clip1", L"clip1", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, 0, 0, wc.hInstance, 0);
    char buf[2048];
    if (!strcmp(argv[1], "set") || !strcmp(argv[1], "delay")) {
        if (!OpenClipboard(h)) { out("FAIL open"); return 1; }
        EmptyClipboard();
        HANDLE r = SetClipboardData(CF_UNICODETEXT, argv[1][0] == 'd' ? NULL : mk());
        CloseClipboard();
        snprintf(buf, sizeof buf, "SET %s", r || argv[1][0] == 'd' ? "ok" : "fail"); out(buf);
        SetTimer(h, 1, 3000, NULL); MSG msg; while (GetMessageW(&msg, 0, 0, 0) > 0) DispatchMessageW(&msg);
        return 0;
    }
    int ansi = !strcmp(argv[1], "geta");
    for (int i = 0; i < 2; i++) {
        printf("avail=%d\n", IsClipboardFormatAvailable(ansi ? CF_TEXT : CF_UNICODETEXT));
        if (!OpenClipboard(h)) { out("FAIL open"); return 1; }
        HANDLE d = GetClipboardData(ansi ? CF_TEXT : CF_UNICODETEXT);
        if (!d) snprintf(buf, sizeof buf, "GET none");
        else if (ansi) snprintf(buf, sizeof buf, "GET %s", (char *)GlobalLock(d));
        else { wchar_t *wp = GlobalLock(d); printf("size=%d w0=%04x w1=%04x\n", (int)GlobalSize(d), wp ? wp[0] : 0xdead, wp ? wp[1] : 0xdead); char u[1500]; WideCharToMultiByte(CP_UTF8, 0, GlobalLock(d), -1, u, sizeof u, 0, 0); snprintf(buf, sizeof buf, "GET %s", u); }
        CloseClipboard();
        out(buf); Sleep(600);
    }
    return 0;
}
