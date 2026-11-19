/* Mutant ownership across threads and processes, plus abandoned semantics.
   Build: x86_64-w64-mingw32-gcc -O1 -mconsole -o mutex_xproc.exe mutex_xproc.c; copy to sysroot/c and run C:\mutex_xproc.exe.
   Run as "mutex_xproc.exe" (parent); it re-launches itself as "mutex_xproc.exe child" and duplicates its mutex into the child.
   CHECK <id> <PASS|FAIL> expect=.. actual=.. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int nfail;
static void check(const char *id, long long expect, long long actual) { int ok = expect == actual; nfail += !ok; printf("CHECK %s %s expect=%lld actual=%lld\n", id, ok ? "PASS" : "FAIL", expect, actual); fflush(stdout); }
static HANDLE mtx;
static DWORD WINAPI t_take_and_die(LPVOID p) { return WaitForSingleObject(mtx, INFINITE); }   /* exits still owning the mutex */
static DWORD WINAPI t_try(LPVOID p) { return WaitForSingleObject(mtx, 100); }

static int child(void)
{
    /* the parent writes the handle value it duplicated into us */
    char b[64] = ""; for (int i = 0; i < 500; i++) { FILE *f = fopen("C:\\mx_handle.txt", "r"); if (f) { int n = fread(b, 1, sizeof b - 1, f); fclose(f); if (n > 0) { b[n] = 0; break; } } Sleep(10); }
    HANDLE h = (HANDLE)(ULONG_PTR)strtoull(b, NULL, 16); int code = 0;
    DWORD r0 = WaitForSingleObject(h, 200); if (r0 == WAIT_TIMEOUT) code |= 1;  /* parent owns it */
    for (int i = 0; i < 300; i++) { DWORD r = WaitForSingleObject(h, 20); if (r == WAIT_OBJECT_0) { code |= 2; break; } }   /* parent releases after ~500 ms */
    if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) code |= 4;                  /* recursive acquire */
    if (ReleaseMutex(h)) code |= 8;                                             /* back to count 1: still owned */
    return code;                                                                  /* exit owning the mutex: abandoned for the parent */
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) return child();
    /* same process: recursion, not-owned release, abandoned by an exited thread */
    mtx = CreateMutexA(NULL, TRUE, NULL);
    check("recursive.wait", WAIT_OBJECT_0, WaitForSingleObject(mtx, 0));
    check("recursive.release1", 1, ReleaseMutex(mtx)); check("recursive.release2", 1, ReleaseMutex(mtx));
    SetLastError(0); check("release_not_owned", 0, ReleaseMutex(mtx)); check("release_not_owned.err", 288, GetLastError());
    HANDLE t = CreateThread(NULL, 0, t_take_and_die, NULL, 0, NULL); WaitForSingleObject(t, 5000); DWORD ec = 99; GetExitCodeThread(t, &ec); check("thread.acquired", WAIT_OBJECT_0, ec); CloseHandle(t);
    check("thread_abandoned.wait", WAIT_ABANDONED, WaitForSingleObject(mtx, 1000));
    t = CreateThread(NULL, 0, t_try, NULL, 0, NULL); WaitForSingleObject(t, 5000); GetExitCodeThread(t, &ec); check("owned_after_abandon.other_thread_times_out", WAIT_TIMEOUT, ec); CloseHandle(t);
    check("abandon_cleared.release", 1, ReleaseMutex(mtx));
    check("abandon_cleared.wait", WAIT_OBJECT_0, WaitForSingleObject(mtx, 0));   /* now owned by main again */

    /* cross process: child sees our ownership, acquires after release, exits owning it */
    DeleteFileA("C:\\mx_handle.txt");
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, sizeof exe); char cmd[MAX_PATH + 16]; snprintf(cmd, sizeof cmd, "\"%s\" child", exe);
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { check("CreateProcess", 1, 0); return 1; }
    HANDLE hc = NULL; check("DuplicateHandle", 1, DuplicateHandle(GetCurrentProcess(), mtx, pi.hProcess, &hc, 0, FALSE, DUPLICATE_SAME_ACCESS));
    { FILE *f = fopen("C:\\mx_handle.txt.tmp", "w"); fprintf(f, "%llx", (unsigned long long)(ULONG_PTR)hc); fclose(f); MoveFileA("C:\\mx_handle.txt.tmp", "C:\\mx_handle.txt"); }
    Sleep(500); check("xproc.release", 1, ReleaseMutex(mtx));
    WaitForSingleObject(pi.hProcess, 20000); DWORD cc = 99; GetExitCodeProcess(pi.hProcess, &cc);
    check("xproc.child_timed_out_while_parent_owned", 1, cc & 1); check("xproc.child_acquired", 2, cc & 2); check("xproc.child_recursion", 4, cc & 4); check("xproc.child_release", 8, cc & 8);
    check("xproc.abandoned_by_child_exit", WAIT_ABANDONED, WaitForSingleObject(mtx, 1000));
    check("xproc.release_after_abandon", 1, ReleaseMutex(mtx));
    DeleteFileA("C:\\mx_handle.txt");
    printf("RESULT %s (%d failed)\n", nfail ? "FAIL" : "PASS", nfail); return nfail;
}
