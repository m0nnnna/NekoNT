// cpubench.exe - how fast the same Windows code runs (ours; tools/wowbench/cpubench.py runs it under nekoNT and Proton-GE).
// usage: cpubench.exe <result-file>      one "name ns_per_op" line per kernel, best of 5; "info ..." lines describe the CPU state
// Build: x86_64-w64-mingw32-g++ -O2 -static -o cpubench.exe tests/cpubench.cpp
#ifdef __linux__
// Native Linux build (the reference side of tools/wowbench/cpubench.py): the same kernels over a thin shim of the few Windows calls used.
// g++ -O2 -pthread -o cpubench-linux tests/cpubench.cpp
#include <sys/mman.h>
#include <sched.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>
typedef unsigned long DWORD, DWORD_PTR; typedef long LONG; typedef void *HANDLE;
#define MEM_COMMIT 0
#define MEM_RESERVE 0
#define MEM_RELEASE 0
#define PAGE_READWRITE 0
#define HEAP_ZERO_MEMORY 0
#define WINAPI
struct LARGE_INTEGER { long long QuadPart; };
struct SYSTEM_INFO { DWORD dwNumberOfProcessors; };
static void QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 1000000000; }
static void QueryPerformanceCounter(LARGE_INTEGER *c) { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); c->QuadPart = t.tv_sec * 1000000000ll + t.tv_nsec; }
static void *VirtualAlloc(void *, size_t n, int, int) { void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); return p == MAP_FAILED ? 0 : p; }
static void VirtualFree(void *p, size_t, int) { (void)p; }   // freed with the process: sizes are not passed on
static HANDLE GetProcessHeap() { return 0; }
static void *HeapAlloc(HANDLE, int, size_t n) { return calloc(1, n); }
static void Sleep(unsigned ms) { if (ms) usleep(ms * 1000); else sched_yield(); }
static HANDLE GetCurrentProcess() { return 0; }
static void GetProcessAffinityMask(HANDLE, DWORD_PTR *p, DWORD_PTR *s) { cpu_set_t c; sched_getaffinity(0, sizeof c, &c); *p = 0; for (int i = 0; i < 64; i++) if (CPU_ISSET(i, &c)) *p |= 1ul << i; *s = (1ul << sysconf(_SC_NPROCESSORS_ONLN)) - 1; }
static void GetSystemInfo(SYSTEM_INFO *i) { i->dwNumberOfProcessors = sysconf(_SC_NPROCESSORS_ONLN); }
static DWORD GetPriorityClass(HANDLE) { return 0; }
struct thr { DWORD (*f)(void *); void *a; pthread_t t; };
static void *thr_main(void *p) { thr *x = (thr *)p; x->f(x->a); return 0; }
static HANDLE CreateThread(void *, size_t, DWORD (*f)(void *), void *a, int, void *) { thr *x = new thr{f, a}; pthread_create(&x->t, 0, thr_main, x); return x; }
static void WaitForMultipleObjects(int n, HANDLE *h, int, int) { for (int i = 0; i < n; i++) pthread_join(((thr *)h[i])->t, 0); }
static void CloseHandle(HANDLE h) { delete (thr *)h; }
#define TRUE 1
#else
#include <windows.h>
#endif
#include <xmmintrin.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

static FILE *res;
static uint64_t sink;
static double now() { static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER c; QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart; }
static uint64_t rnd_state = 0x2545F4914F6CDD1Dull;
static uint64_t rnd() { rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 7; rnd_state ^= rnd_state << 17; return rnd_state; }

// ---- a large code footprint: 8192 distinct functions called in a shuffled order (instruction cache, instruction TLB, branch targets)
template <int N> __attribute__((noinline)) static uint64_t leaf(uint64_t x, const uint64_t *d)
{
    x ^= (uint64_t)N * 0x9E3779B97F4A7C15ull; x *= 0xBF58476D1CE4E5B9ull + 2 * N; x ^= x >> 29;
    if (x & 1) x += d[(x >> 7) & 1023]; else x -= d[(x >> 17) & 1023] >> (N & 15);
    if (x & 2) x = (x << 13) | (x >> 51); x += (uint64_t)N << 3; x ^= d[(x + N) & 1023];
    x *= 0x94D049BB133111EBull; x ^= x >> 31; if (x & 4) x += N * 3; else x ^= N * 5;
    return x;
}
typedef uint64_t (*leaf_t)(uint64_t, const uint64_t *);
static leaf_t leaves[8192];
template <int A, int B> struct fill { static void go() { fill<A, (A + B) / 2>::go(); fill<(A + B) / 2, B>::go(); } };
template <int A> struct fill<A, A + 1> { static void go() { leaves[A] = leaf<A>; } };
static uint64_t data1k[1024];
static unsigned short order[1 << 16];

static uint64_t run_bigcode(long n, uint64_t x) { for (long i = 0; i < n; i++) x = leaves[order[i & 0xffff]](x, data1k); return x; }
static uint64_t run_alu(long n, uint64_t x) { for (long i = 0; i < n; i++) { x = x * 0x5851F42D4C957F2Dull + 1; x ^= x >> 33; } return x; }

// ---- pointer chases: one dependent load per step, in a random cycle of cache lines
static void **chain(void *mem, size_t bytes)
{
    size_t n = bytes / 64; uint32_t *p = (uint32_t *)VirtualAlloc(0, n * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    for (size_t i = 0; i < n; i++) p[i] = (uint32_t)i;
    for (size_t i = n - 1; i; i--) { size_t j = rnd() % i; uint32_t t = p[i]; p[i] = p[j]; p[j] = t; }   // one cycle
    char *b = (char *)mem; for (size_t i = 0; i < n; i++) *(void **)(b + (size_t)p[i] * 64) = b + (size_t)p[(i + 1) % n] * 64;
    VirtualFree(p, 0, MEM_RELEASE); return (void **)b;
}
static uint64_t run_chase(long n, void **&at) { void **p = at; for (long i = 0; i < n; i++) p = (void **)*p; at = p; return (uint64_t)(uintptr_t)p; }

// ---- objects from the process heap, visited in a shuffled order, reading and writing a few fields
struct obj { obj *next; uint64_t a, b, c; float v[8]; };
static obj *heap_list(int n)
{
    obj **all = new obj *[n]; for (int i = 0; i < n; i++) { all[i] = (obj *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(obj) + (rnd() & 96)); all[i]->a = i; }
    for (int i = n - 1; i > 0; i--) { int j = rnd() % (i + 1); obj *t = all[i]; all[i] = all[j]; all[j] = t; }
    for (int i = 0; i < n; i++) all[i]->next = all[(i + 1) % n];
    obj *h = all[0]; delete[] all; return h;
}
static uint64_t run_objs(long n, obj *&at) { obj *p = at; uint64_t s = 0; for (long i = 0; i < n; i++) { s += p->a + p->b; p->c = s; p->v[i & 7] += 1.0f; p = p->next; } at = p; return s; }

// ---- floating point: 4x4 matrix products, and the same with denormal inputs (very slow unless the CPU is set to flush them)
static float run_mat(long n, float seed, float tiny)
{
    __m128 m[4], r[4]; for (int i = 0; i < 4; i++) { m[i] = _mm_set_ps(seed, 0.5f * tiny, 0.25f, 0.125f * i); r[i] = _mm_set1_ps(tiny); }
    for (long k = 0; k < n; k++) for (int i = 0; i < 4; i++) {
        __m128 a = r[i];
        __m128 v = _mm_mul_ps(_mm_shuffle_ps(a, a, 0x00), m[0]);
        v = _mm_add_ps(v, _mm_mul_ps(_mm_shuffle_ps(a, a, 0x55), m[1]));
        v = _mm_add_ps(v, _mm_mul_ps(_mm_shuffle_ps(a, a, 0xAA), m[2]));
        v = _mm_add_ps(v, _mm_mul_ps(_mm_shuffle_ps(a, a, 0xFF), m[3]));
        r[i] = _mm_add_ps(_mm_mul_ps(v, _mm_set1_ps(0.1f)), _mm_set1_ps(tiny));
    }
    float o[4]; _mm_storeu_ps(o, _mm_add_ps(_mm_add_ps(r[0], r[1]), _mm_add_ps(r[2], r[3]))); return o[0];
}

template <class F> static void timed(const char *name, long ops, F f)
{
    double best = 1e30;
    for (int r = 0; r < 5; r++) { double t = now(); f(); double d = now() - t; if (d < best) best = d; }
    fprintf(res, "%s %.3f\n", name, best * 1e9 / ops); fflush(res);
}

static char image_mem[64 << 20];   // inside the program image (.bss), like a game's static data

struct worker { obj *list; void **at; double secs; long done; };
static volatile LONG go_flag, stop_flag;
static DWORD WINAPI work(void *arg)   // like a game thread: spread-out code, heap objects, memory chases
{
    worker *w = (worker *)arg; uint64_t x = (uintptr_t)w; long n = 0;
    while (!go_flag) Sleep(0);
    while (!stop_flag) { x = run_bigcode(20000, x); x += run_objs(5000, w->list); x += run_chase(2000, w->at); n++; }
    w->done = n; sink += x; return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    res = fopen(argv[1], "w"); if (!res) return 2;
    fill<0, 8192>::go();
    for (int i = 0; i < 1024; i++) data1k[i] = rnd();
    for (int i = 0; i < 1 << 16; i++) order[i] = rnd() & 8191;
    unsigned short cw; __asm__ volatile("fnstcw %0" : "=m"(cw));
    DWORD_PTR pm = 0, sm = 0; GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm);
    SYSTEM_INFO si; GetSystemInfo(&si);
    fprintf(res, "info mxcsr=%#x x87cw=%#x affinity=%#llx system=%#llx cpus=%lu priority_class=%#lx\n", _mm_getcsr(), cw,
            (unsigned long long)pm, (unsigned long long)sm, (unsigned long)si.dwNumberOfProcessors, (unsigned long)GetPriorityClass(GetCurrentProcess()));

    uint64_t x = 1;
    timed("alu", 200000000, [&] { x = run_alu(200000000, x); });
    timed("bigcode_call", 5000000, [&] { x = run_bigcode(5000000, x); });
    {
        void **a = chain(VirtualAlloc(0, 4 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), 4 << 20);
        timed("chase_4MB", 20000000, [&] { x += run_chase(20000000, a); });
        void **b = chain(VirtualAlloc(0, 256 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), 256 << 20);
        timed("chase_256MB", 3000000, [&] { x += run_chase(3000000, b); });
        void **c = chain(image_mem, sizeof image_mem);
        timed("chase_64MB_image", 3000000, [&] { x += run_chase(3000000, c); });
    }
    {
        obj *o = heap_list(1000000);
        timed("heap_objects", 3000000, [&] { x += run_objs(3000000, o); });
    }
    float f = 0;
    timed("matrix", 20000000, [&] { f += run_mat(20000000, 1.0f, 1.0f); });
    timed("matrix_denormal", 1000000, [&] { f += run_mat(1000000, 1.0f, 1e-41f); });
    {
        char *a = (char *)VirtualAlloc(0, 64 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), *b = (char *)VirtualAlloc(0, 64 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        memset(a, 1, 64 << 20); memset(b, 2, 64 << 20);
        timed("memcpy_per_KB", 10 * (64 << 10), [&] { for (int i = 0; i < 10; i++) memcpy(i & 1 ? a : b, i & 1 ? b : a, 64 << 20); });
    }
    // seven threads at once, as WoW's main thread and six job workers: time per round of work, per thread
    {
        enum { N = 7 };
        static worker w[N]; HANDLE h[N];
        for (int i = 0; i < N; i++) { w[i].list = heap_list(150000); w[i].at = chain(VirtualAlloc(0, 32 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), 32 << 20); }
        double best = 1e30;
        for (int r = 0; r < 3; r++) {
            go_flag = stop_flag = 0;
            for (int i = 0; i < N; i++) h[i] = CreateThread(0, 0, work, &w[i], 0, 0);
            Sleep(100); double t = now(); go_flag = 1; Sleep(3000); stop_flag = 1; WaitForMultipleObjects(N, h, TRUE, 30000); double d = now() - t;
            long n = 0; for (int i = 0; i < N; i++) { n += w[i].done; CloseHandle(h[i]); }
            double per = d * N / n * 1e9; if (per < best) best = per;
        }
        fprintf(res, "seven_threads_per_round %.1f\n", best);
    }
    fprintf(res, "DONE %llu %f\n", (unsigned long long)(x + sink) & 1, (double)f * 0);
    fclose(res);
    return 0;
}
