/* DuplicateHandle flood into a child that is not looking up handles (the Battle.net browser -> CEF renderer pattern).
   Build: x86_64-w64-mingw32-gcc -O1 -mconsole -o dupflood.exe dupflood.c; copy to sysroot/c and run C:\dupflood.exe.
   Parent starts "dupflood.exe child", which sleeps 3 s without touching handles; meanwhile the parent duplicates N events into it
   (ntlayer ships each over a datagram socket; ~300 undrained ones used to fill the socket and block DuplicateHandle forever).
   Then the parent sends the child the handle values on stdin; the child signals every 7th event and checks each handle with
   WaitForSingleObject(0). CHECK <id> <PASS|FAIL> expect=.. actual=.. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define N 1500
static int nfail;
static void check(const char *id, long long expect, long long actual) { int ok = expect == actual; nfail += !ok; printf("CHECK %s %s expect=%lld actual=%lld\n", id, ok ? "PASS" : "FAIL", expect, actual); fflush(stdout); }

static int child(void)
{
    Sleep(3000);
    static HANDLE hv[N]; DWORD r = 0, got = 0; HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    while (got < sizeof hv && ReadFile(in, (char *)hv + got, sizeof hv - got, &r, NULL) && r) got += r;
    if (got != sizeof hv) return 1000;
    int bad = 0;
    for (int i = 0; i < N; i++) {
        DWORD w = WaitForSingleObject(hv[i], 0);
        if (w != (i % 7 ? WAIT_TIMEOUT : WAIT_OBJECT_0)) bad++;
    }
    return bad;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) return child();
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, sizeof exe); char cmd[MAX_PATH + 16]; snprintf(cmd, sizeof cmd, "\"%s\" child", exe);
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE }; HANDLE rd, wr; CreatePipe(&rd, &wr, &sa, 1 << 16); SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = { sizeof si }; si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = rd; si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi; if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) { check("spawn", 1, 0); return 1; }
    CloseHandle(rd);
    static HANDLE hv[N]; int dupok = 0; DWORD t0 = GetTickCount();
    for (int i = 0; i < N; i++) {
        HANDLE e = CreateEventA(NULL, TRUE, (i % 7) == 0, NULL);
        if (DuplicateHandle(GetCurrentProcess(), e, pi.hProcess, &hv[i], 0, FALSE, DUPLICATE_SAME_ACCESS)) dupok++;
        CloseHandle(e);
    }
    DWORD dt = GetTickCount() - t0;
    check("dup_all", N, dupok);
    check("dup_fast", 1, dt < 2500);   /* the child sleeps 3 s: finishing before then means nothing waited on it to drain */
    DWORD w = 0; WriteFile(wr, hv, sizeof hv, &w, NULL); CloseHandle(wr);
    WaitForSingleObject(pi.hProcess, 30000); DWORD code = 99; GetExitCodeProcess(pi.hProcess, &code);
    check("child_bad", 0, code);
    printf("dup %d handles in %lu ms\n", N, dt);
    return nfail;
}
