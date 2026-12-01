/* A named pipe whose only server handle moves to a child: the creator passes the handle in an explicit handle list, closes its own
 * copy, and then opens the pipe by name as a client. The name must live as long as the child holds the handle. Chromium's crash
 * reporter starts its handler this way and then registers with it through the pipe.
 * usage: pipeinherit.exe <result file>          (it runs itself again as the child) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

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

int wmain(int argc, wchar_t **argv)
{
    WCHAR name[80], self[MAX_PATH], cmd[MAX_PATH + 80];
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    STARTUPINFOEXW si = { { sizeof(si) } };
    PROCESS_INFORMATION pi;
    SIZE_T size = 0;
    HANDLE server, client;
    DWORD n, code = 999, err = 0;
    char buf[16] = { 0 };
    BOOL ok;

    if (argc == 3 && !wcscmp(argv[1], L"child"))
    {
        HANDLE h = (HANDLE)(ULONG_PTR)wcstoul(argv[2], NULL, 10);
        if (!ConnectNamedPipe(h, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) return 1;
        if (!ReadFile(h, buf, 5, &n, NULL) || n != 5 || memcmp(buf, "hello", 5)) return 2;
        if (!WriteFile(h, "ok", 2, &n, NULL) || n != 2) return 3;
        if (!ReadFile(h, buf, 4, &n, NULL) || n != 4 || memcmp(buf, "ping", 4)) return 4;   /* the parent's TransactNamedPipe */
        if (!WriteFile(h, "pong", 4, &n, NULL) || n != 4) return 5;
        FlushFileBuffers(h);
        return 0;
    }
    if (argc < 2 || !(out = _wfopen(argv[1], L"w")))
        return 2;

    swprintf(name, ARRAYSIZE(name), L"\\\\.\\pipe\\nekont_pipeinherit_%lu", GetCurrentProcessId());
    server = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                              1, 512, 512, 0, &sa);
    check(server != INVALID_HANDLE_VALUE, "CreateNamedPipe", GetLastError());
    if (server == INVALID_HANDLE_VALUE) goto done;

    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    si.lpAttributeList = malloc(size);
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &server, sizeof(server), NULL, NULL);
    GetModuleFileNameW(NULL, self, MAX_PATH);
    swprintf(cmd, ARRAYSIZE(cmd), L"\"%s\" child %lu", self, (unsigned long)(ULONG_PTR)server);
    ok = CreateProcessW(self, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi);
    check(ok, "CreateProcess with the pipe in the handle list", ok ? 0 : GetLastError());
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    if (!ok) goto done;

    CloseHandle(server);   /* the child holds the only server handle now */

    client = INVALID_HANDLE_VALUE;
    for (n = 0; n < 50 && client == INVALID_HANDLE_VALUE; n++)
    {
        client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (client == INVALID_HANDLE_VALUE)
        {
            err = GetLastError();
            if (err == ERROR_PIPE_BUSY) WaitNamedPipeW(name, 200); else Sleep(100);
        }
    }
    check(client != INVALID_HANDLE_VALUE, "open the pipe by name after the creator closed its handle", err);
    if (client != INVALID_HANDLE_VALUE)
    {
        ok = WriteFile(client, "hello", 5, &n, NULL);
        check(ok && n == 5, "write to the child", GetLastError());
        ok = ReadFile(client, buf, 2, &n, NULL);
        check(ok && n == 2 && !memcmp(buf, "ok", 2), "read the child's reply", GetLastError());
        memset(buf, 0, sizeof buf);
        ok = TransactNamedPipe(client, "ping", 4, buf, 4, &n, NULL);   /* one call: write the request, read the reply */
        check(ok && n == 4 && !memcmp(buf, "pong", 4), "TransactNamedPipe request and reply", ok ? n : GetLastError());
        CloseHandle(client);
    }
    WaitForSingleObject(pi.hProcess, 10000);
    GetExitCodeProcess(pi.hProcess, &code);
    check(code == 0, "child exit code", code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

done:
    fprintf(out, "%d checks, %d failed\n%s\n", checks, failed, failed ? "PIPEINHERIT FAIL" : "PIPEINHERIT OK");
    fclose(out);
    return failed != 0;
}
