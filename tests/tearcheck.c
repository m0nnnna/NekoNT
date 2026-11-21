/* tearcheck: host-side fake viewer that measures scan-out tearing. ntlayer spawns it like ntview (install as <dir>/ntview, run with
   NT_PRESENT=1 NT_X11=1 NT_VIEWER=<dir>); argv = memfd fd, FB_W, FB_H, input fd. Every TC_PERIOD_US (default 8000) it copies the visible
   mode out of the memfd the way a viewer does (plain copy, or with TC_SEQ=1 the seqlock protocol on cursor-block word [14]) and classifies
   the copy: pure red 0xFF0000 and pure blue 0x0000FF pixels (vkpresent VKP_ALT=1 alternates them per frame). A copy holding both is torn.
   Also counts colour changes between untorn copies (= distinct frames the viewer would show). Stats go to stderr every 2 s and at exit.
   Build: gcc -O2 -o tearcheck tests/tearcheck.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/prctl.h>
static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static unsigned long copies, torn, red, blue, changes, retries, seqcopies; static int last = -1; static double t0;
static void report(const char *tag)
{
    double dt = now() - t0;
    fprintf(stderr, "[tearcheck] %s %.1fs copies %lu (red %lu blue %lu) TORN %lu (%.2f%%) changes %lu (%.1f/s) seq retries %lu seqcopies %lu\n", tag, dt,
            copies, red, blue, torn, copies ? 100.0 * torn / copies : 0, changes, dt > 0 ? changes / dt : 0, retries, seqcopies);
}
int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    int fd = atoi(argv[1]), W = atoi(argv[2]), H = atoi(argv[3]); pid_t parent = getppid();
    prctl(PR_SET_PDEATHSIG, SIGTERM); signal(SIGTERM, on_term); signal(SIGINT, on_term);
    size_t fbsz = (size_t)W * H * 4, cursz = 64 + 64 * 64 * 4;
    const unsigned *fb = mmap(NULL, fbsz + cursz, PROT_READ, MAP_SHARED, fd, 0); if (fb == MAP_FAILED) { perror("tearcheck mmap"); return 1; }
    const volatile unsigned *cur = (const volatile unsigned *)((const char *)fb + fbsz);
    unsigned *buf = malloc(fbsz); int per = getenv("TC_PERIOD_US") ? atoi(getenv("TC_PERIOD_US")) : 8000, useseq = getenv("TC_SEQ") != NULL;
    t0 = now(); double lastrep = t0;
    while (!stop && getppid() == parent) {
        unsigned mw = cur[0] == 0x5543544e ? cur[11] : 0, mh = mw ? cur[12] : 0; int w = W, h = H;
        if (mw >= 64 && mh >= 64 && (int)mw <= W && (int)mh <= H) { w = (int)mw; h = (int)mh; }
        size_t n = (size_t)w * h;
        if (useseq) {
            for (int k = 0;; k++) {
                unsigned s1 = __atomic_load_n(&cur[14], __ATOMIC_ACQUIRE);
                if (s1 & 1) { retries++; usleep(50); continue; }
                memcpy(buf, fb, n * 4);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&cur[14], __ATOMIC_RELAXED) == s1) { if (s1) seqcopies++; break; }
                retries++;
            }
        } else memcpy(buf, fb, n * 4);
        unsigned long r = 0, b = 0;
        for (size_t i = 0; i < n; i++) { unsigned p = buf[i] & 0xffffff; r += p == 0xff0000; b += p == 0x0000ff; }
        if (r > 64 || b > 64) {
            copies++;
            if (r > 64 && b > 64) torn++;
            else { int c = r > b; if (c) red++; else blue++; if (last >= 0 && c != last) changes++; last = c; }
        }
        double t = now(); if (t - lastrep > 2) { lastrep = t; report("progress"); }
        usleep(per);
    }
    report("final");
    return 0;
}
