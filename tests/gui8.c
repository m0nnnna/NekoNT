#include <windows.h>
static void P(const char *f, ...) { char b[200]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, n, &w, NULL); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    HMODULE u = GetModuleHandleA("user32.dll"); SetLastError(0);
    HRSRC r = FindResourceW(u, L"SYSMENU", (LPCWSTR)RT_MENU); P("gui8: user32=%p FindResource(SYSMENU)=%p err=%lu\n", u, r, GetLastError());
    SetLastError(0); HMENU m = LoadMenuW(u, L"SYSMENU"); P("gui8: LoadMenu=%p err=%lu items=%d\n", m, GetLastError(), m ? GetMenuItemCount(m) : -1);
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = hi; wc.lpszClassName = "g8"; RegisterClassA(&wc);
    HWND h = CreateWindowA("g8", "g8", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 10, 10, 200, 100, 0, 0, hi, 0);
    HMENU sm = GetSystemMenu(h, FALSE); P("gui8: GetSystemMenu=%p items=%d\n", sm, sm ? GetMenuItemCount(sm) : -1);
    return 0;
}
