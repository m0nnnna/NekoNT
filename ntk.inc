/* NT virtual screen (win32k's primary surface, desktop and the memfd scan-out). Default = the largest connected host monitor's preferred
   mode (first line of /sys/class/drm/card*-* /modes), so a game's "native" resolution is the monitor's and not more pixels than it can show
   (a fixed 3840x2160 made WoW render 2.25x the pixels of a 2560x1440 monitor). Falls back to 3840x2160 when sysfs has nothing.
   NT_SCREEN=WxH overrides (e.g. NT_SCREEN=1024x768 for the old size). Fixed once read (first mode query / fb init). */
static int ntk_fb_w = 3840, ntk_fb_h = 2160;
#define FB_W ntk_fb_w
#define FB_H ntk_fb_h
static void ntk_screen_cfg(void)
{
    static int done; if (done) return; done = 1;
    const char *s = getenv("NT_SCREEN"); int w, h;
    if (s && sscanf(s, "%dx%d", &w, &h) == 2 && w >= 640 && h >= 480 && w <= 7680 && h <= 4320) { ntk_fb_w = w & ~7; ntk_fb_h = h; }
    else {
        DIR *d = opendir("/sys/class/drm"); struct dirent *de; long best = 0; int bw = 0, bh = 0;
        while (d && (de = readdir(d))) {
            if (strncmp(de->d_name, "card", 4) || !strchr(de->d_name, '-')) continue;
            char p[300], buf[64]; int fd, n;
            snprintf(p, sizeof p, "/sys/class/drm/%s/status", de->d_name);
            if ((fd = open(p, O_RDONLY)) < 0) continue;
            n = read(fd, buf, sizeof buf - 1); close(fd);
            if (n <= 0 || strncmp(buf, "connected", 9)) continue;
            snprintf(p, sizeof p, "/sys/class/drm/%s/modes", de->d_name);
            if ((fd = open(p, O_RDONLY)) < 0) continue;
            n = read(fd, buf, sizeof buf - 1); close(fd);
            if (n <= 0) continue; buf[n] = 0;
            if (sscanf(buf, "%dx%d", &w, &h) == 2 && w >= 640 && h >= 480 && w <= 7680 && h <= 4320 && (long)w * h > best) { best = (long)w * h; bw = w; bh = h; }
        }
        if (d) closedir(d);
        if (best) { ntk_fb_w = bw & ~7; ntk_fb_h = bh; }
    }
    idev_w = ntk_fb_w; idev_h = ntk_fb_h;
}
/* Publish generation (cursor block header word [7]): bumped after anything that may have written the scan-out (every win32k service return,
   SynchronizeDriver, every baton hand-over), so the viewer only diffs window rects when it changed. */
static u32 *ntk_pubgen;
static void ntk_scanout_publish(void);   /* copies the framebuf shadow's dirty rect to scan-out under the fb seqlock (see ntk_shadow_hook) */
#define NTK_PUB() do { if (ntk_pubgen) { ntk_scanout_publish(); __atomic_add_fetch(ntk_pubgen, 1, __ATOMIC_RELEASE); } } while (0)
/* ---------------- NT kernel shim: hosts LiberNT's win32k.sys in-process ---------------- */
#include "w32ksyms.inc"
static struct w32k_syms ntk_syms;   /* addresses in this tree's win32k.sys, loaded by ntk_boot before it is */
typedef u64 MS (*kfn16_t)(u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64);
struct kmod { char name[64]; u8 *base; struct pe pe; };
static struct kmod kmods[8]; static int nkmods;


#define K(n) static u64 MS k_##n
/* ---- kernel timers: polled at every scheduling point ---- */
struct ktimer_ent { u8 *timer; i64 deadline; u8 *dpc; int active; };
static struct ktimer_ent ntk_timers[128];
static void ntk_fb_dump_to(const char *fn);
static i64 ntk_now100(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (i64)ts.tv_sec * 10000000 + ts.tv_nsec / 100; }
static int ntk_mouse_x, ntk_mouse_y;
static void ntk_viewer_maybe(void);
static void ntk_presenter_check(void);
static void ntk_reap_dead_processes(void);
static void ntk_rit_restart(void); static int ntk_rit_dead; static i64 ntk_rit_since;   /* session: the presenter that died with the raw input thread (pid), and since when */
static int lp_state; static void lp_after_sync(i64 t1, i64 t2);
static int ntk_in_timers, ntk_present_ok; static int ntk_booted; static int ntk_input_fd = -1;
static u64 ntk_call(const char *name, int nargs, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5);
/* The framebuf display driver keeps a shadow surface and publishes it to scan-out from win32k's periodic SynchronizeDriver(GCAPS2_SYNCTIMER)
   callback (normally driven by the raw input thread) and on GdiFlush (GCAPS2_SYNCFLUSH). Drive it from the host. */
static i64 ntk_sync_driver(u32 flags)   /* returns the time spent in win32k (100 ns units) */
{
    u8 *w = NULL; for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, "win32k.sys")) w = kmods[i].base;
    if (!w || !ntk_booted) return 0;
    i64 t1 = ntk_now100();
    ((void MS (*)(u32))(w + ntk_syms.sync_driver))(flags);
    i64 t2 = ntk_now100();
    NTK_PUB();
    if (lp_state > 0) lp_after_sync(t1, t2);
    return t2 - t1;
}
/* framebuf publishes a dirty rect of 1 MB or more (a big video frame or a full repaint of a large window, common on the 3840x2160 screen)
   one 1 MB stripe per timer sync. Keep going within one tick while a call still copies something (an empty call takes a few us, a stripe
   much longer), bounded by one full screen, so large updates appear within the tick instead of 1 MB per 16 ms. */
static void ntk_sync_drain(void)
{
    static int nod = -1; if (nod < 0) nod = getenv("NT_SYNC_NODRAIN") != NULL;   /* A/B switch: old one-stripe-per-tick behaviour */
    int max = nod ? 1 : (int)((size_t)FB_W * FB_H * 4 / (1024 * 1024)) + 2;
    for (int k = 0; k < max; k++) if (ntk_sync_driver(0x80) < 200) break;
}
/* Host input -> win32k: 16-byte records {type,a,b,c} from ntview (or NT_INJECT_TEST) become NtUserSendInput calls.
   type 1 = absolute mouse move (a=x, b=y in framebuffer pixels), 2 = mouse button/wheel (a=MOUSEEVENTF_* flags, c=mouseData),
   3 = key (a=scancode, b=KEYEVENTF_* flags). */
static int ntk_is_main_thread(void);
static void ntk_inject(struct ntin *e)
{
    static u32 in[10]; memset(in, 0, sizeof in);
    if (e->type == 1 || e->type == 2) { in[0] = 0; /* INPUT_MOUSE; MOUSEINPUT at +8 */
        u32 *m = in + 2; m[0] = (u32)(e->a * 65535 / (idev_w - 1)); m[1] = (u32)(e->b * 65535 / (idev_h - 1)); m[2] = e->c; m[3] = e->type == 1 ? (0x8000 | 0x1) : (u32)e->a | 0x8000;
        if (e->type == 2) { m[0] = (u32)(ntk_mouse_x * 65535 / (idev_w - 1)); m[1] = (u32)(ntk_mouse_y * 65535 / (idev_h - 1)); }
        if (e->type == 1) { ntk_mouse_x = e->a; ntk_mouse_y = e->b; } }
    else if (e->type == 3) { in[0] = 1; /* INPUT_KEYBOARD; KEYBDINPUT wVk,wScan at +8 */ in[2] = 0; in[2] = (u32)((e->a & 0xffff) << 16); in[3] = (u32)e->b | 0x8; }
    else { if (e->type >= 16) ntk_ctl_push(e); return; }
    { u64 r = ntk_call("NtUserSendInput", 3, 1, (u64)in, 40, 0, 0, 0); if (getenv("NT_INPUTLOG")) fprintf(stderr, "[ntk] input type=%u a=%d b=%d c=%d -> %lu\n", e->type, e->a, e->b, e->c, r); }
}
    /* NT_INJECT_SCRIPT=<file>: internal injection only (never host input). Lines "<ms> <type> <a> <b> <c>" with ms after the first poll;
       type 9 writes the framebuffer to <NT_FBDUMP>.<a> (.<pid> appended with NT_FBDUMP_PID). */
static void ntk_inject_script(void (*feed)(struct ntin *))
{
    if (getenv("NT_INJECT_SCRIPT")) { static FILE *sf; static int sdone; static long nms, na, nb, nc; static int nty = -1; static i64 s0;
        i64 n = ntk_now100(); if (!s0) { s0 = n; sf = fopen(getenv("NT_INJECT_SCRIPT"), "r"); if (!sf) sdone = 1; }
        while (!sdone) {
            if (nty < 0 && fscanf(sf, "%ld %d %ld %ld %ld", &nms, &nty, &na, &nb, &nc) != 5) { sdone = 1; break; }
            if ((n - s0) / 10000 < nms) break;
            if (nty == 9) { const char *p = getenv("NT_FBDUMP"); if (p) { char fn[512]; if (getenv("NT_FBDUMP_PID")) snprintf(fn, sizeof fn, "%s.%ld.%d", p, na, (int)getpid()); else snprintf(fn, sizeof fn, "%s.%ld", p, na); ntk_fb_dump_to(fn); } }
            else { struct ntin e = { nty, (int)na, (int)nb, (int)nc }; feed(&e); }
            nty = -1; } }
}
static void ntk_input_pump(void)
{
    /* only the app's thread is attached to the interactive desktop with input access (NtUserSendInput checks it) */
    if (!ntk_is_main_thread()) return;
    static i64 t0; static int test_stage;
    if (getenv("NT_INJECT_TEST")) { i64 n = ntk_now100(); if (!t0) t0 = n; i64 dt = n - t0;
        struct ntin seq[] = { {1, 300, 250, 0}, {2, 0x2, 0, 0}, {2, 0x4, 0, 0}, {3, 0x1e, 0, 0}, {3, 0x1e, 0x2, 0}, {1, 700, 500, 0} };
        static const i64 at[] = { 30000000, 31000000, 32000000, 33000000, 34000000, 35000000 };
        while (test_stage < 6 && dt > at[test_stage]) ntk_inject(&seq[test_stage++]); }
    ntk_inject_script(ntk_inject);
    if (ntk_input_fd < 0) return;
    struct ntin e; ssize_t r; while ((r = read(ntk_input_fd, &e, sizeof e)) == sizeof e) ntk_inject(&e);
    if (!r || (r < 0 && errno != EAGAIN && errno != EINTR)) ntk_input_lost();
}
/* win32k's MasterTimer (a KTIMER the raw input thread waits on) drives SetTimer/WM_TIMER, menu delays etc. The RIT is parked, so when the
   KeSetTimer shim has signalled it, run the RIT's handler (ProcessTimers under the USER lock) on the app thread. */
static void ntk_master_timer(void)
{
    if (!ntk_is_main_thread()) return;
    u8 *w = NULL; for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, "win32k.sys")) w = kmods[i].base;
    if (!w) return;
    u8 *mt = *(u8 **)(w + ntk_syms.master_timer); if (getenv("NT_TIMERLOG")) { static int n; if (n++ % 2000 == 0) fprintf(stderr, "[ntk] master_timer poll mt=%p sig=%u\n", mt, mt ? *(u32 *)(mt + 4) : 9); } if (!mt || !*(u32 *)(mt + 4)) return;
    *(u32 *)(mt + 4) = 0;
    void MS (*enter_shared)(void) = (void *)(w + ntk_syms.enter_shared), MS (*enter_excl)(void) = (void *)(w + ntk_syms.enter_excl), MS (*leave)(void) = (void *)(w + ntk_syms.leave);
    u32 MS (*process)(u32) = (void *)(w + ntk_syms.process_timers);
    enter_shared(); if (!process(0)) { leave(); enter_excl(); process(1); } leave();
    ntk_sync_driver(0x80);
}
static void ntk_timers_poll(void)
{
    if (ntk_in_timers) return;
    if (ntk_present_ok && idev_enabled()) { ntk_in_timers = 1; ntk_inject_script(idev_feed); idev_poll(ntk_input_fd); if (ntk_rit_dead) ntk_master_timer(); ntk_in_timers = 0; }
    else if (ntk_present_ok) { ntk_in_timers = 1; ntk_input_pump(); ntk_master_timer(); ntk_in_timers = 0; }
    { static i64 last; i64 n = ntk_now100(); if (ntk_present_ok && n - last > 160000) { last = n; ntk_in_timers = 1; ntk_sync_drain(); ntk_in_timers = 0; ntk_presenter_check(); ntk_viewer_maybe(); ntk_in_timers = 1; ntk_reap_dead_processes(); ntk_in_timers = 0; ntk_rit_restart(); } }
    ntk_in_timers = 1; i64 now = ntk_now100();
    for (int i = 0; i < 128; i++) if (ntk_timers[i].active && ntk_timers[i].deadline <= now) {
        struct ktimer_ent e = ntk_timers[i]; ntk_timers[i].active = 0;
        *(u32 *)(e.timer + 4) = 1; ntk_kick(e.timer + 4);
        if (e.dpc) { u8 *d = e.dpc; void *fn = *(void **)(d + 0x18);
            if (fn) { ((void MS (*)(void *, void *, void *, void *))fn)(d, *(void **)(d + 0x20), *(void **)(d + 0x28), *(void **)(d + 0x30)); } }
    }
    ntk_in_timers = 0;
}
K(KeInitializeTimer)(u8 *t) { memset(t, 0, 64); t[0] = 8; t[2] = 10; return 0; }
K(KeSetTimer)(u8 *t, i64 due, u8 *dpc)
{
    int was = 0; for (int i = 0; i < 128; i++) if (ntk_timers[i].active && ntk_timers[i].timer == t) { ntk_timers[i].active = 0; was = 1; }
    if (getenv("NT_TIMERLOG")) fprintf(stderr, "[ntk] KeSetTimer %p due=%ld dpc=%p\n", t, (long)due, dpc);
    *(u32 *)(t + 4) = 0;
    i64 dl = due < 0 ? ntk_now100() + (-due) : ntk_now100();
    for (int i = 0; i < 128; i++) if (!ntk_timers[i].active) { ntk_timers[i].timer = t; ntk_timers[i].deadline = dl; ntk_timers[i].dpc = dpc; ntk_timers[i].active = 1; ntk_kick_poller(); return was; }
    return was;
}
K(KeCancelTimer)(u8 *t) { int was = 0; for (int i = 0; i < 128; i++) if (ntk_timers[i].active && ntk_timers[i].timer == t) { ntk_timers[i].active = 0; was = 1; } return was; }


/* ---------------- NT threads under a single baton ---------------- */
#include <pthread.h>
extern char __executable_start, etext;
struct nthread { pthread_t th; u8 *teb; u64 fs_base; u8 *ethread; u64 w32thread; u32 tid; void (*fn)(void); char name[24]; char sel; int park;
                 volatile int kw; int inpoll, efd, nw, wany, nfd; const void *w[64]; int fds[8]; };   /* ntk_sleep state */
static void ntk_et_ident(u8 *et, u64 ntid);
static void *ntk_salloc(u64 sz);   /* shared kernel-object allocation (kernel pool section below) */
static pthread_mutex_t ntk_baton = PTHREAD_MUTEX_INITIALIZER;
static struct nthread ntk_main_thread; static struct nthread *ntk_cur;
static __thread struct nthread *ntk_tls_me;
static int ntk_nthreads = 1;
static u8 *ntk_ethread; static u64 ntk_w32_thread;
static volatile unsigned long ntk_baton_gen;   /* bumped on every hand-over; the spin monitor (threads.inc) watches it */
/* The baton serialises all emulated-kernel state (handles, objects, waits, win32k, the ntk_* "current thread" globals below). Guest user-mode code
   runs WITHOUT it: sigsys/sigsegv take it on entry (nt_baton_enter) and drop it on the way back to user mode (nt_baton_leave); kernel threads
   and kernel code keep it except while sleeping. sud_selector, teb and the fs/gs bases (nt_tmap) are per thread, so nothing here swaps them.
   NT_SERIAL=1 restores the old one-thread-at-a-time behaviour (the baton is then held across guest code too). */
static __thread int ntk_held;
static int ntk_par_v = -1;
static int ntk_par(void) { if (ntk_par_v < 0) ntk_par_v = !getenv("NT_SERIAL"); return ntk_par_v; }
/* Futex wakes a baton holder makes (ntk_wake_th) are queued and sent once it has dropped the baton: a sleeper's first act on waking is to take the
   baton back, so waking it while still holding the baton made it sleep again on the mutex at once (an extra futex wait, wake and context switch per
   hand-off). The sleeper re-checks its objects after every wake, and nthreads are never freed, so a late or stale wake is harmless. */
#include <linux/futex.h>
static __thread struct nthread *ntk_pw[32]; static __thread int ntk_npw;
static void ntk_wake_flush(void) { int n = ntk_npw; ntk_npw = 0; for (int i = 0; i < n; i++) syscall(SYS_futex, &ntk_pw[i]->kw, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }
static void ntk_baton_release(struct nthread *me) { NTK_PUB(); me->w32thread = ntk_w32_thread; me->ethread = ntk_ethread; ntk_held = 0; pthread_mutex_unlock(&ntk_baton); if (ntk_npw) ntk_wake_flush(); }
static const char *ntk_my_name(void) { return ntk_tls_me ? ntk_tls_me->name : "-"; }
static void ntk_baton_acquire(struct nthread *me)
{
    if (slow_ms > 0 && pthread_mutex_trylock(&ntk_baton)) {   /* NT_SLOWCALL: time the contended acquisitions and remember who held it */
        u32 htid = slow_holder_tid; const char *hsvc = slow_holder_svc; struct nthread *hc = ntk_cur; u64 t0 = slow_now();
        pthread_mutex_lock(&ntk_baton); u64 w = slow_now() - t0;
        slow_bw_ns += w; slow_bw_n++; if (w > slow_bw_max) slow_bw_max = w;
        if (w >= slow_last_wait) { slow_last_wait = w; slow_last_holder = htid; slow_last_holder_svc = hsvc; }
        if (w >= slow_ns) { char b[200]; int n = snprintf(b, sizeof b, "[slowbaton %u %s] waited %.1fms in %s; holder %u (%s) in %s\n", slow_gettid(), ntk_my_name(), w / 1e6,
                                                         slow_name ? slow_name : "-", htid, hc ? hc->name : "-", hsvc ? hsvc : "-"); write(2, b, n); }
    } else if (slow_ms <= 0) pthread_mutex_lock(&ntk_baton);
    if (slow_ms > 0) { slow_holder_tid = slow_gettid(); slow_holder_svc = slow_name ? slow_name : "(kernel/fault)"; }
    ntk_held = 1; ntk_baton_gen++; ntk_cur = me; ntk_w32_thread = me->w32thread; ntk_ethread = me->ethread; teb = me->teb;
}
static int nt_baton_enter(void) { struct nthread *me = ntk_tls_me; if (!me || ntk_held) return 0; ntk_baton_acquire(me); return 1; }
static void nt_baton_leave(int took) { if (took && ntk_held && ntk_par()) ntk_baton_release(ntk_tls_me); }
/* around blocking disk I/O (file_rw in ntlayer.c). NT_SERIAL keeps the baton: it also stops the other guest threads. */
static int io_baton_drop(void) { if (!ntk_par() || !ntk_held || !ntk_tls_me) return 0; ntk_baton_release(ntk_tls_me); return 1; }
static void io_baton_retake(void) { ntk_baton_acquire(ntk_tls_me); }
static void ntk_yield(void)
{
    ntk_timers_poll();
    struct nthread *me = ntk_tls_me; if (!me || ntk_nthreads < 2) { usleep(1000); return; }
    ntk_baton_release(me); usleep(200); ntk_baton_acquire(me);
}

/* ---- sleeping waits ----
   A waiter whose objects are not signalled parks in ntk_sleep instead of cycling the baton every 200 us (dozens of idle threads doing that kept the
   baton mutex in a permanent herd and burnt host CPU). Before sleeping it lists what it waits on: ntk_watch(addr) for a signal word, ntk_watch_fd(fd)
   for a host fd. Every signal site (all run under the baton) calls ntk_kick(addr), which wakes the sleepers watching that word. One sleeper at a time
   is the poller: it sleeps in ppoll() over its own eventfd, the queued async pipe reads, the other sleepers' fds and the input device, with the
   timeout bounded by the next kernel timer, the present tick, AFD polling and audio packet ends, and on waking services them (pio_poll, aud_poll,
   ntk_timers_poll). Callers re-check on a capped timeout anyway, so a signal nobody kicks (another process setting a shared event or releasing a
   shared mutant) costs latency, never a hang. */
#include <linux/futex.h>
#include <sys/eventfd.h>
#define NTK_MAXSLP 1024
static struct nthread *ntk_slps[NTK_MAXSLP]; static int ntk_nslp;
static struct nthread *ntk_poller;
static void ntk_watch_reset(void) { struct nthread *me = ntk_tls_me; if (me) me->nw = me->nfd = me->wany = 0; }
static void ntk_watch(const void *a) { struct nthread *me = ntk_tls_me; if (!me) return; if (me->nw < 64) me->w[me->nw++] = a; else me->wany = 1; }
static void ntk_watch_fd(int fd) { struct nthread *me = ntk_tls_me; if (!me || fd < 0) return; if (me->nfd < 8) me->fds[me->nfd++] = fd; }
static int getenv_nodefer(void) { static int v = -1; if (v < 0) v = getenv("NT_NOWAKEDEFER") != NULL; return v; }   /* NT_NOWAKEDEFER=1: wake at once (A/B) */
static int ntk_sleeping(struct nthread *t) { for (int i = 0; i < ntk_nslp; i++) if (ntk_slps[i] == t) return 1; return 0; }
static void ntk_wake_th(struct nthread *t)
{
    if (t->kw) return; t->kw = 1;
    if (t->inpoll) { u64 one = 1; ssize_t r = write(t->efd, &one, 8); (void)r; }   /* at once: a queued write could reach a closed, reused fd */
    else if (ntk_held && ntk_npw < 32 && !getenv_nodefer()) ntk_pw[ntk_npw++] = t;   /* sent by ntk_baton_release */
    else syscall(SYS_futex, &t->kw, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}
static void ntk_kick(const void *a)
{
    for (int i = 0; i < ntk_nslp; i++) { struct nthread *t = ntk_slps[i]; if (t->kw) continue;
        if (t->wany) { ntk_wake_th(t); continue; }
        for (int j = 0; j < t->nw; j++) if (t->w[j] == a) { ntk_wake_th(t); break; } }
}
static void ntk_kick_all(void) { for (int i = 0; i < ntk_nslp; i++) ntk_wake_th(ntk_slps[i]); }
static void ntk_kick_poller(void) { if (ntk_poller) ntk_wake_th(ntk_poller); }
/* someone is waiting for the baton (glibc: __lock == 2 once a locker had to sleep) */
static int ntk_contended(void) { return ntk_baton.__data.__lock > 1; }
static int pio_pollfds(struct pollfd *pf, int max);   /* threads.inc */
static int afd_pollfds(struct pollfd *pf, void **own, int max);                       /* afd.inc */
static void afd_after_poll(struct pollfd *pf, void **own, int n, unsigned prog0);
static i64 afd_bound(i64 now);
static int afd_dirty, pio_dirty; static unsigned afd_prog;
/* the longest the poller may sleep (100 ns units) */
static i64 ntk_poll_bound(void)
{
    i64 now = ntk_now100(), b = 1000000;
    for (int i = 0; i < 128; i++) if (ntk_timers[i].active && ntk_timers[i].deadline - now < b) b = ntk_timers[i].deadline - now;
    if (ntk_present_ok && b > 160000) b = 160000;
    { i64 a = afd_bound(now); if (a < b) b = a; }
    for (int i = 0; i < AUD_MAXP; i++) if (aud_p[i].active) { i64 d = aud_p[i].sched ? aud_p[i].end - now : 0; if (d < b) b = d; }
    return b < 0 ? 0 : b;
}
static void ntk_sleep(i64 us)
{
    struct nthread *me = ntk_tls_me;
    if (!me || ntk_nthreads < 2) { ntk_timers_poll(); usleep(us < 1000 ? (us > 0 ? us : 1) : 1000); return; }
    if (ntk_nslp >= NTK_MAXSLP) { ntk_yield(); return; }
    if (me->efd <= 0) { me->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); if (me->efd <= 0) { me->efd = 0; ntk_yield(); return; } }
    if (us < 20) us = 20;
    me->kw = 0; me->inpoll = 0; ntk_slps[ntk_nslp++] = me;
    /* become the poller if there is none, or take over when I bring fds of my own (the old poller would not see them) */
    int poller = 0;
    if (!ntk_poller) poller = 1;
    else if (me->nfd) { ntk_wake_th(ntk_poller); poller = 1; }
    enum { NPF = 256 }; struct pollfd pf[NPF]; struct nthread *own[NPF]; void *aown[NPF]; int npf = 0, p0 = 0, p1 = 0, a0 = 0, a1 = 0;
    if (poller) {
        ntk_poller = me; me->inpoll = 1;
        pf[npf] = (struct pollfd){ me->efd, POLLIN, 0 }; own[npf++] = NULL;
        { int k = pio_pollfds(pf + npf, 64); for (int i = 0; i < k; i++) own[npf + i] = NULL; p0 = npf; npf += k; p1 = npf; }
        { int k = afd_pollfds(pf + npf, aown + npf, 128); for (int i = 0; i < k; i++) own[npf + i] = NULL; a0 = npf; npf += k; a1 = npf; }
        if (ntk_present_ok && ntk_input_fd >= 0 && (idev_enabled() || me == &ntk_main_thread)) { pf[npf] = (struct pollfd){ ntk_input_fd, POLLIN, 0 }; own[npf++] = NULL; }
        for (int i = 0; i < ntk_nslp; i++) for (int j = 0; j < ntk_slps[i]->nfd && npf < NPF; j++) { pf[npf] = (struct pollfd){ ntk_slps[i]->fds[j], POLLIN, 0 }; own[npf++] = ntk_slps[i]; }
        i64 b = ntk_poll_bound() / 10; if (us > b) us = b;
    }
    /* a poller with nothing to poll but its own eventfd waits on its futex word instead: no ppoll and no eventfd write/read pair per wake.
       Anything that later needs polling kicks the poller (ntk_kick_poller), which then wakes through the futex. Timers still bound the sleep. */
    static int nofpoll = -1; if (nofpoll < 0) nofpoll = getenv("NT_NOFPOLL") != NULL;
    int fpoll = poller && npf == 1 && !getenv_nodefer() && !nofpoll;
    if (fpoll) me->inpoll = 0;
    else if (poller) { u64 v; ssize_t r = read(me->efd, &v, 8); (void)r; }   /* drain old kicks (all writes happen under the baton, which is held here) */
    ntk_baton_release(me);
    struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
    if (poller && !fpoll) ppoll(pf, npf, &ts, NULL);
    else if (!me->kw) syscall(SYS_futex, &me->kw, FUTEX_WAIT_PRIVATE, 0, &ts, NULL, 0);
    ntk_baton_acquire(me);
    for (int i = 0; i < ntk_nslp; i++) if (ntk_slps[i] == me) { ntk_slps[i] = ntk_slps[--ntk_nslp]; break; }
    if (ntk_poller == me) { ntk_poller = NULL; if (ntk_nslp) ntk_wake_th(ntk_slps[0]); }
    me->inpoll = 0; me->kw = 1;
    if (poller) {
        if (!fpoll) { u64 v; ssize_t r = read(me->efd, &v, 8); (void)r; }
        for (int i = 1; i < npf; i++) if (pf[i].revents && own[i] && own[i] != me && ntk_sleeping(own[i])) ntk_wake_th(own[i]);
        for (int i = p0; i < p1; i++) if (pf[i].revents) pio_dirty = 1;
        for (int i = a0; i < a1; i++) if (pf[i].revents) afd_dirty = 1;
        unsigned prog0 = afd_prog;
        pio_poll(); aud_poll(); ntk_timers_poll();
        if (a1 > a0) afd_after_poll(pf + a0, aown + a0, a1 - a0, prog0);
    }
}
static void ntk_threads_register_main(void)
{
    if (ntk_tls_me) return;
    ntk_main_thread.teb = teb; syscall(SYS_arch_prctl, ARCH_GET_FS, &ntk_main_thread.fs_base); ntk_main_thread.tid = (u32)syscall(SYS_gettid);
    snprintf(ntk_main_thread.name, sizeof ntk_main_thread.name, "main");
    ntk_tls_me = &ntk_main_thread; pthread_mutex_lock(&ntk_baton); ntk_held = 1; ntk_cur = &ntk_main_thread;
}

static void *ntk_thread_tramp(void *a)
{
    struct nthread *me = a; ntk_tls_me = me; me->tid = (u32)syscall(SYS_gettid);
    size_t asz = 8 << 20; void *as = mmap(0, asz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(as, 0x1000, PROT_NONE); as = (char *)as + 0x1000; asz -= 0x1000;   /* guard page below the altstack */
    stack_t ss = { as, SS_AUTODISARM, asz }; sigaltstack(&ss, NULL); alt_lo = (unsigned long)as; alt_hi = alt_lo + asz; nt_dtop = (alt_lo + 0x80000) & ~0xfull;
    me->teb = mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    u8 *t = me->teb;
    pthread_attr_t at; void *sb = NULL; size_t ssz = 0; pthread_getattr_np(pthread_self(), &at); pthread_attr_getstack(&at, &sb, &ssz); pthread_attr_destroy(&at);
    *(u64 *)(t + 0x30) = (u64)t; *(u64 *)(t + 0x60) = (u64)peb; *(u64 *)(t + 0x40) = NTID(getpid()); *(u64 *)(t + 0x48) = NTID(me->tid);
    *(u64 *)(t + 0x08) = (u64)sb + ssz; *(u64 *)(t + 0x10) = (u64)sb;
    *(u16 *)(t + 0x1258) = 0; *(u16 *)(t + 0x125a) = 522; *(u64 *)(t + 0x1260) = (u64)(t + 0x1268);
    me->ethread = ntk_salloc(0x2000); *(u64 *)(t + 0x188) = (u64)me->ethread; ntk_et_ident(me->ethread, NTID(me->tid));
    syscall(SYS_arch_prctl, ARCH_SET_GS, t); syscall(SYS_arch_prctl, ARCH_GET_FS, &me->fs_base); teb = t; sud_selector = me->sel; nt_tmap_self((u64)t, 0);
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, (unsigned long)&__executable_start, (unsigned long)((char *)&etext - (char *)&__executable_start), &sud_selector)) fprintf(stderr, "[ntk] SUD enable failed in thread: %s\n", strerror(errno));
    ntk_baton_acquire(me);
    resv_add((u64)me->teb, 0x4000);
    if (trace) fprintf(stderr, "[ntk] thread '%s' (tid %u) running\n", me->name, me->tid);
    me->fn();
    if (trace) fprintf(stderr, "[ntk] thread '%s' returned\n", me->name);
    nt_tmap_self(0, 1); ntk_nthreads--; ntk_baton_release(me); return NULL;
}
static void ntk_spawn_thread(const char *name, void (*fn)(void))
{
    if (getenv("NT_NOTHREADS")) return;
    struct nthread *me = calloc(1, sizeof *me); me->fn = fn; me->sel = BLOCK; me->park = !strcmp(name, "csrss-rit") && !idev_enabled(); snprintf(me->name, sizeof me->name, "%s", name);
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16 << 20);
    ntk_nthreads++;
    if (pthread_create(&me->th, &at, ntk_thread_tramp, me)) { ntk_nthreads--; fprintf(stderr, "[ntk] pthread_create failed\n"); }
    pthread_detach(me->th);
}

/* ---- real locks (resources, push locks, fast mutexes): owner/shared tracking, contended acquirers yield ----
   The table lives in the session header when NT_SESSION is on, so that the USER lock and the rest of win32k's ERESOURCEs exclude other
   processes too; an owner is a token (pid << 32 | tid) and a lock whose owner process is gone is taken over. */
enum { KL_NSH = 64 };
struct klk { u64 addr; u64 owner; int excl; int sh[KL_NSH]; };   /* sh: one slot per shared hold, the holder's pid. It is the only record of them, so each
   acquire and release is a single store and a process killed at any point cannot leave a hold nobody can drop */
static struct klk ntk_locks_priv[4096];
static struct klk *ntk_locks = ntk_locks_priv;
static volatile int ntk_klock_priv;
static volatile int *ntk_klock = &ntk_klock_priv;   /* guards the table and every owner change: a spin lock, held for a few instructions */
static u64 ntk_tok(void) { static __thread u64 t; if (!t) t = ((u64)getpid() << 32) | (u32)syscall(SYS_gettid); return t; }
static int ntk_pid_gone(int pid);
/* a spin lock that holds its owner's pid, so one left held by a killed process is taken over */
static void ntk_spin_acq(volatile int *l)
{
    int me = (int)getpid();
    for (u32 n = 1; ; n++) {
        int cur = 0; if (__atomic_compare_exchange_n(l, &cur, me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        if (!(n & 1023) && cur != me && ntk_pid_gone(cur) && __atomic_compare_exchange_n(l, &cur, me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        sched_yield();
    }
}
static void ntk_kl_acq(void) { ntk_spin_acq(ntk_klock); }
static void ntk_kl_rel(void) { __atomic_store_n(ntk_klock, 0, __ATOMIC_RELEASE); }
static int ntk_tok_dead(u64 t) { return t && (int)(t >> 32) != getpid() && ntk_pid_gone((int)(t >> 32)); }   /* also true for a killed process nobody has waited for yet */
static void ntk_unstick_gdi_object(u64 lockaddr, int deadpid);
static int ntk_sharers(const struct klk *l) { int n = 0; for (int i = 0; i < KL_NSH; i++) n += l->sh[i] != 0; return n; }
static void ntk_drop_dead_sharers(struct klk *l)
{
    for (int i = 0; i < KL_NSH; i++) if (l->sh[i] && l->sh[i] != (int)getpid() && ntk_pid_gone(l->sh[i])) l->sh[i] = 0;
}
static struct klk *ntk_lk(u64 a)
{
    u32 h = (u32)((a >> 3) * 2654435761u) & 4095;
    for (int i = 0; i < 4096; i++) { struct klk *l = &ntk_locks[(h + i) & 4095]; if (l->addr == a) return l; if (!l->addr) { l->addr = a; return l; } }
    return &ntk_locks[0];
}
static int ntk_nolocks = -1;
static __thread u64 ntk_waitlk; static __thread int ntk_waitlk_sh;   /* the klock this thread is blocked on, for the SIGUSR2 dump */
/* the locks taken while cleaning up after a dead process (ntk_reap_jb set): a failure in there releases them, or the next acquirer would wait
   on this live process forever */
static __thread struct { u64 a; int mode; } ntk_reap_held[64]; static __thread int ntk_reap_nheld;
static void ntk_reap_note(u64 a, int mode) { if (ntk_reap_jb && ntk_reap_nheld < 64) { ntk_reap_held[ntk_reap_nheld].a = a; ntk_reap_held[ntk_reap_nheld++].mode = mode; } }
static void ntk_reap_unnote(u64 a, int mode)
{
    if (!ntk_reap_jb) return;
    for (int i = ntk_reap_nheld - 1; i >= 0; i--) if (ntk_reap_held[i].a == a && (!mode || ntk_reap_held[i].mode == mode)) { ntk_reap_held[i] = ntk_reap_held[--ntk_reap_nheld]; return; }
}
static int ntk_lock_x(u64 a, int wait)
{
    if (ntk_nolocks < 0) ntk_nolocks = getenv("NT_NOLOCKS") != NULL; if (ntk_nolocks) return 1;
    u64 me = ntk_tok();
    for (;;) {
        ntk_kl_acq(); struct klk *l = ntk_lk(a);
        if (ntk_tok_dead(l->owner)) { ntk_unstick_gdi_object(l->addr, (int)(l->owner >> 32)); l->owner = 0; l->excl = 0; }
        int held = ntk_sharers(l); if (held) { ntk_drop_dead_sharers(l); held = ntk_sharers(l); }
        if ((!l->owner || l->owner == me) && !held) { l->owner = me; l->excl++; ntk_kl_rel(); ntk_reap_note(a, 1); return 1; }
        ntk_kl_rel();
        if (!wait) return 0;
        ntk_watch_reset(); ntk_watch(l); ntk_waitlk = a; ntk_waitlk_sh = 0; ntk_sleep(4000); ntk_waitlk = 0;
    }
}
static int ntk_lock_s(u64 a, int wait)
{
    if (ntk_nolocks) return 1;
    u64 me = ntk_tok();
    for (;;) {
        ntk_kl_acq(); struct klk *l = ntk_lk(a);
        if (ntk_tok_dead(l->owner)) { ntk_unstick_gdi_object(l->addr, (int)(l->owner >> 32)); l->owner = 0; l->excl = 0; }
        if (!l->owner || l->owner == me) {
            int i = 0; while (i < KL_NSH && l->sh[i]) i++;
            if (i < KL_NSH) { l->sh[i] = (int)getpid(); ntk_kl_rel(); ntk_reap_note(a, 2); return 1; }
            ntk_drop_dead_sharers(l);   /* every slot taken: wait for one */
        }
        ntk_kl_rel();
        if (!wait) return 0;
        ntk_watch_reset(); ntk_watch(l); ntk_waitlk = a; ntk_waitlk_sh = 1; ntk_sleep(4000); ntk_waitlk = 0;
    }
}
static void ntk_unlock(u64 a, int mode)
{
    if (ntk_nolocks) return;
    ntk_reap_unnote(a, mode);
    u64 me = ntk_tok(); ntk_kl_acq(); struct klk *l = ntk_lk(a); int kick = 0;
    if (mode == 1 || (mode == 0 && l->owner == me && l->excl > 0)) { if (l->excl > 0) { l->excl--; if (!l->excl) { l->owner = 0; kick = 1; } } }
    else for (int i = 0; i < KL_NSH; i++) if (l->sh[i] == (int)getpid()) { l->sh[i] = 0; kick = !ntk_sharers(l); break; }
    ntk_kl_rel(); if (kick) ntk_kick(l);
}
K(LockX)(u64 a) { ntk_lock_x(a, 1); return 0; }
K(LockXTry)(u64 a, u8 wait) { return ntk_lock_x(a, wait); }
K(LockS)(u64 a) { ntk_lock_s(a, 1); return 0; }
K(LockSTry)(u64 a, u8 wait) { return ntk_lock_s(a, wait); }
K(UnlockAny)(u64 a) { ntk_unlock(a, 0); return 0; }
/* FAST_MUTEX: win32k asserts on FAST_MUTEX.Owner (+8) == KeGetCurrentThread() (ETHREAD pointer at TEB+0x188) */
static u64 ntk_cur_ethread(void) { u64 v; __asm__ volatile("movq %%gs:0x188, %0" : "=r"(v)); return v; }
K(FMAcquire)(u64 a) { ntk_lock_x(a, 1); *(u64 *)(a + 8) = ntk_cur_ethread(); return 0; }
K(FMRelease)(u64 a) { *(u64 *)(a + 8) = 0; ntk_unlock(a, 0); return 0; }
K(UnlockX)(u64 a) { ntk_unlock(a, 1); return 0; }
K(UnlockS)(u64 a) { ntk_unlock(a, 2); return 0; }
K(IsOwnedX)(u64 a) { ntk_kl_acq(); struct klk *l = ntk_lk(a); int r = l->owner == ntk_tok() && l->excl > 0; ntk_kl_rel(); return r; }
K(ResInit)(u8 *r) { memset(r, 0, 0x68); return 0; }


static u8 *ntk_stubs; static int ntk_nstubs; static char ntk_stub_names[1024][64];
static u8 *w32k_img; static void ntk_init_dbg(void) { w32k_img_p = &w32k_img; }
static u64 ntk_w32_process;
static u8 *ntk_eprocess;
static void *ntk_callouts;
static u64 *ntk_ssdt; static u32 ntk_ssdt_limit; static u8 *ntk_sspt;
static int ntk_unimpl_calls;
static u64 ntk_objtype_local[16][32];
static void *ntk_salloc(u64 sz);
/* object type tags: objects in the session's pool carry the address of their type, so the tags live in the shared pool too (a per-binary static
   array has a different address in ntlayer and ntlayer-direct, and a type compare in the other binary fails) */
static u64 (*ntk_otb(void))[32];
#define ntk_objtype_blocks ntk_otb()

void MS nt_unimpl_c(u32 idx)
{
    sud_selector = ALLOW;
    fprintf(stderr, "[ntk] UNIMPLEMENTED kernel function: %s (thread %s)\n", idx < 1024 ? ntk_stub_names[idx] : "?", ntk_tls_me ? ntk_tls_me->name : "?");
    if (++ntk_unimpl_calls > 200) { fprintf(stderr, "[ntk] too many unimplemented calls, aborting\n"); _exit(95); }
    sud_selector = BLOCK;
}
extern void nt_unimpl_handler(void);
__asm__(".text\n.globl nt_unimpl_handler\nnt_unimpl_handler:\n  pushq %rax\n  pushq %rcx\n  pushq %rdx\n  pushq %r8\n  pushq %r9\n  pushq %r10\n  pushq %r11\n"
        "  movl %eax, %ecx\n  subq $0x20, %rsp\n  call nt_unimpl_c\n  addq $0x20, %rsp\n"
        "  popq %r11\n  popq %r10\n  popq %r9\n  popq %r8\n  popq %rcx\n  popq %rdx\n  popq %rax\n  xorl %eax, %eax\n  ret\n");

static void *ntk_make_stub(const char *name)
{
    if (!ntk_stubs) ntk_stubs = mmap(0, 0x10000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int idx = ntk_nstubs++; snprintf(ntk_stub_names[idx], 64, "%s", name);
    u8 *p = ntk_stubs + idx * 32;
    p[0] = 0xB8; *(u32 *)(p + 1) = idx;
    p[5] = 0x49; p[6] = 0xBB; *(u64 *)(p + 7) = (u64)nt_unimpl_handler;
    p[15] = 0x41; p[16] = 0xFF; p[17] = 0xE3;
    return p;
}

/* ---- shim functions (MS ABI) ---- */
#define K(n) static u64 MS k_##n
/* ---- kernel pool: a private arena above MmUserProbeAddress, like NT's system space ---- */
#define KPOOL_BASE  0x7ff800000000ull
#define KPOOL_SIZE  (16ull << 30)
#define KPOOL_PROBE 0x7ff7ffff0000ull
/* The arena starts with a header (allocator state, so that it can be shared). With NT_SESSION=1 the arena is a MAP_SHARED memfd: every
   process of a program tree maps the same bytes at the same address, which is the first step of one win32k session for all of them. A child
   inherits the memfd as NT_SESSION_FD. Without NT_SESSION the arena is private anonymous memory exactly as before. */
#define KP_HDR 0x200000ull
#define KP_MODDATA (8ull << 24)   /* 8 module slots of 16 MB each follow the pool in the session file */
#define KP_SECBASE (KPOOL_SIZE + KP_MODDATA)   /* then the section area: anonymous sections' bytes */
#define KP_SECSIZE (4ull << 30)
#define KP_SECVA   0x7ff200000000ull   /* the section area is mapped here in every process: kernel views of a section have the same address everywhere */
#define KP_FVVA    0x7ff100000000ull   /* file-backed kernel views (fonts) */
#define KP_TEBBASE (KP_SECBASE + KP_SECSIZE)
#define KP_TEBSIZE (1ull << 30)
#define KP_TEBVA   0x7ff0c0000000ull   /* thread environment blocks of a session: win32k keeps user pointers into other processes' TEBs (CLIENTINFO), so every TEB is visible to every process, at its own address */
/* What the first process to bring up win32k publishes for the others (see ntk_publish_session / ntk_attach_session). */
struct kreg {
    volatile int w32state;   /* 0 nobody has started win32k, 1 one process is bringing it up, 2 it is up */
    u64 ssdt, ssdt_limit, sspt; u8 callouts[0x100]; volatile u32 warp_prev;   /* ms|1 of the SetCursorPos before the latest (any process): the presenter's relative-mode policy reads it */
    u64 vdev, ddev;   /* the creator binary's \Device\Video0 and DxgKrnl device objects (static addresses, per binary) */
    u64 otypes;   /* the object type tags (16 x 32 u64) in the shared pool, same address in every process */
    u64 wstype;   /* the creator binary's window-station object type tag (a static address that differs per binary) */
    int nkm; struct { char name[64]; u64 base; } km[8];
    int nnamed; u64 named[512];
    u64 fb_addr; int fb_fd_num;
    volatile u32 shinit[8];  /* per module slot: bit set once its writable sections were copied into the session file */
    int nproc; struct { u64 ntid, ep; int upid; } proc[256];
    int nthr; struct { u64 ntid, et; } thr[2048];
    u64 tebnext; int ntfree; u64 tfree[256];   /* TEB area: bump pointer and freed slots */
    u64 secnext; int nsfree; struct { u64 off, size; } sfree[512];   /* section backing area: bump pointer and freed ranges */
    int nfv; struct { char path[256]; u64 off, size, va; } fv[64]; u64 fvnext;   /* file-backed views win32k keeps in session space */
    volatile int presenter;   /* pid of the process that shows the session's screen and feeds it host input */
    volatile int drawn;       /* some process of the session has drawn something */
    u8 *pdevs[8];             /* display driver PDEVs (session pool): whichever process draws has to publish to scan-out */
};
struct kphdr { u32 magic; volatile int alock; u8 *next; void *freel[64]; volatile int klock; struct klk locks[4096]; struct kreg reg; struct katab *gatoms; };
_Static_assert(sizeof(struct kphdr) <= KP_HDR, "the session header outgrew its space");
static struct kphdr *kp_h;
static u8 *kp_base;
static int kp_in(const void *p) { return (u64)p >= KPOOL_BASE && (u64)p < KPOOL_BASE + KPOOL_SIZE; }
static void kp_map(void)
{
    int shared = getenv("NT_SESSION") && *getenv("NT_SESSION") && strcmp(getenv("NT_SESSION"), "0"), fd = -1, first = 1;
    if (shared) {
        const char *e = getenv("NT_SESSION_FD");
        if (e && (fd = atoi(e)) > 2 && lseek(fd, 0, SEEK_END) >= (off_t)KPOOL_SIZE) first = 0; else fd = -1;
        if (fd < 0) { fd = (int)syscall(SYS_memfd_create, "nt-session", 0); if (fd < 0 || ftruncate(fd, KP_TEBBASE + KP_TEBSIZE)) { fprintf(stderr, "[ntk] cannot create the session arena\n"); _exit(96); } }
    }
    kp_base = mmap((void *)KPOOL_BASE, KPOOL_SIZE, PROT_READ | PROT_WRITE, (shared ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS) | MAP_NORESERVE | MAP_FIXED_NOREPLACE, shared ? fd : -1, 0);
    if (kp_base != (u8 *)KPOOL_BASE) { fprintf(stderr, "[ntk] cannot reserve kernel pool arena\n"); _exit(96); }
    kp_h = (struct kphdr *)kp_base; kp_fd = shared ? fd : -1;
    if (shared) { void *tv = mmap((void *)KP_TEBVA, KP_TEBSIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED_NOREPLACE, fd, KP_TEBBASE);
        if (tv != (void *)KP_TEBVA) { fprintf(stderr, "[ntk] cannot map the session TEB area\n"); _exit(96); } }
    if (shared) { void *sv = mmap((void *)KP_SECVA, KP_SECSIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED_NOREPLACE, fd, KP_SECBASE);
        if (sv != (void *)KP_SECVA) { fprintf(stderr, "[ntk] cannot map the session section area\n"); _exit(96); } }
    if (first) { kp_h->magic = 0x4b50484b; kp_h->next = kp_base + KP_HDR; }
    if (shared) { ntk_locks = kp_h->locks; ntk_klock = &kp_h->klock; }
    if (shared) { char b[16]; snprintf(b, sizeof b, "%d", fd); setenv("NT_SESSION_FD", b, 1); if (getenv("NT_PROCLOG")) fprintf(stderr, "[session %d] %s the shared arena (fd %d)\n", (int)getpid(), first ? "created" : "joined", fd); }
}
/* identity of a process or thread, readable from any process: NT id, owning EPROCESS; tables in the session header */
#define ET_PID 0x1000
#define ET_TID 0x1008
#define ET_EPROC 0x1010
#define ET_W32 0x298   /* EPROCESS.Win32Process (ndk says 0x288; this tree's EPROCESS is 0x10 larger there, as Win32WindowStation 0x2c8 and Peb 0x2e0 show): win32k reads it directly */
static void ntk_et_ident(u8 *et, u64 ntid)
{
    if (!et) return; *(u64 *)(et + ET_PID) = NTID(getpid()); *(u64 *)(et + ET_TID) = ntid; *(u64 *)(et + ET_EPROC) = (u64)ntk_eprocess;
    if (kp_fd < 0 || !kp_h) return;
    ntk_kl_acq(); struct kreg *r = &kp_h->reg; int i; for (i = 0; i < r->nthr && r->thr[i].ntid != ntid; i++) ; if (i < 2048) { r->thr[i].ntid = ntid; r->thr[i].et = (u64)et; if (i == r->nthr) r->nthr++; } ntk_kl_rel();
}
static void ntk_ep_ident(u8 *ep)
{
    if (!ep) return; *(u64 *)(ep + ET_PID) = NTID(getpid());
    if (kp_fd < 0 || !kp_h) return;
    ntk_kl_acq(); struct kreg *r = &kp_h->reg; int i; for (i = 0; i < r->nproc && r->proc[i].ntid != NTID(getpid()); i++) ; if (i < 256) { r->proc[i].ntid = NTID(getpid()); r->proc[i].ep = (u64)ep; r->proc[i].upid = (int)getpid(); if (i == r->nproc) r->nproc++; } ntk_kl_rel();
}
static u64 ntk_lookup_ident(int thread, u64 ntid)
{
    if (kp_fd < 0 || !kp_h) return 0; u64 r0 = 0; ntk_kl_acq(); struct kreg *r = &kp_h->reg;
    if (thread) { for (int i = 0; i < r->nthr; i++) if (r->thr[i].ntid == ntid) r0 = r->thr[i].et; }
    else for (int i = 0; i < r->nproc; i++) if (r->proc[i].ntid == ntid) r0 = r->proc[i].ep;
    ntk_kl_rel(); return r0;
}
static void kp_lock(void) { ntk_spin_acq(&kp_h->alock); }
static void kp_unlock(void) { __atomic_store_n(&kp_h->alock, 0, __ATOMIC_RELEASE); }
static void *kp_alloc(u64 sz)
{
    if (!kp_base) kp_map();
    int cls = 5; while (((u64)1 << cls) < sz + 16) cls++;
    u8 *b; int fresh = 0;
    kp_lock();
    if (kp_h->freel[cls]) { b = kp_h->freel[cls]; kp_h->freel[cls] = *(void **)(b + 16); }
    else { b = kp_h->next; kp_h->next += (u64)1 << cls; fresh = 1; }
    kp_unlock();
    if (!fresh) memset(b + 16, 0, sz);
    *(u64 *)b = cls; return b + 16;
}
/* kernel objects (EPROCESS, ETHREAD, object bodies) go in the shared arena in a session so that every process can follow the pointers win32k keeps */
static void *ntk_salloc(u64 sz) { if (!kp_base) kp_map(); return kp_fd >= 0 ? kp_alloc(sz) : calloc(1, sz); }
#undef ntk_objtype_blocks
static u64 (*ntk_otb(void))[32]
{
    if (!kp_base) kp_map();
    if (kp_fd < 0) return ntk_objtype_local;
    u64 v = __atomic_load_n(&kp_h->reg.otypes, __ATOMIC_ACQUIRE);
    if (!v) { u64 n = (u64)ntk_salloc(sizeof ntk_objtype_local), z = 0; if (__atomic_compare_exchange_n(&kp_h->reg.otypes, &z, n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) v = n; else v = z; }
    return (u64 (*)[32])v;
}
#define ntk_objtype_blocks ntk_otb()
static void kp_free(void *p)
{
    if (!p) return; if (!kp_in(p)) { free(p); return; }
    u8 *b = (u8 *)p - 16; int cls = (int)*(u64 *)b; if (cls >= 17 && kp_fd < 0) madvise(b, (u64)1 << cls, MADV_DONTNEED);
    kp_lock(); *(void **)p = kp_h->freel[cls]; kp_h->freel[cls] = b; kp_unlock();
}
K(ExAllocatePool)(u32 t, u64 sz) { return (u64)kp_alloc(sz ? sz : 1); }
static void ntk_pdev_note(void *p, int add);
K(ExAllocatePoolWithTag)(u32 t, u64 sz, u32 tag) { void *p = kp_alloc(sz ? sz : 1); if (tag == 0x46554246 && (u32)sz == 0x140) ntk_pdev_note(p, 1); return (u64)p; }   /* 'FUBF' PDEV */
K(ExAllocatePoolWithQuotaTag)(u32 t, u64 sz, u32 tag) { return (u64)kp_alloc(sz ? sz : 1); }
K(ExFreePool)(void *p) { ntk_pdev_note(p, 0); kp_free(p); return 0; }
K(ExFreePoolWithTag)(void *p, u32 tag) { ntk_pdev_note(p, 0); kp_free(p); return 0; }
K(Nop)(void) { return 0; }
K(One)(void) { return 1; }
K(KeInitializeEvent)(u8 *ev, u32 type, u8 st) { memset(ev, 0, 24); ev[0] = type == 1 ? 1 : 0; *(u32 *)(ev + 4) = st ? 1 : 0; ev[2] = 6; return 0; }
K(KeSetEvent)(u8 *ev, i32 inc, u8 wait) { u32 p = *(u32 *)(ev + 4); *(u32 *)(ev + 4) = 1; ntk_kick(ev + 4); return p; }
K(KeClearEvent)(u8 *ev) { *(u32 *)(ev + 4) = 0; return 0; }
K(KeReadStateEvent)(u8 *ev) { return *(u32 *)(ev + 4); }
K(KePulseEvent)(u8 *ev, i32 inc, u8 wait) { return *(u32 *)(ev + 4); }
/* No system shutdown here: an event that is never set. LiberNT's raw input thread waits on it and leaves its loop when it is signalled; a
   stub that left *ev alone handed it stack garbage, which ntk_sig counts as signalled for most bytes, so the thread could return at once. */
K(PoRequestShutdownEvent)(void **ev) { static u8 never[24]; k_KeInitializeEvent(never, 0, 0); if (ev) *ev = never; return 0; }
static int ntk_sig(u8 *o) { return (o[0] == 0 || o[0] == 1 || o[0] == 8 || o[0] == 9) ? *(u32 *)(o + 4) != 0 : 1; }
static void ntk_consume(u8 *o) { if (o[0] == 1 || o[0] == 9 || o[0] == 8) *(u32 *)(o + 4) = 0; }
/* set while the main thread is inside a message-retrieval service; a kernel wait made there is the idle message wait (win32k's locks do not come through here) */
static int ntk_msgwait;
static void ntk_winlist_idle(void); static int ntk_winlist_due(void); static void ntk_viewer_for_minimized(void);
static u64 ntk_do_wait(u32 count, u8 **objs, int any, i64p to)
{
    if (ntk_tls_me && ntk_tls_me->park && count >= 2 && !getenv("NT_RIT")) { if (trace) fprintf(stderr, "[ntk] raw input thread parked (no input devices yet)\n"); ntk_baton_release(ntk_tls_me); for (;;) pause(); }
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    if (getenv("NT_WAITLOG")) { fprintf(stderr, "[ntk] wait by %s: n=%u any=%d to=%s obj0=%p type=%u state=%u\n", ntk_tls_me ? ntk_tls_me->name : "?", count, any, to ? "timed" : "inf", objs[0], objs[0] ? objs[0][0] : 99, objs[0] ? *(u32 *)(objs[0] + 4) : 99); }
    i64 bo = 1000;
    for (;;) {
        u32 nsig = 0; int first = -1;
        for (u32 i = 0; i < count; i++) if (objs[i] && ntk_sig(objs[i])) { nsig++; if (first < 0) first = i; }
        if ((any && nsig) || (!any && nsig == count)) { if (any) ntk_consume(objs[first]); else for (u32 i = 0; i < count; i++) ntk_consume(objs[i]); return any ? (u64)first : 0; }
        i64 left = 0; if (to) { struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1); i64 el = ((i64)(t1.tv_sec - t0.tv_sec)) * 10000000 + (t1.tv_nsec - t0.tv_nsec) / 100; i64 lim = *to < 0 ? -*to : 0; if (el >= lim) return 0x102; left = (lim - el + 9) / 10; }
        ntk_watch_reset(); for (u32 i = 0; i < count; i++) if (objs[i]) ntk_watch(objs[i] + 4);
        if (ntk_msgwait) ntk_winlist_idle();
        i64 us = bo; bo = bo * 2 > 16000 ? 16000 : bo * 2; if (to && left < us) us = left;
        ntk_sleep(us);
    }
}
K(KeWaitForSingleObject)(u8 *o, u32 r, u32 m, u8 a, i64p to) { return ntk_do_wait(1, &o, 1, to); }
K(KeWaitForMultipleObjects)(u32 n, u8 **objs, u32 type, u32 r, u32 m, u8 a, i64p to, void *wb) { return ntk_do_wait(n, objs, type == 1, to); }
K(KeDelayExecutionThread)(u32 m, u8 a, i64p iv) { if (iv && *iv < 0) { u64 us = (u64)(-*iv) / 10; if (us > 2000000) us = 2000000; if (ntk_nthreads > 1) { struct timespec a0, a1; clock_gettime(CLOCK_MONOTONIC, &a0); for (;;) { clock_gettime(CLOCK_MONOTONIC, &a1); u64 el = (u64)((a1.tv_sec - a0.tv_sec) * 1000000 + (a1.tv_nsec - a0.tv_nsec) / 1000); if (el >= us) break; ntk_watch_reset(); ntk_sleep((i64)(us - el)); } } else usleep(us); } else ntk_yield(); return 0; }
K(KeQueryPerformanceCounter)(i64p freq) { if (freq) *freq = 10000000; return qpc_now(); }
K(KeQueryTimeIncrement)(void) { return 156250; }
K(KeBugCheckEx)(u32 code, u64 a, u64 b, u64 c, u64 d) { sud_selector = ALLOW; fprintf(stderr, "[ntk] KeBugCheckEx %#x (%#lx,%#lx,%#lx,%#lx)\n", code, a, b, c, d); if (ntk_reap_jb) siglongjmp(*ntk_reap_jb, 2); _exit(94); }
K(KeBugCheck)(u32 code) { sud_selector = ALLOW; fprintf(stderr, "[ntk] KeBugCheck %#x\n", code); if (ntk_reap_jb) siglongjmp(*ntk_reap_jb, 2); _exit(94); }
K(KeAddSystemServiceTable)(u64 *base, u32 *cnt, u32 limit, u8 *num, u32 idx) { ntk_ssdt = base; ntk_ssdt_limit = limit; ntk_sspt = num; fprintf(stderr, "[ntk] KeAddSystemServiceTable base=%p limit=%u index=%u\n", base, limit, idx); return 1; }
K(PsEstablishWin32Callouts)(void *c) { static u8 copy[0x100]; memcpy(copy, c, 0x88); ntk_callouts = copy; return 0; }
K(MmPageEntireDriver)(u64 addr) { return (u64)w32k_img; }
K(PsGetCurrentProcessId)(void) { if (ntk_reaping && *(u64 *)(ntk_eprocess + ET_PID)) return *(u64 *)(ntk_eprocess + ET_PID); return NTID(getpid()); }   /* reaping answers as the dead process, or win32k deletes our own GDI objects */
/* NT thread ids are the TEB ClientId (teb+0x48), not NTID(gettid): threads made by NtCreateThreadEx get ut_next_tid ids, which are what
   GetCurrentThreadId returns. win32k's IntTID2PTI (SetWindowsHookEx, PostThreadMessage, AttachThreadInput) checks PsGetThreadId(Lookup(id)) == id,
   so the lookup, the id and the Win32Thread all have to name the target thread (Qt: "failed to install GetMessage hook: 87" on worker threads). */
static u64 ntk_cur_ntid(void) { u64 id = teb ? *(u64 *)(teb + 0x48) : 0; return id ? id : NTID(syscall(SYS_gettid)); }
static struct nthread *ut_nth_by_ntid(u32 tid); static u32 ut_ntid_by_ethread(void *et, struct nthread **nth);   /* threads.inc */
K(PsGetCurrentThreadId)(void) { if (ntk_reaping && ntk_ethread && *(u64 *)(ntk_ethread + ET_TID)) return *(u64 *)(ntk_ethread + ET_TID); return ntk_cur_ntid(); }
K(PsGetCurrentProcessWin32Process)(void) { return ntk_w32_process; }
K(PsGetCurrentThreadWin32Thread)(void) { return ntk_w32_thread; }
K(PsGetProcessWin32Process)(void *p) { if (kp_fd >= 0 && p && (u8 *)p != ntk_eprocess) return *(u64 *)((u8 *)p + ET_W32); return ntk_w32_process; }
K(PsGetThreadWin32Thread)(void *t) { struct nthread *n = NULL; if (t && t != ntk_ethread) { if (ut_ntid_by_ethread(t, &n) && n) return n->w32thread; } return ntk_w32_thread; }
/* NT_TEST_KILL_IN_EXIT (tests/xlife): the process is killed inside its own exit callout, after win32k has torn its PROCESSINFO down but before
   the EPROCESS lets go of it, the way TerminateProcess catches a CEF process that is already exiting */
static __thread int ntk_exiting;   /* this thread is in its win32k exit callout */
K(PsSetProcessWin32Process)(void *p, u64 w, u64 prev) { if (!w && p && (u8 *)p == ntk_eprocess && ntk_exiting && !ntk_reaping && getenv("NT_TEST_KILL_IN_EXIT")) { sud_selector = ALLOW; raise(SIGKILL); }
    if (kp_fd >= 0 && p) *(u64 *)((u8 *)p + ET_W32) = w; if (!p || (u8 *)p == ntk_eprocess) ntk_w32_process = w; return 0; }
K(PsSetThreadWin32Thread)(void *t, u64 w, u64 prev) { ntk_w32_thread = w; if (t) *(u64 *)((u8 *)t + 0x1c8) = w; return 0; }
K(IoGetCurrentProcess)(void) { return (u64)ntk_eprocess; }
K(PsGetThreadProcess)(void *t) { return kp_fd >= 0 && t && *(u64 *)((u8 *)t + ET_EPROC) ? *(u64 *)((u8 *)t + ET_EPROC) : (u64)ntk_eprocess; }
K(PsGetProcessPeb)(void *p) { return (u64)peb; }
K(PsGetProcessPeb32)(void *p) { return wow64 ? (u64)peb32 : 0; }
/* Non-NULL marks a WoW64 process. ntk_wow_pfn_init hides it during NtUserInitializeClientPfnArrays: the WoW64 app is also our only "csrss",
   so its (32-bit) user32 procs and module must become gpsi->apfnClient* / hModClient or win32k never registers the server classes (desktop, menu). */
static int ntk_wow_pfn_init;
K(PsGetProcessWow64Process)(void *p) { return wow64 && !ntk_wow_pfn_init ? (u64)peb32 : 0; }
K(PsGetProcessId)(void *p) { return kp_fd >= 0 && p && *(u64 *)((u8 *)p + ET_PID) ? *(u64 *)((u8 *)p + ET_PID) : NTID(getpid()); }
K(PsGetThreadId)(void *t) { u32 id; if (t && t != ntk_ethread && (id = ut_ntid_by_ethread(t, NULL))) return id; if (kp_fd >= 0 && t && *(u64 *)((u8 *)t + ET_TID)) return *(u64 *)((u8 *)t + ET_TID); return ntk_cur_ntid(); }
K(PsGetThreadProcessId)(void *t) { return kp_fd >= 0 && t && *(u64 *)((u8 *)t + ET_PID) ? *(u64 *)((u8 *)t + ET_PID) : NTID(getpid()); }
K(PsGetProcessSessionId)(void *p) { return 1; }
K(PsGetCurrentProcessSessionId)(void) { return 1; }
K(ExGetPreviousMode)(void) { return 1; }
K(RtlAssert)(char *a, char *f, u32 l, char *m) { sud_selector = ALLOW; fprintf(stderr, "[ntk] ASSERT %s at %s:%u\n", a, f, l); sud_selector = BLOCK; return 0; }
/* Routines of ours that win32k keeps in its shared data are handed out as kernel thunks (ntk_kthunk, after dxgkrnl.inc) */
enum { KT_POOLALLOC, KT_POOLFREE, KT_DXGUNSUP, KT_DXGKMT, KT_SHADOWHOOK, KT_N };
static void *ntk_kthunk(int which);
K(ExInitializePagedLookasideList)(u8 *l, void *alloc, void *fr, u32 flags, u64 size, u32 tag, u16 depth) { memset(l, 0, 0x80); *(u32 *)(l + 40) = tag; *(u32 *)(l + 44) = (u32)size; *(void **)(l + 48) = alloc ? alloc : ntk_kthunk(KT_POOLALLOC); *(void **)(l + 56) = fr ? fr : ntk_kthunk(KT_POOLFREE); return 0; }
K(ExpInterlockedPopEntrySList)(u64 *hdr) { u64 *e = (u64 *)hdr[0]; if (!e) return 0; hdr[0] = *e; return (u64)e; }
K(ExpInterlockedPushEntrySList)(u64 *hdr, u64 *e) { u64 first = hdr[0]; *e = first; hdr[0] = (u64)e; return first; }
K(ExQueryDepthSList)(u64 *hdr) { int n = 0; for (u64 *e = (u64 *)hdr[0]; e && n < 100000; e = (u64 *)*e) n++; return n; }
K(MmGetSystemRoutineAddress)(struct ustr *n) { return 0; }
K(ProbeForRead)(void *a, u64 l, u32 al) { return 0; }
K(ProbeForWrite)(void *a, u64 l, u32 al) { return 0; }
K(MmIsAddressValid)(void *a) { int fd = open("/dev/null", O_WRONLY); int ok = write(fd, a, 1) == 1; close(fd); return ok; }
K(ExQueueWorkItem)(void *w, u32 q) { return 0; }
K(InbvCheckDisplayOwnership)(void) { return 0; }
K(InbvQueryBootScreen)(void) { return 0; }
static void ntk_obj_ref(void *o, int by);   /* only sections and threads are freed when their references run out */
K(ObfReferenceObject)(void *o) { ntk_obj_ref(o, 1); return 1; }
K(ObfDereferenceObject)(void *o) { ntk_obj_ref(o, -1); return 1; }
K(ExSystemTimeToLocalTime)(u64 *s, u64 *l) { *l = *s; return 0; }


/* ---- sections (memfd-backed so kernel and user views alias) ----
   A section is freed when its last reference is dropped. A view stays mapped until it is unmapped, with or without the section.
   win32k makes one for every large bitmap, so keeping either grows a drawing program without limit. */
struct ksec { u32 magic; int fd; u64 size; int filebacked, refs; u64 off; int shared, fdpid; char path[256]; };
/* section backing in a session: a range of the section area of the session file, same bytes and same kernel address in every process */
static u64 ntk_sec_alloc(u64 sz)
{
    sz = (sz + 0xfff) & ~0xfffull; u64 off = ~0ull;
    ntk_kl_acq(); struct kreg *r = &kp_h->reg;
    for (int i = 0; i < r->nsfree; i++) if (r->sfree[i].size >= sz) { off = r->sfree[i].off; if (r->sfree[i].size == sz) r->sfree[i] = r->sfree[--r->nsfree]; else { r->sfree[i].off += sz; r->sfree[i].size -= sz; } break; }
    if (off == ~0ull && r->secnext + sz <= KP_SECSIZE) { off = r->secnext; r->secnext += sz; }
    ntk_kl_rel(); return off;
}
static void ntk_sec_free(u64 off, u64 sz)
{
    sz = (sz + 0xfff) & ~0xfffull; fallocate(kp_fd, 0x03 /* PUNCH_HOLE | KEEP_SIZE */, (off_t)(KP_SECBASE + off), (off_t)sz);
    ntk_kl_acq(); struct kreg *r = &kp_h->reg; if (r->nsfree < 512) { r->sfree[r->nsfree].off = off; r->sfree[r->nsfree].size = sz; r->nsfree++; } ntk_kl_rel();
}
static u8 *ntk_teb_alloc(void)   /* a 0x4000-byte TEB slot in the session's TEB area, or NULL */
{
    if (!kp_base) kp_map(); if (kp_fd < 0) return NULL; u64 off = ~0ull;
    ntk_kl_acq(); struct kreg *r = &kp_h->reg;
    if (r->ntfree) off = r->tfree[--r->ntfree]; else if (r->tebnext + 0x4000 <= KP_TEBSIZE) { off = r->tebnext; r->tebnext += 0x4000; }
    ntk_kl_rel(); return off == ~0ull ? NULL : (u8 *)(KP_TEBVA + off);
}
static int ntk_teb_free(u8 *t)
{
    if ((u64)t < KP_TEBVA || (u64)t >= KP_TEBVA + KP_TEBSIZE) return 0;
    u64 off = (u64)t - KP_TEBVA; memset(t, 0, 0x4000);
    ntk_kl_acq(); struct kreg *r = &kp_h->reg; if (r->ntfree < 256) r->tfree[r->ntfree++] = off; ntk_kl_rel(); return 1;
}
static void ntk_sec_ref(void *o, int by)
{
    struct ksec *k = o;
    if (!k || k->magic != 0x4B534543 || (k->refs += by) > 0) return;
    k->magic = 0;
    if (k->shared) { if (!k->filebacked) ntk_sec_free(k->off, k->size); if (k->fd >= 0 && k->fdpid == getpid()) close(k->fd); kp_free(k); return; }
    close(k->fd); free(k);
}
static int ut_ethread_ref(void *o, int by);   /* threads.inc */
static void ntk_obj_ref(void *o, int by) { if (!ut_ethread_ref(o, by)) ntk_sec_ref(o, by); }   /* a thread's first: reading it as a section would not do */
/* the views mapped here, to know their sizes at unmap time; if the list cannot grow, a view just stays mapped */
static struct kview { u64 base, size; } *ntk_views; static int ntk_nviews, ntk_views_cap;
static void ntk_view_add(u64 base, u64 size)
{
    if (ntk_nviews == ntk_views_cap) {
        int cap = ntk_views_cap ? ntk_views_cap * 2 : 256; struct kview *v = realloc(ntk_views, cap * sizeof *v);
        if (!v) return;
        ntk_views = v; ntk_views_cap = cap;
    }
    ntk_views[ntk_nviews].base = base; ntk_views[ntk_nviews++].size = size;
}
static u32 ntk_unmap_view(u64 base)
{
    if (kp_fd >= 0 && ((base >= KP_SECVA && base < KP_SECVA + KP_SECSIZE) || (base >= KP_FVVA && base < KP_FVVA + (1ull << 30)))) return 0;
    for (int i = ntk_nviews - 1; i >= 0; i--) if (ntk_views[i].base == base) {
        munmap((void *)base, ntk_views[i].size); ntk_views[i] = ntk_views[--ntk_nviews];
        resv_del(base); if (base < 0x100000000ull) low_freed(base);
        break;
    }
    return 0;
}
K(MmCreateSection)(struct ksec **out, u32 acc, void *oa, i64p maxsz, u32 prot, u32 attr, u64 filehandle, u8 *fobj)
{
    struct ksec *k = ntk_salloc(sizeof *k); k->magic = 0x4B534543; k->refs = 1; k->shared = kp_fd >= 0; k->fdpid = getpid();
    int ffd = -1;
    if (fobj && *(u32 *)fobj == 0x4B46494C) ffd = *(int *)(fobj + 8);
    else if (filehandle) { struct handle *fh = h_get(filehandle); if (fh && fh->fd >= 0) ffd = fh->fd; }
    if (ffd >= 0) {
        struct stat st; fstat(ffd, &st); k->fd = dup(ffd); k->size = maxsz && *maxsz ? (u64)*maxsz : (u64)st.st_size; k->filebacked = 1;
        if (k->shared) { char lk[64]; snprintf(lk, sizeof lk, "/proc/self/fd/%d", ffd); ssize_t n = readlink(lk, k->path, sizeof k->path - 1); if (n > 0) k->path[n] = 0; }
        *out = k; return 0;
    }
    k->size = maxsz ? (u64)*maxsz : 0x1000;
    if (k->shared) { k->fd = -1; k->off = ntk_sec_alloc(k->size); if (k->off == ~0ull) { kp_free(k); return ST_NO_MEMORY; } *out = k; return 0; }
    k->fd = memfd_create("ntsec", 0);
    if (k->fd < 0 || ftruncate(k->fd, (k->size + 0xfff) & ~0xfffull)) { free(k); return ST_NO_MEMORY; }
    *out = k; return 0;
}
static u64 ntk_map_sec(struct ksec *k, u64 *pbase, u64 *psize, u64 off, int kernel)
{
    u64 sz = (psize && *psize ? *psize : k->size); sz = (sz + 0xfff) & ~0xfffull;
    /* session, anonymous section: a kernel view is the section's own place in the shared area (same address in every process, nothing to map or
       unmap); a user view maps its bytes from the session file wherever this process likes */
    if (k->shared && !k->filebacked) {
        if (kernel) { if (off + sz > ((k->size + 0xfff) & ~0xfffull)) return (u64)(u32)ST_NO_MEMORY; *pbase = KP_SECVA + k->off + off; if (psize) *psize = sz; return 0; }
        void *m = wow64 ? low_mmap(sz, 0x80000000ull, PROT_READ | PROT_WRITE, MAP_SHARED, kp_fd, KP_SECBASE + k->off + off) : mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, kp_fd, KP_SECBASE + k->off + off);
        if (m == MAP_FAILED) return (u64)(u32)ST_NO_MEMORY;
        resv_add((u64)m, sz); ntk_view_add((u64)m, sz); *pbase = (u64)m; if (psize) *psize = sz; return 0;
    }
    /* session, file-backed section: a kernel view is placed at an address taken from a table in the session header, so that every process maps it
       at the same place (win32k stores such pointers in shared memory) */
    int ffd = k->fd; if (k->shared && k->fdpid != getpid()) ffd = open(k->path, O_RDONLY);
    if (k->shared && kernel) {
        struct kreg *r = &kp_h->reg; ntk_kl_acq(); u64 va = KP_FVVA + r->fvnext; int ix = r->nfv < 64 ? r->nfv++ : -1; if (ix >= 0) r->fvnext += (sz + 0xfffff) & ~0xfffffull;
        if (ix >= 0) { snprintf(r->fv[ix].path, sizeof r->fv[ix].path, "%s", k->path); r->fv[ix].off = off; r->fv[ix].size = sz; r->fv[ix].va = va; } ntk_kl_rel();
        if (ix < 0) return (u64)(u32)ST_NO_MEMORY;
        void *m = mmap((void *)va, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED_NOREPLACE, ffd, off);
        if (ffd != k->fd) close(ffd);
        if (m != (void *)va) return (u64)(u32)ST_NO_MEMORY;
        resv_add(va, sz); *pbase = va; if (psize) *psize = sz; return 0;
    }
    /* WoW64: win32k hands these views (user heap, shared info) to 32-bit user32 via wow64win, which rejects pointers > 4GB */
    int fl = k->filebacked ? MAP_PRIVATE : MAP_SHARED;
    void *m = wow64 ? low_mmap(sz, 0x80000000ull, PROT_READ | PROT_WRITE, fl, ffd, off) : mmap(NULL, sz, PROT_READ | PROT_WRITE, fl, ffd, off);
    if (ffd != k->fd) close(ffd);
    if (m == MAP_FAILED) return (u64)(u32)ST_NO_MEMORY;
    resv_add((u64)m, sz); ntk_view_add((u64)m, sz); *pbase = (u64)m; if (psize) *psize = sz; return 0;
}
/* win32k's own ZwAllocateVirtualMemory / ZwFreeVirtualMemory (the desktop heap's commit routine, user-heap growth): the ntdll stub would run its syscall
   instruction while the selector is BLOCK (win32k runs inside a handled syscall) and reach the Linux kernel itself, which answered -EINVAL (0xFFFFFFEA):
   the commit failed at random, the heap allocation with it, and the Teams threads that needed it ended */
K(ZwAllocateVirtualMemory)(void *proc, u64 *base, u64 zb, u64 *size, u32 type, u32 prot) { u32 old = 0; return (u32)vm_op('A', base, size, type, prot, &old); }
/* While reaping, user addresses belong to the dead process: the same address here is our own memory, so nothing there is freed or unmapped. */
K(ZwFreeVirtualMemory)(void *proc, u64 *base, u64 *size, u32 type) { u32 old = 0; if (ntk_reaping && base && *base < 0x7ff000000000ull) return 0; return (u32)vm_op('F', base, size, type, 0, &old); }
/* win32k's ZwYieldExecution (co_IntGetPeekMessage, when an empty PeekMessage finds nothing and PM_NOYIELD is not set; the user lock is already left):
   resolved to the ntdll stub it was a second SIGSYS trap inside every empty PeekMessage (~2 us). Here it yields as Windows and Wine do, with the
   baton released so a thread that waits on it can run meanwhile. */
K(ZwYieldExecution)(void)
{
    char sel = sud_selector; sud_selector = ALLOW;   /* win32k runs with the selector at BLOCK: a host call from libc (outside ntlayer-direct's range) would trap */
    struct nthread *me = ntk_tls_me; int rel = me && ntk_held && ntk_par();
    if (rel) ntk_baton_release(me);
    sched_yield();
    if (rel) ntk_baton_acquire(me);
    sud_selector = sel; return 0;
}
K(MmMapViewInSessionSpace)(struct ksec *k, u64 *base, u64 *size) { return ntk_map_sec(k, base, size, 0, 1); }
K(MmMapViewInSystemSpace)(struct ksec *k, u64 *base, u64 *size) { return ntk_map_sec(k, base, size, 0, 1); }
K(MmMapViewOfSection)(struct ksec *k, void *proc, u64 *base, u64 zb, u64 commit, i64p off, u64 *size, u32 inh, u32 alloc, u32 prot) { u64 r = ntk_map_sec(k, base, size, off ? (u64)*off : 0, 0); if (getenv("NT_MMLOG")) fprintf(stderr, "[ntk] MmMapViewOfSection k=%p size=%#lx -> %#lx\n", k, size ? *size : 0, r); return r; }
K(MmUnmapViewOfSection)(void *proc, void *base) { if (ntk_reaping && (u64)base < 0x7ff000000000ull) return 0; return ntk_unmap_view((u64)base); }
K(MmUnmapViewInSessionSpace)(void *base) { return ntk_unmap_view((u64)base); }
K(MmUnmapViewInSystemSpace)(void *base) { return ntk_unmap_view((u64)base); }
/* Atom tables. ntdll's allocate their entries from the process heap, which is private to the process that made the table; win32k keeps the window
   station's table (class and message atoms) in shared memory, so in a session the table is made here, in the shared arena. Outside a session the
   ntdll functions are called as before. */
#define KAT_MAX 2048
#define KAT_NAME 128
struct katom { u16 atom, refs; u8 pinned, len; u16 pad; u16 name[KAT_NAME]; };
struct katab { u32 magic; int n; u16 next; struct katom e[KAT_MAX]; };
static void *ntk_ntdll_fn(const char *n) { return find_export(ntdll_img, n); }
static int kat_name(const u16 *in, u16 *out, u32 *len)   /* NUL-terminated name -> upper-cased copy */
{ u32 n = 0; while (in[n] && n < KAT_NAME) { u16 c = in[n]; out[n] = c >= 'a' && c <= 'z' ? c - 32 : c; n++; } if (in[n]) return 0; *len = n; return 1; }
static int kat_int(const u16 *nm, u16 *atom)   /* "#123" is the integer atom 123 */
{ if (nm[0] != '#' || !nm[1]) return 0; u32 v = 0; for (int i = 1; nm[i]; i++) { if (nm[i] < '0' || nm[i] > '9') return 0; v = v * 10 + (nm[i] - '0'); if (v > 0xffff) return 0; } if (!v || v >= 0xC000) return 0; *atom = (u16)v; return 1; }
static struct katom *kat_find(struct katab *t, const u16 *up, u32 len)   /* up is upper-case; stored names keep their spelling */
{ for (int i = 0; i < t->n; i++) { struct katom *e = &t->e[i]; if (!e->atom || e->len != len) continue; u32 k = 0; for (; k < len; k++) { u16 c = e->name[k]; if (c >= 'a' && c <= 'z') c -= 32; if (c != up[k]) break; } if (k == len) return e; } return NULL; }
static struct katom *kat_atom(struct katab *t, u16 a) { for (int i = 0; i < t->n; i++) if (t->e[i].atom == a) return &t->e[i]; return NULL; }
K(RtlCreateAtomTable)(u32 sz, struct katab **out)
{
    if (kp_fd < 0) return ((u64 MS (*)(u32, void *))ntk_ntdll_fn("RtlCreateAtomTable"))(sz, out);
    struct katab *t = ntk_salloc(sizeof *t); if (!t) return 0xC0000017; t->magic = 0x4154424b; t->next = 0xC000; *out = t; return 0;
}
K(RtlDestroyAtomTable)(struct katab *t) { if (kp_fd < 0) return ((u64 MS (*)(void *))ntk_ntdll_fn("RtlDestroyAtomTable"))(t); if (t) kp_free(t); return 0; }
K(RtlAddAtomToAtomTable)(struct katab *t, u16 *nm, u16 *atom)
{
    if (kp_fd < 0) return ((u64 MS (*)(void *, void *, void *))ntk_ntdll_fn("RtlAddAtomToAtomTable"))(t, nm, atom);
    if ((u64)nm < 0x10000) { if (atom) *atom = (u16)(u64)nm; return 0; }
    u16 ia, up[KAT_NAME]; u32 len;
    if (kat_int(nm, &ia)) { *atom = ia; return 0; }
    if (!kat_name(nm, up, &len)) return 0xC0000106; if (!len) return 0xC000000D;
    ntk_kl_acq(); struct katom *e = kat_find(t, up, len); u64 st = 0;
    if (e) { if (e->refs != 0xffff) e->refs++; *atom = e->atom; }
    else if (t->n < KAT_MAX && t->next < 0xFFFF) { e = &t->e[t->n++]; e->atom = t->next++; e->refs = 1; e->len = (u8)len; e->pinned = 0; for (u32 i = 0; i < len; i++) e->name[i] = nm[i]; *atom = e->atom; }
    else st = 0xC0000017;
    ntk_kl_rel();
    return st;
}
K(RtlLookupAtomInAtomTable)(struct katab *t, u16 *nm, u16 *atom)
{
    if (kp_fd < 0) return ((u64 MS (*)(void *, void *, void *))ntk_ntdll_fn("RtlLookupAtomInAtomTable"))(t, nm, atom);
    if ((u64)nm < 0x10000) { if (atom) *atom = (u16)(u64)nm; return 0; }
    u16 ia, up[KAT_NAME]; u32 len; if (kat_int(nm, &ia)) { *atom = ia; return 0; }
    if (!kat_name(nm, up, &len)) return 0xC0000106;
    ntk_kl_acq(); u64 st = 0xC0000034; struct katom *e = kat_find(t, up, len); if (e) { *atom = e->atom; st = 0; }
    ntk_kl_rel(); return st;
}
K(RtlDeleteAtomFromAtomTable)(struct katab *t, u16 atom);
/* NtAddAtom / NtFindAtom: in a session the global atoms are shared by its processes (window properties and DDE name things with them) */
static int ntk_global_atom(const u16 *nm, u32 chars, int add, u16 *atom, u32 *st)
{
    if (kp_fd < 0 || !kp_h) return 0;
    u16 buf[KAT_NAME + 1], a = 0; if (chars > KAT_NAME) { *st = 0xC0000106; return 1; }
    memcpy(buf, nm, chars * 2); buf[chars] = 0;
    struct katab *t = kp_h->gatoms;
    if (!t) {
        struct katab *n = ntk_salloc(sizeof *n); if (!n) { *st = 0xC0000017; return 1; }
        n->magic = 0x4154424b; n->next = 0xC000;
        ntk_kl_acq(); if (!kp_h->gatoms) { kp_h->gatoms = n; n = NULL; } ntk_kl_rel();
        if (n) kp_free(n); t = kp_h->gatoms;
    }
    if (add < 0) { *st = (u32)k_RtlDeleteAtomFromAtomTable(t, *atom); return 1; }
    *st = (u32)(add ? k_RtlAddAtomToAtomTable(t, buf, &a) : k_RtlLookupAtomInAtomTable(t, buf, &a));
    if (!*st && atom) *atom = a;
    return 1;
}
K(RtlDeleteAtomFromAtomTable)(struct katab *t, u16 atom)
{
    if (kp_fd < 0) return ((u64 MS (*)(void *, u32))ntk_ntdll_fn("RtlDeleteAtomFromAtomTable"))(t, atom);
    ntk_kl_acq(); struct katom *e = kat_atom(t, atom); u64 st = 0xC0000008 /* INVALID_HANDLE */;
    if (e) { if (e->pinned) st = 0xC0000030 /* INVALID_PARAMETER_MIX? treat as busy */; else { if (e->refs > 1) e->refs--; else e->atom = 0; st = 0; } }
    ntk_kl_rel(); return st;
}
K(RtlPinAtomInAtomTable)(struct katab *t, u16 atom)
{
    if (kp_fd < 0) return ((u64 MS (*)(void *, u32))ntk_ntdll_fn("RtlPinAtomInAtomTable"))(t, atom);
    if (atom < 0xC000) return 0;
    ntk_kl_acq(); struct katom *e = kat_atom(t, atom); u64 st = 0xC0000008; if (e) { e->pinned = 1; st = 0; } ntk_kl_rel(); return st;
}
K(RtlQueryAtomInAtomTable)(struct katab *t, u16 atom, u32 *refs, u32 *pins, u16 *name, u32 *namelen)
{
    if (kp_fd < 0) return ((u64 MS (*)(void *, u32, void *, void *, void *, void *))ntk_ntdll_fn("RtlQueryAtomInAtomTable"))(t, atom, refs, pins, name, namelen);
    ntk_kl_acq(); u64 st = 0;
    if (atom < 0xC000) { if (!atom) st = 0xC0000008; else { if (refs) *refs = 1; if (pins) *pins = 1; if (name && namelen) { char b[8]; int n = snprintf(b, sizeof b, "#%u", atom); u32 cap = *namelen / 2; if (cap > (u32)n) { for (int i = 0; i < n; i++) name[i] = b[i]; name[n] = 0; *namelen = n * 2; } else { *namelen = n * 2; st = 0xC0000023; } } else if (namelen) { char b[8]; *namelen = snprintf(b, sizeof b, "#%u", atom) * 2; } } }
    else { struct katom *e = kat_atom(t, atom); if (!e) st = 0xC0000008; else { if (refs) *refs = e->refs; if (pins) *pins = e->pinned; if (name && namelen) { u32 cap = *namelen / 2; if (cap > e->len) { memcpy(name, e->name, e->len * 2); name[e->len] = 0; *namelen = e->len * 2; } else { *namelen = e->len * 2; st = 0xC0000023; } } else if (namelen) *namelen = e->len * 2; /* size query: win32k sizes user32's icon module-name buffer from this */ } }
    ntk_kl_rel(); return st;
}
/* NtQueryInformationAtom, AtomBasicInformation: {u16 usage, flags, namelen; WCHAR name[]} */
static int ntk_query_atom(u16 atom, void *out, u32 len, u32 *retlen, u32 *st)
{
    if (kp_fd < 0 || !kp_h) return 0;
    if (!out || len < 8) { *st = 0xC0000004; return 1; }
    if (!kp_h->gatoms && atom >= 0xC000) { *st = 0xC0000008; return 1; }
    u16 *o = out; u32 refs = 0, pins = 0, n = len - 6;
    *st = (u32)k_RtlQueryAtomInAtomTable(kp_h->gatoms, atom, &refs, &pins, o + 3, &n);
    if (!*st) { o[0] = (u16)refs; o[1] = (u16)pins; o[2] = (u16)n; }
    if (retlen) *retlen = 6 + n + 2;
    return 1;
}
/* the logon id of the token: always 0, which is the user LUID of the window station here (nothing ever calls NtUserSetWindowStationUser), so that every process is interactive on it (win32k compares LUIDs) */
K(SeQueryAuthenticationIdToken)(void *tok, u32 *luid) { if (luid) { luid[0] = 0; luid[1] = 0; } return 0; }
K(MmSecureVirtualMemory)(void *a, u64 s, u32 p) { return (u64)a ? (u64)a : 1; }
K(MmUnsecureVirtualMemory)(void *h) { return 0; }

/* ---- object manager (single address space, objects are heap blocks) ---- */
struct kobj { u32 magic; int refs; u64 type; char name[128]; u8 obhdr[0x50]; };  /* obhdr = OBJECT_HEADER_NAME_INFO (0x20) + OBJECT_HEADER (0x30) right before the body */
/* Named objects. In a shared session the list lives in the arena: a window station or desktop one process creates (Chromium's
   sandbox makes an alternate pair for its renderers) has to open by name in the others. */
static struct kobj *ntk_named_own[512]; static int ntk_nnamed_own;
static void ntk_named_add(struct kobj *h)
{
    if (kp_fd < 0) { if (ntk_nnamed_own < 512) ntk_named_own[ntk_nnamed_own++] = h; return; }
    ntk_kl_acq(); struct kreg *r = &kp_h->reg; if (r->nnamed < 512) { r->named[r->nnamed] = (u64)h; __atomic_store_n(&r->nnamed, r->nnamed + 1, __ATOMIC_RELEASE); } ntk_kl_rel();
}
static struct kobj *ntk_named_find(const char *n)
{
    int cnt = kp_fd < 0 ? ntk_nnamed_own : __atomic_load_n(&kp_h->reg.nnamed, __ATOMIC_ACQUIRE);
    for (int i = 0; i < cnt; i++) { struct kobj *h = kp_fd < 0 ? ntk_named_own[i] : (struct kobj *)kp_h->reg.named[i]; if (!strcasecmp(h->name, n)) return h; }
    return NULL;
}
K(ObCreateObject)(u32 mode, u64 type, struct objattr *oa, u32 own, void *pc, u32 size, u32 pcg, u32 npcg, u64 *out)
{
    struct kobj *h = ntk_salloc(sizeof *h + size + 16); h->magic = 0x4B4F424A; h->refs = 1; h->type = type;
    if (oa && oa->name && oa->name->len) {
        u16_to_ascii(oa->name->buf, oa->name->len / 2, h->name, sizeof h->name);
        /* win32k reads OBJECT_HEADER_TO_NAME_INFO (UOI_NAME on window stations): leaf name, InfoMask |= OBP_NAME_INFO_MASK */
        u32 n = oa->name->len / 2, b = 0; for (u32 i = 0; i < n; i++) if (oa->name->buf[i] == '\\') b = i + 1;
        struct ustr *nu = (struct ustr *)(h->obhdr + 8); nu->len = nu->max = (u16)((n - b) * 2); nu->buf = ntk_salloc(nu->len + 2);
        memcpy(nu->buf, oa->name->buf + b, nu->len); nu->buf[n - b] = 0; h->obhdr[0x20 + 0x1a] = 0x02;
    }
    *out = (u64)(h + 1); return 0;
}
static int ntk_handle_for(struct kobj *h, u64 body)
{
    int i = h_alloc(H_OTHER); htab[i].base = (u8 *)body; htab[i].attrs = 0x4B4F; snprintf(htab[i].path, sizeof htab[i].path, "%s", h->name); return i;
}
K(ObInsertObject)(u64 body, void *acc, u32 desired, u32 bias, u64 *newobj, u64 *handle)
{
    struct kobj *h = (struct kobj *)body - 1; if (h->name[0]) ntk_named_add(h);
    if (newobj) *newobj = body;
    if (handle) *handle = I2H(ntk_handle_for(h, body)); return 0;
}
K(ObReferenceObjectByHandle)(u64 handle, u32 acc, u64 type, u32 mode, u64 *obj, void *hinfo)
{
    struct handle *hh = h_get(handle);
    if (!hh) return ST_INVALID_HANDLE;
    if (hh == &htab[MAXH-1]) { *obj = (u64)ntk_eprocess; return 0; }
    if (hh == &htab[MAXH-2]) { *obj = (u64)ntk_ethread; ntk_obj_ref(ntk_ethread, 1); return 0; }
    if (hh->type == H_PROCESS && kp_fd >= 0 && hh->pid > 0 && hh->pid != getpid()) { u64 ep = ntk_lookup_ident(0, NTID(hh->pid)); if (ep) { *obj = ep; return 0; } return ST_INVALID_HANDLE; }   /* a session process: its EPROCESS */
    if (hh->type == H_FILE && hh->fd >= 0) { if (!hh->base) { hh->base = ntk_salloc(0x100); *(u32 *)hh->base = 0x4B46494C; *(int *)(hh->base + 8) = dup(hh->fd); h_share(hh); } *obj = (u64)hh->base; return 0; }
    if (hh->type == H_EVENT) { if (!hh->base) { hh->base = ntk_salloc(64); hh->base[0] = hh->attrs == 1; *(u32 *)(hh->base + 4) = hh->signaled; hh->base[2] = 6; } *obj = (u64)hh->base; return 0; }
    if (hh->attrs == 0x4B4F && hh->base) { *obj = (u64)hh->base; ntk_obj_ref(hh->base, 1); return 0; }
    return ST_INVALID_HANDLE;
}
K(ObReferenceObjectByPointer)(u64 obj, u32 acc, u64 type, u32 mode) { ntk_obj_ref((void *)obj, 1); return 0; }
K(ObOpenObjectByPointer)(u64 obj, u32 attrs, void *state, u32 acc, u64 type, u32 mode, u64 *handle) { struct kobj *h = (struct kobj *)obj - 1; *handle = I2H(ntk_handle_for(h, obj)); ntk_obj_ref((void *)obj, 1); /* closing the handle does not drop this: the section is kept */ return 0; }
K(ObOpenObjectByName)(struct objattr *oa, u64 type, u32 mode, void *state, u32 acc, void *pc, u64 *handle)
{
    char n[128]; get_objname(oa, n, sizeof n);
    if (oa && oa->root) {
        struct handle *rh = h_get(oa->root);
        if (rh && rh->attrs == 0x4B4F && rh->base) {
            struct kobj *ro = (struct kobj *)rh->base - 1;
            void **co = (void **)ntk_callouts;
            if (co && co[14] && (ro->type == (u64)ntk_objtype_blocks[2] || (kp_fd >= 0 && ro->type == kp_h->reg.wstype))) {
                struct ustr remaining = *oa->name, complete = *oa->name; u64 outobj = 0;
                struct { u64 parseobj, objtype, access; u8 mode; u32 attrs; struct ustr *complete; struct ustr *remaining; void *ctx; void *qos; u64 *object; } pp;
                memset(&pp, 0, sizeof pp); static __thread u32 as[64]; memset(as, 0, sizeof as); as[4] = 0; as[5] = acc ? acc : 0x02000000; as[6] = acc;   /* an ACCESS_STATE that grants what was asked: win32k's parse routines read it (RemainingDesiredAccess +0x10, PreviouslyGrantedAccess +0x14) */
                pp.parseobj = (u64)rh->base; pp.objtype = type; pp.access = (u64)as; pp.mode = (u8)mode; pp.attrs = oa->attrs; pp.complete = &complete; pp.remaining = &remaining; pp.ctx = pc; pp.object = &outobj;
                NTSTATUS MS (*parse)(void *) = co[14]; NTSTATUS st = parse(&pp);
                if (st == 0 && outobj) { struct kobj *oo = (struct kobj *)outobj - 1; *handle = I2H(ntk_handle_for(oo, outobj)); return 0; }
                if (trace) fprintf(stderr, "[ntk] ObOpenObjectByName parse of '%s' -> %#x\n", n, (u32)st);
                return st ? st : ST_NOT_FOUND;
            }
        }
    }
    struct kobj *no = ntk_named_find(n);
    if (!no && kp_fd >= 0 && strchr(n, '\\')) no = ntk_named_find(strrchr(n, '\\') + 1);   /* a session-relative path (\Sessions\1\Windows\WindowStations\WinSta0): the named objects here are kept by leaf name */
    if (no) { *handle = I2H(ntk_handle_for(no, (u64)(no + 1))); return 0; }
    if (trace) fprintf(stderr, "[ntk] ObOpenObjectByName: '%s' not found\n", n);
    return ST_NOT_FOUND;
}
K(ObCloseHandle)(u64 handle, u32 mode) { if (ntk_reaping) return 0;   /* the value is from the dead process's table: here it names one of our own handles */ struct handle *h = h_get(handle); if (h && h->type != H_NONE) { h_unarm(h); h->type = H_NONE; int ix = (int)(h - htab); h_closed[ix].tid = (int)syscall(SYS_gettid); h_closed[ix].how = 'O'; } return 0; }
K(ObGetObjectType)(u64 body) { return ((struct kobj *)body - 1)->type; }
K(ObSetHandleAttributes)(void) { return 0; }
K(ObFindHandleForObject)(void) { return ST_NOT_FOUND; }
K(PsSetProcessWindowStation)(u8 *proc, u64 h) { if (trace) fprintf(stderr, "[ntk] PsSetProcessWindowStation(%p, %#lx) eproc=%p\n", proc, h, ntk_eprocess); *(u64 *)(proc + 0x2C8) = h; return 0; }     /* EPROCESS.Win32WindowStation (amd64 offset 0x2C8 found by scanning win32k.sys for IoGetCurrentProcess()->field loads; the 0x2B8 asserted in ndk/pstypes.h is the ARM64 layout) */
K(PsGetProcessWin32WindowStation)(u8 *proc) { return *(u64 *)(proc + 0x2C8); }
K(PsLookupProcessByProcessId)(u64 pid, u64 *proc) { if (kp_fd >= 0 && pid != NTID(getpid())) { u64 ep = ntk_lookup_ident(0, pid); if (ep) { *proc = ep; return 0; } *proc = 0; return 0xC000000B; } *proc = (u64)ntk_eprocess; return 0; }
K(PsLookupThreadByThreadId)(u64 tid, u64 *th)
{
    /* referenced for the caller, which lets go with ObDereferenceObject */
    if ((u32)tid == (u32)ntk_cur_ntid()) { *th = (u64)ntk_ethread; ntk_obj_ref(ntk_ethread, 1); return 0; }
    struct nthread *n = ut_nth_by_ntid((u32)tid); if (n && n->ethread) { *th = (u64)n->ethread; ntk_obj_ref(n->ethread, 1); return 0; }
    { u64 et = ntk_lookup_ident(1, tid); if (et) { *th = et; return 0; } }
    *th = 0; return 0xC000000B;   /* STATUS_INVALID_CID */
}
static u8 ntk_token[0x400];
K(PsReferencePrimaryToken)(void) { return (u64)ntk_token; }
K(PsReferenceImpersonationToken)(void) { return 0; }

K(RtlGetDefaultCodePage)(u16 *ansi, u16 *oem) { *ansi = 1252; *oem = 437; return 0; }

/* ---- video miniport: \Device\Video0 backed by a shared-memory framebuffer ---- */
static u8 *ntk_load(const char *sysname, int force);
static u8 *ntk_fb; static int ntk_fb_fd = -1;
/* Hardware pointer: the framebuf driver hands the cursor shape/position to the miniport, which publishes it in a
   header after the frame in the same memfd; the presenter composites it.  Layout (u32): [0] 'NTCU' [1] serial
   [2] enable [3] col (s32) [4] row (s32) [5] w [6] h, ARGB pixels (NTK_CUR_MAX wide) at +64. */
#define NTK_CUR_MAX 64
#define NTK_CUR_OFF ((size_t)FB_W * FB_H * 4)
/* Window list for the seamless viewer, after the cursor block: header u32 [0]'NTWL' [1]seq (odd while writing) [2]count [3]active hwnd,
   then NTK_WL_MAX entries of struct ntk_wle (top of Z order first). */
#define NTK_WL_OFF (NTK_CUR_OFF + 64 + NTK_CUR_MAX * NTK_CUR_MAX * 4)
#define NTK_WL_MAX 32
struct ntk_wle { u32 hwnd; i32 x, y, w, h; u32 style, exstyle, owner, pad[4]; char title[128]; };
#define NTK_FB_TOTAL (NTK_WL_OFF + 16 + NTK_WL_MAX * sizeof(struct ntk_wle))
static u32 ntk_shared_warp_prev(void) { return kp_fd >= 0 && kp_h ? kp_h->reg.warp_prev : 0; }
static u32 *idev_curblk(void) { return ntk_fb ? (u32 *)(ntk_fb + NTK_CUR_OFF) : NULL; }
/* wakes the viewer's waiter thread, which FUTEX_WAITs on cursor-block word [14] (the fb seqlock) through its own mapping of the memfd:
   shared, not _PRIVATE. Called after each published frame, cursor change and relative-mode change, so the viewer never polls for them. */
static void ntk_view_wake(void) { if (ntk_fb) syscall(SYS_futex, (u32 *)(ntk_fb + NTK_CUR_OFF) + 14, FUTEX_WAKE, 0x7fffffff, NULL, NULL, 0); }
static void ntk_cur_bump(void) { u32 *h = (u32 *)(ntk_fb + NTK_CUR_OFF); h[0] = 0x5543544e; __atomic_add_fetch(&h[1], 1, __ATOMIC_RELEASE); ntk_view_wake(); }
static u8 ntk_video_dev[0x200], ntk_video_file[0x100];
struct kirp { u32 magic; u32 ioctl; u8 *in; u32 inlen; u8 *out; u32 outlen; u64 *iosb; u8 *event; };
static void ntk_spawn_viewer(void);
#define NTK_FB_ADDR 0x7ff4c0000000ull
static void ntk_fb_init(void)
{
    if (ntk_fb) return;
    ntk_screen_cfg();
    ntk_fb_fd = memfd_create("ntfb", 0); ftruncate(ntk_fb_fd, NTK_FB_TOTAL);
    if (kp_fd >= 0) {   /* session: every process maps the one framebuffer at the same address (win32k's display driver keeps pointers into it) */
        ntk_fb = mmap((void *)NTK_FB_ADDR, NTK_FB_TOTAL, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, ntk_fb_fd, 0);
        if (ntk_fb != (u8 *)NTK_FB_ADDR) { fprintf(stderr, "[session] cannot map the framebuffer at %#lx\n", (unsigned long)NTK_FB_ADDR); _exit(97); }
        kp_h->reg.fb_addr = NTK_FB_ADDR; kp_h->reg.fb_fd_num = ntk_fb_fd; { char b[16]; snprintf(b, sizeof b, "%d", ntk_fb_fd); setenv("NT_SESSION_FBFD", b, 1); }
    } else
    ntk_fb = mmap(NULL, NTK_FB_TOTAL, PROT_READ | PROT_WRITE, MAP_SHARED, ntk_fb_fd, 0);
    resv_add((u64)ntk_fb, NTK_FB_TOTAL);
    /* left zero (memfd pages stay unallocated: 33 MB per process at 4K, and most processes - launcher, content - never draw); NT_FBINIT
       fills 0x90 to show what was never drawn */
    if (getenv("NT_FBINIT")) memset(ntk_fb, 0x90, (size_t)FB_W * FB_H * 4);
    ntk_pubgen = (u32 *)(ntk_fb + NTK_CUR_OFF) + 7;
}
/* Tear-free scan-out. framebuf draws into a shadow surface and, left alone, copies dirty rects under 1 MB to scan-out at once but publishes
   bigger ones (a 1080p game frame is 8 MB) one 1 MB stripe per SynchronizeDriver timer tick, so the viewer's copy mixes stripes of several
   frames and shows them on an irregular ~60 Hz beat. framebuf has a publish hook for exactly this (PDEV.ShadowPublish, used by the rpi5vc4 and
   dxgkrnl ports): when set, every dirty rect goes to the hook and the driver's own queue/stripe/timer paths stand down. Our hook only unions the
   rect; ntk_scanout_publish (every NTK_PUB: service return, SynchronizeDriver, baton hand-over) copies it shadow -> scan-out inside a seqlock,
   cursor-block word [14]: odd while copying, even when done. The viewer copies only when [14] is even and unchanged across its copy, so it
   always shows whole frames, at game rate. The PDEV is found through its 'FUBF' pool allocation (EngAllocMem(FL_ZERO_MEMORY, 0x140)) and
   validated by ScreenPtr == our scan-out; offsets are LiberNT framebuf.h x64 (checked against framebuf.dll). */
#define NTK_FB_SEQ 14
enum { PD_W = 0x1c, PD_H = 0x20, PD_DELTA = 0x24, PD_BPP = 0x28, PD_SCREEN = 0x40, PD_SHADOWPTR = 0x58, PD_SHADOWON = 0x60, PD_PUBLISH = 0x68,
       PD_FLUSHVALID = 0x90, PD_PENDVALID = 0x94, PD_FLUSHSTARTED = 0x98 };
static u8 *ntk_own_pdevs[8], *ntk_spdev;
#define ntk_pdevs (kp_fd >= 0 && kp_h ? kp_h->reg.pdevs : ntk_own_pdevs)
static i32 ntk_dirty[4]; static int ntk_dirty_on, ntk_shadow_off = -1;
static void ntk_pdev_note(void *p, int add)
{
    if (add) { for (int i = 0; i < 8; i++) if (!ntk_pdevs[i]) { ntk_pdevs[i] = p; return; } return; }
    if (!p) return; for (int i = 0; i < 8; i++) if (ntk_pdevs[i] == p) { ntk_pdevs[i] = NULL; if (ntk_spdev == p) ntk_spdev = NULL; }
}
static void ntk_dirty_add(i32 l, i32 t, i32 r, i32 b)
{
    if (r < l) { i32 x = l; l = r; r = x; } if (b < t) { i32 x = t; t = b; b = x; }
    if (l >= r || t >= b) return;
    if (!ntk_dirty_on) { ntk_dirty[0] = l; ntk_dirty[1] = t; ntk_dirty[2] = r; ntk_dirty[3] = b; ntk_dirty_on = 1; return; }
    if (l < ntk_dirty[0]) ntk_dirty[0] = l; if (t < ntk_dirty[1]) ntk_dirty[1] = t; if (r > ntk_dirty[2]) ntk_dirty[2] = r; if (b > ntk_dirty[3]) ntk_dirty[3] = b;
}
/* PFRAMEBUF_SHADOW_PUBLISH(SURFOBJ *pso, const RECTL *prcl, CLIPOBJ *pco, FRAMEBUF_SHADOW_OPERATION op); CLIPOBJ: rclBounds at +4, iDComplexity at +0x14 */
static void MS ntk_shadow_hook(void *pso, const i32 *rc, const u8 *pco, u32 op)
{
    (void)pso; (void)op; if (!rc) return;
    i32 l = rc[0], t = rc[1], r = rc[2], b = rc[3];
    if (r < l) { i32 x = l; l = r; r = x; } if (b < t) { i32 x = t; t = b; b = x; }
    if (pco && pco[0x14]) { const i32 *cb = (const i32 *)(pco + 4); if (cb[0] > l) l = cb[0]; if (cb[1] > t) t = cb[1]; if (cb[2] < r) r = cb[2]; if (cb[3] < b) b = cb[3]; }
    ntk_dirty_add(l, t, r, b);
}
static u32 *ntk_fb_seq(void) { return ntk_fb ? (u32 *)(ntk_fb + NTK_CUR_OFF) + NTK_FB_SEQ : NULL; }
static void ntk_fb_seq_begin(void) { u32 *q = ntk_fb_seq(); if (q) { __atomic_store_n(q, *q | 1u, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_RELEASE); } }
static void ntk_fb_seq_end(void) { u32 *q = ntk_fb_seq(); if (q) { __atomic_store_n(q, (*q | 1u) + 1u, __ATOMIC_RELEASE); ntk_view_wake(); } }
/* cursor-block word [15]: the union of scan-out rows written since the viewer last took it, t | b << 16 (b exclusive), 0 = none. Set inside
   the seqlock (after seq_begin), so a viewer that takes it and then sees the sequence unchanged has a complete copy of those rows; ntview-wl
   snapshots and diffs only these rows instead of every window's whole rect on every publish. */
static void ntk_fb_rows(u32 t, u32 b)
{
    if (!ntk_fb || b <= t) return; if (b > 0xffff) b = 0xffff;
    u32 *q = (u32 *)(ntk_fb + NTK_CUR_OFF) + 15, o = __atomic_load_n(q, __ATOMIC_RELAXED), n;
    do { n = o ? ((o & 0xffff) < t ? (o & 0xffff) : t) | ((o >> 16) > b ? (o >> 16) : b) << 16 : t | b << 16; }
    while (n != o && !__atomic_compare_exchange_n(q, &o, n, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
}
static int ntk_pdev_ok(u8 *p)
{
    return p && *(u8 **)(p + PD_SCREEN) == ntk_fb && *(u32 *)(p + PD_SHADOWON) && *(u8 **)(p + PD_SHADOWPTR) && p[PD_BPP] == 32 &&
           *(u32 *)(p + PD_W) && *(u32 *)(p + PD_W) <= (u32)FB_W && *(u32 *)(p + PD_H) && *(u32 *)(p + PD_H) <= (u32)FB_H &&
           *(u32 *)(p + PD_DELTA) >= *(u32 *)(p + PD_W) * 4 && (u64)*(u32 *)(p + PD_DELTA) * *(u32 *)(p + PD_H) <= (u64)FB_W * FB_H * 4;
}
static void ntk_scanout_publish(void)
{
    if (ntk_shadow_off < 0) ntk_shadow_off = getenv("NT_SHADOW_STRIPES") != NULL;   /* A/B switch: framebuf's own striped publishing */
    if (ntk_shadow_off || !ntk_fb) return;
    u8 *p = ntk_spdev;
    if (!p || !ntk_pdev_ok(p) || *(void **)(p + PD_PUBLISH) != ntk_kthunk(KT_SHADOWHOOK)) {
        p = NULL; for (int i = 0; i < 8 && !p; i++) if (ntk_pdev_ok(ntk_pdevs[i])) p = ntk_pdevs[i];
        if (!p) return;
        void **hk = (void **)(p + PD_PUBLISH); if (*hk && *hk != ntk_kthunk(KT_SHADOWHOOK)) return;   /* someone else's hook: leave it */
        *hk = ntk_kthunk(KT_SHADOWHOOK); ntk_spdev = p;
        /* the driver's own queue no longer drains once the hook is set: take it over by republishing the whole screen */
        *(u32 *)(p + PD_FLUSHVALID) = 0; *(u32 *)(p + PD_PENDVALID) = 0; *(u32 *)(p + PD_FLUSHSTARTED) = 0;
        ntk_dirty_add(0, 0, (i32)*(u32 *)(p + PD_W), (i32)*(u32 *)(p + PD_H));
        if (getenv("NT_MODELOG")) fprintf(stderr, "[ntk] scan-out publish hook on PDEV %p (%ux%u delta %u)\n", p, *(u32 *)(p + PD_W), *(u32 *)(p + PD_H), *(u32 *)(p + PD_DELTA));
    }
    if (!ntk_dirty_on) return;
    ntk_dirty_on = 0;
    i32 W = (i32)*(u32 *)(p + PD_W), H = (i32)*(u32 *)(p + PD_H); u32 delta = *(u32 *)(p + PD_DELTA);
    i32 l = ntk_dirty[0] < 0 ? 0 : ntk_dirty[0], t = ntk_dirty[1] < 0 ? 0 : ntk_dirty[1], r = ntk_dirty[2] > W ? W : ntk_dirty[2], b = ntk_dirty[3] > H ? H : ntk_dirty[3];
    if (l >= r || t >= b) return;
    u32 bl = ((u32)l * 4) & ~63u, br = ((u32)r * 4 + 63) & ~63u; if (br > delta) br = delta;
    const u8 *src = *(u8 **)(p + PD_SHADOWPTR); u8 *dst = *(u8 **)(p + PD_SCREEN);
    ntk_fb_seq_begin(); ntk_fb_rows((u32)((u64)t * delta / ((u64)FB_W * 4)), (u32)(((u64)b * delta + FB_W * 4 - 1) / ((u64)FB_W * 4)));   /* in full-stride rows */
    if (bl == 0 && br == delta) memcpy(dst + (size_t)t * delta, src + (size_t)t * delta, (size_t)(b - t) * delta);
    else for (i32 y = t; y < b; y++) memcpy(dst + (size_t)y * delta + bl, src + (size_t)y * delta + bl, br - bl);
    ntk_fb_seq_end();
}
/* Spawn the viewer lazily, once the program itself has asked for a window or a DC and the driver has published something other than the
   initial fill (the Firefox launcher process never draws). The session sets the display up for every process, so what is published
   alone does not tell. */
static int ntk_app_draws;
static int ntk_viewer_up; static pid_t ntk_viewer_pid;
/* The viewer's end of the input socket closed: it died (it SIGTERMs us when the user closes it). An EOF socket stays readable, so leaving
   it in the poller's set spins every sleeping thread through ppoll; drop it, reap the viewer, and let ntk_viewer_maybe start a new one. */
static volatile int nt_term_req;   /* set while a SIGTERM shutdown is under way: the viewer going away then is part of it, not a crash */
static void ntk_input_lost(void)
{
    static int respawns; if (ntk_input_fd < 0) return;
    close(ntk_input_fd); ntk_input_fd = -1;
    if (ntk_viewer_pid > 0) { waitpid(ntk_viewer_pid, NULL, WNOHANG); ntk_viewer_pid = 0; }
    int again = !nt_term_req && respawns < 3; fprintf(stderr, "[ntk] viewer gone%s\n", again ? ", restarting it" : "");
    if (again) { respawns++; ntk_viewer_up = 0; }
}
static int ntk_attach;
/* A GDI object's push lock sits right after its dwThreadId and cExclusiveLock. If the holder died, those
 * still name it and the next owner would count on top of them and never unlock, so clear them. */
static void ntk_unstick_gdi_object(u64 lockaddr, int deadpid)
{
    if (!kp_h) return;
    struct kreg *r = &kp_h->reg;
    u32 tid = *(volatile u32 *)(lockaddr - 8); if (!tid) return;
    for (int k = 0; k < r->nthr; k++) {
        if (r->thr[k].ntid != tid || !r->thr[k].et) continue;
        u64 ep = *(u64 *)((u8 *)r->thr[k].et + ET_EPROC);
        for (int i = 0; i < r->nproc; i++) if (r->proc[i].ep == ep && r->proc[i].upid == deadpid) {
            *(volatile u32 *)(lockaddr - 8) = 0; *(volatile u16 *)(lockaddr - 4) = 0; return; }
    }
}
static int ntk_pid_gone(int pid)
{
    char path[32], b[256]; snprintf(path, sizeof path, "/proc/%d/stat", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return errno == ENOENT;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return 1;
    b[n] = 0; char *q = strrchr(b, ')'); return q && (q[2] == 'Z' || q[2] == 'X');   /* an unreaped process presents nothing either */
}
/* Session: the presenting process is gone, so the first survivor to notice takes the screen, the window list and host input over. */
static void ntk_presenter_check(void)
{
    if (!ntk_attach || kp_fd < 0 || !kp_h || !ntk_fb || !ntk_is_main_thread()) return;
    static i64 last; i64 n = ntk_now100(); if (n - last < 3000000) return; last = n;
    int old = kp_h->reg.presenter; if (!old || !ntk_pid_gone(old)) return;
    if (!__atomic_compare_exchange_n(&kp_h->reg.presenter, &old, (int)getpid(), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    u32 *wl = (u32 *)(ntk_fb + NTK_WL_OFF); if (wl[1] & 1) wl[1]++;   /* it died while writing the list */
    ntk_attach = 0; ntk_viewer_up = 0;
    fprintf(stderr, "[session %d] process %d is gone, presenting the session from here\n", (int)getpid(), old);
    /* win32k's raw input thread lived there too. Host input keeps going to the class devices (queued meanwhile) and a new raw input thread is
       started here once the reaper has cleaned up after that process (ntk_rit_restart); without the names it needs, through NtUserSendInput. */
    if (!idev_enabled()) return;
    /* ReactOS-style win32k: gdwPendingSystemThreads and the device handles; LiberNT: the session's PendingSystemThreads (its Start
       functions make fresh device tables) */
    int names = ntk_syms.pti_raw && ((ntk_syms.pending_sys && ntk_syms.mouse_dev && ntk_syms.kbd_dev) || ntk_syms.cur_session);
    if (names && ntk_callouts) { ntk_rit_dead = old; ntk_rit_since = n; return; }
    idev_on = 0;
    fprintf(stderr, "[session %d] %s: raw input (WM_INPUT, mouse-look) is off from here%s\n", (int)getpid(),
        !names ? "win32k.syms lacks ptiRawInput and UserGetCurrentSession (or gdwPendingSystemThreads/ghMouseDevice/ghKeyboardDevice)" : "win32k has no process callouts",
        !names ? ". Rewrite it with tools/win32k_syms.py" : "");
}
static void ntk_viewer_maybe(void)
{
    if (ntk_viewer_up || !(ntk_app_draws || (kp_fd >= 0 && kp_h && kp_h->reg.drawn)) || ntk_attach || !ntk_fb || !getenv("NT_PRESENT")) return;
    u32 *p = (u32 *)ntk_fb; u32 base = getenv("NT_FBINIT") ? 0x90909090 : 0;
    /* a 32 px grid (8k samples at 3840x2160): the desktop paint or the first window covers it, and only every 32nd row's pages get
       touched (reading a memfd hole allocates the page) in processes that never draw */
    for (int y = 16; y < FB_H; y += 32) for (int x = 16; x < FB_W; x += 32) if (p[(size_t)y * FB_W + x] != base) { ntk_viewer_up = 1; ntk_spawn_viewer(); return; }
}
/* NT_PRESENT=1: show the framebuffer in a host window by running ./ntview (X11/XWayland) with the memfd inherited. */
static void ntk_spawn_viewer(void)
{
    char self[1024]; ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1); if (n <= 0) return; self[n] = 0;
    char *sl = strrchr(self, '/'); if (sl) *sl = 0;
    char path[1100], a1[16], a2[16], a3[16]; snprintf(path, sizeof path, "%s/ntview-wl", getenv("NT_VIEWER") ? getenv("NT_VIEWER") : self);
    if (getenv("NT_X11") || !getenv("WAYLAND_DISPLAY") || access(path, X_OK)) snprintf(path, sizeof path, "%s/ntview", getenv("NT_VIEWER") ? getenv("NT_VIEWER") : self);
    snprintf(a1, sizeof a1, "%d", ntk_fb_fd); snprintf(a2, sizeof a2, "%d", FB_W); snprintf(a3, sizeof a3, "%d", FB_H);
    int sp[2]; char a4[16] = "-1"; if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0) { snprintf(a4, sizeof a4, "%d", sp[1]); fcntl(sp[0], F_SETFD, FD_CLOEXEC); fcntl(sp[0], F_SETFL, O_NONBLOCK); ntk_input_fd = sp[0]; }
    pid_t p = fork();
    if (p == 0) { for (int s = 1; s < 32; s++) signal(s, SIG_DFL); execl(path, "ntview", a1, a2, a3, a4, (char *)NULL); _exit(127); }
    if (p > 0) ntk_viewer_pid = p;
    if (ntk_input_fd >= 0) close(sp[1]);
}
/* Display modes (ours; the VIDEO_MODE_INFORMATION list a miniport returns, as LiberNT's framebuf DrvGetModes consumes it). Every standard
   size that fits the NT_SCREEN framebuffer, plus that size itself, times the refresh rates in NT_REFRESH (the first is the boot rate;
   by default the host monitor's current rate, then 60,75,120,144,165,240). All modes share the framebuffer's stride, so a smaller mode is
   the top-left of the scan-out. The refresh rate is only reported (EnumDisplaySettings, D3D9 adapter modes): DXVK caps a vsync'ed
   fullscreen swapchain at it. */
static u32 ntk_modes[200][3]; static int ntk_nmodes, ntk_mode_cur, ntk_hz0 = 60;
/* Refresh rate the host is scanning out now, from the CRTCs of /dev/dri/card* (read-only mode getters, no DRM master): the fastest CRTC
   showing a w x h mode, else the fastest of the largest one. 0 if no card can be read. */
static int ntk_host_hz(int w, int h)
{
    int exact = 0, other = 0; long other_area = 0;
    for (int n = 0; n < 8; n++) {
        char path[32]; snprintf(path, sizeof path, "/dev/dri/card%d", n);
        int fd = open(path, O_RDWR | O_CLOEXEC); if (fd < 0) continue;
        u32 ids[32]; struct drm_mode_card_res res; memset(&res, 0, sizeof res);
        if (!ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) && res.count_crtcs && res.count_crtcs <= 32) {
            u32 nc = res.count_crtcs; memset(&res, 0, sizeof res); res.count_crtcs = nc; res.crtc_id_ptr = (u64)(uintptr_t)ids;
            if (!ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) for (u32 i = 0; i < nc && i < res.count_crtcs; i++) {
                struct drm_mode_crtc c; memset(&c, 0, sizeof c); c.crtc_id = ids[i];
                if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &c) || !c.mode_valid) continue;
                int hz = (int)c.mode.vrefresh; if (hz < 24 || hz > 500) continue;
                long area = (long)c.mode.hdisplay * c.mode.vdisplay;
                if (c.mode.hdisplay == w && c.mode.vdisplay == h && hz > exact) exact = hz;
                if (area > other_area || (area == other_area && hz > other)) { other_area = area; other = hz; }
            }
        }
        close(fd);
    }
    return exact ? exact : other;
}
static void ntk_modes_init(void)
{
    if (ntk_nmodes) return; ntk_screen_cfg();
    int hz[8], nh = 0; const char *r = getenv("NT_REFRESH");
    if (!r || !*r) { r = "60,75,120,144,165,240"; int host = ntk_host_hz(FB_W, FB_H); if (host) hz[nh++] = host; }
    for (const char *p = r; *p && nh < 8; ) { int v = atoi(p); int dup = 0; for (int i = 0; i < nh; i++) dup |= hz[i] == v;
        if (v >= 24 && v <= 500 && !dup) hz[nh++] = v; p += strcspn(p, ","); if (*p) p++; }
    if (!nh) hz[nh++] = 60; ntk_hz0 = hz[0];
    for (int i = 0; i < nh; i++) for (int j = i + 1; j < nh; j++) if (hz[j] < hz[i]) { int t = hz[i]; hz[i] = hz[j]; hz[j] = t; }
    static const u16 rs[][2] = { {640,480}, {800,600}, {1024,768}, {1152,864}, {1280,720}, {1280,800}, {1280,960}, {1280,1024}, {1366,768}, {1440,900},
        {1600,900}, {1600,1200}, {1680,1050}, {1920,1080}, {1920,1200}, {2560,1080}, {2560,1440}, {2560,1600}, {3440,1440}, {3840,2160} };
    u32 res[24][2]; int nr = 0, nat = 0;
    for (unsigned i = 0; i < sizeof rs / sizeof *rs; i++) if (rs[i][0] <= FB_W && rs[i][1] <= FB_H) { res[nr][0] = rs[i][0]; res[nr][1] = rs[i][1]; nat |= rs[i][0] == FB_W && rs[i][1] == FB_H; nr++; }
    if (!nat) { res[nr][0] = FB_W; res[nr][1] = FB_H; nr++; }
    for (int i = 0; i < nr; i++) for (int j = i + 1; j < nr; j++) if (res[j][0] < res[i][0] || (res[j][0] == res[i][0] && res[j][1] < res[i][1])) { u32 a = res[i][0], b = res[i][1]; res[i][0] = res[j][0]; res[i][1] = res[j][1]; res[j][0] = a; res[j][1] = b; }
    for (int i = 0; i < nr; i++) for (int k = 0; k < nh; k++) { u32 *m = ntk_modes[ntk_nmodes]; m[0] = res[i][0]; m[1] = res[i][1]; m[2] = hz[k];
        if (m[0] == (u32)FB_W && m[1] == (u32)FB_H && m[2] == (u32)ntk_hz0) ntk_mode_cur = ntk_nmodes; ntk_nmodes++; }
}
static void ntk_fill_mode(u32 *m, int i)
{
    ntk_modes_init(); u32 *md = ntk_modes[i];
    memset(m, 0, 0x50);
    m[0] = 0x50; m[1] = i; m[2] = md[0]; m[3] = md[1]; m[4] = md[0] * 4; m[5] = 1; m[6] = 32; m[7] = md[2]; m[8] = 320; m[9] = 240;
    m[10] = 8; m[11] = 8; m[12] = 8; m[13] = 0xFF0000; m[14] = 0xFF00; m[15] = 0xFF; m[16] = 0x23; m[17] = md[0]; m[18] = md[1];
}
/* Each mode is packed at its own stride (w*4) from the start of the scan-out: framebuf's shadow is EngCreateBitmap(NULL bits), which
   sizes rows from cx and ignores lWidth, so a wider ScreenStride overruns it. Viewers unpack a smaller mode to their top-left. */
/* SET_CURRENT_MODE: the absolute-pointer scale follows the mode, the cursor block publishes it ([11] w [12] h [13] Hz), and a switch to a
   different size clears the scan-out so nothing of the old desktop stays outside the new one. */
static void ntk_set_mode(u32 i)
{
    ntk_modes_init(); i &= 0x7fffffff; if (i >= (u32)ntk_nmodes) return;
    ntk_fb_init(); u32 *o = ntk_modes[ntk_mode_cur], *n = ntk_modes[i]; u32 *cb = (u32 *)(ntk_fb + NTK_CUR_OFF);
    if ((o[0] != n[0] || o[1] != n[1]) && cb[11]) { ntk_fb_seq_begin(); ntk_fb_rows(0, FB_H); memset(ntk_fb, 0, (size_t)FB_W * FB_H * 4); ntk_fb_seq_end(); }
    ntk_mode_cur = (int)i; idev_w = (int)n[0]; idev_h = (int)n[1]; cb[11] = n[0]; cb[12] = n[1]; cb[13] = n[2];
    if (getenv("NT_INPUTLOG") || getenv("NT_MODELOG")) fprintf(stderr, "[ntk] display mode %u: %ux%u %u Hz\n", i, n[0], n[1], n[2]);
}
/* The device's DefaultSettings (what win32k boots into), rewritten every start so NT_SCREEN / NT_REFRESH choose it whatever an app saved
   with CDS_UPDATEREGISTRY. */
static void dxg_display_reg(const char *vkey); static u64 dxg_pdo_addr(void);   /* dxgkrnl.inc */
static void ntk_display_reg(void)
{
    ntk_modes_init(); const char *k = VKEY "\\0000";
    reg_set_dword(k, "DefaultSettings.BitsPerPel", 32); reg_set_dword(k, "DefaultSettings.XResolution", (u32)FB_W);
    reg_set_dword(k, "DefaultSettings.YResolution", (u32)FB_H); reg_set_dword(k, "DefaultSettings.VRefresh", (u32)ntk_hz0);
    reg_set_dword(k, "DefaultSettings.Flags", 0); reg_set_dword(k, "DefaultSettings.XPanning", 0); reg_set_dword(k, "DefaultSettings.YPanning", 0);
    dxg_display_reg(k);
}
/* NT_FBDUMP: every GUI process has its own framebuffer (memfd) but they all share the one dump name, and the last one to write wins. Most
   processes never draw (launcher, CEF children), so a dump from one of them would overwrite the real window with black: skip undrawn ones. */
static int ntk_fb_drawn(void)
{
    if (!ntk_fb) return 0; const u32 *p = (const u32 *)ntk_fb; u32 base = getenv("NT_FBINIT") ? 0x90909090 : 0;
    for (int y = 16; y < FB_H; y += 32) for (int x = 16; x < FB_W; x += 32) if (p[(size_t)y * FB_W + x] != base) return 1;
    return 0;
}
static void ntk_fb_dump_to(const char *fn) { if (!ntk_fb_drawn()) return; int fd = open(fn, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd < 0) return; write(fd, ntk_fb, (size_t)FB_W * FB_H * 4); close(fd); }
static void ntk_fb_dump(void)
{
    const char *p = getenv("NT_FBDUMP"); if (!p || !ntk_fb_drawn()) return;
    if (ntk_present_ok) for (int i = 0; i < 8; i++) ntk_sync_driver(0x40);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd < 0) return; write(fd, ntk_fb, FB_W * FB_H * 4); close(fd);
}
/* NT_LATPROBE=<logfile>: input -> display latency probe (internal injection only, never host input). From NT_LATPROBE_T seconds (default 25)
   after the first input poll it feeds an absolute pointer move every 500 ms, alternating x=150/750 at y=350, and logs per move (ms after the feed):
   rit = the raw input thread's pending read completed, cur = the arrow cursor (black outline pixels) is published at the target in the framebuffer,
   page = the pixel 60 px right/below the target shows lat.html's mousemove colour (clientX<400 red, else blue). Once a second it logs the
   SynchronizeDriver calls, the time spent in them and the published frames (sampled checksum changes). */
static FILE *lp_f; static int lp_state = -1; static i64 lp_t0, lp_inj, lp_rit_t, lp_cur_t, lp_page_t, lp_next, lp_sec; static int lp_x, lp_y, lp_n;
static i64 lp_sync_n, lp_sync_ns, lp_frames, lp_ptr_n; static u64 lp_sum;
static int lp_enabled(void)
{
    if (lp_state < 0) { const char *p = getenv("NT_LATPROBE"); lp_state = p && *p; if (lp_state) { char fn[512]; snprintf(fn, sizeof fn, "%s.%d", p, (int)getpid()); lp_f = fopen(fn, "w"); if (!lp_f) lp_state = 0; else setvbuf(lp_f, NULL, _IOLBF, 0); } }
    return lp_state;
}
static void lp_finish(void)
{
    if (!lp_inj) return;
    fprintf(lp_f, "move %d x=%d rit=%.1f cur=%.1f page=%.1f\n", lp_n, lp_x, lp_rit_t ? (lp_rit_t - lp_inj) / 1e4 : -1, lp_cur_t ? (lp_cur_t - lp_inj) / 1e4 : -1, lp_page_t ? (lp_page_t - lp_inj) / 1e4 : -1);
    lp_inj = 0;
}
static void lp_tick(void)
{
    if (!lp_enabled()) return;
    i64 n = ntk_now100(); if (!lp_t0) { lp_t0 = n; const char *s = getenv("NT_LATPROBE_T"); lp_next = n + (s ? atoi(s) : 25) * 10000000LL; }
    if (n < lp_next) return;
    if (lp_inj) lp_finish();
    lp_next = n + 5000000; lp_n++; lp_x = (lp_n & 1) ? 150 : 750; lp_y = 350;
    struct ntin e = { 1, lp_x, lp_y, 0 }; idev_feed(&e);
    lp_inj = n; lp_rit_t = lp_cur_t = lp_page_t = 0;
}
static void lp_rit(int kind) { if (lp_state > 0 && lp_inj && kind == IDEV_MOU && !lp_rit_t) lp_rit_t = ntk_now100(); }
static int lp_cursor_at(u32 *fb, int x, int y)
{
    int k = 0; for (int j = y; j < y + 19 && j < FB_H; j++) for (int i = x; i < x + 12 && i < FB_W; i++) if (!(fb[j * FB_W + i] & 0xffffff)) k++;
    return k >= 6;
}
static void lp_after_sync(i64 t1, i64 t2)
{
    if (lp_state <= 0 || !ntk_fb) return;
    u32 *fb = (u32 *)ntk_fb;
    lp_sync_n++; lp_sync_ns += (t2 - t1) * 100;
    size_t st = (size_t)FB_W * FB_H / 25000 | 1; if (st < 31) st = 31;   /* ~25k samples whatever the screen size, so the probe costs the same at 4K */
    u64 s = 0; for (size_t i = 0; i < (size_t)FB_W * FB_H; i += st) s = s * 31 + fb[i];
    if (s != lp_sum) { lp_sum = s; lp_frames++; }
    if (lp_inj) {
        if (!lp_cur_t && !((u32 *)(ntk_fb + NTK_CUR_OFF))[5] && lp_cursor_at(fb, lp_x, lp_y)) lp_cur_t = t2;
        if (!lp_page_t) { u32 want = lp_x < 400 ? 0xff0000 : 0x0000ff; if ((fb[(lp_y + 60) * FB_W + lp_x + 60] & 0xffffff) == want) lp_page_t = t2; }
        if (lp_cur_t && lp_page_t && lp_rit_t) lp_finish();
    }
    if (!lp_sec) lp_sec = t2;
    if (t2 - lp_sec >= 10000000) {
        fprintf(lp_f, "sec syncs=%ld sync_ms=%.1f frames=%ld ptrioctl=%ld px(%d,%d)=%06x\n", (long)lp_sync_n, lp_sync_ns / 1e6, (long)lp_frames, (long)lp_ptr_n, lp_x + 60, lp_y + 60, fb[(lp_y + 60) * FB_W + lp_x + 60] & 0xffffff);
        static int dumps; if (dumps++ % 10 == 0) { char fn[512]; snprintf(fn, sizeof fn, "%s.%d.fb", getenv("NT_LATPROBE"), (int)getpid()); int fd = open(fn, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd >= 0) { (void)!write(fd, fb, FB_W * FB_H * 4); close(fd); } }
        lp_sync_n = lp_sync_ns = lp_frames = lp_ptr_n = 0; lp_sec = t2;
    }
}
static NTSTATUS ntk_video_ioctl(struct kirp *q, u64 *info)
{
    u32 code = q->ioctl; *info = 0;
    if (lp_state > 0 && code >= 0x230438 && code <= 0x230450) { lp_ptr_n++; static int seen[8]; if (!seen[(code - 0x230438) / 4]++) fprintf(lp_f, "video pointer ioctl %#x\n", code); }
    switch (code) {
    case 0x23001C: { /* INIT_WIN32K_CALLBACKS */ if (q->outlen >= 0x28) { q->out[0x10] = 0; *(u64 *)(q->out + 0x18) = dxg_pdo_addr();   /* pPhysDeviceObject */ *(u32 *)(q->out + 0x20) = 0; } *info = q->outlen; return 0; }
    case 0x230404: if (q->outlen < 8) return ST_BUF_TOO_SMALL; ntk_modes_init(); ((u32 *)q->out)[0] = (u32)ntk_nmodes; ((u32 *)q->out)[1] = 0x50; *info = 8; return 0;
    case 0x230400: ntk_modes_init(); if (q->outlen < (u32)ntk_nmodes * 0x50) return ST_BUF_TOO_SMALL; for (int i = 0; i < ntk_nmodes; i++) ntk_fill_mode((u32 *)q->out + i * 20, i); *info = (u64)ntk_nmodes * 0x50; return 0;
    case 0x230408: if (q->outlen < 0x50) return ST_BUF_TOO_SMALL; ntk_modes_init(); ntk_fill_mode((u32 *)q->out, ntk_mode_cur); *info = 0x50; return 0;
    case 0x23040C: ntk_fb_init(); if (q->inlen >= 4) ntk_set_mode(*(u32 *)q->in); return 0;
    case 0x230410: return 0;
    case 0x230458: { ntk_fb_init(); if (q->outlen < 0x20) return ST_BUF_TOO_SMALL; memset(q->out, 0, 0x20); *(u64 *)q->out = (u64)ntk_fb; *(u32 *)(q->out + 8) = FB_W * FB_H * 4; *(u64 *)(q->out + 0x10) = (u64)ntk_fb; *(u32 *)(q->out + 0x18) = FB_W * FB_H * 4; *info = 0x20; return 0; }
    case 0x23045C: case 0x23041C: return 0;
    case 0x230450: /* QUERY_POINTER_CAPABILITIES: colour (ARGB) pointer up to 64x64 */
        if (getenv("NT_SWCURSOR")) return ST_NOTIMPL; /* fall back to GDI's software cursor */
        if (q->outlen < 20) return ST_BUF_TOO_SMALL; memset(q->out, 0, 20);
        ((u32 *)q->out)[0] = 0x04 | 0x01; ((u32 *)q->out)[1] = NTK_CUR_MAX; ((u32 *)q->out)[2] = NTK_CUR_MAX; *info = 20; return 0;
    case 0x230438: case 0x23043C: /* ENABLE / DISABLE_POINTER */
        ntk_fb_init(); ((u32 *)(ntk_fb + NTK_CUR_OFF))[2] = code == 0x230438; ntk_cur_bump(); return 0;
    case 0x230448: /* SET_POINTER_POSITION {SHORT col,row} */
        if (q->inlen < 4) return ST_INVALID_PARAM; ntk_fb_init();
        { u32 *h = (u32 *)(ntk_fb + NTK_CUR_OFF); h[3] = (u32)(int)((short *)q->in)[0]; h[4] = (u32)(int)((short *)q->in)[1]; ntk_cur_bump();
          if (lp_state > 0 && lp_inj && !lp_cur_t && abs((int)h[3] - lp_x) < 40 && abs((int)h[4] - lp_y) < 40) lp_cur_t = ntk_now100(); } return 0;
    case 0x230440: { /* SET_POINTER_ATTR: VIDEO_POINTER_ATTRIBUTES {Flags,Width,Height,WidthInBytes,Enable; SHORT Column,Row; Pixels} */
        if (q->inlen < 24) return ST_INVALID_PARAM; ntk_fb_init();
        u32 *a = (u32 *)q->in, w = a[1], hgt = a[2], wib = a[3]; if (w > NTK_CUR_MAX || hgt > NTK_CUR_MAX || wib < w * 4 || 24 + (size_t)wib * hgt > q->inlen) return ST_INVALID_PARAM;
        u32 *h = (u32 *)(ntk_fb + NTK_CUR_OFF); u32 *px = h + 16;
        for (u32 y = 0; y < hgt; y++) memcpy(px + y * NTK_CUR_MAX, q->in + 24 + (size_t)y * wib, w * 4);
        h[5] = w; h[6] = hgt; h[2] = a[4] != 0; h[3] = (u32)(int)((short *)(q->in + 20))[0]; h[4] = (u32)(int)((short *)(q->in + 20))[1]; ntk_cur_bump(); return 0; }
    case 0x230468: return ST_NOTIMPL;
    default: if (trace) fprintf(stderr, "[ntk] video ioctl %#x not handled\n", code); return ST_NOTIMPL;
    }
}
#include "dxgkrnl.inc"
/* Kernel thunks. win32k keeps some of our routines in its data, which a session shares: lookaside lists hold their Allocate/Free routines (and
   call them inline), the DxgKrnl interface table holds DispatchKmtIoctl, the framebuf PDEV holds the shadow publish hook. Those routines have
   different addresses in ntlayer and ntlayer-direct, so what win32k is given is a thunk on a private page that sits at the same address in
   every process and jumps to this binary's routine. */
#define NTK_THUNKVA 0x7ff4fff00000ull
static void *ntk_kthunk(int which)
{
    static u8 *pg;
    void *t[KT_N] = { (void *)k_ExAllocatePoolWithTag, (void *)k_ExFreePoolWithTag, (void *)dxg_unsupported, (void *)dxg_dispatch_kmt, (void *)ntk_shadow_hook };
    if (!pg) {
        u8 *p = mmap((void *)NTK_THUNKVA, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != (u8 *)NTK_THUNKVA) { fprintf(stderr, "[ntk] cannot map the kernel thunk page at %#llx\n", NTK_THUNKVA); if (p != MAP_FAILED) munmap(p, 0x1000); return t[which]; }
        for (int i = 0; i < KT_N; i++) { u8 *q = p + i * 16; q[0] = 0x48; q[1] = 0xb8; memcpy(q + 2, &t[i], 8); q[10] = 0xff; q[11] = 0xe0; }   /* mov rax,fn; jmp rax */
        mprotect(p, 0x1000, PROT_READ | PROT_EXEC); pg = p;
    }
    return pg + which * 16;
}
K(IoGetDeviceObjectPointer)(struct ustr *name, u32 acc, u64 *fobj, u64 *dobj)
{
    char n[128]; u16_to_ascii(name->buf, name->len / 2, n, sizeof n);
    if (!strcasecmp(n, "\\Device\\Video0")) { *fobj = (u64)ntk_video_file; *dobj = (u64)ntk_video_dev; return 0; }
    if (!strcasecmp(n, "\\Device\\DxgKrnl") && !getenv("NT_NODXG")) { *fobj = (u64)ntk_dxg_file; *dobj = (u64)ntk_dxg_dev; return 0; }
    if (trace) fprintf(stderr, "[ntk] IoGetDeviceObjectPointer(%s) -> not found\n", n);
    return ST_NOT_FOUND;
}
/* A fake IRP with the real x64 layout (IoSetCompletionRoutine / IoGetNextIrpStackLocation are macros that poke it): header 0xD0 bytes, two stack locations of 0x48.
   Offsets: Type/Size 0, AssociatedIrp.SystemBuffer 0x18, IoStatus 0x30, StackCount 0x42, CurrentLocation 0x43, UserIosb 0x48, UserEvent 0x50, UserBuffer 0x78,
   Tail.Overlay.CurrentStackLocation 0xB8. IO_STACK_LOCATION: MajorFunction 0, Control 3, DeviceIoControl {OutputBufferLength 8, InputBufferLength 0x10, IoControlCode 0x18},
   DeviceObject 0x28, CompletionRoutine 0x38, Context 0x40. */
K(IoBuildDeviceIoControlRequest)(u32 code, void *dev, u8 *in, u32 inlen, u8 *out, u32 outlen, u8 internal, u8 *event, u64 *iosb)
{
    u8 *irp = calloc(1, 0x100 + 2 * 0x48); u8 *stk = irp + 0x100;
    *(u16 *)irp = 6; *(u16 *)(irp + 2) = (u16)(0xd0 + 2 * 0x48); irp[0x42] = 2; irp[0x43] = 2;
    *(u64 *)(irp + 0x18) = (u64)in; *(u64 *)(irp + 0x48) = (u64)iosb; *(u64 *)(irp + 0x50) = (u64)event; *(u64 *)(irp + 0x78) = (u64)out;
    *(u64 *)(irp + 0xb8) = (u64)(stk + 2 * 0x48);                      /* CurrentStackLocation: one past the last, "next" = stk + 0x48 */
    u8 *next = stk + 0x48; next[0] = internal ? 0x0f : 0x0e; *(u32 *)(next + 8) = outlen; *(u32 *)(next + 0x10) = inlen; *(u32 *)(next + 0x18) = code;
    return (u64)irp;
}
K(IofCallDriver)(void *dev, u8 *irp)
{
    u8 *cur = *(u8 **)(irp + 0xb8) - 0x48; *(u8 **)(irp + 0xb8) = cur; *(u64 *)(cur + 0x28) = (u64)dev;   /* IoCallDriver: step into the callee's stack location */
    u32 code = *(u32 *)(cur + 0x18), inlen = *(u32 *)(cur + 0x10), outlen = *(u32 *)(cur + 8); u8 *in = *(u8 **)(irp + 0x18), *out = *(u8 **)(irp + 0x78); u64 info = 0; NTSTATUS st;
    if (dev == (void *)ntk_video_dev || (kp_fd >= 0 && (u64)dev == kp_h->reg.vdev)) { struct kirp q = { 0x49525021, code, in, inlen, out, outlen, NULL, NULL }; st = ntk_video_ioctl(&q, &info); }
    else if (dev == (void *)ntk_dxg_dev || (kp_fd >= 0 && (u64)dev == kp_h->reg.ddev)) st = dxg_device_ioctl(code, in, inlen, out, outlen, &info);
    else st = ST_NOTIMPL;
    *(u32 *)(irp + 0x30) = (u32)st; *(u64 *)(irp + 0x38) = info;
    /* IoCompleteRequest: the completion routine registered in this location, then the I/O manager's copy to UserIosb and the event signal */
    u8 ctl = cur[3]; int run = st >= 0 ? (ctl & 0x40) : (ctl & 0x80); NTSTATUS cs = 0;
    if (run && *(u64 *)(cur + 0x38)) cs = ((NTSTATUS MS (*)(void *, void *, void *))*(u64 *)(cur + 0x38))(dev, irp, *(void **)(cur + 0x40));
    if (cs != (NTSTATUS)0xC0000016) { u64 *iosb = *(u64 **)(irp + 0x48); if (iosb) { iosb[0] = (u32)*(u32 *)(irp + 0x30); iosb[1] = *(u64 *)(irp + 0x38); } u8 *ev = *(u8 **)(irp + 0x50); if (ev) { *(u32 *)(ev + 4) = 1; ntk_kick(ev + 4); } }
    return (u32)st;
}
K(IoGetRelatedDeviceObject)(void *f) { return (u64)ntk_video_dev; }
K(ZeroStatus)(void) { return 0; }
static NTSTATUS ntk_load_gdi(u8 *info)
{
    struct ustr *dn = (struct ustr *)info; char n[256]; u16_to_ascii(dn->buf, dn->len / 2, n, sizeof n);
    const char *base = basename_of(n);
    for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, base)) { u8 *m = kmods[i].base; goto have; }
    if (!ntk_load(base, 0)) return ST_NOT_FOUND;
have:;
    u8 *m = NULL; for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, base)) m = kmods[i].base;
    u8 *opt = m + *(u32 *)(m + 0x3c) + 24; u32 ep = *(u32 *)(opt + 16), erva = *(u32 *)(opt + 112), imgsz = *(u32 *)(opt + 56);
    *(u64 *)(info + 0x10) = (u64)m; *(u64 *)(info + 0x18) = (u64)m; *(u64 *)(info + 0x20) = (u64)(m + ep); *(u64 *)(info + 0x28) = erva ? (u64)(m + erva) : 0; *(u32 *)(info + 0x30) = imgsz;
    if (trace) fprintf(stderr, "[ntk] loaded GDI driver %s at %p entry %p\n", base, m, m + ep);
    return 0;
}


static u8 *ntk_user32_base(void) { for (int i = 0; i < nmods; i++) if (!strcasecmp(mods[i].name, "user32.dll")) return (u8 *)mods[i].base; return NULL; }
static void ntk_csrss_user_thread(void)
{
    void **co = (void **)ntk_callouts; NTSTATUS MS (*tc)(void *, u32) = co ? co[1] : NULL;
    /* "rit": a raw input thread started again in a process that is not CSRSS (ntk_rit_restart). Its thread callout makes a user callback
       (ClientThreadSetup), which needs the user frame of a system call: it gets the callout at its first win32k call instead (ntk_syscall).
       In a WoW64 process that callback is answered without user32 (k_KeUserModeCallback), so the callout is made here. */
    if (tc && (wow64 || strcmp(ntk_tls_me->name, "rit"))) { NTSTATUS st = tc(ntk_ethread, 0); if (trace) fprintf(stderr, "[ntk] csrss thread callout -> %#x (w32thread=%#lx)\n", (u32)st, ntk_w32_thread); }
    /* WoW64: the process user32 is 32-bit and cannot be called from host (64-bit) code; do what CreateSystemThreads does */
    if (wow64) { ntk_call("NtUserCallOneParam", 2, 1, 0x22 /* ONEPARAM_ROUTINE_CREATESYSTEMTHREADS */, 0, 0, 0, 0); return; }
    u8 *u32b = ntk_user32_base(); void *cst = u32b ? find_export(u32b, "CreateSystemThreads") : NULL;
    if (!cst) { fprintf(stderr, "[ntk] CreateSystemThreads not found\n"); return; }
    sud_selector = BLOCK;
    ((u64 MS (*)(u64))cst)(0);
    sud_selector = ALLOW;
}
K(LpcCsrCall)(void *port, u8 *msg)
{
    u32 api = *(u32 *)(msg + 0x30);
    if (trace) fprintf(stderr, "[ntk] kernel->CSRSS call: server=%u api=%u\n", api >> 16, api & 0xffff);
    if (api == ((3u << 16) | 1032)) { static int nth; nth++; if (getenv("NT_NORIT") && nth == 2) { if (trace) fprintf(stderr, "[ntk] RIT thread suppressed\n"); } else ntk_spawn_thread(nth == 1 ? "csrss-rit" : "csrss-desktop", ntk_csrss_user_thread); }
    *(i32 *)(msg + 0x34) = 0; return 0;
}
K(LpcSendWaitReceivePort)(void *port, u32 flags, u8 *send, u8 *recv, u64 *len, void *to) { return k_LpcCsrCall(port, send); }


/* NT's system-call dispatcher flushes the user-mode GDI batch (TEB.GdiBatchCount) before every service of a GUI thread, NtCallbackReturn included:
   win32k's own kernel->user callbacks (UserExtTextOutW -> gdi32 ExtTextOutW, caption/menu text) queue their drawing in the batch and the kernel
   deletes the font it selected as soon as the callback returns, so the batch has to run at the NtCallbackReturn. */
static void ntk_gdi_flush(void)
{
    if (ntk_callouts && *(void **)(ntk_callouts + 0x30)) { u64 tb; __asm__ volatile("movq %%gs:0x30, %0" : "=r"(tb)); if (*(u32 *)(tb + 0x1740) > 0) ((u64 MS (*)(void))*(void **)(ntk_callouts + 0x30))(); }
}
/* ---- kernel -> user callbacks: direct call; NtCallbackReturn longjmps back ---- */
#include <setjmp.h>
static __thread jmp_buf ntk_cbjb[16]; static __thread int ntk_cbdepth;
static __thread u8 (*ntk_cbsnap)[0x4000]; static __thread u64 ntk_cbsnap_sp[16], ntk_cbsnap_n[16], o_lim[16];
static __thread u64 ntk_cb_res, ntk_cb_len; static __thread NTSTATUS ntk_cb_st;
static __thread u8 *ntk_cb_rb[16]; static __thread u64 ntk_cb_rbn[16];   /* copies of callback results, one per depth */
static void ntk_cb_free(void) { for (int i = 0; i < 16; i++) { free(ntk_cb_rb[i]); ntk_cb_rb[i] = NULL; ntk_cb_rbn[i] = 0; } }
static NTSTATUS ntk_cb_return(u64 res, u64 len, NTSTATUS st)
{
    if (ntk_cbdepth <= 0) return (NTSTATUS)0xC0000001;
    ntk_gdi_flush();
    /* Copy the result out of the callee's (about to be abandoned) user stack frame: NT's NtCallbackReturn does the same, and the kernel
       caller reads the result only after running more code on this stack. */
    { int d = ntk_cbdepth - 1; u8 **rb = ntk_cb_rb; u64 *rbn = ntk_cb_rbn;
      if (res && len) { if (rbn[d] < len) { rb[d] = realloc(rb[d], len + 16); rbn[d] = len + 16; } memcpy(rb[d], (void *)res, len); res = (u64)rb[d]; } }
    ntk_cb_res = res; ntk_cb_len = len; ntk_cb_st = st;
    longjmp(ntk_cbjb[ntk_cbdepth - 1], 1);
}
static int ntk_main_depth;   /* main thread: how deep ntk_syscall is nested; zero while a user callback runs */
static int ntk_is_main_thread(void);
static void ut_cb_user_enter(void); static void ut_cb_kernel_enter(void);   /* threads.inc: SuspendThread around user callbacks */
K(KeUserModeCallback)(u32 api, void *in, u32 inlen, u64 *out, u32 *outlen)
{
    /* a thread that is ending runs no more of the program's code (it may have been terminated) */
    if (ntk_exiting) { if (trace) fprintf(stderr, "[ntk] KeUserModeCallback(%u) while exiting: refused\n", api); if (out) *out = 0; if (outlen) *outlen = 0; return (NTSTATUS)0xC000004B /* STATUS_THREAD_IS_TERMINATING */; }
    /* The raw input thread started again in a WoW64 process (ntk_rit_restart) is a win32k system thread: it runs no user32 code, and the
       process user32 is 32-bit, out of reach of a host thread. Its ClientThreadSetup (USER32_CALLBACK_CLIENTTHREADSTARTUP, 7, the only
       callback it makes, from its thread callout because the process is not the session's CSRSS) succeeds with nothing to do. */
    if (api == 7 && wow64 && ntk_tls_me && !strcmp(ntk_tls_me->name, "rit")) { if (out) *out = 0; if (outlen) *outlen = 0; return 0; }
    u64 *tbl = *(u64 **)(peb + 0x58);
    if (!tbl) { if (trace) fprintf(stderr, "[ntk] KeUserModeCallback(%u): no callback table\n", api); return ST_NOTIMPL; }
    void *fn = (void *)tbl[api];
    if (getenv("NT_CBLOG")) { fprintf(stderr, "[ntk] KeUserModeCallback api=%u inlen=%u depth=%d", api, inlen, ntk_cbdepth); if (api == 6) fprintf(stderr, " hModule=%#lx name=%.*ls", *(u64 *)in, 12, (wchar_t *)((u8 *)in + 0x10)); if (api == 0 && inlen >= 0x30) fprintf(stderr, " WNDPROC hwnd=%#lx msg=%#x wp=%#lx lp=%#lx proc=%#lx", *(u64 *)((u8 *)in + 0x10), *(u32 *)((u8 *)in + 0x18), *(u64 *)((u8 *)in + 0x20), *(u64 *)((u8 *)in + 0x28), *(u64 *)in); fprintf(stderr, "\n"); }
    if (ntk_cbdepth >= 16) return ST_NO_MEMORY;
    /* Code in a callback is ordinary user code: a modal loop run from a wndproc (a dialog shown during WM_CREATE) must still publish
       its windows and receive viewer input, so the enclosing syscall stops counting until the callback returns. */
    int ism = ntk_is_main_thread(), o_md = ism ? ntk_main_depth : 0;
    /* NT (KiUserModeCallout) runs the callback on the thread's user stack, below the rsp of the syscall being serviced, entered through
       ntdll!KiUserCallbackDispatcher on a UCALLOUT_FRAME whose MACHINE_FRAME is that syscall's rip/rsp. Calling it on the host altstack
       instead breaks guest code that looks at its stack: SwitchToFiber inside a wndproc saves the altstack limit into the thread's fiber,
       switching back loads StackBase=user top with StackLimit=altstack, and an exception raised later unwinds the host frames above the
       callback as leaf functions, off the top of the altstack (an AV loop in RtlpUnwindInternal, then Wow_loader's 0x906 Security Crash).
       Nested syscalls and signals from the callback land on the part of the altstack below this frame (re-armed; SS_AUTODISARM). */
    static void *kucd; if (!kucd) kucd = find_export(ntdll_img, "KiUserCallbackDispatcher");
    u64 ursp = sc_user_rsp, urip = sc_user_rip;
    if (kucd && ursp && alt_hi && !getenv("NT_CBDIRECT")) {
        u64 buf = (ursp - inlen - 0x40) & ~0xfull, fr = (buf - 0x58) & ~0xfull;   /* 0x40: keep clear of the syscall stub's return address */
        if (mem_readable((void *)(fr - 0x2000), ursp - fr + 0x2000)) {
            int depth = ntk_cbdepth++;
            u64 o_sb = *(u64 *)(teb + 8), o_sl = *(u64 *)(teb + 0x10), o_usb = user_sb, o_usl = user_sl;
            if (ism) ntk_main_depth = 0;
            if (setjmp(ntk_cbjb[depth]) == 0) {
                if (inlen) memcpy((void *)buf, in, inlen);
                memset((void *)fr, 0, 0x58);
                *(u64 *)(fr + 0x20) = buf; *(u32 *)(fr + 0x28) = inlen; *(u32 *)(fr + 0x2c) = api;
                *(u64 *)(fr + 0x30) = urip; *(u64 *)(fr + 0x38) = 0x33; *(u64 *)(fr + 0x40) = 0x202; *(u64 *)(fr + 0x48) = ursp; *(u64 *)(fr + 0x50) = 0x2b;
                { u64 gsl = o_usl; if (alt_hi && gsl >= alt_lo && gsl < alt_hi && !(o_usb > alt_lo && o_usb <= alt_hi)) {   /* never hand the guest the altstack limit */
                    u64 ds = *(u64 *)(teb + 0x1478); gsl = ds && ds < o_usb && ursp >= ds && ursp < o_usb ? ds : (ursp - 0x100000) & ~0xfffull;
                    static int nw; if (nw++ < 4) { char b[200]; int n = snprintf(b, sizeof b, "[cbstack] guest StackLimit %#lx was on the altstack (base %#lx, rsp %#lx); using %#lx\n", o_usl, o_usb, ursp, gsl); write(2, b, n); } }
                  *(u64 *)(teb + 8) = o_usb; *(u64 *)(teb + 0x10) = gsl; }   /* the guest's own limits while its code runs */
                u64 here; __asm__ volatile("mov %%rsp, %0" : "=r"(here)); here = (here - 0x400) & ~0xfull;
                stack_t ss = { (void *)alt_lo, SS_AUTODISARM, here - alt_lo }; syscall(SYS_sigaltstack, &ss, NULL);
                int rel = ntk_par() && ntk_held && ntk_tls_me; if (rel) ntk_baton_release(ntk_tls_me);   /* NtCallbackReturn comes back holding it */
                ut_cb_user_enter();
                /* diag (NT_PROCLOG): the caller's frames must come back from the callback unchanged */
                if (getenv("NT_PROCLOG") && (ntk_cbsnap || (ntk_cbsnap = malloc(16 * 0x4000)))) { u64 sp; __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
                    u64 n = sp >= alt_lo && sp < alt_hi ? alt_hi - sp : 0x2000; if (n > 0x4000) n = sizeof ntk_cbsnap[0];
                    ntk_cbsnap_sp[depth] = sp; ntk_cbsnap_n[depth] = n; memcpy(ntk_cbsnap[depth], (void *)sp, n); o_lim[depth] = nt_cb_limit; nt_cb_limit = here;
                    if (!(sp >= alt_lo && sp < alt_hi)) fprintf(stderr, "[cbclobber] callback %u from a stack outside the altstack: sp=%#lx alt %#lx..%#lx\n", api, sp, alt_lo, alt_hi); }
                { unsigned k = nt_cbring_n++ % 16; nt_cbring[k].api = api; nt_cbring[k].depth = depth; nt_cbring[k].ret = 0; nt_cbring[k].sp = here; }
                sc_user_rsp = 0; sc_user_rip = 0;   /* the callback's frames are below ursp: guest code it runs on the altstack has no user rsp to inherit */
                sud_selector = BLOCK;
                __asm__ volatile("mov %0, %%rsp\n\tcld\n\tjmp *%1" :: "r"(fr), "r"(kucd) : "memory");
                __builtin_unreachable();
            }
            /* back from NtCallbackReturn (longjmp, on this frame): the nested signal left the altstack disarmed, as it is for this handler */
            sud_selector = BLOCK; ut_cb_kernel_enter();
            { unsigned k = nt_cbring_n++ % 16; nt_cbring[k].api = api; nt_cbring[k].depth = depth; nt_cbring[k].ret = 1; __asm__ volatile("mov %%rsp, %0" : "=r"(nt_cbring[k].sp)); }
            if (ntk_cbsnap_n[depth]) { u64 *now = (u64 *)ntk_cbsnap_sp[depth], *was = (u64 *)ntk_cbsnap[depth], cnt = 0, lo = 0, hi = 0;
                for (u64 i = 0; i < ntk_cbsnap_n[depth] / 8; i++) if (now[i] != was[i] && i * 8 >= 0xe0) {   /* below sp+0xe0: our own locals and spills; above: our saved xmm6-15 and registers, then the callers */ if (!cnt) lo = i * 8; hi = i * 8; if (cnt++ < 8) fprintf(stderr, "[cbclobber]   callback %u depth %d sp+%#lx: %#lx -> %#lx\n", api, depth, i * 8, was[i], now[i]); }
                if (cnt) fprintf(stderr, "[cbclobber] callback %u depth %d changed %lu caller qwords, sp+%#lx..%#lx (sp=%#lx, returned on depth %d)\n", api, depth, cnt, lo, hi, ntk_cbsnap_sp[depth], ntk_cbdepth);
                ntk_cbsnap_n[depth] = 0; nt_cb_limit = o_lim[depth]; }
            { stack_t ss = { NULL, SS_DISABLE, 0 }; syscall(SYS_sigaltstack, &ss, NULL); }
            *(u64 *)(teb + 8) = o_sb; *(u64 *)(teb + 0x10) = o_sl; user_sb = o_usb; user_sl = o_usl; sc_user_rsp = ursp; sc_user_rip = urip;
            ntk_cbdepth = depth; if (ism) ntk_main_depth = o_md;
            if (getenv("NT_CBLOG")) fprintf(stderr, "[ntk]   callback %u returned len=%lu status=%#x (user stack)\n", api, ntk_cb_len, (u32)ntk_cb_st);
            if (out) *out = ntk_cb_res; if (outlen) *outlen = (u32)ntk_cb_len;
            return ntk_cb_st;
        }
    }
    int depth = ntk_cbdepth++;
    if (ism) ntk_main_depth = 0;
    u64 f_usb = user_sb, f_usl = user_sl;   /* NtCallbackReturn longjmps past the nested syscall's own restore */
    if (setjmp(ntk_cbjb[depth]) == 0) {
        int rel = ntk_par() && ntk_held && ntk_tls_me; if (rel) ntk_baton_release(ntk_tls_me);   /* user code runs without the baton; NtCallbackReturn comes back holding it */
        ut_cb_user_enter();
        sud_selector = BLOCK;
        ((NTSTATUS MS (*)(void *, u32))fn)(in, inlen);
        sud_selector = BLOCK; ut_cb_kernel_enter();
        if (rel) ntk_baton_acquire(ntk_tls_me);
        user_sb = f_usb; user_sl = f_usl; ntk_cbdepth = depth; if (ism) ntk_main_depth = o_md; if (out) *out = 0; if (outlen) *outlen = 0; return 0;
    }
    sud_selector = BLOCK; ut_cb_kernel_enter(); user_sb = f_usb; user_sl = f_usl; ntk_cbdepth = depth; if (ism) ntk_main_depth = o_md;
    if (getenv("NT_CBLOG")) { fprintf(stderr, "[ntk]   callback %u returned len=%lu status=%#x", api, ntk_cb_len, (u32)ntk_cb_st); if (api == 0 && ntk_cb_len >= 0x40) fprintf(stderr, " result=%#lx", *(u64 *)((u8 *)ntk_cb_res + 0x38)); if (api == 6 && ntk_cb_len >= 8) fprintf(stderr, " result=%#lx", *(u64 *)ntk_cb_res); fprintf(stderr, "\n"); }
    if (out) *out = ntk_cb_res; if (outlen) *outlen = (u32)ntk_cb_len;
    return ntk_cb_st;
}


K(IoGetStackLimits)(u64 *lo, u64 *hi) { *lo = *(u64 *)(teb + 0x10); *hi = *(u64 *)(teb + 8); return 0; }
K(RtlClearBit)(u8 *bm, u32 bit) { u8 *buf = *(u8 **)(bm + 8); buf[bit >> 3] &= ~(1u << (bit & 7)); return 0; }
K(IoGetDeviceInterfaces)(const u8 *g, void *pdo, u32 flags, u16 **out)
{   /* virtual class devices: one keyboard and one mouse interface (multi-sz of symbolic links), every other class is empty */
    static const u8 gk[16] = { 0xc3,0x96,0x4b,0x88,0xef,0x56,0xd1,0x11,0xbc,0x8c,0x00,0xa0,0xc9,0x14,0x05,0xdd }, gm[16] = { 0x4c,0xe4,0x8d,0x37,0xef,0x56,0xd1,0x11,0xbc,0x8c,0x00,0xa0,0xc9,0x14,0x05,0xdd };
    const char *l = NULL; if (idev_enabled()) { if (!memcmp(g, gk, 16)) l = "\\??\\ROOT#NTLAYER_KBD#0000#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}"; else if (!memcmp(g, gm, 16)) l = "\\??\\ROOT#NTLAYER_MOU#0000#{378de44c-56ef-11d1-bc8c-00a0c91405dd}"; }
    size_t n = l ? strlen(l) : 0; u16 *w = (u16 *)kp_alloc((n + 2) * 2); memset(w, 0, (n + 2) * 2); for (size_t i = 0; i < n; i++) w[i] = (u8)l[i]; *out = w; return 0;
}
K(IoRegisterPlugPlayNotification)(u32 cat, u32 flags, void *g, void *drv, void *cb, void *ctx, u64 *entry) { static u8 blk[64]; if (idev_enabled()) return 0xC0000002; /* no PnP: win32k falls back to \Device\KeyboardClass0 / PointerClass0 */ *entry = (u64)blk; return 0; }


/* kernel-pool flavours of the Rtl string helpers that allocate (ntdll's use the user heap) */
struct astr { u16 len, max; u32 pad; u8 *buf; };
K(RtlCreateUnicodeString)(struct ustr *d, u16 *s) { u32 n = 0; while (s[n]) n++; u16 *b = kp_alloc((n + 1) * 2); memcpy(b, s, n * 2); d->len = n * 2; d->max = (n + 1) * 2; d->buf = b; return 1; }
K(RtlFreeUnicodeString)(struct ustr *u) { if (u->buf) kp_free(u->buf); u->buf = NULL; u->len = u->max = 0; return 0; }
K(RtlAnsiStringToUnicodeString)(struct ustr *d, struct astr *a, u8 alloc)
{
    u32 n = a->len; if (alloc) { d->buf = kp_alloc((n + 1) * 2); d->max = (n + 1) * 2; } else if (d->max < n * 2) return (u64)(u32)ST_BUF_TOO_SMALL;
    for (u32 i = 0; i < n; i++) d->buf[i] = a->buf[i]; if (d->max >= (n + 1) * 2) d->buf[n] = 0; d->len = n * 2; return 0;
}
K(RtlUnicodeStringToAnsiString)(struct astr *d, struct ustr *s, u8 alloc)
{
    u32 n = s->len / 2; if (alloc) { d->buf = kp_alloc(n + 1); d->max = n + 1; } else if (d->max < n) return (u64)(u32)ST_BUF_TOO_SMALL;
    for (u32 i = 0; i < n; i++) d->buf[i] = s->buf[i] < 256 ? (u8)s->buf[i] : '?'; if (d->max > n) d->buf[n] = 0; d->len = n; return 0;
}
K(RtlFormatCurrentUserKeyPath)(struct ustr *d) { const char *p = "\\Registry\\User\\.Default"; u32 n = strlen(p); d->buf = kp_alloc((n + 1) * 2); for (u32 i = 0; i < n; i++) d->buf[i] = p[i]; d->len = n * 2; d->max = (n + 1) * 2; return 0; }

static u8 ntk_fake_sd[64];
K(ObGetObjectSecurity)(u64 obj, u64 *sd, u8 *mem) { *sd = (u64)ntk_fake_sd; *mem = 0; return 0; }
struct kfn { const char *name; void *fn; };
#define KF(n) { #n, (void *)k_##n }
static const struct kfn kfns[] = {
    KF(ExAllocatePool), KF(ExAllocatePoolWithTag), KF(ExAllocatePoolWithQuotaTag), KF(ExFreePool), KF(ExFreePoolWithTag),
    KF(KeInitializeEvent), KF(KeSetEvent), KF(KeClearEvent), KF(KeReadStateEvent), KF(KePulseEvent), KF(KeWaitForSingleObject),
    KF(KeDelayExecutionThread), KF(KeWaitForMultipleObjects), KF(KeQueryPerformanceCounter), KF(KeQueryTimeIncrement), KF(KeBugCheckEx), KF(KeBugCheck),
    KF(KeAddSystemServiceTable), KF(PsEstablishWin32Callouts), KF(MmPageEntireDriver),
    KF(PsGetCurrentProcessId), KF(PsGetCurrentThreadId), KF(PsGetCurrentProcessWin32Process), KF(PsGetCurrentThreadWin32Thread),
    KF(PsGetProcessWin32Process), KF(PsGetThreadWin32Thread), KF(PsSetProcessWin32Process), KF(PsSetThreadWin32Thread),
    KF(IoGetCurrentProcess), KF(PsGetThreadProcess), KF(PsGetProcessPeb), KF(PsGetProcessId), KF(PsGetThreadId), KF(PsGetThreadProcessId),
    KF(PsGetProcessSessionId), KF(PsGetCurrentProcessSessionId), KF(ExGetPreviousMode), KF(RtlAssert), KF(ExInitializePagedLookasideList),
    KF(ExpInterlockedPopEntrySList), KF(ExpInterlockedPushEntrySList), KF(ExQueryDepthSList), KF(MmGetSystemRoutineAddress),
    KF(KeInitializeTimer), KF(KeSetTimer), KF(KeCancelTimer), KF(ProbeForRead), KF(ProbeForWrite), KF(MmIsAddressValid), KF(ExQueueWorkItem),
    KF(InbvCheckDisplayOwnership), KF(InbvQueryBootScreen), KF(ObfReferenceObject), KF(ObfDereferenceObject), KF(ExSystemTimeToLocalTime),
    
    /* no-op family */
    { "ExAcquireFastMutex", (void *)k_FMAcquire }, { "ExAcquireFastMutexUnsafe", (void *)k_FMAcquire }, { "ExReleaseFastMutex", (void *)k_FMRelease },
    { "ExReleaseFastMutexUnsafe", (void *)k_FMRelease }, { "ExEnterCriticalRegionAndAcquireFastMutexUnsafe", (void *)k_FMAcquire },
    { "ExReleaseFastMutexUnsafeAndLeaveCriticalRegion", (void *)k_FMRelease }, { "KeEnterCriticalRegion", (void *)k_Nop }, { "KeLeaveCriticalRegion", (void *)k_Nop },
    { "ExInitializeResourceLite", (void *)k_ResInit }, { "ExDeleteResourceLite", (void *)k_Nop }, { "ExReleaseResourceLite", (void *)k_UnlockAny },
    { "ExReleaseResourceAndLeaveCriticalRegion", (void *)k_UnlockAny }, { "ExInitializeRundownProtection", (void *)k_Nop },
    { "ExReInitializeRundownProtection", (void *)k_Nop }, { "ExReleaseRundownProtection", (void *)k_Nop }, { "ExWaitForRundownProtectionRelease", (void *)k_Nop },
    { "ExfAcquirePushLockExclusive", (void *)k_LockX }, { "ExfAcquirePushLockShared", (void *)k_LockS }, { "ExfReleasePushLockExclusive", (void *)k_UnlockX },
    { "ExfReleasePushLockShared", (void *)k_UnlockS }, { "ExfTryToWakePushLock", (void *)k_Nop },
    { "KeAttachProcess", (void *)k_Nop }, { "KeDetachProcess", (void *)k_Nop }, { "KeStackAttachProcess", (void *)k_Nop }, { "KeUnstackDetachProcess", (void *)k_Nop },
    { "KeSetKernelStackSwapEnable", (void *)k_Nop }, { "KeSetPriorityThread", (void *)k_Nop },
    { "ExAcquireResourceExclusiveLite", (void *)k_LockXTry }, { "ExEnterCriticalRegionAndAcquireResourceExclusive", (void *)k_LockX },
    { "ExEnterCriticalRegionAndAcquireResourceShared", (void *)k_LockS }, { "ExIsResourceAcquiredExclusiveLite", (void *)k_IsOwnedX },
    { "ExAcquireRundownProtection", (void *)k_One }, { "KeIsAttachedProcess", (void *)k_Nop },
    KF(ZwAllocateVirtualMemory), KF(ZwFreeVirtualMemory), KF(ZwYieldExecution), KF(SeQueryAuthenticationIdToken), KF(RtlCreateAtomTable), KF(RtlDestroyAtomTable), KF(RtlAddAtomToAtomTable), KF(RtlLookupAtomInAtomTable), KF(RtlDeleteAtomFromAtomTable), KF(RtlPinAtomInAtomTable), KF(RtlQueryAtomInAtomTable), KF(MmCreateSection), KF(MmMapViewInSessionSpace), KF(MmMapViewInSystemSpace), KF(MmMapViewOfSection), KF(MmUnmapViewOfSection), KF(MmUnmapViewInSessionSpace), KF(MmUnmapViewInSystemSpace),
    KF(MmSecureVirtualMemory), KF(MmUnsecureVirtualMemory), KF(ObCreateObject), KF(ObInsertObject), KF(ObReferenceObjectByHandle),
    KF(ObReferenceObjectByPointer), KF(ObOpenObjectByPointer), KF(ObOpenObjectByName), KF(ObCloseHandle), KF(ObGetObjectType),
    KF(ObSetHandleAttributes), KF(ObFindHandleForObject), KF(PsLookupProcessByProcessId), KF(PsLookupThreadByThreadId),
    KF(PsReferencePrimaryToken), KF(PsReferenceImpersonationToken),
    KF(RtlGetDefaultCodePage), KF(RtlCreateUnicodeString), KF(RtlFreeUnicodeString), KF(RtlAnsiStringToUnicodeString), KF(RtlUnicodeStringToAnsiString), KF(RtlFormatCurrentUserKeyPath), KF(IoGetStackLimits), KF(RtlClearBit), KF(IoRegisterPlugPlayNotification), KF(IoGetDeviceInterfaces), KF(KeUserModeCallback), KF(ObGetObjectSecurity), { "LpcRequestPort", (void *)k_LpcCsrCall }, KF(LpcSendWaitReceivePort), { "ObReleaseObjectSecurity", (void *)k_Nop }, KF(IoGetDeviceObjectPointer), KF(IoGetDeviceProperty), KF(IoBuildDeviceIoControlRequest), KF(IofCallDriver), KF(IoGetRelatedDeviceObject),
    { "KdSystemDebugControl", (void *)k_Nop },
    { "PsGetProcessWow64Process", (void *)k_PsGetProcessWow64Process }, { "PsGetCurrentProcessWow64Process", (void *)k_PsGetProcessWow64Process }, KF(PsGetProcessPeb32),
    { "PsIsSystemProcess", (void *)k_Nop }, { "PsIsSystemThread", (void *)k_Nop }, { "PsIsThreadTerminating", (void *)k_Nop },
    { "PsGetProcessExitProcessCalled", (void *)k_Nop }, { "InbvDiscardBootScreen", (void *)k_Nop }, { "InbvNotifyDisplayOwnershipLost", (void *)k_Nop },
    { "PoRegisterPowerSettingCallback", (void *)k_Nop }, { "PoUnregisterPowerSettingCallback", (void *)k_Nop }, { "PoRequestShutdownEvent", (void *)k_PoRequestShutdownEvent },
    { "PsDereferencePrimaryToken", (void *)k_Nop }, { "ObAssignSecurity", (void *)k_Nop }, { "PsGetProcessJob", (void *)k_Nop },
    { "PsGetJobUIRestrictionsClass", (void *)k_Nop }, { "PsGetProcessMitigationPolicyFlags", (void *)k_Nop }, { "PsGetThreadFreezeCount", (void *)k_Nop },
    { "PsGetProcessSessionIdEx", (void *)k_PsGetProcessSessionId }, { "PsGetProcessSequenceNumber", (void *)k_Nop }, { "PsGetProcessCreateTimeQuadPart", (void *)k_Nop },
    { "PsSetProcessPriorityByClass", (void *)k_Nop }, { "PsSetProcessPriorityClass", (void *)k_Nop }, { "PsGetProcessPriorityClass", (void *)k_Nop },
    { "PsGetProcessExitStatus", (void *)k_Nop }, { "PsGetProcessImageFileName", (void *)k_Nop }, { "PsGetProcessWin32WindowStation", (void *)k_PsGetProcessWin32WindowStation },
    { "PsSetProcessWindowStation", (void *)k_PsSetProcessWindowStation }, { "RtlSetActiveConsoleId", (void *)k_Nop },
    { NULL, NULL }
};
static u64 ntk_data[16];
static u8 *ntk_sharedusd;
struct kdata { const char *name; u64 *slot; };
static void *ntk_data_symbol(const char *name)
{
    static const char *objtypes[] = { "ExDesktopObjectType", "ExEventObjectType", "ExWindowStationObjectType", "IoFileObjectType", "LpcPortObjectType", "MmSectionObjectType", "PsJobType", "PsProcessType", "PsThreadType", NULL };
    static u64 objtype_ptrs[16];
    for (int i = 0; objtypes[i]; i++) if (!strcmp(name, objtypes[i])) { objtype_ptrs[i] = (u64)ntk_objtype_blocks[i]; return &objtype_ptrs[i]; }
    if (!strcmp(name, "KdDebuggerEnabled")) { static u8 v; return &v; }
    if (!strcmp(name, "MmHighestUserAddress")) { static u64 v = 0x7ffffffeffffull; return &v; }
    if (!strcmp(name, "MmSystemRangeStart")) { static u64 v = 0xffff800000000000ull; return &v; }
    if (!strcmp(name, "MmUserProbeAddress")) { static u64 v = KPOOL_PROBE; return &v; }
    if (!strcmp(name, "MmWriteableSharedUserData")) { static u64 v; v = 0x7ffe0000; return &v; }
    if (!strcmp(name, "NlsMbCodePageTag")) { static u8 v; return &v; }
    if (!strcmp(name, "SeExports")) {
        static u64 v; static u8 blk[0x400], sids[32][32]; static int init;
        if (!init) { init = 1; v = (u64)blk;
            for (int i = 0; i < 22; i++) { u8 *s = sids[i]; s[0] = 1; s[1] = 1; s[7] = 1; *(u32 *)(s + 8) = 0; *(u64 *)(blk + 184 + i * 8) = (u64)s; }
            #define MKSID(idx, auth, n, a, b) { u8 *s = sids[idx]; s[0] = 1; s[1] = n; s[7] = auth; *(u32 *)(s + 8) = a; *(u32 *)(s + 12) = b; }
            MKSID(9, 5, 1, 4, 0); MKSID(10, 5, 1, 18, 0); MKSID(11, 5, 2, 32, 544); MKSID(12, 5, 2, 32, 545); MKSID(19, 5, 1, 11, 0); } return &v; }
    return NULL;
}

/* ExRaiseStatus / ExRaiseAccessViolation tail-jump into ntdll's RtlRaiseStatus so the exception is raised from the caller's
   (win32k) frame and its SEH handlers (probes run inside __try) see it. */
static void *ntk_raise_stub(const char *name)
{
    static u8 *pg; static int n; void *rr = find_export(ntdll_img, "RtlRaiseStatus"); if (!rr) return NULL;
    if (!pg) pg = mmap(0, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    u8 *p = pg + n++ * 32, *q = p;
    if (!strcmp(name, "ExRaiseAccessViolation")) { *q++ = 0xB9; *(u32 *)q = 0xC0000005; q += 4; }
    *q++ = 0x49; *q++ = 0xBB; *(u64 *)q = (u64)rr; q += 8; *q++ = 0x41; *q++ = 0xFF; *q++ = 0xE3;
    return p;
}
static void *ntk_resolve(const char *dll, const char *name)
{
    if (!strcmp(name, "ExRaiseStatus") || !strcmp(name, "ExRaiseAccessViolation")) { void *s = ntk_raise_stub(name); if (s) return s; }
    for (const struct kfn *f = kfns; f->name; f++) if (!strcmp(f->name, name)) return f->fn;
    void *d = ntk_data_symbol(name); if (d) return d;
    for (int i = 0; i < nkmods; i++) if (strcasecmp(kmods[i].name, dll) == 0) { void *p = find_export(kmods[i].base, name); if (p) return p; }
    void *p = find_export(ntdll_img, name); if (p) return p;
    return ntk_make_stub(name);
}


/* ---- NT_BP: tiny function tracer. NT_BP="win32k.sys:1d7d0:name,framebuf.dll:139d0:name" (RVAs); logs rcx/rdx/r8/r9 on entry and rax on return ---- */
struct ntbp { u64 addr; u8 orig; char name[48]; };
static int ntk_readable(u64 a, u64 n) { unsigned char v[4]; u64 pg = a & ~0xfffull; if (mincore((void *)pg, 1, v)) return 0; if (((a + n - 1) & ~0xfffull) != pg && mincore((void *)((a + n - 1) & ~0xfffull), 1, v)) return 0; return 1; }
static struct ntbp bps[64]; static int nbps; static u64 bp_pend; static u64 bp_rets[512]; static int bp_nrs; static u8 *bp_tramp;
static void ntk_bp_install(const char *modname, u8 *base, u64 size)
{
    const char *e = getenv("NT_BP"); if (!e) return;
    char *dup = strdup(e), *sv = NULL;
    for (char *t = strtok_r(dup, ",", &sv); t; t = strtok_r(NULL, ",", &sv)) {
        char mn[64], nm[48] = ""; unsigned long rva; if (sscanf(t, "%63[^:]:%lx:%47s", mn, &rva, nm) < 2 || strcasecmp(mn, modname) || nbps >= 64) continue;
        if (!bp_tramp) { bp_tramp = mmap(0, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); bp_tramp[0] = 0xCC; }
        struct ntbp *b = &bps[nbps++]; b->addr = (u64)base + rva; snprintf(b->name, sizeof b->name, "%s", nm[0] ? nm : t);
        if (mprotect((void *)(b->addr & ~0xfffull), 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC)) { fprintf(stderr, "[bp] mprotect failed errno=%d for %s (module %s base=%p imgsize=%#lx addr=%#lx)\n", errno, b->name, modname, base, size, b->addr); nbps--; { FILE *mf = fopen("/proc/self/maps", "r"); char ml[300]; while (mf && fgets(ml, sizeof ml, mf)) if (strstr(ml, "7ff503")) fputs(ml, stderr); } continue; } b->orig = *(u8 *)b->addr; *(u8 *)b->addr = 0xCC;
        fprintf(stderr, "[bp] %s at %#lx\n", b->name, b->addr);
    }
    free(dup);
}
static int ntk_bp_trap(greg_t *r, int si_code)
{
    if (bp_pend && si_code == 2 /*TRAP_TRACE*/) { *(u8 *)bp_pend = 0xCC; bp_pend = 0; r[REG_EFL] &= ~0x100; return 1; }
    u64 pc = r[REG_RIP] - 1;
    if (bp_tramp && pc == (u64)bp_tramp && bp_nrs > 0) { u64 ra = bp_rets[--bp_nrs]; fprintf(stderr, "[bp]   ret rax=%#llx fb(800,600)=%08x fb(10,10)=%08x\n", (unsigned long long)r[REG_RAX], ntk_fb ? ((u32 *)ntk_fb)[600 * FB_W + 800] : 0, ntk_fb ? ((u32 *)ntk_fb)[10 * FB_W + 10] : 0); r[REG_RIP] = ra; return 1; }
    for (int i = 0; i < nbps; i++) if (bps[i].addr == pc) {
        fprintf(stderr, "[bp] %s rcx=%#llx rdx=%#llx r8=%#llx r9=%#llx\n", bps[i].name, (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9]);
        if (getenv("NT_BPDEREF")) { u64 av[4] = { (u64)r[REG_RCX], (u64)r[REG_RDX], (u64)r[REG_R8], (u64)r[REG_R9] };
            for (int k = 0; k < 4; k++) if (av[k] > 0x10000 && av[k] < 0x7fffffff0000ull && ntk_readable(av[k], 192)) { if (getenv("NT_BPDEREF")[0] == 'w') { unsigned short *ws = (unsigned short *)av[k]; fprintf(stderr, "[bp]   arg%d=\"", k); for (int w = 0; w < 400 && ws[w] && ntk_readable((u64)&ws[w], 2); w++) fputc(ws[w] < 128 ? ws[w] : '?', stderr); fprintf(stderr, "\"\n"); continue; } u64 *q = (u64 *)av[k]; fprintf(stderr, "[bp]   arg%d->", k); for (int w = 0; w < 24; w++) fprintf(stderr, "%s%llx", w ? " " : "", (unsigned long long)q[w]); fprintf(stderr, "\n");
                if (getenv("NT_BPDEREF")[0] == 'p') for (int w = 0; w < 46; w++) { u64 qv; memcpy(&qv, (u8 *)q + w * 4, 8); if (!(qv > 0x10000 && qv < 0x7fffffff0000ull && ntk_readable(qv, 4))) continue; unsigned short *ws = (unsigned short *)qv; if (ws[0] < 32 || ws[0] > 126 || ws[1] > 126) continue;
                    fprintf(stderr, "[bp]     +%#x=\"", w * 4); for (int c = 0; c < 600 && ws[c] && ntk_readable((u64)&ws[c], 2); c++) fputc(ws[c] < 128 ? ws[c] : '?', stderr); fprintf(stderr, "\"\n"); } } }
        *(u8 *)pc = bps[i].orig; r[REG_RIP] = pc; bp_pend = pc; r[REG_EFL] |= 0x100;
        if (bp_nrs < 512) { bp_rets[bp_nrs++] = *(u64 *)r[REG_RSP]; *(u64 *)r[REG_RSP] = (u64)bp_tramp; }
        return 1;
    }
    return 0;
}

/* a session shares each kernel module's writable sections: the first process to load the module copies its bytes into the session file, every
   process then maps that file over the sections (same module base everywhere, see ntk_reg_base) */
static u64 ntk_reg_base(const char *name)
{
    if (kp_fd < 0 || !kp_h || kp_h->reg.w32state < 2) return 0;
    for (int i = 0; i < kp_h->reg.nkm; i++) if (!strcasecmp(kp_h->reg.km[i].name, name)) return kp_h->reg.km[i].base;
    return 0;
}
static void ntk_share_data(const char *name, u8 *m)
{
    if (kp_fd < 0 || !kp_h) return;
    int slot = (int)(((u64)m - 0x7ff500000000ull) >> 24); if (slot < 0 || slot >= 8) { fprintf(stderr, "[session] %s base %p is outside the module slots\n", name, m); return; }
    u32 pe = *(u32 *)(m + 0x3c); u16 nsec = *(u16 *)(m + pe + 6), osz = *(u16 *)(m + pe + 20); u8 *sec = m + pe + 24 + osz;
    int init = !(__atomic_fetch_or(&kp_h->reg.shinit[slot], 1u, __ATOMIC_ACQ_REL) & 1);
    for (int i = 0; i < nsec; i++, sec += 40) {
        u32 vsz = *(u32 *)(sec + 8), va = *(u32 *)(sec + 12), rsz = *(u32 *)(sec + 16), chars = *(u32 *)(sec + 36);
        if (!(chars & 0x80000000u) || (chars & 0x20000000u)) continue;   /* writable data only: code stays private (it is identical) */
        u64 len = ((vsz > rsz ? vsz : rsz) + 0xfff) & ~0xfffull; if (!len) continue;
        void *tmp = NULL; if (init) { tmp = malloc(len); memcpy(tmp, m + va, len); }
        off_t off = (off_t)(KPOOL_SIZE + ((u64)slot << 24) + va);
        void *r = mmap(m + va, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, kp_fd, off);
        if (r == MAP_FAILED) { fprintf(stderr, "[session] cannot share %s section %d: %s\n", name, i, strerror(errno)); free(tmp); continue; }
        if (init) { memcpy(m + va, tmp, len); free(tmp); }
        if (getenv("NT_PROCLOG")) fprintf(stderr, "[session %d] %s: section at +%#x (%#lx bytes) %s\n", (int)getpid(), name, va, (unsigned long)len, init ? "copied into the session" : "mapped from the session");
    }
}
static u8 *ntk_load(const char *sysname, int force)
{
    char path[1100]; snprintf(path, sizeof path, "c:\\windows\\system32\\%s", sysname);
    char hp[1100]; if (nt_to_host(path, hp, sizeof hp)) snprintf(path, sizeof path, "c:\\windows\\system32\\drivers\\%s", sysname);
    if (nt_to_host(path, hp, sizeof hp)) { fprintf(stderr, "[ntk] cannot find %s in sysroot\n", sysname); return NULL; }
    ntk_kthunk(0);   /* before any module code runs: the session's shared data may point at the thunks */
    int fd = open(hp, O_RDONLY); struct pe pe;
    static u64 nextbase = 0x7ff500000000ull; u64 want = ntk_reg_base(sysname); if (!want) want = nextbase;
    u8 *m = map_image(fd, &pe, want); if (want >= nextbase) nextbase = want + 0x1000000;
    if (!m) { fprintf(stderr, "[ntk] map failed for %s\n", sysname); return NULL; }
    struct kmod *km = &kmods[nkmods++]; snprintf(km->name, sizeof km->name, "%s", sysname); km->base = m; km->pe = pe;
    mod_note((u64)m, pe.size, sysname);
    if (nt_kmod_nrng < 16) { nt_kmod_rng[nt_kmod_nrng][0] = (u64)m; nt_kmod_rng[nt_kmod_nrng][1] = (u64)m + pe.size; __atomic_store_n(&nt_kmod_nrng, nt_kmod_nrng + 1, __ATOMIC_RELEASE); }   /* nt_veh_filter */
    { u8 *o2 = m + *(u32 *)(m + 0x3c) + 24; u32 prva = *(u32 *)(o2 + 112 + 3 * 8), psz = *(u32 *)(o2 + 112 + 3 * 8 + 4); void *raf = find_export(ntdll_img, "RtlAddFunctionTable");
      if (prva && raf) { ((u64 MS (*)(void *, u32, u64))raf)(m + prva, psz / 12, (u64)m); } }
    { int npatch = 0; for (u64 o = 0; o + 8 <= pe.size; o++) { u32 hi = *(u32 *)(m + o + 4), lo = *(u32 *)(m + o); if (hi == 0xfffff780u && lo < 0x1000) { *(u64 *)(m + o) = 0x7ffe0000ull + lo; npatch++; o += 7; } }
      if (npatch) fprintf(stderr, "[ntk] patched %d kernel shared-data references in %s\n", npatch, sysname); }
    ntk_share_data(sysname, m);
    /* resolve imports */
    u8 *opt = m + *(u32 *)(m + 0x3c) + 24; u32 irva = *(u32 *)(opt + 112 + 8);
    int nres = 0, nstub0 = ntk_nstubs;
    for (u8 *d = m + irva; *(u32 *)(d + 12); d += 20) {
        const char *dll = (char *)m + *(u32 *)(d + 12);
        if (strcasecmp(dll, "ntoskrnl.exe") && strcasecmp(dll, "ntdll.dll") && strcasecmp(dll, "hal.dll")) {
            int have = 0; for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, dll)) have = 1;
            if (!have) ntk_load(dll, 0);
        }
        u64 *ilt = (u64 *)(m + (*(u32 *)d ? *(u32 *)d : *(u32 *)(d + 16))), *iat = (u64 *)(m + *(u32 *)(d + 16));
        for (; *ilt; ilt++, iat++) {
            if (*ilt >> 63) { *iat = (u64)ntk_make_stub("<ordinal>"); continue; }
            *iat = (u64)ntk_resolve(dll, (char *)m + (*ilt & 0x7fffffff) + 2); nres++;
        }
    }
    fprintf(stderr, "[ntk] loaded %s at %p (%d imports, %d unresolved stubs)\n", sysname, m, nres, ntk_nstubs - nstub0);
    ntk_bp_install(sysname, m, pe.size);
    return m;
}

static void ntk_list_stubs(void) { for (int i = 0; i < ntk_nstubs; i++) fprintf(stderr, "[ntk]   stub: %s\n", ntk_stub_names[i]); }

static u64 ntk_call(const char *name, int nargs, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    for (u32 id = 0x1000; id < 0x1000 + ntk_ssdt_limit && id < 8192; id++) if (sysnames[id] && !strcmp(sysnames[id], name))
        { u64 r = ((kfn16_t)ntk_ssdt[id - 0x1000])(a0, a1, a2, a3, a4, a5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0); NTK_PUB(); return r; }
    fprintf(stderr, "[ntk] service %s not found\n", name); return (u64)(u32)ST_NOT_FOUND;
}
static kfn16_t ntk_fn(const char *name)
{
    for (u32 id = 0x1000; id < 0x1000 + ntk_ssdt_limit && id < 8192; id++) if (sysnames[id] && !strcmp(sysnames[id], name)) return (kfn16_t)ntk_ssdt[id - 0x1000];
    fprintf(stderr, "[ntk] service %s not found\n", name); return NULL;
}
/* Seamless mode: publish the visible top-level windows (rect, style, owner, title) into the memfd for ntview-wl, which shows each as its
   own host toplevel cropped from the framebuffer, and apply its window-management requests (ntk_ctlq). Main thread, outermost syscall only. */
static u64 ntk_hdesk;
static int ntk_attach;   /* this process joined a win32k another process brought up (session): it neither presents nor lists windows */
static void ntk_winlist_update(void)
{
    if (ntk_attach) return;
    static i64 last; i64 n = ntk_now100(); if (n - last < 400000) return; last = n;
    if (!ntk_fb || !ntk_hdesk) return;
    /* NT_RESIZE_TEST=WxH[@sec]: internal host-resize test (no host input): after sec (default 20) s, queue a type 21 record (NT client := WxH)
       for the foreground window, exactly what ntview-wl sends when the host window is resized/maximized. */
    { static int rs; const char *s = getenv("NT_RESIZE_TEST"); if (s && !rs) { static i64 r0; i64 n = ntk_now100(); if (!r0) r0 = n;
        int w = 0, h = 0, sec = 20; sscanf(s, "%dx%d@%d", &w, &h, &sec);
        /* NT_RESIZE_STEPS=N[:ms]: emulate a host drag instead: N type 21 records from the start size to WxH, one every ms (default 120) */
        static int st, stn = -1, stms = 120, sw0, sh0; static i64 slast;
        if (stn < 0) { stn = 0; const char *q = getenv("NT_RESIZE_STEPS"); if (q) sscanf(q, "%d:%d", &stn, &stms); }
        if (n - r0 > sec * 10000000LL && n - slast >= stms * 10000LL) { u32 fg = (u32)ntk_call("NtUserGetForegroundWindow", 0, 0, 0, 0, 0, 0, 0); if (fg) {
            if (stn <= 1) { rs = 1; struct ntin e = { 21, (i32)fg, w, h }; ntk_ctl_push(&e); }
            else { if (!st) { u32 wi[16] = { 0 }; i32 *cr = (i32 *)wi + 4; ntk_call("NtUserCallHwndParam", 3, fg, (u64)wi, 123, 0, 0, 0); sw0 = cr[2] - cr[0]; sh0 = cr[3] - cr[1]; }
                st++; slast = n; struct ntin e = { 21, (i32)fg, sw0 + (w - sw0) * st / stn, sh0 + (h - sh0) * st / stn }; ntk_ctl_push(&e); if (st >= stn) rs = 1; } } } } }
    static kfn16_t bhl, cwp, gwt; static int dbg = -1, spi;
    if (!bhl) { bhl = ntk_fn("NtUserBuildHwndList"); cwp = ntk_fn("NtUserCallHwndParam"); gwt = ntk_fn("NtUserInternalGetWindowText"); dbg = getenv("NT_WINLOG") != NULL; if (!bhl || !cwp || !gwt) { ntk_fb = ntk_fb; return; } }
    if (!bhl || !cwp || !gwt) return;
    if (!spi && !getenv("NT_VIEW_DESKTOP")) { spi = 1; ntk_call("NtUserSystemParametersInfo", 4, 0x25 /*SPI_SETDRAGFULLWINDOWS*/, 1, 0, 0, 0, 0); }   /* caption drags move the real window, which the viewer turns into a host move */
    static u64 list[128]; u32 need = 0; memset(list, 0, sizeof list);
    u32 st = (u32)bhl(ntk_hdesk, 0, 0, 1, 0, 128, (u64)list, (u64)&need, 0, 0, 0, 0, 0, 0, 0, 0);
    if (st) { if (dbg) fprintf(stderr, "[winlist] BuildHwndList -> %#x\n", st); return; }
    static struct ntk_wle cur[NTK_WL_MAX], old[NTK_WL_MAX]; static u32 oldcnt; u32 cnt = 0; memset(cur, 0, sizeof cur);
    for (u32 i = 0; i < need && i < 128 && cnt < NTK_WL_MAX; i++) {
        u64 h = list[i]; if (h == 0 || h == 1) break;
        u32 style = (u32)cwp(h, (u64)-16, 118, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        if (!(style & 0x10000000)) continue;                                    /* WS_VISIBLE */
        i32 rc[4] = { 0 }; if (!cwp(h, (u64)rc, 120, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) continue;
        /* a minimized window (WS_MINIMIZE, parked off screen) is listed all the same: the viewer minimizes its host window, rather than
           closing it and leaving the app with no window to come back to; its rect is not one to show */
        if (!(style & 0x20000000) && (rc[2] - rc[0] < 2 || rc[3] - rc[1] < 2 || rc[2] <= 0 || rc[3] <= 0 || rc[0] >= FB_W || rc[1] >= FB_H)) continue;
        struct ntk_wle *e = &cur[cnt++]; e->hwnd = (u32)h; e->x = rc[0]; e->y = rc[1]; e->w = rc[2] - rc[0]; e->h = rc[3] - rc[1]; e->style = style;
        if (style & 0x20000000) {   /* minimized: the rect it is restored to (WINDOWPLACEMENT.rcNormalPosition), the client taken as all of it */
            u32 wp[11] = { 44 }; i32 *nr = (i32 *)wp + 7;
            if (ntk_call("NtUserGetWindowPlacement", 2, h, (u64)wp, 0, 0, 0, 0) && nr[2] > nr[0] && nr[3] > nr[1]) { e->x = nr[0]; e->y = nr[1]; e->w = nr[2] - nr[0]; e->h = nr[3] - nr[1]; }
            e->pad[0] = e->x; e->pad[1] = e->y; e->pad[2] = e->w; e->pad[3] = e->h;
        } else { u32 wi[16] = { 0 }; i32 *cr = (i32 *)wi + 4;                   /* ROS_GETWINDOWINFO: rcWindow, rcClient (screen) */
          if (cwp(h, (u64)wi, 123, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) && cr[2] > cr[0] && cr[3] > cr[1]) { e->pad[0] = cr[0]; e->pad[1] = cr[1]; e->pad[2] = cr[2] - cr[0]; e->pad[3] = cr[3] - cr[1]; }
          else { e->pad[0] = e->x; e->pad[1] = e->y; e->pad[2] = e->w; e->pad[3] = e->h; } }
        e->exstyle = (u32)cwp(h, (u64)-20, 118, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0); e->owner = (u32)cwp(h, 4 /*GW_OWNER*/, 122, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        static u16 wt[128]; memset(wt, 0, sizeof wt); i64 nl = (i64)gwt(h, (u64)wt, 127, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0); if (nl < 0) nl = 0; if (nl > 127) nl = 127;
        char *o = e->title, *oe = e->title + sizeof e->title - 4;                /* UTF-16 -> UTF-8 */
        for (i64 k = 0; k < nl && o < oe; k++) { u32 c = wt[k]; if (c >= 0xd800 && c < 0xdc00 && k + 1 < nl && wt[k + 1] >= 0xdc00 && wt[k + 1] < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (wt[k + 1] - 0xdc00); k++; }
            if (c < 0x80) *o++ = (char)c; else if (c < 0x800) { *o++ = 0xc0 | c >> 6; *o++ = 0x80 | (c & 63); } else if (c < 0x10000) { *o++ = 0xe0 | c >> 12; *o++ = 0x80 | ((c >> 6) & 63); *o++ = 0x80 | (c & 63); }
            else { *o++ = 0xf0 | c >> 18; *o++ = 0x80 | ((c >> 12) & 63); *o++ = 0x80 | ((c >> 6) & 63); *o++ = 0x80 | (c & 63); } }
    }
    u32 act = (u32)ntk_call("NtUserGetForegroundWindow", 0, 0, 0, 0, 0, 0, 0);
    u32 *hd = (u32 *)(ntk_fb + NTK_WL_OFF);
    if (cnt == oldcnt && !memcmp(cur, old, sizeof cur) && hd[3] == act && hd[0] == 0x4c57544e) return;
    if (dbg) { static int wa; if (!wa++) { i32 r[4] = { 0 }; ntk_call("NtUserSystemParametersInfo", 4, 0x30 /*SPI_GETWORKAREA*/, 0, (u64)r, 0, 0, 0); fprintf(stderr, "[winlist] screen %dx%d work area %d,%d-%d,%d\n", FB_W, FB_H, r[0], r[1], r[2], r[3]); }
        fprintf(stderr, "[winlist] %u windows (of %u), active %#x\n", cnt, need, act); for (u32 i = 0; i < cnt; i++) fprintf(stderr, "[winlist]   %#x %d,%d %dx%d client=%d,%d %dx%d style=%#x ex=%#x owner=%#x '%s'\n", cur[i].hwnd, cur[i].x, cur[i].y, cur[i].w, cur[i].h, (i32)cur[i].pad[0], (i32)cur[i].pad[1], (i32)cur[i].pad[2], (i32)cur[i].pad[3], cur[i].style, cur[i].exstyle, cur[i].owner, cur[i].title); }
    __atomic_add_fetch(&hd[1], 1, __ATOMIC_ACQ_REL);                                  /* odd: writing */
    memcpy(hd + 4, cur, sizeof cur); hd[2] = cnt; hd[3] = act; hd[0] = 0x4c57544e;
    __atomic_add_fetch(&hd[1], 1, __ATOMIC_ACQ_REL);
    memcpy(old, cur, sizeof cur); oldcnt = cnt;
}
/* SIGTERM (manager Stop, viewer quit): nt_term_handler (ntlayer.c) sets nt_term_req = 1 when this process has published top-level windows,
   and the main thread's next message call posts WM_CLOSE to each unowned one, exactly like the user clicking X: the app exits through
   ExitProcess and gets to flush its state (CEF cookie/LevelDB stores, account databases). A second SIGTERM, or NT_TERM_GRACE seconds
   (default 8), exits hard. */
static volatile int nt_term_req; static int ntk_session_done;
/* A window to close: unowned, or its owner is not itself on screen (Delphi/Inno Setup own their forms by a hidden application window). */
static int ntk_term_root(const struct ntk_wle *w, u32 cnt, u32 i)
{
    if (!w[i].owner) return 1;
    for (u32 j = 0; j < cnt && j < NTK_WL_MAX; j++) if (w[j].hwnd == w[i].owner) return 0;
    return 1;
}
static int ntk_term_windows(void)   /* async-signal-safe: reads only the published window list */
{
    if (!ntk_fb || !ntk_present_ok || !ntk_session_done) return 0;
    u32 *hd = (u32 *)(ntk_fb + NTK_WL_OFF); if (hd[0] != 0x4c57544e) return 0;
    struct ntk_wle *w = (struct ntk_wle *)(hd + 4); int n = 0;
    for (u32 i = 0; i < hd[2] && i < NTK_WL_MAX; i++) if (ntk_term_root(w, hd[2], i)) n++;
    return n;
}
static void ntk_term_close(void)
{
    nt_term_req = 2; u32 *hd = (u32 *)(ntk_fb + NTK_WL_OFF); struct ntk_wle *w = (struct ntk_wle *)(hd + 4); int n = 0;
    for (u32 i = 0; i < hd[2] && i < NTK_WL_MAX; i++) if (ntk_term_root(w, hd[2], i)) { struct ntin e = { 18, (i32)w[i].hwnd }; ntk_ctl_push(&e); n++; }
    fprintf(stderr, "[ntlayer] SIGTERM: closing %d window(s)\n", n);
}
static void ntk_ctl_drain(void)
{
    while (ntk_ctl_h != ntk_ctl_t) {
        struct ntin e = ntk_ctlq[ntk_ctl_h]; ntk_ctl_h = (ntk_ctl_h + 1) % 64; u64 h = (u32)e.a, r = 0;
        static kfn16_t swp, cwp; if (!swp) { swp = ntk_fn("NtUserSetWindowPos"); cwp = ntk_fn("NtUserCallHwndParam"); } if (!swp || !cwp) return;
        i32 rc[4] = { 0 }; cwp(h, (u64)rc, 120, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        if (e.type == 16) r = swp(h, 0, e.b, e.c, 0, 0, 0x15 /*NOSIZE|NOZORDER|NOACTIVATE*/, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        else if (e.type == 17) { i32 w = e.b < 64 ? 64 : e.b > FB_W ? FB_W : e.b, hh = e.c < 32 ? 32 : e.c > FB_H ? FB_H : e.c, x = rc[0], y = rc[1];
            if (x + w > FB_W) x = FB_W - w; if (y + hh > FB_H) y = FB_H - hh; if (x < 0) x = 0; if (y < 0) y = 0;
            r = swp(h, 0, x, y, w, hh, 0x14 /*NOZORDER|NOACTIVATE*/, 0, 0, 0, 0, 0, 0, 0, 0, 0); }
        else if (e.type == 21) {                                                     /* host resized: make the NT CLIENT area exactly b x c */
            u32 wi[16] = { 0 }; i32 *wr = (i32 *)wi, *cr = wr + 4; cwp(h, (u64)wi, 123, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            if (cr[2] <= cr[0]) memcpy(cr, rc, 16);
            i32 cw = e.b < 32 ? 32 : e.b > FB_W ? FB_W : e.b, ch = e.c < 16 ? 16 : e.c > FB_H ? FB_H : e.c;
            i32 ox = cr[0] - rc[0], oy = cr[1] - rc[1], dw = (rc[2] - rc[0]) - (cr[2] - cr[0]), dh = (rc[3] - rc[1]) - (cr[3] - cr[1]);
            i32 cx = cr[0], cy = cr[1]; if (cx + cw > FB_W) cx = FB_W - cw; if (cy + ch > FB_H) cy = FB_H - ch; if (cx < 0) cx = 0; if (cy < 0) cy = 0;
            r = swp(h, 0, cx - ox, cy - oy, cw + dw, ch + dh, 0x14 /*NOZORDER|NOACTIVATE*/, 0, 0, 0, 0, 0, 0, 0, 0, 0); }
        else if (e.type == 18) r = ntk_call("NtUserPostMessage", 4, h, 0x10 /*WM_CLOSE*/, 0, 0, 0, 0);
        else if (e.type == 19) r = ntk_call("NtUserShowWindow", 2, h, e.b ? 3 : 9, 0, 0, 0, 0);
        else if (e.type == 20) r = ntk_call("NtUserSetActiveWindow", 1, h, 0, 0, 0, 0, 0);
        if (getenv("NT_WINLOG")) fprintf(stderr, "[winlist] ctl type=%u hwnd=%#lx b=%d c=%d -> %#lx\n", e.type, h, e.b, e.c, r);
    }
}
static u64 ntk_mkname(struct objattr *oa, struct ustr *us, u16 *buf, const char *s, u64 root)
{
    int n = strlen(s); for (int i = 0; i < n; i++) buf[i] = s[i]; buf[n] = 0;
    us->len = n * 2; us->max = n * 2 + 2; us->buf = buf; memset(oa, 0, sizeof *oa); oa->len = 0x30; oa->root = root; oa->name = us; oa->attrs = 0x40; return 0;
}
static u64 ntk_hwinsta;
static void ntk_publish_session(void);
/* NrGuiAppsRunning when win32k.syms predates it (a prefix keeps the file it was made with): co_IntGraphicsCheck(TRUE) counts the
   process in with "lock xadd reg, [rip+disp]" and takes it out with "lock dec dword [rip+disp]"; both must name the same address */
static u32 ntk_gui_apps_from_code(u8 *w)
{
    u8 *f = w + ntk_syms.graphics_check; u32 add = 0, dec = 0;
    for (int i = 0; i < 0x100 && !(add && dec); i++) {
        if (f[i] == 0xf0 && f[i + 1] == 0x0f && f[i + 2] == 0xc1 && (f[i + 3] & 0xc7) == 0x05 && !add)
            add = (u32)(f + i + 8 + *(int32_t *)(f + i + 4) - w);
        if (f[i] == 0xf0 && f[i + 1] == 0xff && f[i + 2] == 0x0d && !dec)
            dec = (u32)(f + i + 7 + *(int32_t *)(f + i + 3) - w);
        if (f[i] == 0xc3 && add) break;
    }
    fprintf(stderr, "[session %d] win32k.syms has no NrGuiAppsRunning; co_IntGraphicsCheck counts at %#x/%#x\n", (int)getpid(), add, dec);
    return add && add == dec ? add : 0;
}
static void ntk_session_setup(void)
{
    struct objattr oa; struct ustr us; static u16 b1[64], b2[64];
    { u64 off; u8 *u32b = NULL; for (int i = 0; i < nmods; i++) if (!strcasecmp(mods[i].name, "user32.dll")) u32b = (u8 *)mods[i].base;
      void *rl = u32b && !wow64 ? find_export(u32b, "RegisterLogonProcess") : NULL;
      if (wow64) { u64 rr = ntk_call("NtUserCallTwoParam", 3, NTID(getpid()), 1, 0x69 /* TWOPARAM_ROUTINE_REGISTERLOGONPROCESS */, 0, 0, 0); fprintf(stderr, "[ntk] RegisterLogonProcess (wow64, direct) -> %lu\n", rr); } else
      if (rl) { u64 rr = ((u64 MS (*)(u64, u64))rl)(NTID(getpid()), 1); fprintf(stderr, "[ntk] RegisterLogonProcess -> %lu\n", rr); } else fprintf(stderr, "[ntk] RegisterLogonProcess not found\n"); }
    { struct kobj *po = ntk_salloc(sizeof *po + 64); po->magic = 0x4B4F424A; po->refs = 1; po->type = (u64)ntk_objtype_blocks[4]; snprintf(po->name, sizeof po->name, "CsrApiPort");
      u64 ph = I2H(ntk_handle_for(po, (u64)(po + 1))); u64 r2 = ntk_call("NtUserSetInformationThread", 4, (u64)-2, 10, (u64)&ph, 8, 0, 0); fprintf(stderr, "[ntk] set CSR api port -> %#lx\n", r2); }
    ntk_mkname(&oa, &us, b1, "WinSta0", 0);
    ntk_hwinsta = ntk_call("NtUserCreateWindowStation", 6, (u64)&oa, 0xF037F, 0, 0, 0, 0);
    fprintf(stderr, "[ntk] NtUserCreateWindowStation -> %#lx\n", ntk_hwinsta);
    if (!ntk_hwinsta || (ntk_hwinsta & 0xC0000000) == 0xC0000000) return;
    u64 ok = ntk_call("NtUserSetProcessWindowStation", 1, ntk_hwinsta, 0, 0, 0, 0, 0);
    fprintf(stderr, "[ntk] NtUserSetProcessWindowStation -> %#lx\n", ok);
    ntk_mkname(&oa, &us, b2, "Default", ntk_hwinsta);
    ntk_hdesk = ntk_call("NtUserCreateDesktop", 5, (u64)&oa, 0, 0, 0, 0xF01FF, 0);
    fprintf(stderr, "[ntk] NtUserCreateDesktop -> %#lx\n", ntk_hdesk);
    if (!ntk_hdesk) return;
    ok = ntk_call("NtUserSetThreadDesktop", 1, ntk_hdesk, 0, 0, 0, 0, 0); fprintf(stderr, "[ntk] NtUserSetThreadDesktop -> %#lx\n", ok);
    ok = ntk_call("NtUserSwitchDesktop", 1, ntk_hdesk, 0, 0, 0, 0, 0); fprintf(stderr, "[ntk] NtUserSwitchDesktop -> %#lx\n", ok); ntk_present_ok = 1;
    { /* winlogon would load the user's keyboard layout; do it for US-English so keyboard input has a layout */
      static u16 klid[] = { '0','0','0','0','0','4','0','9', 0 }; static struct ustr us = { 16, 18, 0, klid };
      for (u32 id = 0x1000; id < 0x1000 + ntk_ssdt_limit && id < 8192; id++) if (sysnames[id] && !strcmp(sysnames[id], "NtUserLoadKeyboardLayoutEx")) {
          u64 r = ((kfn16_t)ntk_ssdt[id - 0x1000])(0, 0, 0, 0, (u64)&us, 0x04090409, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0);
          fprintf(stderr, "[ntk] NtUserLoadKeyboardLayoutEx(00000409) -> %#lx\n", r); break; } }
    /* Set up the display now. win32k does it on demand, at the program's first window or screen DC (co_IntGraphicsCheck); on Windows
       the session's own windows come first, so a program finds it done. Left to the program's first window, win32k placed that window
       before it had attached a monitor (at 0,0, as 800x600), and GetSystemMetrics said 640x480 until then. win32k drops this
       process's claim on the display again when the process exits. BOOL FASTCALL co_IntGraphicsCheck(BOOL Create), USER lock held. */
    { u8 *w = NULL; for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, "win32k.sys")) w = kmods[i].base;
      if (w) { void MS (*enter_excl)(void) = (void *)(w + ntk_syms.enter_excl), MS (*leave)(void) = (void *)(w + ntk_syms.leave);
          u32 MS (*graphics_check)(u32) = (void *)(w + ntk_syms.graphics_check);
          enter_excl(); u32 ready = graphics_check(1);
          /* A shared win32k outlives the process that set the display up. When the last GUI process exits, win32k takes the desktop
             graphics down, and the next one's first DC redoes them by sending the desktop window a message; its thread is gone with
             the first process, so that never returns. Hold one extra count for as long as the session lives. */
          if (kp_fd >= 0 && ready) { u32 apps = ntk_syms.gui_apps ? ntk_syms.gui_apps : ntk_gui_apps_from_code(w);
              if (apps) __atomic_add_fetch((int *)(w + apps), 1, __ATOMIC_SEQ_CST);
              else fprintf(stderr, "[session %d] cannot find NrGuiAppsRunning; rewrite win32k.syms with tools/win32k_syms.py\n", (int)getpid()); }
          leave(); fprintf(stderr, "[ntk] display set up -> %u\n", ready); } }
    ntk_app_draws = 0;   /* DCs that user32's callbacks asked for during the setup are not the program drawing */
    ntk_publish_session();
}

/* diag (NT_CBTRAP): co_MsqDispatchOneSentMessage keeps its thread's win32k info in rsi, and it has come back wrong after one of its
   calls. Send every call through a thunk that checks rsi, names the call that changed it and puts it back. Offsets are for the one
   win32k build this was written against (the prologue is checked); the thunks have no unwind data, so this is for diagnosis only. */
static u64 MS nt_trap_report(u64 site, u64 want, u64 got)
{
    fprintf(stderr, "[cbtrap] pid=%d tid=%ld call at win32k+%#llx changed rsi %#llx -> %#llx (restored)\n", (int)getpid(), (long)syscall(SYS_gettid), (unsigned long long)site, (unsigned long long)want, (unsigned long long)got);
    return 0;
}
static void ntk_trap_install(u8 *w)
{
    static const u32 site[] = { 0x93d58, 0x93da5, 0x93daf, 0x93dd2, 0x93df5, 0x93e2a, 0x93e52, 0x93ef9, 0x93f03, 0x93f2f, 0x93f3a, 0x93f44, 0x93f5f,
                                0x93fec, 0x93ff6, 0x9400f, 0x94033, 0x9406d, 0x94088, 0x9409a, 0x940a5, 0x940cb, 0x9411d, 0x9412f };
    if (memcmp(w + 0x93ca0, "\x56\x57\x53\x48\x83\xec\x30\x48\x89\xce", 10)) { fprintf(stderr, "[cbtrap] different win32k build, not installed\n"); return; }
    u8 *t = MAP_FAILED;   /* within rel32 of the calls */
    for (long d = 0x400000; t == MAP_FAILED && d < 0x60000000l; d += 0x100000) {
        void *h = (void *)(((uintptr_t)w + d) & ~0xfffful); t = mmap(h, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (t == MAP_FAILED) { h = (void *)(((uintptr_t)w - d) & ~0xfffful); t = mmap(h, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0); }
    }
    if (t == MAP_FAILED || llabs((long long)(t - w)) > 0x70000000ll) { fprintf(stderr, "[cbtrap] no memory near win32k\n"); return; }
    u8 *p = t; int n = 0;
#define B(...) do { const u8 b_[] = { __VA_ARGS__ }; memcpy(p, b_, sizeof b_); p += sizeof b_; } while (0)
#define Q(v) do { u64 v_ = (u64)(v); memcpy(p, &v_, 8); p += 8; } while (0)
    for (unsigned i = 0; i < sizeof site / sizeof *site; i++) {
        u8 *c = w + site[i], *target; int len, ind = 0; i32 rel;
        if (c[0] == 0xe8) { memcpy(&rel, c + 1, 4); target = c + 5 + rel; len = 5; }
        else if (c[0] == 0xff && c[1] == 0x15) { memcpy(&rel, c + 2, 4); target = c + 6 + rel; len = 6; ind = 1; }
        else continue;
        u8 *th = p;
        B(0x56, 0x48, 0x83, 0xec, 0x30);                                   /* push rsi; sub rsp,0x30 */
        B(0x48, 0x8b, 0x44, 0x24, 0x60, 0x48, 0x89, 0x44, 0x24, 0x20);     /* pass on the 5th and 6th arguments */
        B(0x48, 0x8b, 0x44, 0x24, 0x68, 0x48, 0x89, 0x44, 0x24, 0x28);
        B(0x48, 0xb8); Q(target); if (ind) B(0x48, 0x8b, 0x00);            /* mov rax,target (through the import slot) */
        B(0xff, 0xd0, 0x48, 0x83, 0xc4, 0x30);                             /* call rax; add rsp,0x30 */
        B(0x48, 0x39, 0x34, 0x24, 0x74, 0x00); u8 *je = p;                 /* cmp [rsp],rsi; je ok */
        B(0x50, 0x48, 0x83, 0xec, 0x28);                                   /* push rax; sub rsp,0x28 */
        B(0x48, 0xb9); Q(site[i]);                                         /* rcx = site */
        B(0x48, 0x8b, 0x54, 0x24, 0x30, 0x49, 0x89, 0xf0);                 /* rdx = wanted, r8 = got */
        B(0x48, 0xb8); Q(nt_trap_report); B(0xff, 0xd0);
        B(0x48, 0x83, 0xc4, 0x28, 0x58, 0x48, 0x8b, 0x34, 0x24);           /* add rsp,0x28; pop rax; mov rsi,[rsp] */
        je[-1] = (u8)(p - je);
        B(0x48, 0x83, 0xc4, 0x08, 0xc3);                                   /* add rsp,8; ret */
        rel = (i32)(th - (c + 5));
        uintptr_t pg = (uintptr_t)c & ~0xffful; mprotect((void *)pg, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC);
        c[0] = 0xe8; memcpy(c + 1, &rel, 4); if (len == 6) c[5] = 0x90;
        mprotect((void *)pg, 0x2000, PROT_READ | PROT_EXEC); n++;
    }
#undef B
#undef Q
    mprotect(t, 0x1000, PROT_READ | PROT_EXEC);
    fprintf(stderr, "[cbtrap] installed on %d calls\n", n);
}
static int ntk_booted;
static void ntk_boot(void)
{
    ntk_booted = 1;
    ntk_eprocess = ntk_salloc(0x2000);
    /* EPROCESS.Peb (+0x2e0 in the pinned LiberNT release; recheck when the pin moves): its win32k reads
       PsGetCurrentProcess()->Peb->ProcessParameters when it places a top-level window (IntFixWindowCoordinates) */
    *(u64 *)((u8 *)ntk_eprocess + 0x2e0) = (u64)peb;
    ntk_ethread = ntk_salloc(0x2000); *(u64 *)(teb + 0x188) = (u64)ntk_ethread; ntk_et_ident(ntk_ethread, ntk_cur_ntid()); ntk_ep_ident(ntk_eprocess); ntk_threads_register_main();
    { char list[1200], image[1200], why[6000];
      snprintf(list, sizeof list, "%s/win32k.syms", sysroot);
      if (nt_to_host("c:\\windows\\system32\\win32k.sys", image, sizeof image)) { fprintf(stderr, "[ntk] cannot find win32k.sys in sysroot\n"); ntk_booted = -1; return; }
      if (w32k_syms_load(list, image, &ntk_syms, why, sizeof why)) { fprintf(stderr, "[ntk] %s\n", why); ntk_booted = -1; return; } }
    if (kp_fd >= 0) {   /* the first process that needs win32k brings it up, the others attach to it */
        int exp = 0;
        if (!__atomic_compare_exchange_n(&kp_h->reg.w32state, &exp, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            for (int w = 0; w < 6000 && __atomic_load_n(&kp_h->reg.w32state, __ATOMIC_ACQUIRE) != 2; w++) usleep(10000);
            if (kp_h->reg.w32state != 2) { fprintf(stderr, "[session] win32k never came up in the process that started it\n"); ntk_booted = -1; return; }
            ntk_attach = 1;
        }
    }
    ntk_init_dbg(); w32k_img = ntk_load("win32k.sys", 1);
    if (!w32k_img) return;
    if (getenv("NT_CBTRAP")) { u8 *w = NULL; for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, "win32k.sys")) w = kmods[i].base; if (w) ntk_trap_install(w); }
    if (ntk_attach) {   /* the same modules at the same addresses, and the registrations DriverEntry made in the first process */
        struct kreg *r = &kp_h->reg;
        for (int k = 0; k < r->nkm; k++) { int have = 0; for (int j = 0; j < nkmods; j++) if (!strcasecmp(kmods[j].name, r->km[k].name)) have = 1; if (!have) ntk_load(r->km[k].name, 0); }
        ntk_ssdt = (u64 *)r->ssdt; ntk_ssdt_limit = (u32)r->ssdt_limit; ntk_sspt = (u8 *)r->sspt; ntk_callouts = r->callouts;
        for (int k = 0; k < r->nfv; k++) { int fd = open(r->fv[k].path, O_RDONLY); void *m = fd >= 0 ? mmap((void *)r->fv[k].va, r->fv[k].size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, r->fv[k].off) : MAP_FAILED;
            if (fd >= 0) close(fd); if (m != (void *)r->fv[k].va) fprintf(stderr, "[session] cannot map the session view of %s\n", r->fv[k].path); else resv_add(r->fv[k].va, r->fv[k].size); }
        ntk_fb_fd = atoi(getenv("NT_SESSION_FBFD") ? getenv("NT_SESSION_FBFD") : "-1");
        if (ntk_fb_fd > 2 && r->fb_addr) { ntk_fb = mmap((void *)r->fb_addr, NTK_FB_TOTAL, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, ntk_fb_fd, 0);
            if (ntk_fb != (u8 *)r->fb_addr) { fprintf(stderr, "[session] cannot map the session framebuffer\n"); ntk_booted = -1; return; }
            resv_add((u64)ntk_fb, NTK_FB_TOTAL); ntk_pubgen = (u32 *)(ntk_fb + NTK_CUR_OFF) + 7; }
        fprintf(stderr, "[ntk] attached to the session's win32k (%d modules, ssdt %p)\n", r->nkm, (void *)ntk_ssdt);
        void **co = (void **)ntk_callouts; NTSTATUS MS (*pc)(void *, u8) = co[0]; NTSTATUS MS (*tc)(void *, u32) = co[1]; NTSTATUS st;
        if (pc) { st = pc(ntk_eprocess, 1); fprintf(stderr, "[ntk] process callout -> %#x (w32process=%#lx)\n", (u32)st, ntk_w32_process); }
        if (tc) { st = tc(ntk_ethread, 0); fprintf(stderr, "[ntk] thread callout -> %#x (w32thread=%#lx)\n", (u32)st, ntk_w32_thread); }
        return;
    }
    if (getenv("NT_LISTSTUBS")) ntk_list_stubs();
    u8 *opt = w32k_img + *(u32 *)(w32k_img + 0x3c) + 24; u32 ep = *(u32 *)(opt + 16);
    struct ustr regpath; static u16 rp[64]; const char *rps = "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\Win32k"; int n = strlen(rps); for (int i = 0; i < n; i++) rp[i] = rps[i];
    regpath.len = n * 2; regpath.max = n * 2 + 2; regpath.buf = rp;
    static u8 drvobj[0x200]; *(u16 *)drvobj = 4; *(u16 *)(drvobj + 2) = 0x150;
    NTSTATUS MS (*entry)(void *, void *) = (void *)(w32k_img + ep);
    fprintf(stderr, "[ntk] calling win32k DriverEntry at %p\n", (void *)entry);
    NTSTATUS st = entry(drvobj, &regpath);
    fprintf(stderr, "[ntk] win32k DriverEntry returned %#x\n", (u32)st);
    if (st) { ntk_booted = -1; return; }
    if (ntk_callouts) {
        void **co = (void **)ntk_callouts;
        NTSTATUS MS (*pc)(void *, u8) = co[0]; NTSTATUS MS (*tc)(void *, u32) = co[1];
        if (pc) { st = pc(ntk_eprocess, 1); fprintf(stderr, "[ntk] process callout -> %#x (w32process=%#lx)\n", (u32)st, ntk_w32_process); }
        if (tc) { st = tc(ntk_ethread, 0); fprintf(stderr, "[ntk] thread callout -> %#x (w32thread=%#lx)\n", (u32)st, ntk_w32_thread); }
    }

}
static int ntk_session_done;
/* the process that brought win32k up tells the others where everything is, then opens the door */
static void ntk_publish_session(void)
{
    if (kp_fd < 0 || ntk_attach) return;
    struct kreg *r = &kp_h->reg;
    r->wstype = (u64)ntk_objtype_blocks[2]; r->vdev = (u64)ntk_video_dev; r->ddev = (u64)ntk_dxg_dev; r->ssdt = (u64)ntk_ssdt; r->ssdt_limit = ntk_ssdt_limit; r->sspt = (u64)ntk_sspt; if (ntk_callouts) memcpy(r->callouts, ntk_callouts, 0x100);
    r->nkm = nkmods; for (int i = 0; i < nkmods && i < 8; i++) { snprintf(r->km[i].name, sizeof r->km[i].name, "%s", kmods[i].name); r->km[i].base = (u64)kmods[i].base; }
    r->presenter = (int)getpid();
    __atomic_store_n(&r->w32state, 2, __ATOMIC_RELEASE);
    fprintf(stderr, "[session] win32k published for other processes (%d modules, %d named objects)\n", r->nkm, r->nnamed);
}
/* a process joining the session: the window station and desktop exist, open them */
static void ntk_session_attach_setup(void)
{
    struct objattr oa; struct ustr us; static u16 b1[64], b2[64];
    ntk_mkname(&oa, &us, b1, "WinSta0", 0);
    ntk_hwinsta = ntk_call("NtUserOpenWindowStation", 2, (u64)&oa, 0xF037F, 0, 0, 0, 0);
    fprintf(stderr, "[ntk] NtUserOpenWindowStation -> %#lx\n", ntk_hwinsta);
    if (!ntk_hwinsta || (ntk_hwinsta & 0xC0000000) == 0xC0000000) return;
    u64 ok = ntk_call("NtUserSetProcessWindowStation", 1, ntk_hwinsta, 0, 0, 0, 0, 0); fprintf(stderr, "[ntk] NtUserSetProcessWindowStation -> %#lx\n", ok);
    ntk_mkname(&oa, &us, b2, "Default", ntk_hwinsta);
    ntk_hdesk = ntk_call("NtUserOpenDesktop", 3, (u64)&oa, 0, 0xF01FF, 0, 0, 0); fprintf(stderr, "[ntk] NtUserOpenDesktop -> %#lx\n", ntk_hdesk);
    if (!ntk_hdesk) return;
    ok = ntk_call("NtUserSetThreadDesktop", 1, ntk_hdesk, 0, 0, 0, 0, 0); fprintf(stderr, "[ntk] NtUserSetThreadDesktop -> %#lx\n", ok);
    ntk_present_ok = 1; ntk_app_draws = 0;
}
static void ntk_session_start(void)
{
    ntk_session_done = 1;
    if (ntk_attach) { ntk_session_attach_setup(); return; }
    if (getenv("NT_W32K_SESSION")) {
        for (u32 id = 0x1000; id < 0x1000 + ntk_ssdt_limit && id < 8192; id++) if (sysnames[id] && !strcmp(sysnames[id], "NtUserInitialize")) {
            typedef u64 MS (*f3)(u64, u64, u64);
            fprintf(stderr, "[ntk] calling NtUserInitialize (id %#x)\n", id);
            int e1 = h_alloc(H_EVENT), e2 = h_alloc(H_EVENT); u64 r = ((f3)ntk_ssdt[id - 0x1000])(0x50000, I2H(e1), I2H(e2));
            fprintf(stderr, "[ntk] NtUserInitialize -> %#x\n", (u32)r); if (r == 0) ntk_session_setup(); break;
        }
    }
}
static void ntk_w32_thread_exit(void)
{
    if (!ntk_callouts) return;
    ntk_exiting = 1; ntk_cbdepth = 0;
    NTSTATUS MS (*tc)(void *, u32) = ((void **)ntk_callouts)[1]; if (!tc) return;
    NTSTATUS st = tc(ntk_ethread, 1 /* PsW32ThreadCalloutExit */); if (trace) fprintf(stderr, "[ntk] thread exit callout -> %#x (w32thread=%#lx)\n", (u32)st, ntk_w32_thread);
}
/* Session: win32k outlives this process, so what it owns (windows, classes, hooks, queues) has to be torn down before it goes.
   Without a session the whole win32k dies with the process and there is nothing to do. */
static void ntk_forget_ident(u64 ep, u64 et)
{
    if (kp_fd < 0 || !kp_h) return; ntk_kl_acq(); struct kreg *r = &kp_h->reg;
    for (int i = 0; i < r->nthr; i++) if (et && r->thr[i].et == et) r->thr[i].ntid = r->thr[i].et = 0;
    for (int i = 0; i < r->nproc; i++) if (ep && r->proc[i].ep == ep) r->proc[i].ntid = r->proc[i].ep = r->proc[i].upid = 0;
    ntk_kl_rel();
}
/* Session: a process that was killed or crashed ran no exit callouts, so its windows are still there. The presenting process runs them for it:
   for the length of each callout this thread answers as the dead thread of the dead process. */
#define TI_NLOCKS 0x330      /* THREADINFO.cExclusiveLocks and acExclusiveLockCount[] (checked build) */
#define TI_LOCKCOUNTS 0x354
#define TI_NTYPES 64      /* bytes: USHORT per GDI object type */
#define TI_REFLIST 0x328   /* THREADINFO.ReferencesList in this tree's win32k */
/* THREADINFO.pClientInfo points into the thread's TEB. A dead 32-bit process's TEB address is ordinary memory here (often our own TEB), and the
   exit callouts write through it, so the reaper points it at a scratch CLIENTINFO. The offset is found in our own THREADINFO. */
static int ntk_ti_clientinfo(u64 wt)
{
    static int off; if (off || !wt || !teb) return off;
    for (int o = 0; o < 0x300; o += 8) if (*(u64 *)(wt + o) == (u64)teb + 0x800) return off = o;
    return 0;
}
/* PROCESSINFO.hwinsta is a handle in the dead process's own table, which we cannot look up. Without a window station, win32k leaves the dead
   windows linked in the clipboard lists after freeing them. Found like pClientInfo: by our own value in our own PROCESSINFO. */
static int ntk_pi_hwinsta(u64 wp)
{
    static int off; if (off || !wp || !ntk_hwinsta) return off;
    for (int o = 8; o < 0x400; o += 8) if (*(u64 *)(wp + o) == ntk_hwinsta) return off = o;
    return 0;
}
/* Run a dead process's win32k exit callouts here, as that process. A failure in there (an unhandled exception in win32k, a bug check) comes
   back to the sigsetjmp below through ntk_reap_jb: the locks taken since are released, the state the syscall layer keeps per thread is put
   back, and the dead process's objects are left behind, but the presenter lives on. */
static void ntk_reap_one(u64 ep, int upid)
{
    struct kreg *r = &kp_h->reg;
    u8 *s_ep = ntk_eprocess, *s_et = ntk_ethread; u64 s_wp = ntk_w32_process, s_wt = ntk_w32_thread;
    NTSTATUS MS (*pc)(void *, u8) = ((void **)ntk_callouts)[0]; NTSTATUS MS (*tc)(void *, u32) = ((void **)ntk_callouts)[1];
    int ci = ntk_ti_clientinfo(s_wt); static u8 ci_scratch[0x1000];
    if (!ci) { fprintf(stderr, "[session %d] THREADINFO.pClientInfo not found; not cleaning up after process %d\n", (int)getpid(), upid); return; }
    u64 dead_wp = *(u64 *)((u8 *)ep + ET_W32);
    /* W32PF_TERMINATED (PROCESSINFO.W32PF_flags, +0xC) is the first thing win32k's process exit callout sets, and the EPROCESS lets go of the
       PROCESSINFO only at its end: a process killed in between (TerminateProcess on a CEF process that is already exiting) has been taken off
       gppiList and had its GDI handles and pools destroyed. Running the callout a second time asserts in ExitProcessCallback and faults in
       GdiPoolDestroy. Its threads' callouts still run; the PROCESSINFO itself is left. */
    int died_in_exit = dead_wp && (*(u32 *)(dead_wp + 0xC) & 0x1000) && !getenv("NT_TEST_REAP_NOSKIP");
    u64 s_sb = teb ? *(u64 *)(teb + 8) : 0, s_sl = teb ? *(u64 *)(teb + 0x10) : 0, s_usb = user_sb, s_usl = user_sl, s_ursp = sc_user_rsp, s_urip = sc_user_rip;
    int s_sud = sud_selector;
    volatile int nt = 0;
    sigjmp_buf jb;
    if (sigsetjmp(jb, 1)) {
        ntk_reap_jb = NULL;
        for (int i = ntk_reap_nheld - 1; i >= 0; i--) ntk_unlock(ntk_reap_held[i].a, ntk_reap_held[i].mode);
        ntk_reap_nheld = 0;
        if (teb) { *(u64 *)(teb + 8) = s_sb; *(u64 *)(teb + 0x10) = s_sl; }
        user_sb = s_usb; user_sl = s_usl; sc_user_rsp = s_ursp; sc_user_rip = s_urip; ntk_cbdepth = 0;
        fprintf(stderr, "[session %d] cleaning up after process %d failed; its win32k objects are left behind\n", (int)getpid(), upid);
        goto done;
    }
    ntk_reap_nheld = 0; ntk_reap_jb = &jb;
    ntk_exiting = 1; ntk_reaping = 1;
    ntk_eprocess = (u8 *)ep; ntk_w32_process = dead_wp;
    int wso = ntk_pi_hwinsta(s_wp); u64 dead_ws = 0;
    if (!wso) fprintf(stderr, "[session %d] PROCESSINFO.hwinsta not found; process %d may stay in the clipboard lists\n", (int)getpid(), upid);
    else if (ntk_w32_process && !died_in_exit) { dead_ws = *(u64 *)(ntk_w32_process + wso); *(u64 *)(ntk_w32_process + wso) = ntk_hwinsta; }
    for (int k = 0; k < r->nthr; k++) {
        u8 *et = (u8 *)r->thr[k].et; if (!et || *(u64 *)(et + ET_EPROC) != ep || !*(u64 *)(et + 0x1c8)) continue;
        ntk_ethread = et; ntk_w32_thread = *(u64 *)(et + 0x1c8);
        memset(ci_scratch, 0, sizeof ci_scratch); *(u64 *)(ntk_w32_thread + ci) = (u64)ci_scratch;
        *(u64 *)(ntk_w32_thread + TI_REFLIST) = 0;   /* its entries are locals on the dead thread's private kernel stack: drop them (the objects keep a reference) */
        *(u32 *)(ntk_w32_thread + TI_NLOCKS) = 0; memset((void *)(ntk_w32_thread + TI_LOCKCOUNTS), 0, TI_NTYPES);   /* GDI locks it was killed holding */
        if (tc) { tc(et, 1 /* PsW32ThreadCalloutExit */); nt++; }
    }
    ntk_ethread = s_et; ntk_w32_thread = s_wt;
    /* the dead process's handle values (PROCESSINFO.hwinsta, the EPROCESS's cached Win32WindowStation) belong to its own table: win32k closes
       them in the process callout, which here would close whatever handle of the same number this process (e.g. libcef) owns */
    if (dead_ws && ntk_w32_process) *(u64 *)(ntk_w32_process + wso) = 0;
    *(u64 *)((u8 *)ep + 0x2C8) = 0;
    if (died_in_exit) fprintf(stderr, "[session %d] process %d died while win32k was cleaning up after it; not running its process callout again\n", (int)getpid(), upid);
    else if (ntk_w32_process && pc) pc((void *)ep, 0);
    ntk_reap_jb = NULL; ntk_reap_nheld = 0;
    fprintf(stderr, "[session %d] cleaned up after process %d (%d threads)\n", (int)getpid(), upid, nt);
done:
    ntk_eprocess = s_ep; ntk_ethread = s_et; ntk_w32_process = s_wp; ntk_w32_thread = s_wt; ntk_exiting = 0; ntk_reaping = 0; sud_selector = s_sud;
    while (ntk_reap_npages) munmap(ntk_reap_pages[--ntk_reap_npages], 0x1000);
    /* forgotten either way: a failure would only repeat */
    for (int k = 0; k < r->nthr; k++) { u8 *et = (u8 *)r->thr[k].et; if (et && *(u64 *)(et + ET_EPROC) == ep) ntk_forget_ident(0, (u64)et); }
    ntk_forget_ident(ep, 0);
}
static void ntk_reap_dead_processes(void)
{
    if (kp_fd < 0 || !kp_h || ntk_attach || !ntk_callouts || !ntk_session_done || ntk_exiting || ntk_cbdepth || !ntk_is_main_thread()) {
        static int told; if (ntk_rit_dead && !told && kp_fd >= 0 && kp_h) { told = 1;
            fprintf(stderr, "[session %d] not cleaning up after dead processes here: attach=%d callouts=%d session_done=%d exiting=%d cbdepth=%d main=%d\n",
                    (int)getpid(), ntk_attach, ntk_callouts != NULL, ntk_session_done, ntk_exiting, ntk_cbdepth, ntk_is_main_thread()); }
        return;
    }
    static i64 last; i64 n = ntk_now100(); if (n - last < 5000000) return; last = n;
    struct kreg *r = &kp_h->reg;
    for (int i = 0; i < r->nproc; i++) {
        u64 ep = r->proc[i].ep; int upid = r->proc[i].upid;
        if (!ep || upid <= 0 || upid == (int)getpid() || !ntk_pid_gone(upid)) continue;
        ntk_reap_one(ep, upid);
    }
}
/* Session: the presenter died, and win32k's raw input thread with it; its globals still name that thread's THREADINFO and that process's
   device handles (ReactOS-style RawInputThreadMain only opens a device while its handle is NULL; LiberNT's input Start functions replace
   their tables). Once the reaper has run the dead threads' exit callouts (which free the old THREADINFO and its TMRF_RIT timers), clear
   them and ask for a new raw input thread, the way UserCreateSystemThread does, in this process: the ST_RIT bit goes into
   gdwPendingSystemThreads, or into this process's USER_SESSION.PendingSystemThreads (LiberNT session.h, offset 0x20). If it is not reading both devices a few seconds later, host input falls back to NtUserSendInput. */
static void ntk_rit_restart(void)
{
    static int stage; static u32 *pending; struct kreg *r = &kp_h->reg;
    if (!ntk_rit_dead || kp_fd < 0 || !kp_h || !ntk_is_main_thread() || ntk_cbdepth) return;
    i64 n = ntk_now100();
    u8 *w = NULL; for (int i = 0; i < nkmods; i++) if (!strcasecmp(kmods[i].name, "win32k.sys")) w = kmods[i].base;
    const char *why = !w ? "win32k.sys is not loaded" : NULL;
    if (!why && stage == 0) {
        int reaped = 1; for (int i = 0; i < r->nproc; i++) if (r->proc[i].ep && r->proc[i].upid == ntk_rit_dead) reaped = 0;
        if (!reaped) {
            /* its THREADINFO stays in pti_raw and its TMRF_RIT timers stay queued: replace it anyway (the old one is leaked), rather than lose raw input */
            if (n - ntk_rit_since < 100000000) return;
            fprintf(stderr, "[session %d] the old presenter %d was not cleaned up after; starting a raw input thread anyway\n", (int)getpid(), ntk_rit_dead);
        }
        {
            void MS (*enter_excl)(void) = (void *)(w + ntk_syms.enter_excl), MS (*leave)(void) = (void *)(w + ntk_syms.leave);
            enter_excl();
            if (ntk_syms.pending_sys) pending = (u32 *)(w + ntk_syms.pending_sys);
            else { u64 MS (*cur)(void) = (void *)(w + ntk_syms.cur_session); u8 *ses = (u8 *)cur(); pending = ses ? (u32 *)(ses + 0x20) /* USER_SESSION.PendingSystemThreads */ : NULL; }
            if (pending) {
                if (ntk_syms.mouse_dev) *(u64 *)(w + ntk_syms.mouse_dev) = 0;
                if (ntk_syms.kbd_dev) *(u64 *)(w + ntk_syms.kbd_dev) = 0;
                *(u64 *)(w + ntk_syms.pti_raw) = 0; *pending |= 1 /* ST_RIT */; idev_opened = 0;
            }
            leave();
            if (!pending) why = "win32k has no USER session for this process";
            else {
                ntk_spawn_thread("rit", ntk_csrss_user_thread);
                stage = 1; ntk_rit_since = n;
                fprintf(stderr, "[session %d] starting a raw input thread here\n", (int)getpid());
                return;
            }
        }
    }
    if (!why) {
        if (*(u64 *)(w + ntk_syms.pti_raw) && idev_opened == (IDEV_KBD | IDEV_MOU)) {
            fprintf(stderr, "[session %d] raw input thread running\n", (int)getpid());
            ntk_rit_dead = 0; stage = 0; return;
        }
        if (n - ntk_rit_since < 50000000) return;
        why = "the new raw input thread did not open the input devices";
    }
    if (stage == 1 && pending) __atomic_and_fetch(pending, ~1u, __ATOMIC_SEQ_CST);   /* a thread that never got there */
    idev_on = 0; ntk_rit_dead = 0; stage = 0;
    fprintf(stderr, "[session %d] %s: raw input (WM_INPUT, mouse-look) is off, host input goes through NtUserSendInput\n", (int)getpid(), why);
}
static void ntk_w32_process_exit(void)
{
    if (kp_fd < 0 || !ntk_callouts || !ntk_session_done || ntk_exiting) return;
    ntk_w32_thread_exit();
    NTSTATUS MS (*pc)(void *, u8) = ((void **)ntk_callouts)[0]; if (!pc) return;
    NTSTATUS st = pc(ntk_eprocess, 0); ntk_forget_ident((u64)ntk_eprocess, (u64)ntk_ethread); if (getenv("NT_PROCLOG")) fprintf(stderr, "[session %d] process exit callout -> %#x\n", (int)getpid(), (u32)st);
}
typedef u64 MS (*kfn16)(u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64);
#include "clipboard.inc"
static NTSTATUS ntk_syscall(u32 id, u64 *a, u64 *ret)
{
    if (!ntk_booted) ntk_boot();
    if (ntk_booted < 0 || !ntk_ssdt) return (NTSTATUS)0xC000001C;
    /* an NT user thread other than the first one makes its first win32k call: give it a win32k THREADINFO like PsW32ThreadCallout would at thread creation */
    if (ntk_callouts && ntk_tls_me && !ntk_w32_thread && !ntk_is_main_thread() && (!strcmp(ntk_tls_me->name, "user") || !strcmp(ntk_tls_me->name, "rit"))) {
        void **co = (void **)ntk_callouts; NTSTATUS MS (*tc)(void *, u32) = co[1]; if (tc) { NTSTATUS st = tc(ntk_ethread, 0); if (trace) fprintf(stderr, "[ntk] thread callout for user thread -> %#x (w32thread=%#lx)\n", (u32)st, ntk_w32_thread); }
        if (ntk_hdesk && strcmp(ntk_tls_me->name, "rit")) { u64 ok = ntk_call("NtUserSetThreadDesktop", 1, ntk_hdesk, 0, 0, 0, 0, 0); if (trace) fprintf(stderr, "[ntk] user thread attached to the desktop -> %#lx\n", ok); } }
    u32 idx = id - 0x1000; if (idx >= ntk_ssdt_limit) return (NTSTATUS)0xC000001C;
    kfn16 f = (kfn16)ntk_ssdt[idx];
    if (!ntk_app_draws && id < 8192 && sysnames[id] && (!strcmp(sysnames[id], "NtUserCreateWindowEx") || !strcmp(sysnames[id], "NtUserGetDC") ||
        !strcmp(sysnames[id], "NtUserGetDCEx") || !strcmp(sysnames[id], "NtUserGetWindowDC") || !strcmp(sysnames[id], "NtGdiOpenDCW")))
        { ntk_app_draws = 1; if (kp_fd >= 0 && kp_h) kp_h->reg.drawn = 1; }
    /* Mouse-look (see idev_relmode_update): record the app's SetCursorPos (NtUserCallTwoParam routine 0x6f TWOPARAM_ROUTINE_SETCURSORPOS)
       and ClipCursor in the cursor block. No input poll on the warp call itself: a move the raw input thread applied between the app's
       GetCursorPos and its SetCursorPos(centre) would be overwritten, losing camera motion (measured: 8 of 20 moves). The RIT is its own
       thread, so that can still happen mid-pair; in relative mode the warp therefore keeps whatever moved since the app's last GetCursorPos
       (NtUserCallOneParam routine 0x26 ONEPARAM_ROUTINE_GETCURSORPOS): SetCursorPos(x + cur - seen) (measured: 13-15 of 20 without). */
    static u32 id_2p = 1, id_1p, id_clip; static void *seen_by; static i32 seen_x, seen_y;
    if (id_2p == 1) { id_2p = 0; for (u32 i = 0x1000; i < 0x1000 + ntk_ssdt_limit && i < 8192; i++) if (sysnames[i]) {
            if (!strcmp(sysnames[i], "NtUserCallTwoParam")) id_2p = i; else if (!strcmp(sysnames[i], "NtUserCallOneParam")) id_1p = i; else if (!strcmp(sysnames[i], "NtUserClipCursor")) id_clip = i; } }
    int warp = 0, getpos = 0;
    /* The keep-motion adjustment is for centre-warp loops only (the previous SetCursorPos < 250 ms ago). A one-off warp is a restore:
       WoW's mouse-look clips and hides the cursor, reads raw input, never warps, and on button release puts the cursor back with one
       SetCursorPos(press point). Adjusted, that restore was shifted by the whole look (log: "warp 1367,859 keeps -140,-12"), leaving the
       cursor far from the still-locked host pointer, which then snapped it back on the next host move: the release "position reset". */
    if (ntk_fb && id && id == id_2p && (u32)a[2] == 0x6f) { warp = 1; u32 *cb = idev_curblk(); u32 now = idev_ms() | 1, prev = cb[8]; idev_warp_prev = prev; if (kp_fd >= 0) kp_h->reg.warp_prev = prev; cb[8] = now;
        int loop = prev && now - prev < 250;
        if (loop && seen_by && seen_by == (void *)ntk_tls_me && cb[10]) { i32 cp[2] = { seen_x, seen_y };
            if (id_1p && ((kfn16)ntk_ssdt[id_1p - 0x1000])((u64)cp, 0x26, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) && (cp[0] != seen_x || cp[1] != seen_y)) {
                if (getenv("NT_INPUTLOG")) fprintf(stderr, "[idev] warp %d,%d keeps %d,%d moved since GetCursorPos\n", (i32)a[0], (i32)a[1], cp[0] - seen_x, cp[1] - seen_y);
                a[0] = (u64)(i64)((i32)a[0] + cp[0] - seen_x); a[1] = (u64)(i64)((i32)a[1] + cp[1] - seen_y); } }
        else if (!loop && getenv("NT_INPUTLOG")) fprintf(stderr, "[idev] warp %d,%d (one-off/restore, not adjusted)\n", (i32)a[0], (i32)a[1]);
        seen_by = NULL; }
    else if (ntk_fb && id && id == id_1p && (u32)a[1] == 0x26) getpos = 1;
    else if (ntk_fb && id && id == id_clip) idev_curblk()[9] = a[0] != 0;
    if (!warp) { static i64 lastpoll; i64 n = ntk_now100(); if (n - lastpoll > 10000 && !ntk_in_timers) { lastpoll = n; ntk_timers_poll(); if (!ntk_par() && idev_enabled() && ntk_nthreads > 1 && ntk_tls_me && ntk_contended()) ntk_yield(); } }   /* app threads that never block in a kernel wait (PeekMessage loops) still need timers/input/present ticks */
    /* Like NT's system-call dispatcher: a pending user-mode GDI batch (TEB.GdiBatchCount, filled by gdi32 for PatBlt/FillRect/
       ExtTextOut and friends) is flushed through win32k's BatchFlushRoutine before the next GUI service runs. */
    int ism = ntk_is_main_thread();
    /* Host window-control events (resize/move/show/activate/close) run SetWindowPos & co., which SEND WM_SIZE/WM_WINDOWPOSCHANGED/WM_ACTIVATE
       straight into the app's WindowProc. Real Windows only delivers sent messages inside message-retrieval calls, and apps rely on it:
       Gecko calls PostMessage (nsAppShell::ScheduleNativeEventCallback) while holding its TaskController/event-queue mutex, so applying a
       host resize there re-entered Gecko on the same non-recursive lock and deadlocked the main thread for good (shrinking the window froze it,
       and WM_CLOSE could no longer be delivered). So drain only at the syscalls where Windows would dispatch sent messages. */
    static u8 *msgcall; if (!msgcall && ism && ntk_session_done) { msgcall = calloc(8192, 1); static const char *const mc[] = { "NtUserPeekMessage", "NtUserGetMessage", "NtUserRealInternalGetMessage",
            "NtUserMsgWaitForMultipleObjectsEx", "NtUserWaitMessage", "NtUserRealWaitMessageEx", "NtUserWaitForMsgAndEvent" };
        for (u32 i = 0x1000; i < 0x1000 + ntk_ssdt_limit && i < 8192; i++) if (sysnames[i]) for (unsigned j = 0; j < sizeof mc / sizeof *mc; j++) if (!strcmp(sysnames[i], mc[j])) msgcall[i] = 1; }
    if (ism && !ntk_main_depth && ntk_present_ok && ntk_session_done) { ntk_main_depth++; if (msgcall && id < 8192 && msgcall[id]) { if (nt_term_req == 1) ntk_term_close(); ntk_ctl_drain(); } if (ntk_winlist_due()) { ntk_winlist_update(); ntk_viewer_for_minimized(); } ntk_main_depth--; }
    ntk_gdi_flush();
    int o_mw = ntk_msgwait; if (ism) ntk_msgwait = msgcall && id < 8192 && msgcall[id];
    if (ism) ntk_main_depth++;
    if (wow64 && sysnames[id] && !strcmp(sysnames[id], "NtUserInitializeClientPfnArrays")) ntk_wow_pfn_init = 1;
    int clipop = ntk_clip_pre(id, a);   /* shared clipboard (clipboard.inc) */
    *ret = f(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
    if (clipop) ntk_clip_post(clipop, a, *ret);
    if (getpos && (u32)*ret && a[0]) { seen_x = ((i32 *)a[0])[0]; seen_y = ((i32 *)a[0])[1]; seen_by = ntk_tls_me; }
    if (ism) { ntk_main_depth--; ntk_msgwait = o_mw; }
    ntk_wow_pfn_init = 0;
    NTK_PUB();
    if (!ntk_session_done && getenv("NT_W32K_SESSION") && sysnames[id] && !strcmp(sysnames[id], "NtUserInitializeClientPfnArrays")) ntk_session_start();
    return 0;
}

/* The list is otherwise published only on entry to a system call, and rate-limited: an app that shows a window and at once blocks in GetMessage
   would never get it published. So also publish while the main thread idles in the message wait. */
static void ntk_winlist_idle(void)
{
    if (!ntk_present_ok || !ntk_session_done || !ntk_is_main_thread()) return;
    static i64 last; i64 n = ntk_now100(); if (n - last < 1000000) return;
    if (!ntk_winlist_due()) return;
    last = n;
    int o = ntk_msgwait; ntk_msgwait = 0; ntk_main_depth++; ntk_winlist_update(); ntk_viewer_for_minimized();
    /* Host window requests (close, resize, ...) and SIGTERM are applied only on entry to a message call, since they send messages into the app.
       An idle app makes none, so post it a WM_NULL: the wait returns and the next message call applies them. */
    u32 h = 0; if (ntk_ctl_h != ntk_ctl_t) h = (u32)ntk_ctlq[ntk_ctl_h].a;
    else if (nt_term_req == 1) { u32 *hd = (u32 *)(ntk_fb + NTK_WL_OFF); if (hd[2]) h = ((struct ntk_wle *)(hd + 4))[0].hwnd; }
    if (h) ntk_call("NtUserPostMessage", 4, h, 0 /*WM_NULL*/, 0, 0, 0, 0);
    ntk_main_depth--; ntk_msgwait = o;
}
static int ntk_is_main_thread(void) { return ntk_tls_me && !strcmp(ntk_tls_me->name, "main"); }
/* The viewer starts once the app draws (ntk_viewer_maybe).  An app whose only window starts minimized (Teams after it was minimized when last
   closed) draws nothing: the list is then also taken once a second without a viewer, and a minimized window in it starts one, which shows it
   on the host's taskbar. */
static int ntk_winlist_due(void)
{
    if (ntk_viewer_up || getenv("NT_WINLOG")) return 1;
    if (!getenv("NT_PRESENT") || ntk_attach || !ntk_fb) return 0;
    static i64 last; i64 n = ntk_now100(); if (n - last < 10000000) return 0; last = n; return 1;
}
static void ntk_viewer_for_minimized(void)
{
    if (ntk_viewer_up || !getenv("NT_PRESENT") || ntk_attach || !ntk_fb) return;
    u32 *hd = (u32 *)(ntk_fb + NTK_WL_OFF); if (hd[0] != 0x4c57544e) return;
    struct ntk_wle *w = (struct ntk_wle *)(hd + 4);
    for (u32 i = 0; i < hd[2] && i < NTK_WL_MAX; i++) if ((w[i].style & 0x20000000) && !w[i].owner) { ntk_viewer_up = 1; ntk_spawn_viewer(); return; }
}
