#include <windows.h>
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r = { 10, 10, 200, 60 }; FillRect(dc, &r, (HBRUSH)(COLOR_HIGHLIGHT + 1)); TextOutA(dc, 20, 80, "Hello from LiberNT on Linux", 27); EndPaint(h, &ps); return 0; }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_TIMER: DestroyWindow(h); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = "gui1"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    if (!RegisterClassA(&wc)) return 10;
    HWND h = CreateWindowA("gui1", "LiberNT GUI test", WS_OVERLAPPEDWINDOW, 100, 100, 400, 300, NULL, NULL, hi, NULL);
    if (!h) return 11;
    ShowWindow(h, SW_SHOW); UpdateWindow(h);
    { HDC d = GetDC(GetDesktopWindow()); RECT r = { 600, 400, 900, 700 }; FillRect(d, &r, CreateSolidBrush(RGB(255,0,0))); RECT b; GetClipBox(d, &b); GdiFlush(); } SetTimer(h, 1, 1500, NULL);
    MSG msg; while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}
