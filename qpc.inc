/* qpc.inc - the user-mode performance counter, host side (docs/superpowers/specs/2026-11-29-user-qpc-design.md). The clock thread keeps the
   block of qpc_math.h in KUSER_SHARED_DATA matched to CLOCK_MONOTONIC and sets SharedUserData->QpcData (+0x3c6) while LiberNT's kernel32 and
   ntdll may compute the counter from the CPU clock themselves. qpc_now() applies the same block, so every counter handed to Windows code has
   one source. ONLY the clock thread writes the block; it blocks all signals, so no handler can run on it part way through a write.
   Settings: NT_NOUSERQPC=1 off; NT_QPCCHECK=1 prints the largest difference from the Linux clock once a second; tests only:
   NT_QPC_CLOCKSOURCE_FILE=<path> instead of the sysfs file, NT_QPC_TEST_PAUSE=<after_ms>:<for_ms> stalls the updater once. */
#include "qpc_math.h"
#define QPC_DATA_OFFSET 0x3c6
#define QPC_RING 256   /* samples 4 ms apart or more: the rate is measured over at least the last second */
static struct nk_qpc *qpc_blk;
static volatile uint16_t *qpc_data;

static inline uint64_t qpc_rdtsc(void) { uint32_t lo, hi; __asm__ volatile("lfence\n\trdtsc\n\tlfence" : "=a"(lo), "=d"(hi) :: "memory"); return ((uint64_t)hi << 32) | lo; }
static uint64_t qpc_mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }

/* any thread, from signal handlers too: no lock, no allocation, no system call (clock_gettime is the vDSO's) */
static uint64_t qpc_now(void)
{
    struct nk_qpc *b = qpc_blk;
    if (!b) return qpc_mono_ns() / 100;
    for (;;) {
        uint32_t s = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
        if (s & 1) { __builtin_ia32_pause(); continue; }
        int on = *qpc_data == 1;
        struct nk_qpc c = *(volatile struct nk_qpc *)b;
        uint64_t tsc = qpc_rdtsc();
        if (__atomic_load_n(&b->seq, __ATOMIC_ACQUIRE) != s) continue;
        if (on && nkq_fresh(&c, tsc)) return nkq_value(&c, tsc, NULL);
        uint64_t m = qpc_mono_ns() / 100, least = on ? nkq_least(&c, m) : c.floor;
        __builtin_ia32_lfence();   /* the clock's own rdtsc does not hold back later loads: the recheck must come after the clock reading */
        if (__atomic_load_n(&b->seq, __ATOMIC_ACQUIRE) != s) continue;   /* the writer had not started when the clock was read */
        return m > least ? m : least;
    }
}

static void qpc_setup(uint8_t *kusd)
{
    *(uint64_t *)(kusd + 0x300) = 10000000;   /* QpcFrequency */
    *(volatile uint16_t *)(kusd + QPC_DATA_OFFSET) = 0;
    struct nk_qpc *b = (struct nk_qpc *)(kusd + NKQ_OFFSET); memset(b, 0, sizeof *b); b->magic = NKQ_MAGIC;
    qpc_data = (volatile uint16_t *)(kusd + QPC_DATA_OFFSET); qpc_blk = b;
}

/* the tightest of three readings of both clocks: tsc is the middle of the pair around clock_gettime */
static void qpc_sample(uint64_t *tsc, uint64_t *ns)
{
    uint64_t best = ~0ull;
    for (int i = 0; i < 3; i++) {
        uint64_t a = qpc_rdtsc(), n = qpc_mono_ns(), z = qpc_rdtsc();
        if (z - a < best) { best = z - a; *tsc = a + (z - a) / 2; *ns = n; }
    }
}

#define QPC_LOG(...) do { char l_[200]; int n_ = snprintf(l_, sizeof l_, __VA_ARGS__); if (write(2, l_, n_)) {} } while (0)

/* why the route must be off, or NULL; the clock source is read again once a second */
static const char *qpc_why_off(uint64_t now_ns)
{
    static int fixed = -1; static const char *fixed_why;
    if (fixed < 0) {
        unsigned a, b, c, d; const char *e = getenv("NT_NOUSERQPC");
        if (e && *e == '1') fixed_why = "NT_NOUSERQPC";
        else if (!__get_cpuid(0x80000007, &a, &b, &c, &d) || !(d & (1u << 8))) fixed_why = "no invariant CPU clock";
        fixed = 1;
    }
    if (fixed_why) return fixed_why;
    static uint64_t checked; static char why[80]; static const char *last;
    if (!checked || now_ns - checked >= 1000000000ull) {
        checked = now_ns;
        const char *path = getenv("NT_QPC_CLOCKSOURCE_FILE");
        if (!path) path = "/sys/devices/system/clocksource/clocksource0/current_clocksource";
        char s[32] = ""; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd >= 0) { ssize_t n = read(fd, s, sizeof s - 1); s[n > 0 ? n : 0] = 0; close(fd); }
        s[strcspn(s, "\n")] = 0;
        if (!strcmp(s, "tsc")) last = NULL; else { snprintf(why, sizeof why, "clock source is '%s'", s); last = why; }
    }
    return last;
}

/* writes the next block. The sequence goes odd BEFORE the CPU clock is read: a reader that accepted the old fields had read the clock earlier. */
static void qpc_publish(int on, uint64_t rate)
{
    struct nk_qpc *b = qpc_blk;
    uint32_t s = b->seq;
    __atomic_store_n(&b->seq, s + 1, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t tsc, ns; qpc_sample(&tsc, &ns);
    struct nk_qpc o = *b, n = o;
    int was_on = *qpc_data == 1;
    if (on) nkq_next(&n, &o, was_on, tsc, ns / 100, (uint64_t)(((unsigned __int128)(ns % 100) << 64) / 100), rate);
    else if (was_on) { uint64_t f = nkq_off_floor(&o, tsc, ns / 100); if (f > n.floor) n.floor = f; }
    b->base_tsc = n.base_tsc; b->base_qpc = n.base_qpc; b->base_frac = n.base_frac; b->scale = n.scale; b->max_age = n.max_age; b->floor = n.floor; b->base_mono = n.base_mono;
    *qpc_data = on ? 1 : 0;
    __atomic_store_n(&b->seq, s + 2, __ATOMIC_RELEASE);
}

/* the clock thread, every 4 ms */
static void qpc_tick(void)
{
    static struct { uint64_t tsc, ns; } ring[QPC_RING];
    static int count, next, said = -1;
    static uint64_t rate, first_ns, check_from, check_max;
    static int pause_done, check = -1;
    if (!qpc_blk) return;
    uint64_t tsc, ns; qpc_sample(&tsc, &ns);
    if (!first_ns) first_ns = ns;
    { const char *p = pause_done ? NULL : getenv("NT_QPC_TEST_PAUSE"); unsigned after, dur;
      if (p && sscanf(p, "%u:%u", &after, &dur) == 2 && ns - first_ns >= after * 1000000ull) { pause_done = 1; QPC_LOG("[qpc] test pause %u ms\n", dur); usleep(dur * 1000); qpc_sample(&tsc, &ns); } }
    if (check < 0) { const char *e = getenv("NT_QPCCHECK"); check = e && *e == '1'; }
    if (check && *qpc_data == 1 && nkq_fresh(qpc_blk, tsc)) {
        uint64_t f, v = nkq_value(qpc_blk, tsc, &f); int64_t d = (int64_t)(v * 100 + (uint64_t)(((unsigned __int128)f * 100) >> 64) - ns);
        if (d < 0) d = -d;
        if ((uint64_t)d > check_max) check_max = d;
        if (!check_from) check_from = ns;
        if (ns - check_from >= 1000000000ull) { QPC_LOG("[qpc] %d max_err_ns=%llu\n", (int)getpid(), (unsigned long long)check_max); check_from = ns; check_max = 0; }
    }
    /* the rate: CLOCK_MONOTONIC ticks per CPU tick over the ring. A gap (stall, sleep) or a CPU clock that stepped starts it again. */
    if (count) {
        int prev = (next + QPC_RING - 1) % QPC_RING; uint64_t dn = ns - ring[prev].ns, dt = tsc - ring[prev].tsc;
        int odd = dn > 100000000ull || (int64_t)dt <= 0;
        if (!odd && rate) { uint64_t r = (uint64_t)(((unsigned __int128)dn << 64) / ((unsigned __int128)dt * 100)); odd = r > rate + rate / 100 || r < rate - rate / 100; }
        if (odd) count = next = 0;
    }
    ring[next].tsc = tsc; ring[next].ns = ns; next = (next + 1) % QPC_RING; if (count < QPC_RING) count++;
    int old = (next + QPC_RING - count) % QPC_RING;
    if (ns - ring[old].ns >= 100000000ull && tsc > ring[old].tsc)   /* at least 100 ms of samples; until then the last rate stands */
        rate = (uint64_t)(((unsigned __int128)(ns - ring[old].ns) << 64) / ((unsigned __int128)(tsc - ring[old].tsc) * 100));
    const char *why = qpc_why_off(ns);
    int on = !why && rate;
    if (on || *qpc_data == 1) qpc_publish(on, rate);
    if (on && said != 1) { said = 1; QPC_LOG("[qpc] %d user-mode timer on\n", (int)getpid()); }
    else if (why && said != 0) { said = 0; QPC_LOG("[qpc] %d user-mode timer off: %s\n", (int)getpid(), why); }
}
