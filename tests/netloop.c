/* netloop.exe <result file> - what a program needs from networking, using only loopback: a TCP connection to its own listener with
   data both ways, a UDP datagram to itself, the protocol and service names, and the TCP table (iphlpapi) listing its listener.
   Build and run: tests/net_run.sh */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
static FILE *out; static int bad;
static void step(const char *what, int ok) { fprintf(out, "%s %s%s", what, ok ? "ok" : "FAILED", ok ? "\n" : ""); if (!ok) { fprintf(out, " (error %d)\n", WSAGetLastError()); bad = 1; } fflush(out); }
int main(int argc, char **argv)
{
    if (argc != 2 || !(out = fopen(argv[1], "w"))) return 2;
    WSADATA w; step("startup", !WSAStartup(MAKEWORD(2, 2), &w));
    struct sockaddr_in a = {0}; int n = sizeof a; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7f000001);
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); step("tcp-socket", l != INVALID_SOCKET);
    step("tcp-bind", !bad && !bind(l, (void *)&a, n)); step("tcp-listen", !bad && !listen(l, 1)); step("getsockname", !bad && !getsockname(l, (void *)&a, &n));
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); step("tcp-connect", !bad && !connect(c, (void *)&a, n));
    SOCKET s = bad ? INVALID_SOCKET : accept(l, 0, 0); char b[8] = {0};
    step("tcp-data", !bad && send(c, "ping", 4, 0) == 4 && recv(s, b, 4, 0) == 4 && !memcmp(b, "ping", 4) && send(s, "pong", 4, 0) == 4 && recv(c, b, 4, 0) == 4 && !memcmp(b, "pong", 4));
    DWORD size = 0; int listed = 0;
    if (GetTcpTable(NULL, &size, FALSE) == ERROR_INSUFFICIENT_BUFFER) {
        MIB_TCPTABLE *t = malloc(size * 2); size *= 2;
        if (GetTcpTable(t, &size, FALSE) == NO_ERROR) for (DWORD i = 0; i < t->dwNumEntries; i++) if (t->table[i].dwLocalPort == a.sin_port) listed = 1;
    }
    step("tcp-table", listed);
    struct sockaddr_in u = {0}; int un = sizeof u; u.sin_family = AF_INET; u.sin_addr.s_addr = htonl(0x7f000001);
    SOCKET d = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    step("udp", d != INVALID_SOCKET && !bind(d, (void *)&u, un) && !getsockname(d, (void *)&u, &un) && sendto(d, "udp!", 4, 0, (void *)&u, un) == 4 && recv(d, b, 4, 0) == 4 && !memcmp(b, "udp!", 4));
    /* the databases in system32\drivers\etc, whose folder ws2_32 reads from the registry */
    struct protoent *pe = getprotobyname("udp"); step("protocol-by-name", pe && pe->p_proto == 17);
    struct servent *se = getservbyname("http", "tcp"); step("service-by-name", se && ntohs(se->s_port) == 80);
    fprintf(out, "%s\n", bad ? "NETLOOP FAIL" : "NETLOOP OK"); fclose(out);
    return bad;
}
