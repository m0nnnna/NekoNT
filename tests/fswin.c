/* fswin.exe - a captioned window that turns into a caption-less WS_POPUP covering the screen (DXVK/WoW fullscreen style) for ~2.5 s,
   then back to an 800x600 overlapped window. Checks ntview-wl's host fullscreen mapping. Build: x86_64-w64-mingw32-gcc -O2 -o tests/fswin.exe tests/fswin.c -mwindows */
#include <windows.h>
#include <stdio.h>
static FILE *o;
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{ if (m == WM_PAINT) { PAINTSTRUCT ps; HDC d = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r); HBRUSH b = CreateSolidBrush(RGB(20, 60, 120)); FillRect(d, &r, b); DeleteObject(b); EndPaint(h, &ps); return 0; }
  return DefWindowProcA(h, m, w, l); }
static void pump(int ms) { DWORD t = GetTickCount(); MSG m; while (GetTickCount() - t < (DWORD)ms) { while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); } }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cl, int sh_)
{
  o = fopen("C:\\fswin.txt", "w");
  WNDCLASSA c = { 0 }; c.lpfnWndProc = wp; c.lpszClassName = "fswin"; c.hInstance = hi; c.hCursor = LoadCursor(0, IDC_ARROW); RegisterClassA(&c);
  HWND h = CreateWindowExA(0, "fswin", "fswin", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 800, 600, 0, 0, hi, 0);
  pump(1500);
  int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN); fprintf(o, "screen %dx%d -> fullscreen\n", sw, sh); fflush(o);
  SetWindowLongA(h, GWL_STYLE, WS_POPUP | WS_SYSMENU | WS_VISIBLE); SetWindowPos(h, HWND_TOPMOST, 0, 0, sw, sh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
  pump(2500);
  RECT r; GetWindowRect(h, &r); fprintf(o, "in fs: window %ld,%ld %ldx%ld\n", r.left, r.top, r.right - r.left, r.bottom - r.top); fflush(o);
  SetWindowLongA(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE); SetWindowPos(h, HWND_NOTOPMOST, 100, 100, 800, 600, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
  pump(1500);
  GetWindowRect(h, &r); fprintf(o, "back: window %ld,%ld %ldx%ld\nSUMMARY DONE\n", r.left, r.top, r.right - r.left, r.bottom - r.top); fclose(o); return 0;
}
