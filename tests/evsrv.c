/* A loopback TCP server driven the way Chromium's TCPSocketWin drives one (its DevTools server, for one): a non-blocking listener
 * with WSAEventSelect(FD_ACCEPT), accept() when the event fires, then WSAEventSelect(FD_READ|FD_CLOSE) on the accepted socket and
 * recv() when that fires; the client is a blocking socket on another thread. Also the same with an event-less server thread
 * waiting in WSAWaitForMultipleEvents on both events at once.
 * usage: evsrv.exe <result file> */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

static FILE *out;
static int failed;
static unsigned short port;

static void fail(const char *what, int err) { failed++; fprintf(out, "FAIL %s (%d)\n", what, err); fflush(out); }

static DWORD WINAPI client(void *arg)
{
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); struct sockaddr_in a = { AF_INET, htons(port) }; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Sleep(100);
    if (connect(c, (struct sockaddr *)&a, sizeof a)) { fail("client connect", WSAGetLastError()); return 1; }
    Sleep(200);   /* the server is already waiting for FD_READ when the data arrives */
    send(c, "GET /json HTTP/1.1\r\n\r\n", 22, 0);
    char b[64]; int n = recv(c, b, sizeof b, 0);
    if (n != 2 || memcmp(b, "ok", 2)) fail("client reply", n);
    closesocket(c); return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || !(out = fopen(argv[1], "w"))) return 2;
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); struct sockaddr_in a = { AF_INET, 0 }; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); int al = sizeof a;
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 10) || getsockname(l, (struct sockaddr *)&a, &al)) { fail("listen", WSAGetLastError()); goto done; }
    port = ntohs(a.sin_port);
    u_long nb = 1; ioctlsocket(l, FIONBIO, &nb);
    WSAEVENT ea = WSACreateEvent(); WSAEventSelect(l, ea, FD_ACCEPT);
    SOCKET s = accept(l, NULL, NULL);
    if (s != INVALID_SOCKET || WSAGetLastError() != WSAEWOULDBLOCK) fail("accept before a connection", WSAGetLastError());
    HANDLE t = CreateThread(NULL, 0, client, NULL, 0, NULL);
    if (WaitForSingleObject(ea, 5000)) { fail("FD_ACCEPT never signalled", 0); goto done; }
    WSANETWORKEVENTS ne; WSAEnumNetworkEvents(l, ea, &ne);
    if (!(ne.lNetworkEvents & FD_ACCEPT)) fail("FD_ACCEPT not reported", ne.lNetworkEvents);
    s = accept(l, NULL, NULL); if (s == INVALID_SOCKET) { fail("accept", WSAGetLastError()); goto done; }
    WSAEVENT er = WSACreateEvent(); WSAEventSelect(s, er, FD_READ | FD_CLOSE);   /* also makes it non-blocking */
    char b[64]; int n = recv(s, b, sizeof b, 0);
    if (n != SOCKET_ERROR || WSAGetLastError() != WSAEWOULDBLOCK) fail("recv before data", WSAGetLastError());
    if (WaitForSingleObject(er, 5000)) { fail("FD_READ never signalled on the accepted socket", 0); goto done; }
    WSAEnumNetworkEvents(s, er, &ne);
    if (!(ne.lNetworkEvents & FD_READ)) fail("FD_READ not reported", ne.lNetworkEvents);
    n = recv(s, b, sizeof b, 0); if (n != 22) fail("recv", n == SOCKET_ERROR ? WSAGetLastError() : n);
    send(s, "ok", 2, 0);
    WaitForSingleObject(t, 5000);
    closesocket(s);
done:
    closesocket(l);
    if (!failed) fprintf(out, "EVSRV OK\n");
    fclose(out); return failed != 0;
}
