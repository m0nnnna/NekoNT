/* pipeapc: ReadFileEx / WriteFileEx completion routines on an overlapped named pipe (Teams' native-module channels): a read that is
   pending when issued, a read whose data is already there, and a write, each must run its completion routine in the next alertable
   wait (SleepEx). See tests/pipeapc_run.sh. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
static int nr, nw; static DWORD lastn;
static VOID CALLBACK rdone(DWORD err, DWORD n, LPOVERLAPPED o) { nr++; lastn = n; (void)err; (void)o; }
static VOID CALLBACK wdone(DWORD err, DWORD n, LPOVERLAPPED o) { nw++; (void)err; (void)n; (void)o; }
int main(void)
{
    const char *name = "\\\\.\\pipe\\nekont-pipeapc"; int fail = 0; char buf[256]; OVERLAPPED ro, wo; DWORD k;
    HANDLE s = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 4096, 4096, 0, NULL);
    HANDLE c = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (s == INVALID_HANDLE_VALUE || c == INVALID_HANDLE_VALUE) { printf("FAIL pipe setup %lu\n", GetLastError()); return 1; }
    { DWORD m = PIPE_READMODE_MESSAGE; SetNamedPipeHandleState(c, &m, NULL, NULL); }
    /* 1: read pending when issued, data written afterwards */
    memset(&ro, 0, sizeof ro); ReadFileEx(c, buf, sizeof buf, &ro, rdone);
    memset(&wo, 0, sizeof wo); wo.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL); WriteFile(s, "hello", 5, NULL, &wo); GetOverlappedResult(s, &wo, &k, TRUE);
    for (k = 0; k < 50 && !nr; k++) SleepEx(20, TRUE);
    if (nr == 1 && lastn == 5) printf("PASS pending ReadFileEx ran its routine\n"); else { printf("FAIL pending ReadFileEx: %d calls, %lu bytes\n", nr, lastn); fail = 1; }
    /* 2: data already there */
    WriteFile(s, "second message", 14, NULL, &wo); GetOverlappedResult(s, &wo, &k, TRUE);
    memset(&ro, 0, sizeof ro); ReadFileEx(c, buf, sizeof buf, &ro, rdone);
    for (k = 0; k < 50 && nr < 2; k++) SleepEx(20, TRUE);
    if (nr == 2 && lastn == 14) printf("PASS immediate ReadFileEx ran its routine\n"); else { printf("FAIL immediate ReadFileEx: %d calls, %lu bytes\n", nr, lastn); fail = 1; }
    /* 3: WriteFileEx */
    memset(&wo, 0, sizeof wo); WriteFileEx(c, "reply", 5, &wo, wdone);
    for (k = 0; k < 50 && !nw; k++) SleepEx(20, TRUE);
    if (nw == 1) printf("PASS WriteFileEx ran its routine\n"); else { printf("FAIL WriteFileEx: %d calls\n", nw); fail = 1; }
    printf("SUMMARY %s\n", fail ? "FAIL" : "OK");
    return fail;
}
