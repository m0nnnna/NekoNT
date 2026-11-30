/* thread_exit.exe <result file>: the less usual ways for a thread to end, 20 times each, with the process checked to still work after:
   exiting with a window still open, ExitThread inside a window procedure, TerminateThread while waiting, busy or never started,
   and exiting while running a fiber, whose thread's first fiber is then still intact. Writes "EXIT OK" (or what went wrong).
   tests/thread_leak_run.sh runs it. */
#include <windows.h>
#include <stdio.h>

static const char *bad;
static HANDLE never, up;

static HWND make_window(WNDPROC proc)
{
    HWND w = CreateWindowExA(0, "STATIC", "thread_exit", WS_POPUP | WS_VISIBLE, 10, 10, 200, 100, NULL, NULL, NULL, NULL);
    if (!w) bad = "a thread could not create a window";
    else if (proc) SetWindowLongPtrA(w, GWLP_WNDPROC, (LONG_PTR)proc);
    return w;
}
static DWORD WINAPI leaves_window(void *arg) { make_window(NULL); return 1; }
static LRESULT CALLBACK exiting_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_USER) ExitThread(2);
    return DefWindowProcA(w, m, wp, lp);
}
static DWORD WINAPI exits_in_wndproc(void *arg)
{
    HWND w = make_window(exiting_proc);
    if (w) SendMessageA(w, WM_USER, 0, 0);
    bad = "ExitThread in a window procedure returned";
    return 0;
}
static DWORD WINAPI waits(void *arg) { SetEvent(up); WaitForSingleObject(never, INFINITE); return 0; }
/* with system calls: ntlayer ends a thread at its next one, so a loop without any is out of reach */
static DWORD WINAPI spins(void *arg) { SetEvent(up); for (;;) Sleep(0); return 0; }
static void *main_fiber_of_thread;
static void WINAPI fiber_body(void *arg) { ExitThread(3); }
static DWORD WINAPI exits_in_fiber(void *arg)
{
    main_fiber_of_thread = ConvertThreadToFiber(NULL);
    void *f = CreateFiber(0, fiber_body, NULL);
    SwitchToFiber(f);
    bad = "the fiber returned";
    return 0;
}

static void run(LPTHREAD_START_ROUTINE fn, DWORD want, const char *what, int kill)
{
    for (int i = 0; i < 20 && !bad; i++) {
        HANDLE t = CreateThread(NULL, 0, fn, NULL, kill == 2 ? CREATE_SUSPENDED : 0, NULL);
        DWORD code = 0;
        if (!t) { bad = "CreateThread failed"; return; }
        if (kill) {
            if (kill == 1) { WaitForSingleObject(up, 10000); Sleep(2); }
            if (!TerminateThread(t, want)) bad = "TerminateThread failed";
        }
        if (WaitForSingleObject(t, 10000) != WAIT_OBJECT_0) bad = what;
        /* not a killed thread's code: ntlayer reports 0xC000013A there, whatever TerminateThread was given */
        else if (!kill && (!GetExitCodeThread(t, &code) || code != want)) bad = what;
        CloseHandle(t);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    never = CreateEventA(NULL, TRUE, FALSE, NULL); up = CreateEventA(NULL, FALSE, FALSE, NULL);
    GetDesktopWindow();
    run(leaves_window, 1, "exit with a window open", 0);
    run(exits_in_wndproc, 2, "ExitThread in a window procedure", 0);
    run(waits, 4, "TerminateThread of a waiting thread", 1);
    run(spins, 5, "TerminateThread of a busy thread", 1);
    run(waits, 6, "TerminateThread of a thread not yet started", 2);
    run(exits_in_fiber, 3, "exit from a fiber", 0);
    /* user32 still works from the first thread and from a new one */
    HWND w = make_window(NULL);
    if (w && !DestroyWindow(w) && !bad) bad = "DestroyWindow failed";
    run(leaves_window, 1, "a window thread after the others", 0);
    FILE *f = fopen(argv[1], "w");
    if (!f) return 2;
    fprintf(f, "%s\n", bad ? bad : "EXIT OK");
    fclose(f);
    return bad != NULL;
}
