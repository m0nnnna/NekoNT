/* WSAEventSelect nonblocking connect (the pattern Wow.exe uses): wsaev.exe host port [msg]
   connect -> wait for FD_CONNECT via WSAEnumNetworkEvents; with msg: send it, wait FD_READ, print the reply. Without msg nothing is sent. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <string.h>
static int pr(SOCKET s, WSAEVENT e, const char *what)
{
    WSANETWORKEVENTS ne = {0}; DWORD w = WaitForSingleObject(e, 10000);
    int r = WSAEnumNetworkEvents(s, e, &ne);
    printf("%s: wait=%lu enum=%d wsa=%d events=%#lx connect_err=%d read_err=%d close_err=%d\n", what, w, r, r ? WSAGetLastError() : 0,
           r ? 0 : ne.lNetworkEvents, ne.iErrorCode[FD_CONNECT_BIT], ne.iErrorCode[FD_READ_BIT], ne.iErrorCode[FD_CLOSE_BIT]); fflush(stdout);
    return r ? -1 : (int)ne.lNetworkEvents;
}
int main(int argc, char **argv)
{
    WSADATA w; WSAStartup(MAKEWORD(2,2), &w);
    const char *h = argc > 1 ? argv[1] : "127.0.0.1", *port = argc > 2 ? argv[2] : "8765", *msg = argc > 3 ? argv[3] : NULL;
    struct addrinfo hints = {0}, *ai = 0; hints.ai_socktype = SOCK_STREAM; hints.ai_family = AF_INET;
    if (getaddrinfo(h, port, &hints, &ai)) { printf("gai fail %d\n", WSAGetLastError()); return 1; }
    printf("resolved %s\n", inet_ntoa(((struct sockaddr_in *)ai->ai_addr)->sin_addr));
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0); WSAEVENT e = WSACreateEvent();
    int r = WSAEventSelect(s, e, FD_CONNECT | FD_READ | FD_WRITE | FD_CLOSE); printf("eventselect=%d\n", r);
    r = connect(s, ai->ai_addr, (int)ai->ai_addrlen); printf("connect=%d wsa=%d\n", r, WSAGetLastError());
    int ev = 0;
    for (int i = 0; i < 3 && !(ev & FD_CONNECT); i++) { int g = pr(s, e, "connect-wait"); if (g < 0) break; ev |= g; }
    printf("FD_CONNECT %s\n", (ev & FD_CONNECT) ? "seen" : "MISSING");
    if (msg) {
        r = send(s, msg, (int)strlen(msg), 0); printf("send=%d wsa=%d\n", r, r < 0 ? WSAGetLastError() : 0);
        for (int i = 0; i < 3; i++) { int g = pr(s, e, "read-wait"); if (g < 0) break;
            if (g & FD_READ) { char b[128] = {0}; r = recv(s, b, sizeof b - 1, 0); printf("recv=%d '%s'\n", r, b); break; } }
    }
    closesocket(s); WSACloseEvent(e); puts("done"); return 0;
}
