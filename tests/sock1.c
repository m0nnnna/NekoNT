#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    WSADATA w; int r = WSAStartup(MAKEWORD(2,2), &w); printf("WSAStartup=%d\n", r); fflush(stdout);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); printf("socket=%u err=%d\n", (unsigned)s, WSAGetLastError()); fflush(stdout);
    if (s == INVALID_SOCKET) return 1;
    struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_port = htons(argc > 1 ? atoi(argv[1]) : 8765); a.sin_addr.s_addr = inet_addr("127.0.0.1");
    r = connect(s, (struct sockaddr *)&a, sizeof a); printf("connect=%d err=%d\n", r, WSAGetLastError()); fflush(stdout);
    struct sockaddr_in l; int ll = sizeof l; r = getsockname(s, (struct sockaddr *)&l, &ll); printf("getsockname=%d port=%u\n", r, ntohs(l.sin_port));
    r = send(s, "hello", 5, 0); printf("send=%d\n", r); fflush(stdout);
    fd_set rf; FD_ZERO(&rf); FD_SET(s, &rf); struct timeval tv = {5, 0}; r = select(0, &rf, 0, 0, &tv); printf("select=%d\n", r); fflush(stdout);
    char b[64] = {0}; r = recv(s, b, sizeof b - 1, 0); printf("recv=%d '%s'\n", r, b); fflush(stdout);
    u_long nb = 1; r = ioctlsocket(s, FIONBIO, &nb); printf("fionbio=%d\n", r);
    r = recv(s, b, 10, 0); printf("recv-nb=%d err=%d\n", r, WSAGetLastError()); fflush(stdout);
    r = recv(s, b, 10, 0); 
    closesocket(s);
    struct addrinfo *ai = 0, hint = {0}; hint.ai_family = AF_INET; hint.ai_flags = AI_NUMERICHOST;
    r = getaddrinfo("127.0.0.1", "80", &hint, &ai); printf("getaddrinfo=%d\n", r);
    WSACleanup(); puts("done"); return 0;
}
