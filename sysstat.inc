/* sysstat.inc - NT_SYSSTAT=1 (diagnostic): per thread, how often it leaves its code for the kernel in the ways ntlayer adds or sees: trapped
   Windows system calls by name, (ntlayer-direct) trapped Linux calls of host libraries by number and library, and host libraries' mmap / munmap
   by calling library. A thread that made at least SST_MIN of them in about 10 s prints its rates on stderr: [sysstat] lines.
   Counting costs a few instructions; with the variable unset, one test. */
#define SST_MIN 2000
#define SST_NLIB 24
struct sst { u32 nt[8192]; u32 host[512][SST_NLIB]; u32 map[SST_NLIB], unmap[SST_NLIB]; u64 mapb[SST_NLIB], unmapb[SST_NLIB]; u32 total, tick; u32 why[8]; u64 why_rip; u64 caller[6]; u32 caller_n[6], caller_other; struct timespec from; char out[8192]; };
static __thread struct sst *sst_me;
static int sst_state = -1;
static int sst_on(void) { if (__builtin_expect(sst_state < 0, 0)) { const char *e = getenv("NT_SYSSTAT"); sst_state = e && *e == '1'; } return sst_state; }
static char sst_libs[SST_NLIB][40]; static int sst_nlib = 1;   /* 0: unknown */
static const char *sst_lib_of(u64 rip);                         /* NT_VKD: vkd_hostsys.inc names the host library an address is in */
static const char *sst_module(u64 rip);                         /* the Windows module an address is in (ntlayer.c) */
static const char *sst_module_at(u64 rip, u64 *off);            /* ... and the offset in it */
static int sst_lib(u64 rip)
{
    const char *n = sst_lib_of(rip); if (!n) return 0;
    for (int i = 1, k = __atomic_load_n(&sst_nlib, __ATOMIC_ACQUIRE); i < k; i++) if (!strncmp(sst_libs[i], n, 39)) return i;
    int i = __atomic_fetch_add(&sst_nlib, 1, __ATOMIC_ACQ_REL); if (i >= SST_NLIB) { sst_nlib = SST_NLIB; return 0; }
    snprintf(sst_libs[i], 40, "%s", n); return i;
}
static struct sst *sst_get(void)   /* only from the trap handler (system calls allowed): allocates on first use */
{
    if (!sst_me) { void *m = mmap(NULL, sizeof *sst_me, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) return NULL; sst_me = m; clock_gettime(CLOCK_MONOTONIC, &sst_me->from); }
    return sst_me;
}
#include <stdarg.h>
/* NT_MISSLOG=1 (diagnostic): what a program asked for and was not given - registry keys and values, kernel graphics queries (these also when
   answered), unimplemented system calls - each line once per process, whatever NT_QUIET says. */
static int miss_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("NT_MISSLOG"); on = e && *e == '1'; } return on; }
static void miss_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void miss_log(const char *fmt, ...)
{
    static uint64_t seen[16384];
    if (!miss_on()) return;
    char b[700]; int n = snprintf(b, sizeof b, "[miss] %d ", (int)getpid()), head = n;
    va_list ap; va_start(ap, fmt); n += vsnprintf(b + n, sizeof b - n - 1, fmt, ap); va_end(ap);
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    uint64_t h = 1469598103934665603ull; for (int i = head; i < n; i++) h = (h ^ (unsigned char)b[i]) * 1099511628211ull;
    h |= 1;
    for (unsigned i = 0, at = (unsigned)(h % 16384); i < 64; i++, at = (at + 1) % 16384) { if (seen[at] == h) return; if (!seen[at]) { seen[at] = h; break; } }
    b[n++] = '\n'; if (write(2, b, n)) {}
}
static void sst_report(struct sst *s, double secs, int is_main)
{
    char *b = s->out; int cap = sizeof s->out, n = 0;
    u64 nt = 0, host = 0; for (int i = 0; i < 8192; i++) nt += s->nt[i]; for (int i = 0; i < 512; i++) for (int l = 0; l < SST_NLIB; l++) host += s->host[i][l];
#define P(...) do { if (n < cap - 160) n += snprintf(b + n, cap - n, __VA_ARGS__); } while (0)
    P("[sysstat] %d %d main=%d secs=%.1f nt_per_s=%.0f host_per_s=%.0f\n[sysstat]  nt:", (int)getpid(), (int)syscall(SYS_gettid), is_main, secs, nt / secs, host / secs);
    for (int round = 0; round < 18; round++) { int best = -1; for (int i = 0; i < 8192; i++) if (s->nt[i] && (best < 0 || s->nt[i] > s->nt[best])) best = i; if (best < 0) break;
        P(" %s#%x=%.0f", sysnames[best] ? sysnames[best] : "?", best, s->nt[best] / secs); s->nt[best] = 0; }
    P("\n[sysstat]  host(call@library):");
    for (int round = 0; round < 14; round++) { int bi = -1, bl = 0; u32 bc = 0; for (int i = 0; i < 512; i++) for (int l = 0; l < SST_NLIB; l++) if (s->host[i][l] > bc) { bc = s->host[i][l]; bi = i; bl = l; } if (bi < 0) break;
        P(" %d@%s=%.0f", bi, bl ? sst_libs[bl] : "?", bc / secs); s->host[bi][bl] = 0; }
    P("\n[sysstat]  library mmap/munmap per s (KB per s):");
    for (int l = 0; l < SST_NLIB; l++) if (s->map[l] || s->unmap[l]) P(" %s: mmap=%.0f(%.0f) munmap=%.0f(%.0f)", l ? sst_libs[l] : "?", s->map[l] / secs, s->mapb[l] / 1024 / secs, s->unmap[l] / secs, s->unmapb[l] / 1024 / secs);
    P("\n[sysstat]  timer requests that trapped, why no shortcut: other-code=%.0f suspended=%.0f foreign-fs=%.0f busy=%.0f no-stack=%.0f on-alt-stack=%.0f not-served=%.0f", s->why[1] / secs, s->why[2] / secs, s->why[3] / secs, s->why[4] / secs, s->why[5] / secs, s->why[6] / secs, s->why[7] / secs);
    if (s->why[1]) P(" other-code-at=%#llx(%s)", (unsigned long long)s->why_rip, sst_module(s->why_rip));
    P("\n");
    { u64 all = s->caller_other; for (int i = 0; i < 6; i++) all += s->caller_n[i];
      if (all) { P("[sysstat]  timer callers:"); for (int round = 0; round < 6; round++) { int best = -1; for (int i = 0; i < 6; i++) if (s->caller_n[i] && (best < 0 || s->caller_n[i] > s->caller_n[best])) best = i; if (best < 0) break;
              u64 off = 0; const char *m = sst_module_at(s->caller[best], &off); P(" %s+%#llx=%.0f", m, (unsigned long long)off, s->caller_n[best] / secs); s->caller_n[best] = 0; }
          P(" other=%.0f\n", s->caller_other / secs); } }
#undef P
    if (write(2, b, n)) {}
}
static void sst_tick(struct sst *s, int is_main)
{
    if (++s->tick & 255) return;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); double secs = (t.tv_sec - s->from.tv_sec) + (t.tv_nsec - s->from.tv_nsec) / 1e9;
    if (secs < 10) return;
    if (s->total >= SST_MIN) sst_report(s, secs, is_main);
    memset(s->why, 0, sizeof s->why); memset(s->caller_n, 0, sizeof s->caller_n); s->caller_other = 0; memset(s->nt, 0, sizeof s->nt); memset(s->host, 0, sizeof s->host); memset(s->map, 0, sizeof s->map); memset(s->unmap, 0, sizeof s->unmap); memset(s->mapb, 0, sizeof s->mapb); memset(s->unmapb, 0, sizeof s->unmapb);
    s->total = 0; s->from = t;
}
/* a trapped NtQueryPerformanceCounter, which nt_direct_patch gives a shortcut: why did this one trap? at: the instruction after its syscall */
static void sst_why(struct sst *s, int why, u64 at) { s->why[why & 7]++; if (why == 1) s->why_rip = at; }
/* who called a trapped NtQueryPerformanceCounter: the return address at the trapped stack pointer. Six places; the rest are summed. */
static void sst_caller(struct sst *s, u64 ret)
{
    for (int i = 0; i < 6; i++) { if (s->caller_n[i] && s->caller[i] != ret) continue; s->caller[i] = ret; s->caller_n[i]++; return; }
    s->caller_other++;
}
/* a host library's mmap (map = 1) or munmap, from the interposed functions: counted only once the thread has its counters */
static void sst_mapping(const void *ra, size_t len, int map)
{
    struct sst *s = sst_me; if (!s || !sst_on()) return;
    int l = sst_lib((u64)ra); if (map) { s->map[l]++; s->mapb[l] += len; } else { s->unmap[l]++; s->unmapb[l] += len; }
}
