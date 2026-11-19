#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    WSADATA w; WSAStartup(MAKEWORD(2,2), &w);
    const char *h = argc > 1 ? argv[1] : "example.com";
    struct addrinfo hints = {0}, *r = 0; hints.ai_socktype = SOCK_STREAM;
    int e = getaddrinfo(h, "80", &hints, &r); printf("getaddrinfo(%s) = %d (wsa %d)\n", h, e, WSAGetLastError());
    for (struct addrinfo *a = r; a; a = a->ai_next) { char b[64]; DWORD n = sizeof b; WSAAddressToStringA(a->ai_addr, a->ai_addrlen, 0, b, &n); printf("  %s\n", b); }
    return 0;
}
