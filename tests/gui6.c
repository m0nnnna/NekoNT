#include <windows.h>
/* input test: left click draws a red square at the click point, a key press draws its character, mouse move tracked */
static int mx = -1, my = -1, clicks, keys; static char last = '?';
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_MOUSEMOVE: mx = (short)LOWORD(l); my = (short)HIWORD(l); InvalidateRect(h, NULL, FALSE); return 0;
    case WM_LBUTTONDOWN: clicks++; mx = (short)LOWORD(l); my = (short)HIWORD(l); InvalidateRect(h, NULL, FALSE); return 0;
    case WM_KEYDOWN: keys++; if (w >= 'A' && w <= 'Z') last = (char)w; InvalidateRect(h, NULL, FALSE); return 0;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r); FillRect(dc, &r, (HBRUSH)(COLOR_WINDOW + 1));
        if (clicks) { RECT q = { mx - 10, my - 10, mx + 10, my + 10 }; FillRect(dc, &q, CreateSolidBrush(RGB(255,0,0))); }
        if (keys) { RECT q = { 20, 20, 60, 60 }; FillRect(dc, &q, CreateSolidBrush(RGB(0,160,0))); TextOutA(dc, 30, 32, &last, 1); }
        if (mx >= 0) { RECT q = { 5, r.bottom - 15, 15, r.bottom - 5 }; FillRect(dc, &q, CreateSolidBrush(RGB(0,0,255))); }
        EndPaint(h, &ps); return 0; }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = "gui6"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassA(&wc);
    HWND h = CreateWindowA("gui6", "gui6 input", WS_OVERLAPPEDWINDOW, 100, 100, 400, 300, NULL, NULL, hi, NULL);
    ShowWindow(h, SW_SHOW); UpdateWindow(h); SetFocus(h);
    MSG msg; while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}
