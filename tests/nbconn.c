/* nonblocking connect + select + getsockname/getpeername + send/recv: nbconn.exe host port */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv)
{
    WSADATA w; WSAStartup(MAKEWORD(2,2), &w);
    const char *h = argc > 1 ? argv[1] : "127.0.0.1", *port = argc > 2 ? argv[2] : "8001";
    struct addrinfo hints = {0}, *r = 0; hints.ai_socktype = SOCK_STREAM; hints.ai_family = AF_INET;
    if (getaddrinfo(h, port, &hints, &r)) { printf("gai fail %d\n", WSAGetLastError()); return 1; }
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0); u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    int c = connect(s, r->ai_addr, r->ai_addrlen); printf("connect=%d wsa=%d\n", c, WSAGetLastError());
    fd_set wf, ef; FD_ZERO(&wf); FD_ZERO(&ef); FD_SET(s, &wf); FD_SET(s, &ef); struct timeval tv = {10, 0};
    int n = select(0, 0, &wf, &ef, &tv); printf("select=%d w=%d e=%d\n", n, FD_ISSET(s, &wf), FD_ISSET(s, &ef));
    int err = -1, el = sizeof err; getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el); printf("SO_ERROR=%d\n", err);
    struct sockaddr_in a; int al = sizeof a;
    int g = getsockname(s, (struct sockaddr *)&a, &al); printf("getsockname=%d wsa=%d fam=%d %s:%d len=%d\n", g, WSAGetLastError(), a.sin_family, inet_ntoa(a.sin_addr), ntohs(a.sin_port), al);
    memset(&a, 0, sizeof a); al = sizeof a;
    g = getpeername(s, (struct sockaddr *)&a, &al); printf("getpeername=%d wsa=%d fam=%d %s:%d len=%d\n", g, WSAGetLastError(), a.sin_family, inet_ntoa(a.sin_addr), ntohs(a.sin_port), al);
    char req[256]; snprintf(req, sizeof req, "GET / HTTP/1.0\r\nHost: %s\r\n\r\n", h);
    int sn = send(s, req, strlen(req), 0); printf("send=%d wsa=%d\n", sn, WSAGetLastError());
    char buf[512]; int tot = 0;
    for (int i = 0; i < 100; i++) {
        int rn = recv(s, buf, sizeof buf - 1, 0);
        if (rn > 0) { if (!tot) { buf[rn] = 0; printf("first: %.40s\n", buf); } tot += rn; continue; }
        if (rn == 0) break;
        int e = WSAGetLastError(); if (e != WSAEWOULDBLOCK) { printf("recv err %d\n", e); break; }
        fd_set rf; FD_ZERO(&rf); FD_SET(s, &rf); struct timeval t2 = {5, 0}; select(0, &rf, 0, 0, &t2);
    }
    printf("recv total=%d\n", tot); closesocket(s); return 0;
}
