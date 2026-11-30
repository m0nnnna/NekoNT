/* disk I/O benchmark, same loops for Windows (mingw, run under ntlayer) and native Linux (gcc). Page-cached file: measures call overhead and
   contention, not the disk. Synchronous handles. usage: iobench <dir> [seconds-per-case] [size write rand threadcase(0..2)] : the last four run just that case (for profiling) */
#ifdef _WIN32
#include <windows.h>
typedef HANDLE F; typedef HANDLE T;
static double now(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart; }
static F opn(const char *p) { return CreateFileA(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS, 0, 0); }
static void cls(F f) { CloseHandle(f); }
static int seq(F f, int wr, void *b, unsigned n) { DWORD d = 0; if (wr) WriteFile(f, b, n, &d, 0); else ReadFile(f, b, n, &d, 0); return d == n; }
static int at(F f, int wr, void *b, unsigned n, unsigned long long o) { DWORD d = 0; OVERLAPPED v = {0}; v.Offset = (DWORD)o; v.OffsetHigh = (DWORD)(o >> 32); if (wr) WriteFile(f, b, n, &d, &v); else ReadFile(f, b, n, &d, &v); return d == n; }
static void rew(F f) { SetFilePointer(f, 0, 0, FILE_BEGIN); }
#define TFN static DWORD WINAPI
static T spawn(DWORD (WINAPI *fn)(void *), void *a) { return CreateThread(0, 0, fn, a, 0, 0); }
static void join(T t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
static void del(const char *p) { DeleteFileA(p); }
#else
#define _GNU_SOURCE
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
typedef int F; typedef pthread_t T;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static F opn(const char *p) { return open(p, O_RDWR | O_CREAT, 0644); }
static void cls(F f) { close(f); }
static int seq(F f, int wr, void *b, unsigned n) { return (wr ? write(f, b, n) : read(f, b, n)) == (long)n; }
static int at(F f, int wr, void *b, unsigned n, unsigned long long o) { return (wr ? pwrite(f, b, n, o) : pread(f, b, n, o)) == (long)n; }
static void rew(F f) { lseek(f, 0, SEEK_SET); }
#define TFN static void *
static T spawn(void *(*fn)(void *), void *a) { pthread_t t; pthread_create(&t, 0, fn, a); return t; }
static void join(T t) { pthread_join(t, 0); }
static void del(const char *p) { unlink(p); }
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FSIZE (64u << 20)
#define NB 4096
struct job { char path[300]; unsigned sz; int wr, rnd; double secs, took; unsigned long long ops, bad, hist[NB]; double worst; };
static int bucket(double us) { int i = 0; double v = 0.1; while (us > v && i < NB - 1) { v *= 1.05; i++; if (i > 400) break; } return i; }
TFN work(void *a)
{
    struct job *j = a; F f = opn(j->path); char *b = malloc(j->sz); memset(b, 7, j->sz); unsigned long long x = 88172645463325252ull ^ (size_t)j, nblk = FSIZE / j->sz, i = 0;
    double t0 = now(), t = t0;
    while (t - t0 < j->secs) {
        int ok;
        if (j->rnd) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; ok = at(f, j->wr, b, j->sz, (x % nblk) * j->sz); }
        else { if (i == nblk) { rew(f); i = 0; } ok = seq(f, j->wr, b, j->sz); i++; }
        double u = now(), us = (u - t) * 1e6; t = u; j->ops++; j->bad += !ok; j->hist[bucket(us)]++; if (us > j->worst) j->worst = us;
    }
    j->took = t - t0; cls(f); free(b); return 0;
}
int main(int argc, char **argv)
{
    const char *dir = argv[1]; double secs = argc > 2 ? atof(argv[2]) : 1.0; char p[4][300]; static struct job j[4];
    char *fill = malloc(1 << 20); memset(fill, 3, 1 << 20);
    for (int k = 0; k < 4; k++) { snprintf(p[k], sizeof p[k], "%s/iobench%d.bin", dir, k); F f = opn(p[k]); for (unsigned o = 0; o < FSIZE; o += 1 << 20) at(f, 1, fill, 1 << 20, o); cls(f); }
    static const unsigned sizes[] = { 512, 4096, 65536, 4u << 20 };
    static const struct { const char *name; int n, own; } th[] = { { "1", 1, 0 }, { "4same", 4, 0 }, { "4own", 4, 1 } };
    for (int s = 0; s < 4; s++) for (int wr = 0; wr < 2; wr++) for (int rnd = 0; rnd < 2; rnd++) for (int c = 0; c < 3; c++) {
        if (argc > 6 && ((unsigned)atoi(argv[3]) != sizes[s] || atoi(argv[4]) != wr || atoi(argv[5]) != rnd || atoi(argv[6]) != c)) continue;
        T t[4]; memset(j, 0, sizeof j);
        for (int k = 0; k < th[c].n; k++) { strcpy(j[k].path, p[th[c].own ? k : 0]); j[k].sz = sizes[s]; j[k].wr = wr; j[k].rnd = rnd; j[k].secs = secs; t[k] = spawn(work, &j[k]); }
        for (int k = 0; k < th[c].n; k++) join(t[k]);
        unsigned long long ops = 0, bad = 0, h[NB] = {0}, acc = 0; double rate = 0, worst = 0;
        for (int k = 0; k < th[c].n; k++) { ops += j[k].ops; bad += j[k].bad; rate += j[k].ops / j[k].took; if (j[k].worst > worst) worst = j[k].worst; for (int i = 0; i < NB; i++) h[i] += j[k].hist[i]; }
        double v = 0.1, p999 = 0; for (int i = 0; i < NB; i++) { acc += h[i]; if (acc >= ops - ops / 1000) { p999 = v; break; } v *= 1.05; }
        printf("R %u %s %s %s %.0f %.1f %.1f %llu\n", sizes[s], wr ? "write" : "read", rnd ? "rand" : "seq", th[c].name, rate, p999, worst, bad); fflush(stdout);
    }
    for (int k = 0; k < 4; k++) del(p[k]);
    return 0;
}
