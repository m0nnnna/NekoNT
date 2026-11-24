/* fslaunch.exe [a|b|c|d] - a game window that is fullscreen from its first appearance (WoW started with fullscreen saved).
   a: WS_POPUP covering the screen at creation; b: overlapped, restyled to a covering popup before the first message pump;
   c: overlapped hidden, restyled + SetWindowPos(SHOWWINDOW) (DXVK SetFullscreenState on a fresh window); d: like b after a 100 ms pump.
   Build: x86_64-w64-mingw32-gcc -O2 -o tests/fslaunch.exe tests/fslaunch.c -lgdi32 -mwindows */
#include <windows.h>
#include <stdio.h>
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{ if (m == WM_PAINT) { PAINTSTRUCT ps; HDC d = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r); HBRUSH b = CreateSolidBrush(RGB(120, 60, 20)); FillRect(d, &r, b); DeleteObject(b); EndPaint(h, &ps); return 0; }
  return DefWindowProcA(h, m, w, l); }
static void pump(int ms) { DWORD t = GetTickCount(); MSG m; while (GetTickCount() - t < (DWORD)ms) { while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); } }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cl, int sh_)
{
  FILE *o = fopen("C:\\fslaunch.txt", "w"); char v = cl && *cl ? *cl : 'a';
  WNDCLASSA c = { 0 }; c.lpfnWndProc = wp; c.lpszClassName = "fslaunch"; c.hInstance = hi; c.hCursor = LoadCursor(0, IDC_ARROW); RegisterClassA(&c);
  int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN); HWND h;
  if (v == 'a') h = CreateWindowExA(0, "fslaunch", "fslaunch", WS_POPUP | WS_VISIBLE, 0, 0, sw, sh, 0, 0, hi, 0);
  else {
    h = CreateWindowExA(0, "fslaunch", "fslaunch", WS_OVERLAPPEDWINDOW | (v == 'c' ? 0 : WS_VISIBLE), 100, 100, 1280, 720, 0, 0, hi, 0);
    if (v == 'd') pump(100);
    SetWindowLongA(h, GWL_STYLE, WS_POPUP | WS_SYSMENU | (v == 'c' ? 0 : WS_VISIBLE)); SetWindowPos(h, HWND_TOPMOST, 0, 0, sw, sh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
  }
  pump(4000);
  RECT r; GetWindowRect(h, &r); fprintf(o, "variant %c screen %dx%d window %ld,%ld %ldx%ld style %#lx\nSUMMARY DONE\n", v, sw, sh, r.left, r.top, r.right - r.left, r.bottom - r.top, GetWindowLongA(h, GWL_STYLE)); fclose(o); return 0;
}
