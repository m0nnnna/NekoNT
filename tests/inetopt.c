/* WinINet accepts the timeout options MSAL sets on every request handle:
 * receive, connect, send and listen (11). A failure here is fatal to MSAL. */
#include <windows.h>
#include <wininet.h>
#include <stdio.h>

int wmain(int argc, wchar_t **argv)
{
    FILE *o = argc > 1 ? _wfopen(argv[1], L"w") : stdout;
    static const DWORD opts[] = { INTERNET_OPTION_RECEIVE_TIMEOUT, INTERNET_OPTION_CONNECT_TIMEOUT,
                                  INTERNET_OPTION_SEND_TIMEOUT, INTERNET_OPTION_LISTEN_TIMEOUT };
    HINTERNET s, c, r, h[3];
    DWORD ms = 30000, i, j;
    int bad = 0;

    if (!o) return 1;
    s = InternetOpenW(L"inetopt", INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    c = s ? InternetConnectW(s, L"localhost", INTERNET_DEFAULT_HTTPS_PORT, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0) : NULL;
    r = c ? HttpOpenRequestW(c, L"POST", L"/x", NULL, NULL, NULL, INTERNET_FLAG_SECURE | INTERNET_FLAG_NO_COOKIES, 0) : NULL;
    if (!r) { fprintf(o, "FAIL open: %lu\n", GetLastError()); return 1; }
    h[0] = s; h[1] = c; h[2] = r;
    for (j = 0; j < 3; j++)
        for (i = 0; i < ARRAYSIZE(opts); i++)
            if (!InternetSetOptionW(h[j], opts[i], &ms, sizeof(ms))) {
                fprintf(o, "FAIL handle %lu option %lu: %lu\n", j, opts[i], GetLastError()); bad = 1;
            }
    /* a wrong size is still an error */
    if (InternetSetOptionW(r, INTERNET_OPTION_LISTEN_TIMEOUT, &ms, 2)) { fprintf(o, "FAIL short buffer accepted\n"); bad = 1; }
    InternetCloseHandle(r); InternetCloseHandle(c); InternetCloseHandle(s);
    if (!bad) fprintf(o, "INETOPT OK\n");
    fclose(o);
    return bad;
}
