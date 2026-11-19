#include <windows.h>
/* timer test: WM_TIMER ticks are counted and reported on stderr; after 5 ticks of a 200 ms timer the window is destroyed and the process exits 0 */
static void P(const char *f, ...) { char b[200]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, n, &w, NULL); }
static int ticks;
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_TIMER) { P("gui7: WM_TIMER id=%u tick=%lu t=%lu\n", (unsigned)w, ++ticks, GetTickCount()); if (ticks >= 5) { KillTimer(h, 1); DestroyWindow(h); } return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcA(h, m, w, l);
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = "gui7"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassA(&wc);
    HWND h = CreateWindowA("gui7", "gui7", WS_OVERLAPPEDWINDOW, 100, 100, 300, 200, NULL, NULL, hi, NULL);
    ShowWindow(h, SW_SHOW); UpdateWindow(h);
    P("gui7: SetTimer -> %lu t=%lu\n", (unsigned long)SetTimer(h, 1, 200, NULL), GetTickCount());
    MSG msg; while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    P("gui7: loop ended\n"); return 0;
}
