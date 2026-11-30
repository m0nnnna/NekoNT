/* Two-pipe deadlock regression: the main thread feeds a child's stdin while a second thread drains its stdout; the child echoes.
   A pipe write must not stop the process's other threads. Hangs (no "PASS") when it does. Not under NT_SERIAL=1.
   build: x86_64-w64-mingw32-gcc -O2 -static -o tests/pipedl.exe tests/pipedl.c    run: C:\pipedl.exe */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#define TOTAL (16u<<20)
static volatile LONG got;
static DWORD WINAPI drain(void *h) { static char b[65536]; DWORD n; while (ReadFile(h, b, sizeof b, &n, NULL) && n) InterlockedExchangeAdd(&got, n); return 0; }
int main(int argc, char **argv)
{
    if (argc > 1) { static char b[65536]; DWORD n, w; HANDLE i = GetStdHandle(STD_INPUT_HANDLE), o = GetStdHandle(STD_OUTPUT_HANDLE);
        while (ReadFile(i, b, sizeof b, &n, NULL) && n) if (!WriteFile(o, b, n, &w, NULL)) return 3; return 0; }
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE }; HANDLE ir, iw, orr, ow;
    CreatePipe(&ir, &iw, &sa, 0); CreatePipe(&orr, &ow, &sa, 0);
    SetHandleInformation(iw, HANDLE_FLAG_INHERIT, 0); SetHandleInformation(orr, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = { sizeof si }; si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = ir; si.hStdOutput = ow; si.hStdError = ow;
    PROCESS_INFORMATION pi; char exe[MAX_PATH], cmd[MAX_PATH + 16]; GetModuleFileNameA(NULL, exe, sizeof exe); snprintf(cmd, sizeof cmd, "\"%s\" child", exe);
    if (!CreateProcessA(exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) { printf("spawn failed %lu\n", GetLastError()); return 2; }
    CloseHandle(ir); CloseHandle(ow);
    HANDLE t = CreateThread(NULL, 0, drain, orr, 0, NULL);
    static char chunk[1u<<20]; memset(chunk, 'x', sizeof chunk); DWORD w;
    for (unsigned s = 0; s < TOTAL; s += sizeof chunk) { if (!WriteFile(iw, chunk, sizeof chunk, &w, NULL)) { printf("write failed\n"); return 4; } printf("fed %u MB\n", (s >> 20) + 1); fflush(stdout); }
    CloseHandle(iw); WaitForSingleObject(t, INFINITE);
    printf("echoed %ld of %u: %s\n", got, TOTAL, got == TOTAL ? "PASS" : "FAIL"); return got != TOTAL;
}
