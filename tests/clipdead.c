/* Session: a process killed while its window listens on the clipboard must not leave that window in win32k's lists. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static HWND make(void) { return CreateWindowA("STATIC", "clipdead", WS_OVERLAPPED, 0, 0, 100, 100, 0, 0, 0, 0); }
static void pump(DWORD ms) { MSG m; DWORD end = GetTickCount() + ms; while (GetTickCount() < end) { while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(20); } }

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) {
        HWND w = make(); printf("child listening %d\n", w && AddClipboardFormatListener(w)); fflush(stdout); pump(60000); return 0;
    }
    HWND keep = make(); AddClipboardFormatListener(keep);
    for (int round = 0; round < 3; round++) {
        char cmd[MAX_PATH + 16], self[MAX_PATH]; STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
        GetModuleFileNameA(0, self, sizeof self); snprintf(cmd, sizeof cmd, "\"%s\" child", self);
        if (!CreateProcessA(0, cmd, 0, 0, TRUE, 0, 0, 0, &si, &pi)) { printf("spawn failed %lu\n", GetLastError()); return 1; }
        pump(5000); TerminateProcess(pi.hProcess, 1); pump(4000);
        for (int i = 0; i < 50; i++) { HWND w = make(); AddClipboardFormatListener(w); DestroyWindow(w); }
        for (int i = 0; i < 50; i++) DestroyWindow(make());
        HWND probe = make(); if (!AddClipboardFormatListener(probe)) { printf("FAIL: round %d, cleanup broke our window station (%lu)\n", round, GetLastError()); return 1; }
        DestroyWindow(probe);
        printf("round %d survived\n", round); fflush(stdout);
    }
    DestroyWindow(keep); puts("PASS"); return 0;
}
