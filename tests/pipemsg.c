/* pipemsg: a PIPE_TYPE_MESSAGE named pipe keeps each WriteFile as one message. Two writes queued before a read must come back as two
   reads, and a message larger than the read buffer must come back in pieces, every piece but the last failing with ERROR_MORE_DATA.
   Teams' calling engine (SlimCore) sends JSON messages this way, back to back: merged into one read, Teams could not parse them and lost
   the engine's "media initialized" event, so its Settings > Devices page stayed empty. Checked in-process, overlapped, and across
   processes (the child connects by name). See tests/pipemsg_run.sh. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
static const char *name = "\\\\.\\pipe\\nekont-pipemsg";
static int fail;
static void expect(HANDLE h, const char *want, DWORD bufsz, DWORD werr, const char *what)
{
    char buf[512] = {0}; DWORD n = 0; BOOL ok = ReadFile(h, buf, bufsz, &n, NULL); DWORD e = ok ? 0 : GetLastError();
    size_t wl = strlen(want);
    if (n == wl && !memcmp(buf, want, wl) && e == werr) printf("PASS %s\n", what);
    else { printf("FAIL %s: got %lu bytes '%.*s' err %lu, want '%s' err %lu\n", what, n, (int)n, buf, e, want, werr); fail = 1; }
}
static int child(void)
{
    HANDLE c = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (c == INVALID_HANDLE_VALUE) { printf("child open failed %lu\n", GetLastError()); return 1; }
    DWORD k; WriteFile(c, "alpha", 5, &k, NULL); WriteFile(c, "beta", 4, &k, NULL); WriteFile(c, "0123456789", 10, &k, NULL);
    char b[8]; ReadFile(c, b, sizeof b, &k, NULL);   /* wait for the parent's "done" before closing */
    CloseHandle(c); return 0;
}
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) return child();
    DWORD k;
    /* 1: same process */
    HANDLE s = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 4, 4096, 4096, 0, NULL);
    HANDLE c = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (s == INVALID_HANDLE_VALUE || c == INVALID_HANDLE_VALUE) { printf("FAIL pipe setup %lu\n", GetLastError()); return 1; }
    { DWORD m = PIPE_READMODE_MESSAGE; SetNamedPipeHandleState(c, &m, NULL, NULL); }
    WriteFile(c, "one", 3, &k, NULL); WriteFile(c, "two", 3, &k, NULL);
    expect(s, "one", 64, 0, "first of two queued messages read alone");
    expect(s, "two", 64, 0, "second queued message read alone");
    WriteFile(s, "0123456789", 10, &k, NULL);
    expect(c, "0123", 4, ERROR_MORE_DATA, "large message, first piece: ERROR_MORE_DATA");
    { DWORD avail = 0, left = 0; PeekNamedPipe(c, NULL, 0, NULL, &avail, &left);
      if (avail == 6) printf("PASS PeekNamedPipe counts the rest of the message\n"); else { printf("FAIL PeekNamedPipe after a piece: %lu bytes\n", avail); fail = 1; } }
    expect(c, "4567", 4, ERROR_MORE_DATA, "large message, second piece");
    expect(c, "89", 4, 0, "large message, last piece");
    WriteFile(c, "after", 5, &k, NULL);
    expect(s, "after", 64, 0, "next message after pieces");
    CloseHandle(c); CloseHandle(s);
    /* 2: overlapped read of two queued messages */
    s = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 4, 4096, 4096, 0, NULL);
    c = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    { OVERLAPPED o = {0}; char buf[64] = {0}; o.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
      ReadFile(s, buf, sizeof buf, NULL, &o);   /* pending: nothing written yet */
      WriteFile(c, "x1", 2, &k, NULL); WriteFile(c, "y22", 3, &k, NULL);
      DWORD n = 0; GetOverlappedResult(s, &o, &n, TRUE);
      if (n == 2 && !memcmp(buf, "x1", 2)) printf("PASS overlapped read gets one message\n"); else { printf("FAIL overlapped read: %lu bytes '%.*s'\n", n, (int)n, buf); fail = 1; }
      ResetEvent(o.hEvent); memset(buf, 0, sizeof buf); n = 0;
      if (!ReadFile(s, buf, sizeof buf, NULL, &o) && GetLastError() != ERROR_IO_PENDING) printf("overlapped read 2 err %lu\n", GetLastError());
      GetOverlappedResult(s, &o, &n, TRUE);
      if (n == 3 && !memcmp(buf, "y22", 3)) printf("PASS overlapped read gets the next message\n"); else { printf("FAIL overlapped read 2: %lu bytes '%.*s'\n", n, (int)n, buf); fail = 1; } }
    CloseHandle(c); CloseHandle(s);
    /* 3: across processes */
    s = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 4, 4096, 4096, 0, NULL);
    char cmd[MAX_PATH + 16]; GetModuleFileNameA(NULL, cmd, MAX_PATH); strcat(cmd, " child");
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("FAIL CreateProcess %lu\n", GetLastError()); return 1; }
    if (!ConnectNamedPipe(s, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) printf("connect err %lu\n", GetLastError());
    Sleep(300);   /* let all three messages queue up */
    expect(s, "alpha", 64, 0, "cross-process: first message alone");
    expect(s, "beta", 64, 0, "cross-process: second message alone");
    expect(s, "012345", 6, ERROR_MORE_DATA, "cross-process: large message, first piece");
    expect(s, "6789", 64, 0, "cross-process: large message, rest");
    WriteFile(s, "done", 4, &k, NULL); WaitForSingleObject(pi.hProcess, 5000); CloseHandle(s);
    printf(fail ? "SUMMARY FAIL\n" : "SUMMARY OK\n"); return fail;
}
