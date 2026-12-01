/* winpos.exe <screen width> <screen height> <result file> [nodraw | draw] - a program's very first look at the display, and its very first window:
   the screen metrics are right before it has made any window, and an ordinary (overlapped) window is created where it asked to be.
   With nodraw it makes no window at all; with draw it shows its window; both then idle for 3 s (for the viewer checks).
   Build and run: tests/winpos_run.sh */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv)
{
    if (argc != 4 && argc != 5) return 2;
    const char *mode = argc == 5 ? argv[4] : "";
    FILE *out = fopen(argv[3], "w"); if (!out) return 2;
    int w = atoi(argv[1]), h = atoi(argv[2]), bad = 0;
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);   /* before any window or DC */
    fprintf(out, "screen %dx%d %s\n", sw, sh, sw == w && sh == h ? "ok" : (bad = 1, "WRONG"));
    if (!strcmp(mode, "nodraw")) { fprintf(out, "%s\n", bad ? "WINPOS FAIL" : "WINPOS OK"); fclose(out); Sleep(3000); return bad; }
    WNDCLASSA wc = {0}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(0); wc.lpszClassName = "winpos"; RegisterClassA(&wc);
    HWND win = CreateWindowA("winpos", "first window", WS_OVERLAPPEDWINDOW, 50, 60, 300, 200, 0, 0, wc.hInstance, 0);
    RECT r = {0}; GetWindowRect(win, &r);
    int ok = r.left == 50 && r.top == 60 && r.right - r.left == 300 && r.bottom - r.top == 200;
    fprintf(out, "first window %ld,%ld %ldx%ld %s\n", r.left, r.top, r.right - r.left, r.bottom - r.top, ok ? "ok" : (bad = 1, "WRONG"));
    fprintf(out, "%s\n", bad ? "WINPOS FAIL" : "WINPOS OK");
    fclose(out);
    if (!strcmp(mode, "draw")) {
        ShowWindow(win, SW_SHOW); UpdateWindow(win);
        for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < 3000; Sleep(10))
            for (MSG m; PeekMessageA(&m, 0, 0, 0, PM_REMOVE); ) DispatchMessageA(&m);
    }
    return bad;
}
