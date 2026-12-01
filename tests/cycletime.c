/* QueryProcessCycleTime (NtQueryInformationProcess, ProcessCycleTime): Chromium's browser process asks for its own cycle count
 * through a real handle to itself and aborts when the call fails.
 * usage: cycletime.exe <result file> */
#include <windows.h>
#include <stdio.h>

static FILE *out;
static int checks, failed;

static void check(int ok, const char *what, unsigned long got)
{
    checks++;
    if (!ok)
    {
        failed++;
        fprintf(out, "FAIL %s (got %lu)\n", what, got);
    }
}

static ULONG64 burn(void)
{
    volatile ULONG64 x = 0;
    DWORD t = GetTickCount();
    while (GetTickCount() - t < 150) x += 1;
    return x;
}

int main(int argc, char **argv)
{
    ULONG64 a = 0, b = 0, c = 0;
    HANDLE self;
    BOOL ok;

    if (argc < 2 || !(out = fopen(argv[1], "w")))
        return 2;

    ok = QueryProcessCycleTime(GetCurrentProcess(), &a);
    check(ok, "pseudo handle: QueryProcessCycleTime", ok ? 0 : GetLastError());
    check(a > 0, "pseudo handle: some cycles used", (unsigned long)a);
    burn();
    ok = QueryProcessCycleTime(GetCurrentProcess(), &b);
    check(ok && b > a, "pseudo handle: grows while the process computes", (unsigned long)(b - a));

    self = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    check(self != NULL, "OpenProcess on ourselves", GetLastError());
    if (self)
    {
        ok = QueryProcessCycleTime(self, &c);
        check(ok, "real handle: QueryProcessCycleTime", ok ? 0 : GetLastError());
        check(ok && c >= b, "real handle: not behind the pseudo handle", (unsigned long)c);
        CloseHandle(self);
    }

    fprintf(out, "%d checks, %d failed\n%s\n", checks, failed, failed ? "CYCLETIME FAIL" : "CYCLETIME OK");
    fclose(out);
    return failed != 0;
}
