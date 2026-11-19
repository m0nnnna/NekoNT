/* text-in-kernel-drawn-UI probe: caption, menu bar, DrawCaption, DrawTextA with the caption font */
#include <windows.h>
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        NONCLIENTMETRICSA nm; nm.cbSize = sizeof nm; SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
        HFONT f = CreateFontIndirectA(&nm.lfCaptionFont); HFONT o = SelectObject(dc, f); SetBkMode(dc, TRANSPARENT);
        TextOutA(dc, 10, 10, "TextOut caption font", 20); RECT r = { 10, 40, 300, 70 }; DrawTextA(dc, "DrawText caption font", -1, &r, DT_LEFT);
        { RECT cr = { 10, 120, 300, 150 }; ExtTextOutA(dc, 10, 125, ETO_CLIPPED, &cr, "ExtTextOut CLIPPED", 18, NULL); RECT orr = { 10, 160, 300, 190 }; ExtTextOutA(dc, 10, 165, ETO_OPAQUE | ETO_CLIPPED, &orr, "ExtTextOut OPAQUE|CLIPPED", 25, NULL); ExtTextOutA(dc, 10, 200, ETO_OPAQUE, &(RECT){10,195,300,225}, "ExtTextOut OPAQUE", 17, NULL); }
        SelectObject(dc, o); DeleteObject(f);
        RECT c = { 10, 80, 300, 110 }; DrawCaption(h, dc, &c, DC_TEXT | DC_ACTIVE | DC_GRADIENT);
        RECT mi; GetMenuItemRect(h, GetMenu(h), 0, &mi);
        EndPaint(h, &ps); return 0; }
    if (m == WM_DESTROY) PostQuitMessage(0); return DefWindowProcA(h, m, w, l); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = hi; wc.lpszClassName = "g9"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); RegisterClassA(&wc);
    HMENU mb = CreateMenu(), pop = CreatePopupMenu(); AppendMenuA(pop, MF_STRING, 1, "Open"); AppendMenuA(mb, MF_POPUP, (UINT_PTR)pop, "File"); AppendMenuA(mb, MF_STRING, 2, "Edit");
    HWND w = CreateWindowExA(0, "g9", "Caption Title", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 400, 300, NULL, mb, hi, NULL);
    MSG m; DWORD t0 = GetTickCount(); while (GetTickCount() - t0 < 3000) { while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); }
    return 0; }
