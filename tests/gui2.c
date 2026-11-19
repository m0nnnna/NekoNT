#include <windows.h>
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: { HDC dc = (HDC)w; RECT r; GetClientRect(h, &r); HBRUSH b = CreateSolidBrush(RGB(0,128,255)); FillRect(dc, &r, b); return 1; } /* blue background */
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT r1 = { 10, 10, 60, 40 };   FillRect(dc, &r1, CreateSolidBrush(RGB(255,0,0)));        /* red: custom solid brush */
        RECT r2 = { 70, 10, 120, 40 };  FillRect(dc, &r2, (HBRUSH)(COLOR_HIGHLIGHT + 1));        /* sys color brush */
        SelectObject(dc, CreateSolidBrush(RGB(0,255,0))); PatBlt(dc, 130, 10, 50, 30, PATCOPY);  /* green: PatBlt */
        SelectObject(dc, CreateSolidBrush(RGB(255,255,0))); Rectangle(dc, 190, 10, 240, 40);     /* yellow rect */
        SetPixel(dc, 10, 60, RGB(255,0,255)); SetPixel(dc, 11, 60, RGB(255,0,255));
        HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, 50, 30); SelectObject(mem, bm);
        RECT rm = { 0, 0, 50, 30 }; FillRect(mem, &rm, CreateSolidBrush(RGB(255,128,0)));
        BitBlt(dc, 10, 70, 50, 30, mem, 0, 0, SRCCOPY);                                           /* orange: memDC->screen */
        SetBkColor(dc, RGB(0,255,255)); ExtTextOutA(dc, 70, 70, ETO_OPAQUE, &(RECT){70,70,120,100}, "", 0, NULL); /* cyan opaque */
        TextOutA(dc, 20, 120, "gui2", 4);
        EndPaint(h, &ps); return 0; }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_TIMER: DestroyWindow(h); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = "gui2"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    if (!RegisterClassA(&wc)) return 10;
    HWND h = CreateWindowA("gui2", "gui2", WS_OVERLAPPEDWINDOW, 100, 100, 400, 300, NULL, NULL, hi, NULL);
    if (!h) return 11;
    ShowWindow(h, SW_SHOW); UpdateWindow(h);
    SetTimer(h, 1, 1500, NULL);
    MSG msg; while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}
