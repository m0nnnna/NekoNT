/* NT_WAITSTAT=1 (ours, a wall-clock profile): where each thread's time goes while it is inside ntlayer, which CPU sampling cannot show. Every
   system call (SIGSYS and direct), every wait for the baton and every fault is timed on the calling thread; calls of 200 us or more are keyed by
   the first three guest return addresses outside ntdll/kernel32/kernelbase on its stack and, for alert and keyed-event waits, by the thread that
   woke it (ut_poke). Keyed-event waits are also grouped by their key (the address of the contended lock, for critical sections), however short,
   and every 256th short one gets its callers recorded as an extra "(sampled)" row. About every 10 s of its activity a thread writes one [waitstat] line and its [ws] rows to stderr, then starts over.
   Nested calls (win32k callbacks) count inside the outer call as well. */
#define WS_BATON 0x2000
#define WS_FAULT 0x2001
#define WS_ROWS 192
#define WS_SAMPLED 0x8000
#define WS_SITES 5
struct ws_row { u32 id, waker, n; u64 key, site[WS_SITES], ns, max; };
static __thread struct ws_row *ws_tab; static __thread int ws_n; static __thread u64 ws_since, ws_cpu_since;
static u32 ws_waker_take(void); static int ws_is_main(void);   /* threads.inc */
static int ws_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("NT_WAITSTAT"); on = e && *e && *e != '0'; } return on; }
static u64 ws_clock(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (u64)t.tv_sec * 1000000000ull + t.tv_nsec; }
static int ws_is_keyed_wait(u32 id)
{
    static int kid = -2; if (kid == -2) { int k = -1; for (int i = 0; i < 8192; i++) if (sysnames[i] && !strcmp(sysnames[i], "NtWaitForKeyedEvent")) { k = i; break; } kid = k; }
    return kid >= 0 && id == (u32)kid;
}
/* a stack word that really is a return address: the bytes before it are a call (E8 rel32, or FF /2 in its 2, 3, 6 and 7 byte forms) */
static int ws_is_return(u64 a)
{
    u8 b[8]; struct iovec li = { b, 8 }, ri = { (void *)(a - 8), 8 };
    if (syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) != 8) return 0;
    return b[3] == 0xe8 || (b[6] == 0xff && (b[7] & 0x38) == 0x10) || (b[5] == 0xff && (b[6] & 0x38) == 0x10) || (b[2] == 0xff && (b[3] & 0x38) == 0x10) || (b[1] == 0xff && (b[2] & 0x38) == 0x10);
}
/* up to n return addresses on the guest stack outside ntdll/kernel32/kernelbase, nearest first */
static void ws_callers(u64 usp, u64 *site, int n)
{
    u64 stk[512]; struct iovec li = { stk, sizeof stk }, ri = { (void *)usp, sizeof stk };
    long got = syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0);
    for (long i = 0, k = 0; i < got / 8 && k < n; i++) { u64 off; if (stk[i] < 0x10000) continue; const char *m = mod_for(stk[i], &off);
        if (m[0] == '?' || !strncasecmp(m, "ntdll", 5) || !strncasecmp(m, "kernel", 6) || !ws_is_return(stk[i])) continue; site[k++] = stk[i]; }
}
static u32 ws_tid(void) { u64 t; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(t)); return (u32)t; }
static void ws_flush(u64 now)
{
    char b[600]; u64 cpu = ws_clock(CLOCK_THREAD_CPUTIME_ID);
    int n = snprintf(b, sizeof b, "[waitstat] %d %u main=%d interval_ms=%llu cpu_ms=%llu\n", (int)getpid(), ws_tid(), ws_is_main(),
                     (unsigned long long)((now - ws_since) / 1000000), (unsigned long long)((cpu - ws_cpu_since) / 1000000)); write(2, b, n);
    for (int r = 0; r < 32; r++) {
        int best = -1; for (int i = 0; i < ws_n; i++) if (ws_tab[i].ns && (best < 0 || ws_tab[i].ns > ws_tab[best].ns)) best = i;
        if (best < 0) break;
        struct ws_row *w = &ws_tab[best];
        if (w->ns < 1000000 && !(w->id & WS_SAMPLED)) { w->ns = 0; continue; }
        u32 id = w->id & ~WS_SAMPLED;
        const char *call = id == WS_BATON ? "(waiting for the baton)" : id == WS_FAULT ? "(fault handling)" : id == 0xfee ? "(GPU bridge call)" : id < 8192 && sysnames[id] ? sysnames[id] : "(unnamed)";
        n = snprintf(b, sizeof b, "[ws] %d %u total_us=%llu n=%u max_us=%llu waker=%u call=%s%s site=", (int)getpid(), ws_tid(), (unsigned long long)(w->ns / 1000), w->n, (unsigned long long)(w->max / 1000), w->waker, w->id & WS_SAMPLED ? "(sampled) " : "", call);
        for (int k = 0; k < WS_SITES && w->site[k] && n < 480; k++) { u64 off; const char *m = mod_for(w->site[k], &off); n += snprintf(b + n, sizeof b - n, "%s%s+%#llx", k ? "<" : "", m, (unsigned long long)off); }
        if (w->key) { u64 off; const char *m = mod_for(w->key, &off); n += snprintf(b + n, sizeof b - n, " key=%s+%#llx", m, (unsigned long long)off); }
        b[n++] = '\n'; write(2, b, n); w->ns = 0;
    }
    ws_n = 0; ws_since = now; ws_cpu_since = cpu;
}
static void ws_row_add(u32 id, u32 waker, u64 key, const u64 *site, u64 d)
{
    int i = 0; while (i < ws_n && !(ws_tab[i].id == id && ws_tab[i].waker == waker && ws_tab[i].key == key && !memcmp(ws_tab[i].site, site, sizeof ws_tab[i].site))) i++;
    if (i == ws_n) {
        if (ws_n == WS_ROWS) { for (i = 0; i < ws_n && ws_tab[i].id != id; i++) ; if (i == ws_n) i = 0; }
        else { ws_tab[ws_n] = (struct ws_row){ .id = id, .waker = waker, .key = key }; memcpy(ws_tab[ws_n].site, site, sizeof ws_tab[ws_n].site); ws_n++; }
    }
    ws_tab[i].ns += d; ws_tab[i].n++; if (d > ws_tab[i].max) ws_tab[i].max = d;
}
static void ws_add(u32 id, u64 t0, u64 usp, u64 arg1)
{
    if (!ws_tab) { void *m = mmap(0, WS_ROWS * sizeof *ws_tab, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (m == MAP_FAILED) return; ws_tab = m; }
    if (!ws_since) { ws_since = t0; ws_cpu_since = ws_clock(CLOCK_THREAD_CPUTIME_ID); }
    u64 now = ws_clock(CLOCK_MONOTONIC), d = now - t0, site[WS_SITES] = { 0 }; u32 waker = 0; u64 key = ws_is_keyed_wait(id) ? arg1 : 0;
    if (d >= 200000) {
        if (id != WS_BATON && id != WS_FAULT) waker = ws_waker_take();
        ws_callers(usp, site, 3);
    }
    ws_row_add(id, waker, key, site, d);
    static __thread u32 nshort;
    if (key && d < 200000 && !(++nshort & 255)) { u64 cs[WS_SITES] = { 0 }; ws_callers(usp, cs, WS_SITES); ws_row_add(id | WS_SAMPLED, 0, key, cs, d); }
    if (now - ws_since >= 10000000000ull) ws_flush(now);
}
/* times the enclosing scope: ws_scope_end runs on every return (not on a longjmp out, which then goes uncounted) */
struct ws_scope { u64 t0, usp, arg1; u32 id; };
/* The handlers end with system-call dispatch back on (BLOCK), and a vDSO clock read may fall back to a real syscall from outside ntlayer's
   exempt text: dispatch is off while the tracer runs, then put back, with errno (a fault may have interrupted host code). */
static void ws_scope_end(struct ws_scope *s)
{
    if (!s->t0) return;
    char sel = sud_selector; sud_selector = ALLOW; int e = errno; ws_add(s->id, s->t0, s->usp, s->arg1); errno = e; sud_selector = sel;
}
static void ws_waker_clear(void) { ws_waker_take(); }
static u64 ws_scope_start(void) { char sel = sud_selector; sud_selector = ALLOW; int e = errno; ws_waker_clear(); u64 t = ws_clock(CLOCK_MONOTONIC); errno = e; sud_selector = sel; return t; }
#define WS_SCOPE(ident, stack, second_arg) struct ws_scope ws_sc __attribute__((cleanup(ws_scope_end))) = { 0, (u64)(stack), (u64)(second_arg), (u32)(ident) }; \
    if (ws_on()) ws_sc.t0 = ws_scope_start();
