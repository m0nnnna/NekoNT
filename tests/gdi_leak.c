/* gdi_leak.exe <rounds> <result file>: each round creates, paints and deletes a large bitmap and repaints the desktop. Then a few
   threads each make a window, draw on it and exit, and one more bitmap is painted. Writes "GDI OK" (or what went wrong), then
   waits so that the host can measure this process's memory. tests/gdi_leak_run.sh runs it. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static const char *bad;

static void check_pixel(HDC dc, int x, int y, COLORREF want, const char *what)
{
    if (!bad && GetPixel(dc, x, y) != want) bad = what;
}

static void bitmap_round(HDC screen, HDC mem)
{
    HBITMAP b = CreateCompatibleBitmap(screen, 1000, 1000);
    if (!b) { bad = "CreateCompatibleBitmap failed"; return; }
    HGDIOBJ old = SelectObject(mem, b);
    PatBlt(mem, 0, 0, 1000, 1000, WHITENESS);
    check_pixel(mem, 999, 999, RGB(255, 255, 255), "bitmap did not keep what was painted");
    SelectObject(mem, old);
    if (!DeleteObject(b) && !bad) bad = "DeleteObject failed";
}

static DWORD WINAPI window_thread(void *arg)
{
    HWND w = CreateWindowExA(0, "STATIC", "gdi_leak", WS_POPUP | WS_VISIBLE, 10, 10, 200, 100, NULL, NULL, NULL, NULL);
    if (!w) { bad = "a thread could not create a window"; return 0; }
    HDC dc = GetDC(w);
    PatBlt(dc, 0, 0, 200, 100, BLACKNESS);
    check_pixel(dc, 5, 5, RGB(0, 0, 0), "a thread's window did not keep what was painted");
    ReleaseDC(w, dc);
    if (!DestroyWindow(w) && !bad) bad = "DestroyWindow failed";
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    int rounds = atoi(argv[1]);
    HDC screen = GetDC(NULL), mem = CreateCompatibleDC(screen);
    for (int i = 0; i < rounds && !bad; i++) {
        bitmap_round(screen, mem);
        if (!RedrawWindow(GetDesktopWindow(), NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW) && !bad) bad = "RedrawWindow failed";
    }
    /* threads that come and go with windows, so that win32k maps and unmaps its per-thread views. The same number in every run:
       each new thread still costs some memory of its own, whatever it does, and that is not what this measures */
    for (int i = 0; i < 5 && !bad; i++) {
        HANDLE t = CreateThread(NULL, 0, window_thread, NULL, 0, NULL);
        if (!t || WaitForSingleObject(t, 10000) != WAIT_OBJECT_0) { bad = "window thread did not finish"; break; }
        CloseHandle(t);
    }
    /* what was set up before the rounds still works after them */
    if (!bad) bitmap_round(screen, mem);
    FILE *f = fopen(argv[2], "w");
    if (!f) return 2;
    fprintf(f, "%s\n", bad ? bad : "GDI OK");
    fclose(f);
    Sleep(6000);
    return bad != NULL;
}
