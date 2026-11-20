/* ntlayer-only (ours): mouse-look test. Emulates WoW's camera loop: right button down -> SetCapture + ShowCursor(FALSE), then every
   iteration GetCursorPos, delta = pos - centre, SetCursorPos(centre); button up -> restore the cursor. Host motion comes from
   tests/mlook.scr (NT_INJECT_SCRIPT): phase A = 20 absolute host positions 5 px apart (what an unlocked viewer sends), phase B = 20
   relative (5,-2) records (what ntview-wl sends with the pointer locked), each phase between a right-button down/up.
   PASS = every phase sums to the injected motion (100,0) / (100,-40) with no single delta beyond the injected step: a stable camera. */
#include <windows.h>
static HANDLE outf;
static void P(const char *f, ...) { char b[300]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); }
static int looking, phase, nd[3], maxd[3]; static long sx[3], sy[3]; static POINT save, ctr;
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_RBUTTONDOWN && !looking) { looking = 1; phase++; SetCapture(h); GetCursorPos(&save); ShowCursor(FALSE); SetCursorPos(ctr.x, ctr.y); P("phase %d: down at %ld,%ld\n", phase, save.x, save.y); }
    if (m == WM_RBUTTONUP && looking) { looking = 0; ReleaseCapture(); SetCursorPos(save.x, save.y); ShowCursor(TRUE); P("phase %d: up\n", phase); }
    return DefWindowProcA(h, m, w, l); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
    outf = CreateFileA("C:\\mlook.txt", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    int W = GetSystemMetrics(SM_CXSCREEN), H = GetSystemMetrics(SM_CYSCREEN); ctr.x = W / 2; ctr.y = H / 2;
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = hi; wc.lpszClassName = "mlook"; wc.hCursor = LoadCursor(NULL, IDC_ARROW); RegisterClassA(&wc);
    HWND w = CreateWindowExA(0, "mlook", "mlook", WS_POPUP | WS_VISIBLE, 0, 0, W, H, NULL, NULL, hi, NULL); SetForegroundWindow(w);
    P("screen %dx%d centre %ld,%ld\n", W, H, ctr.x, ctr.y);
    DWORD t0 = GetTickCount(); MSG m;
    while (GetTickCount() - t0 < 12000) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        if (looking && phase <= 2) { POINT p; GetCursorPos(&p); int dx = p.x - ctr.x, dy = p.y - ctr.y;
            if (dx || dy) { sx[phase] += dx; sy[phase] += dy; nd[phase]++; int a = abs(dx) > abs(dy) ? abs(dx) : abs(dy); if (a > maxd[phase]) maxd[phase] = a;
                if (nd[phase] <= 40) P("  d %d,%d\n", dx, dy); }
            SetCursorPos(ctr.x, ctr.y); }
        Sleep(4); }
    static const long ex[3] = { 0, 100, 100 }, ey[3] = { 0, 0, -40 };
    int ok = 1; for (int i = 1; i <= 2; i++) { int pass = sx[i] == ex[i] && sy[i] == ey[i] && maxd[i] <= 10; ok &= pass;
        P("mlook.phase%d.%s %s (sum %ld,%ld n=%d max %d)\n", i, i == 1 ? "abs_host" : "rel_host", pass ? "PASS" : "FAIL", sx[i], sy[i], nd[i], maxd[i]); }
    P("SUMMARY %s\n", ok ? "PASS" : "FAIL");
    return 0; }
