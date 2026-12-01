/* thread_leak.exe <threads> <plain|window> <result file>: creates that many threads one after another, waiting for each to exit before
   the next. A plain thread just returns; a window thread makes a window, draws on it and destroys it first. Writes "THREADS OK" (or
   what went wrong), then waits so that the host can measure this process's memory. tests/thread_leak_run.sh runs it. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *bad;
static volatile LONG ran;

static DWORD WINAPI plain_thread(void *arg)
{
    InterlockedIncrement(&ran);
    return (DWORD)(ULONG_PTR)arg;
}

static DWORD WINAPI window_thread(void *arg)
{
    HWND w = CreateWindowExA(0, "STATIC", "thread_leak", WS_POPUP | WS_VISIBLE, 10, 10, 200, 100, NULL, NULL, NULL, NULL);
    if (!w) { bad = "a thread could not create a window"; return 0; }
    HDC dc = GetDC(w);
    PatBlt(dc, 0, 0, 200, 100, BLACKNESS);
    if (GetPixel(dc, 5, 5) != RGB(0, 0, 0) && !bad) bad = "a thread's window did not keep what was painted";
    ReleaseDC(w, dc);
    if (!DestroyWindow(w) && !bad) bad = "DestroyWindow failed";
    return plain_thread(arg);
}

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    int n = atoi(argv[1]);
    LPTHREAD_START_ROUTINE fn = strcmp(argv[2], "window") ? plain_thread : window_thread;
    GetDesktopWindow();   /* loads and connects user32 */
    for (int i = 0; i < n && !bad; i++) {
        HANDLE t = CreateThread(NULL, 0, fn, (void *)(ULONG_PTR)(i + 1), 0, NULL);
        DWORD code = 0;
        if (!t) { bad = "CreateThread failed"; break; }
        if (WaitForSingleObject(t, 10000) != WAIT_OBJECT_0) { bad = "a thread did not finish"; break; }
        /* what an exited thread leaves behind for its handle must still be right */
        if (!GetExitCodeThread(t, &code) || code != (DWORD)(i + 1)) bad = "wrong exit code";
        CloseHandle(t);
    }
    if (!bad && ran != n) bad = "not every thread ran";
    FILE *f = fopen(argv[3], "w");
    if (!f) return 2;
    fprintf(f, "%s\n", bad ? bad : "THREADS OK");
    fclose(f);
    Sleep(6000);
    return bad != NULL;
}
