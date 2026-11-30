/* dnsprobe.exe <result file> - name lookup. Expects tests/dns_server.py's names: neko.test is 10.11.12.13, any other .test name does
   not exist. localhost must be answered without asking a server. Build and run: tests/dns_run.sh */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <string.h>
static FILE *out; static int bad;
/* the first IPv4 address of name as text, or "error N" */
static const char *look(const char *name)
{
    static char text[64];
    struct addrinfo hint = {0}, *res = 0; hint.ai_family = AF_INET;
    int e = getaddrinfo(name, NULL, &hint, &res);
    if (e || !res) snprintf(text, sizeof text, "error %d", e);
    else { unsigned char *p = (unsigned char *)&((struct sockaddr_in *)res->ai_addr)->sin_addr; snprintf(text, sizeof text, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]); freeaddrinfo(res); }
    return text;
}
static void want(const char *what, const char *got, int ok) { fprintf(out, "%s %s%s%s\n", what, ok ? "ok" : "FAILED (", ok ? "" : got, ok ? "" : ")"); fflush(out); if (!ok) bad = 1; }
int main(int argc, char **argv)
{
    if (argc != 2 || !(out = fopen(argv[1], "w"))) return 2;
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    const char *g;
    g = look("localhost");   want("localhost", g, !strcmp(g, "127.0.0.1"));
    g = look("LocalHost");   want("localhost-any-case", g, !strcmp(g, "127.0.0.1"));
    g = look("neko.test");   want("name-from-the-dns-server", g, !strcmp(g, "10.11.12.13"));
    g = look("nosuch.test"); want("unknown-name-fails", g, !strncmp(g, "error ", 6) && strcmp(g, "error 0"));
    g = look("192.0.2.7");   want("numeric-address", g, !strcmp(g, "192.0.2.7"));
    char host[256] = ""; gethostname(host, sizeof host);
    g = look(host);          want("own-host-name", g, strncmp(g, "error ", 6) != 0);
    fprintf(out, "%s\n", bad ? "DNSPROBE FAIL" : "DNSPROBE OK"); fclose(out);
    return bad;
}
