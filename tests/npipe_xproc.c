/* Named pipes across processes (the Burn/installer pattern) plus the in-process cases that must keep working.
   Build: x86_64-w64-mingw32-gcc -O1 -mconsole -o npipe_xproc.exe npipe_xproc.c; copy to sysroot/c and run C:\npipe_xproc.exe.
   Parent creates \\.\pipe\nekotest.<pid> (FIRST_PIPE_INSTANCE, message mode), re-launches itself as "npipe_xproc.exe child <pid>",
   the child connects, writes a message, reads the reply. Also: PIPE_NOWAIT ConnectNamedPipe polling, overlapped ConnectNamedPipe,
   a second FIRST_PIPE_INSTANCE create of the same name from the child (must fail), anonymous CreatePipe, in-process named pipe.
   CHECK <id> <PASS|FAIL> expect=.. actual=.. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int nfail;
static void check(const char *id, long long expect, long long actual) { int ok = expect == actual; nfail += !ok; printf("CHECK %s %s expect=%lld actual=%lld\n", id, ok ? "PASS" : "FAIL", expect, actual); fflush(stdout); }

static int child(DWORD ppid)
{
    char name[128]; snprintf(name, sizeof name, "\\\\.\\pipe\\nekotest.%lu", ppid); int code = 0;
    HANDLE dup = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE, 4, 4096, 4096, 0, NULL);
    if (dup != INVALID_HANDLE_VALUE) { code |= 1; CloseHandle(dup); }
    for (int round = 0; round < 2; round++) {
        if (!WaitNamedPipeA(name, 5000)) { code |= 2; printf("child: WaitNamedPipe round %d err=%lu\n", round, GetLastError()); fflush(stdout); }
        HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) { code |= 4; continue; }
        DWORD mode = PIPE_READMODE_MESSAGE; SetNamedPipeHandleState(h, &mode, NULL, NULL);
        char msg[32]; snprintf(msg, sizeof msg, "hello%d", round); DWORD w = 0;
        if (!WriteFile(h, msg, (DWORD)strlen(msg), &w, NULL) || w != strlen(msg)) code |= 8;
        char b[64] = ""; DWORD r = 0; if (!ReadFile(h, b, sizeof b - 1, &r, NULL)) code |= 16; b[r] = 0;
        char want[32]; snprintf(want, sizeof want, "reply%d", round); if (strcmp(b, want)) code |= 32;
        CloseHandle(h);
    }
    return code;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "child")) return child((DWORD)strtoul(argv[2], NULL, 10));

    /* anonymous pipe, in process */
    { HANDLE r, w; check("anon.create", 1, CreatePipe(&r, &w, NULL, 0)); DWORD n = 0; char b[8] = "";
      WriteFile(w, "abc", 3, &n, NULL); ReadFile(r, b, sizeof b, &n, NULL); check("anon.rw", 3, n); check("anon.data", 0, memcmp(b, "abc", 3)); CloseHandle(r); CloseHandle(w); }

    /* named pipe, both ends in this process */
    { const char *nm = "\\\\.\\pipe\\nekotest.local"; HANDLE s = CreateNamedPipeA(nm, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, 1, 4096, 4096, 0, NULL);
      check("local.create", 1, s != INVALID_HANDLE_VALUE); HANDLE c = CreateFileA(nm, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
      check("local.open", 1, c != INVALID_HANDLE_VALUE); BOOL cn = ConnectNamedPipe(s, NULL); check("local.connected", 1, cn || GetLastError() == ERROR_PIPE_CONNECTED);
      DWORD n = 0; char b[8] = ""; WriteFile(c, "xyz", 3, &n, NULL); ReadFile(s, b, sizeof b, &n, NULL); check("local.rw", 3, n); CloseHandle(c); CloseHandle(s); }

    /* WaitNamedPipe on a name nobody serves: fails at once with ERROR_FILE_NOT_FOUND */
    { DWORD t0 = GetTickCount(); BOOL w = WaitNamedPipeA("\\\\.\\pipe\\nekotest.nobody", 2000); DWORD e = GetLastError();
      check("wait.none", 0, w); check("wait.none.err", ERROR_FILE_NOT_FOUND, e); check("wait.none.fast", 1, GetTickCount() - t0 < 1000); }

    /* cross process */
    char name[128]; snprintf(name, sizeof name, "\\\\.\\pipe\\nekotest.%lu", GetCurrentProcessId());
    HANDLE s = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT, 1, 4096, 4096, 0, NULL);
    check("x.create", 1, s != INVALID_HANDLE_VALUE);
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH); char cmd[400]; snprintf(cmd, sizeof cmd, "\"%s\" child %lu", exe, GetCurrentProcessId());
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi; check("x.spawn", 1, CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));

    /* round 0: PIPE_NOWAIT polling (Burn) */
    int listening = 0, connected = 0; for (int i = 0; i < 1000 && !connected; i++) {
        if (ConnectNamedPipe(s, NULL)) { connected = 1; break; } DWORD e = GetLastError();
        if (e == ERROR_PIPE_CONNECTED) connected = 1; else if (e == ERROR_PIPE_LISTENING) { listening = 1; Sleep(10); } else { printf("connect err %lu\n", e); break; } }
    check("x.nowait.listening", 1, listening); check("x.nowait.connected", 1, connected);
    DWORD mode = PIPE_READMODE_MESSAGE | PIPE_WAIT; check("x.setwait", 1, SetNamedPipeHandleState(s, &mode, NULL, NULL));
    OVERLAPPED ov = { 0 }; ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL); char b[64] = ""; DWORD n = 0;
    if (!ReadFile(s, b, sizeof b - 1, &n, &ov) && GetLastError() == ERROR_IO_PENDING) GetOverlappedResult(s, &ov, &n, TRUE); b[n] = 0;
    check("x.read0", 0, strcmp(b, "hello0"));
    ResetEvent(ov.hEvent); if (!WriteFile(s, "reply0", 6, &n, &ov) && GetLastError() == ERROR_IO_PENDING) GetOverlappedResult(s, &ov, &n, TRUE); check("x.write0", 6, n);
    Sleep(200); check("x.disconnect", 1, DisconnectNamedPipe(s));

    /* round 1: overlapped ConnectNamedPipe on the same instance */
    ResetEvent(ov.hEvent); BOOL c1 = ConnectNamedPipe(s, &ov); DWORD e1 = GetLastError(); int ok = c1 || e1 == ERROR_PIPE_CONNECTED;
    if (!ok && e1 == ERROR_IO_PENDING) ok = WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0 && GetOverlappedResult(s, &ov, &n, FALSE);
    check("x.ovl.connected", 1, ok);
    ResetEvent(ov.hEvent); n = 0; memset(b, 0, sizeof b); if (!ReadFile(s, b, sizeof b - 1, &n, &ov) && GetLastError() == ERROR_IO_PENDING) GetOverlappedResult(s, &ov, &n, TRUE);
    check("x.read1", 0, strcmp(b, "hello1"));
    ResetEvent(ov.hEvent); if (!WriteFile(s, "reply1", 6, &n, &ov) && GetLastError() == ERROR_IO_PENDING) GetOverlappedResult(s, &ov, &n, TRUE); check("x.write1", 6, n);

    WaitForSingleObject(pi.hProcess, 10000); DWORD code = 99; GetExitCodeProcess(pi.hProcess, &code); check("x.child", 0, code);
    CloseHandle(s);
    printf("RESULT %s (%d failed)\n", nfail ? "FAIL" : "PASS", nfail); return nfail;
}
