/* connto: a connect to an unreachable host must give up at the caller's timeout, not at the host's SYN timeout (~127 s on Linux).
   connto.exe host port ms [sel|inet]   (use a blackhole such as 192.0.2.1 80)
   sel : nonblocking connect + select(write) with TIMEVAL {0, ms*1000} (wininet's create_connect_socket form) + closesocket
   inet: wininet InternetOpenUrl with INTERNET_OPTION_CONNECT_TIMEOUT = ms
   The work runs on a second thread while the main thread polls with Sleep(1), as a game waiting for its network thread at exit does.
   Windows: sel gives select=0 after ~ms. inet fails with 12029: LiberNT wininet connects in blocking mode (its timeout is not applied), so
   the bound is the TCP SYN give-up time, 21 s on Windows (127 s on a Linux host without afd.inc's TCP_USER_TIMEOUT). PASS = ms+2 s for sel,
   23 s for inet. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wininet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static const char *host, *port, *mode; static DWORD ms;
static DWORD WINAPI work(void *arg)
{
    (void)arg; DWORD t0 = GetTickCount();
    if (!strcmp(mode, "inet")) {
        HMODULE wi = LoadLibraryA("wininet.dll");   /* loaded at run time: the 32-bit SDK has no wininet import library */
        HINTERNET (WINAPI *pOpen)(LPCSTR, DWORD, LPCSTR, LPCSTR, DWORD) = (void *)GetProcAddress(wi, "InternetOpenA");
        BOOL (WINAPI *pSet)(HINTERNET, DWORD, LPVOID, DWORD) = (void *)GetProcAddress(wi, "InternetSetOptionA");
        HINTERNET (WINAPI *pUrl)(HINTERNET, LPCSTR, LPCSTR, DWORD, DWORD, DWORD_PTR) = (void *)GetProcAddress(wi, "InternetOpenUrlA");
        BOOL (WINAPI *pClose)(HINTERNET) = (void *)GetProcAddress(wi, "InternetCloseHandle");
        if (!pOpen || !pSet || !pUrl || !pClose) { printf("no wininet\n"); return 1; }
        HINTERNET hi = pOpen("connto", INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
        pSet(hi, INTERNET_OPTION_CONNECT_TIMEOUT, &ms, sizeof ms);
        char url[256]; snprintf(url, sizeof url, "http://%s:%s/", host, port);
        HINTERNET hu = pUrl(hi, url, NULL, 0, INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE, 0);
        printf("CONNTO inet open=%p err=%lu elapsed=%lu\n", (void *)hu, hu ? 0 : GetLastError(), GetTickCount() - t0); fflush(stdout);
        if (hu) pClose(hu);
        pClose(hi);
        return 0;
    }
    struct addrinfo hints = {0}, *r = 0; hints.ai_socktype = SOCK_STREAM; hints.ai_family = AF_INET;
    if (getaddrinfo(host, port, &hints, &r)) { printf("gai fail %d\n", WSAGetLastError()); return 1; }
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0); u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    int c = connect(s, r->ai_addr, r->ai_addrlen); printf("connect=%d wsa=%d\n", c, WSAGetLastError()); fflush(stdout);
    fd_set wf; FD_ZERO(&wf); FD_SET(s, &wf); TIMEVAL tv = {0, (long)(ms * 1000)};
    int n = select(s + 1, NULL, &wf, NULL, &tv);
    printf("CONNTO sel select=%d wsa=%d elapsed=%lu\n", n, n < 0 ? WSAGetLastError() : 0, GetTickCount() - t0); fflush(stdout);
    DWORD t1 = GetTickCount(); closesocket(s);
    printf("CONNTO sel closesocket elapsed=%lu\n", GetTickCount() - t1); fflush(stdout);
    return 0;
}
int main(int argc, char **argv)
{
    WSADATA w; WSAStartup(MAKEWORD(2,2), &w);
    host = argc > 1 ? argv[1] : "192.0.2.1"; port = argc > 2 ? argv[2] : "80"; ms = argc > 3 ? strtoul(argv[3], 0, 0) : 3000; mode = argc > 4 ? argv[4] : "sel";
    DWORD t0 = GetTickCount(), polls = 0;
    HANDLE t = CreateThread(NULL, 0, work, NULL, 0, NULL);
    while (WaitForSingleObject(t, 0) == WAIT_TIMEOUT) { Sleep(1); polls++; }
    printf("CONNTO done mode=%s total=%lu polls=%lu %s\n", mode, GetTickCount() - t0, polls, GetTickCount() - t0 < (strcmp(mode, "inet") ? ms + 2000 : 23000) ? "PASS" : "FAIL");
    return 0;
}
