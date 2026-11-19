#include <windows.h>
#include <stdio.h>
static void P(const char *f, ...) { char b[256]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, n, &w, NULL); }
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        HBRUSH b = CreateSolidBrush(RGB(0,255,0));
        { char *pb = (char *)__readgsqword(0x60); unsigned long long *t = *(unsigned long long **)(pb + 0xf8); P("gui3: PEB gdi table=%p dcattrlist=%p\n", t, *(void **)(pb + 0x100)); if (t) { for (unsigned i = 0x6c; i < 0x76; i++) { unsigned char *q = (unsigned char *)t + i * 0x18; P("  [%02x] kd=%p w8=%04x w10=%04x w12=%04x type=%04x user=%p\n", i, *(void **)q, *(unsigned short *)(q + 8), *(unsigned short *)(q + 10), *(unsigned short *)(q + 12), *(unsigned short *)(q + 14), *(void **)(q + 16)); } unsigned int idx = (unsigned)(((unsigned long long)b)&0xffff); unsigned char *e = (unsigned char *)t + idx * 0x18; P("gui3: entry[(unsigned)(((unsigned long long)b)&0xffff)]: kd=%p pid=%u type=%04x user=%p\n", *(void **)e, *(unsigned *)(e + 8), *(unsigned short *)(e + 14), *(void **)(e + 16)); unsigned char *e2 = (unsigned char *)t + (((unsigned long long)dc) & 0xffff) * 0x18; P("gui3: entry[dc]: kd=%p pid=%u type=%04x user=%p\n", *(void **)e2, *(unsigned *)(e2 + 8), *(unsigned short *)(e2 + 14), *(void **)(e2 + 16)); } }
        HGDIOBJ cur0 = GetCurrentObject(dc, OBJ_BRUSH);
        HGDIOBJ old = SelectObject(dc, b);
        HGDIOBJ cur1 = GetCurrentObject(dc, OBJ_BRUSH);
        P("gui3: hdc=%p brush=%p cur0=%p old=%p cur1=%p type(b)=%d err=%d\n", dc, b, cur0, old, cur1, GetObjectType(b), GetLastError());
        BOOL ok = PatBlt(dc, 20, 20, 50, 30, PATCOPY);
        P("gui3: batchcount@1740=%u offset@2f0=%u hdc@2f8=%p\n", *(unsigned *)(__readgsqword(0x30) + 0x1740), *(unsigned *)(__readgsqword(0x30) + 0x2f0), *(void **)(__readgsqword(0x30) + 0x2f8));
        P("gui3: PatBlt=%d pixel(30,30)=%08x\n", ok, GetPixel(dc, 30, 30));
        COLORREF oldbk = SetBkColor(dc, RGB(255,0,0)); P("gui3: SetBkColor old=%08x now=%08x\n", oldbk, GetBkColor(dc));
        SetPixel(dc, 100, 100, RGB(0,0,255)); P("gui3: pixel(100,100)=%08x\n", GetPixel(dc, 100, 100));
        EndPaint(h, &ps); return 0;
    }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (m == WM_TIMER) { DestroyWindow(h); return 0; }
    return DefWindowProcA(h, m, w, l);
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = "gui3"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassA(&wc);
    HWND h = CreateWindowA("gui3", "gui3", WS_OVERLAPPEDWINDOW, 100, 100, 400, 300, NULL, NULL, hi, NULL);
    ShowWindow(h, SW_SHOW); UpdateWindow(h); SetTimer(h, 1, 1500, NULL);
    MSG msg; while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}
