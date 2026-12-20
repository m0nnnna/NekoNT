/* A minimized window stays in the window list for the viewer (flagged WS_MINIMIZE), so the viewer minimizes its host window instead of
 * closing it; restored, it is listed as before.  See tests/minimize_run.sh. */
#include <windows.h>
int main(void)
{
    MSG m; DWORD t; HWND h = CreateWindowExA(0, "STATIC", "minitest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 300, 200, NULL, NULL, NULL, NULL);
    for (t = GetTickCount(); GetTickCount() - t < 1500; Sleep(10)) while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
    ShowWindow(h, SW_MINIMIZE);
    for (t = GetTickCount(); GetTickCount() - t < 1500; Sleep(10)) while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
    ShowWindow(h, SW_RESTORE);
    for (t = GetTickCount(); GetTickCount() - t < 1500; Sleep(10)) while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
    return 0;
}
