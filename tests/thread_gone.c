/* thread_gone.exe <scenario> <result file>: what is left of a thread once it has ended.
   crowd:      12 threads at a time make windows, send messages and exit, 25 times over.
   killed:     a thread that owns a window and is waiting is terminated; its window must go with it, and using it must still work.
   killedpump: the same, with the thread in its message loop.
   returned:   the thread returns instead, with its window open.
   Writes "GONE OK" (or what went wrong). tests/thread_gone_run.sh runs it. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define ROUNDS_CROWD 25
#define ROUNDS_VICTIM 10
static const char *bad;
static HANDLE up, never;
static HWND theirs, mainwin;
static CRITICAL_SECTION cs;
static volatile LONG shared;

static HWND make_window(void) { return CreateWindowExA(0, "STATIC", "thread_gone", WS_POPUP | WS_VISIBLE, 5, 5, 120, 80, NULL, NULL, NULL, NULL); }
static void pump(void) { MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); } }

static DWORD WINAPI owner_waits(void *a) { theirs = make_window(); SetEvent(up); WaitForSingleObject(never, INFINITE); return 0; }
static DWORD WINAPI owner_pumps(void *a)
{
    theirs = make_window(); SetEvent(up);
    for (;;) { pump(); MsgWaitForMultipleObjects(0, NULL, FALSE, INFINITE, QS_ALLINPUT); }
}
static DWORD WINAPI owner_returns(void *a) { theirs = make_window(); SetEvent(up); Sleep(30); return 9; }
static DWORD WINAPI quick(void *a) { HWND w = make_window(); if (w) DestroyWindow(w); return 7; }
static DWORD WINAPI busy(void *a)
{
    int id = (int)(ULONG_PTR)a;
    HWND w = make_window();
    if (!w) return 100;
    for (int i = 0; i < 150; i++) { EnterCriticalSection(&cs); shared++; if (!(i & 15)) Sleep(0); LeaveCriticalSection(&cs); }
    DWORD_PTR r;
    SendMessageTimeoutA(mainwin, WM_NULL, 0, 0, SMTO_NORMAL, 3000, &r);
    HDC dc = GetDC(w); PatBlt(dc, 0, 0, 100, 50, WHITENESS); ReleaseDC(w, dc);
    if (id % 3 == 0) DestroyWindow(w);
    if (id % 2 == 0) ExitThread(5);
    return 5;
}

/* waits for the thread, answering messages sent here meanwhile */
static void join(HANDLE t, const char *what)
{
    if (!t) { bad = "CreateThread failed"; return; }
    for (;;) {
        DWORD w = MsgWaitForMultipleObjects(1, &t, FALSE, 15000, QS_ALLINPUT);
        if (w == WAIT_OBJECT_0) break;
        if (w != WAIT_OBJECT_0 + 1) { bad = what; break; }
        pump();
    }
    CloseHandle(t);
}

static void crowd(void)
{
    for (int round = 0; round < ROUNDS_CROWD && !bad; round++) {
        HANDLE h[12];
        for (int i = 0; i < 12; i++) h[i] = CreateThread(NULL, 0, busy, (void *)(ULONG_PTR)i, 0, NULL);
        for (int i = 0; i < 12 && !bad; i++) {
            HANDLE d; DWORD code = 0;
            DuplicateHandle(GetCurrentProcess(), h[i], GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
            join(h[i], "a thread of the crowd did not finish");
            if (!GetExitCodeThread(d, &code) || code != 5) bad = "wrong exit code in the crowd";
            CloseHandle(d);
        }
    }
}

/* a window whose thread has gone is gone too; using its handle, with new threads and windows in between, must do no harm */
static void victims(LPTHREAD_START_ROUTINE fn, int terminate)
{
    for (int round = 0; round < ROUNDS_VICTIM && !bad; round++) {
        HANDLE t = CreateThread(NULL, 0, fn, NULL, 0, NULL);
        WaitForSingleObject(up, 10000); Sleep(10);
        if (terminate && !TerminateThread(t, 1)) bad = "TerminateThread failed";
        join(t, "the thread did not end");
        for (int k = 0; k < 3 && !bad; k++) join(CreateThread(NULL, 0, quick, NULL, 0, NULL), "a later thread did not finish");
        if (!bad && IsWindow(theirs)) bad = "the window outlived its thread";
        DWORD_PTR r;
        if (!bad && SendMessageTimeoutA(theirs, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 300, &r)) bad = "a message reached a window that is gone";
        PostMessageA(theirs, WM_NULL, 0, 0);
        ShowWindow(theirs, SW_SHOW);
        RedrawWindow(GetDesktopWindow(), NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        SetForegroundWindow(mainwin);
        pump();
        HWND w = make_window();
        if (!w && !bad) bad = "no window could be made afterwards";
        else DestroyWindow(w);
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    up = CreateEventA(NULL, FALSE, FALSE, NULL); never = CreateEventA(NULL, TRUE, FALSE, NULL); InitializeCriticalSection(&cs);
    mainwin = make_window();
    if (!strcmp(argv[1], "crowd")) crowd();
    else if (!strcmp(argv[1], "killed")) victims(owner_waits, 1);
    else if (!strcmp(argv[1], "killedpump")) victims(owner_pumps, 1);
    else if (!strcmp(argv[1], "returned")) victims(owner_returns, 0);
    else return 2;
    FILE *f = fopen(argv[2], "w");
    if (!f) return 2;
    fprintf(f, "%s\n", bad ? bad : "GONE OK");
    fclose(f);
    return bad != NULL;
}
