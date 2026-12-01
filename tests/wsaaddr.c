/* wsaaddr.exe <result file> - the behavior third_party/libernt-patches/0002 fixes: WSAStringToAddress("127.0.0.1:1120") returns the
   address and port in network byte order. Needs the patched msafd.dll. Build and run: tests/net_run.sh --patched */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    FILE *out; if (argc != 2 || !(out = fopen(argv[1], "w"))) return 2;
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    struct sockaddr_in a = {0}; int n = sizeof a; char s[] = "127.0.0.1:1120";
    if (WSAStringToAddressA(s, AF_INET, 0, (struct sockaddr *)&a, &n)) { fprintf(out, "error %d\n", WSAGetLastError()); fclose(out); return 2; }
    unsigned char *ip = (unsigned char *)&a.sin_addr, *pt = (unsigned char *)&a.sin_port;
    int ok = ip[0] == 127 && ip[1] == 0 && ip[2] == 0 && ip[3] == 1 && (pt[0] << 8 | pt[1]) == 1120;
    fprintf(out, "address %u.%u.%u.%u port %u %s\n", ip[0], ip[1], ip[2], ip[3], pt[0] << 8 | pt[1], ok ? "CORRECT" : "WRONG");
    fclose(out); return !ok;
}
