/* ntview-wl: native Wayland presenter for ntlayer (wl_shm + xdg-shell). Same CLI as ntview: argv = memfd W H [input-fd].
   Default: seamless mode -- every visible NT top-level window (window list published by ntlayer after the cursor block in the memfd)
   becomes its own xdg_toplevel (popups/menus reaching outside their owner become xdg_popups), cropped from the framebuffer, titled from
   the NT window; input is offset to the window position; host close/resize/maximize/focus go back as control records 16..20.
   NT_VIEW_DESKTOP=1: old single window showing the whole NT desktop.
   Build: see Makefile line in PLAN.md (wayland-scanner generates xdg-shell-*.{h,c}). Input records match ntview (type 1 move, 2 button/wheel, 3 key). */
#define _GNU_SOURCE
#include <sys/stat.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"
#include "xdg-decoration-client.h"
#include "relative-pointer-client.h"
#include "pointer-constraints-client.h"
#include <sys/mman.h>
#include <sys/prctl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <linux/futex.h>
struct ev { unsigned type; int a, b, c; };
static int ifd = -1, W, H, running = 1, configured;
static unsigned *fb, *prev;
static pid_t parent;
static struct zxdg_decoration_manager_v1 *deco;
static struct wl_compositor *comp; static struct wl_shm *shm; static struct xdg_wm_base *wm; static struct wl_seat *seat;
static struct wl_surface *surf; static struct wl_pointer *ptr; static struct wl_keyboard *kbd;
#define NBUF 3   /* one held by the compositor, one ready (mailbox), one being filled */
static struct { struct wl_buffer *b; unsigned *px; int busy; } bufs[NBUF];
static double px_, py_; static int focused;
static void send_ev(unsigned t, int a, int b, int c) { struct ev e = { t, a, b, c }; if (ifd >= 0) (void)!write(ifd, &e, sizeof e); }
/* evdev keycode -> PC set-1 scancode (+extended flag) */
static int key_scan(unsigned k, int *ext)
{
    *ext = 0;
    switch (k) { case KEY_KPENTER: *ext = 1; return 0x1c; case KEY_RIGHTCTRL: *ext = 1; return 0x1d; case KEY_KPSLASH: *ext = 1; return 0x35; case KEY_RIGHTALT: *ext = 1; return 0x38;
        case KEY_HOME: *ext = 1; return 0x47; case KEY_UP: *ext = 1; return 0x48; case KEY_PAGEUP: *ext = 1; return 0x49; case KEY_LEFT: *ext = 1; return 0x4b; case KEY_RIGHT: *ext = 1; return 0x4d;
        case KEY_END: *ext = 1; return 0x4f; case KEY_DOWN: *ext = 1; return 0x50; case KEY_PAGEDOWN: *ext = 1; return 0x51; case KEY_INSERT: *ext = 1; return 0x52; case KEY_DELETE: *ext = 1; return 0x53;
        case KEY_LEFTMETA: *ext = 1; return 0x5b; case KEY_RIGHTMETA: *ext = 1; return 0x5c; case KEY_COMPOSE: *ext = 1; return 0x5d; }
    return k >= 1 && k < 0x59 ? (int)k : 0;
}
static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t s) { xdg_wm_base_pong(w, s); }
static const struct xdg_wm_base_listener wml = { wm_ping };
static void xs_conf(void *d, struct xdg_surface *x, uint32_t s) { xdg_surface_ack_configure(x, s); configured = 1; }
static const struct xdg_surface_listener xsl = { xs_conf };
static void tl_conf(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s) {}
static void tl_close(void *d, struct xdg_toplevel *t) { running = 0; }
static const struct xdg_toplevel_listener tll = { tl_conf, tl_close };
static void b_rel(void *d, struct wl_buffer *b) { *(int *)d = 0; }
static const struct wl_buffer_listener bl = { b_rel };
/* seamless mode: pointer coordinates are surface-local; (pofx, pofy) maps them into the framebuffer. While a button is held the offset
   stays frozen, so an NT-side move/size loop does not feed back into the pointer position. */
static int seamless, pofx, pofy, btn_held; static uint32_t press_serial;
static void sm_pointer_enter(struct wl_surface *f);
/* Mouse-look (ours; the policy is Wine winewayland's: pointer locked + relative motion while the app hides and warps/clips the cursor).
   A Wayland client cannot warp the host pointer, so with absolute positions every SetCursorPos(centre) of a camera loop was undone by the
   next host move and the camera spun. ntlayer publishes "relative mode" in cursor-block word 10 (inputdev.inc idev_relmode_update); then
   the pointer is locked on the surface it is over and zwp_relative_pointer_v1 deltas (unaccelerated: win32k applies the Windows mouse
   acceleration) go out as type-4 records. Word 10 back to 0 unlocks; the host pointer is still where the look started. */
static struct zwp_relative_pointer_manager_v1 *relmgr; static struct zwp_pointer_constraints_v1 *pcons;
static struct zwp_relative_pointer_v1 *relp; static struct zwp_locked_pointer_v1 *lockp; static int locked; static double rel_fx, rel_fy;
static void lp_locked(void *d, struct zwp_locked_pointer_v1 *l) { locked = 1; rel_fx = rel_fy = 0; }
static void lp_unlocked(void *d, struct zwp_locked_pointer_v1 *l) { locked = 0; }
static const struct zwp_locked_pointer_v1_listener lpl = { lp_locked, lp_unlocked };
static void rp_motion(void *d, struct zwp_relative_pointer_v1 *r, uint32_t hi, uint32_t lo, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t udx, wl_fixed_t udy)
{
    if (!locked) return;
    rel_fx += wl_fixed_to_double(udx); rel_fy += wl_fixed_to_double(udy); int ix = (int)rel_fx, iy = (int)rel_fy;
    if (ix || iy) { rel_fx -= ix; rel_fy -= iy; send_ev(4, ix, iy, 0); }
}
static const struct zwp_relative_pointer_v1_listener rpl = { rp_motion };
static struct wl_surface *psurf;
static void relmode_tick(volatile unsigned *cur)
{
    int want = cur && cur[0] == 0x5543544e && cur[10] == 1;
    if (want && !lockp && relmgr && pcons && ptr && psurf) {
        if (!relp) { relp = zwp_relative_pointer_manager_v1_get_relative_pointer(relmgr, ptr); zwp_relative_pointer_v1_add_listener(relp, &rpl, NULL); }
        lockp = zwp_pointer_constraints_v1_lock_pointer(pcons, psurf, ptr, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT); zwp_locked_pointer_v1_add_listener(lockp, &lpl, NULL);
    } else if (!want && lockp) { zwp_locked_pointer_v1_destroy(lockp); lockp = NULL; locked = 0; }
}
static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *f, wl_fixed_t x, wl_fixed_t y) { wl_pointer_set_cursor(p, s, NULL, 0, 0); psurf = f; if (seamless && !btn_held) sm_pointer_enter(f); px_ = wl_fixed_to_double(x); py_ = wl_fixed_to_double(y); send_ev(1, pofx + (int)px_, pofy + (int)py_, 0); }
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *f) { if (psurf == f) psurf = NULL; }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { px_ = wl_fixed_to_double(x); py_ = wl_fixed_to_double(y); if (!locked) send_ev(1, pofx + (int)px_, pofy + (int)py_, 0); }
static void p_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st)
{
    int dn = st == WL_POINTER_BUTTON_STATE_PRESSED;
    if (seamless) { if (dn) { if (!btn_held && psurf) sm_pointer_enter(psurf); btn_held |= 1 << (b & 7); press_serial = s; } else { btn_held &= ~(1 << (b & 7)); } }
    if (!locked) send_ev(1, pofx + (int)px_, pofy + (int)py_, 0);
    if (b == BTN_LEFT) send_ev(2, dn ? 0x2 : 0x4, 0, 0); else if (b == BTN_MIDDLE) send_ev(2, dn ? 0x20 : 0x40, 0, 0); else if (b == BTN_RIGHT) send_ev(2, dn ? 0x8 : 0x10, 0, 0);
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v)
{ if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) { double dv = wl_fixed_to_double(v); if (dv) send_ev(2, 0x800, 0, dv < 0 ? 120 : -120); } }
static void p_noop() {}
static const struct wl_pointer_listener pl = { p_enter, p_leave, p_motion, p_button, p_axis, p_noop, p_noop, p_noop, p_noop, p_noop, p_noop };
static void k_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t sz) { close(fd); }
static void sm_kbd_enter(struct wl_surface *f);
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) { focused = 1; if (seamless) sm_kbd_enter(sf); }
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf)
{   /* release nothing tracked: modifiers could stick, so send key-ups for common modifiers */
    focused = 0; static const int mods[] = { 0x2a, 0x36, 0x1d, 0x38 }; for (int i = 0; i < 4; i++) send_ev(3, mods[i], 2, 0); send_ev(3, 0x1d, 3, 0); send_ev(3, 0x38, 3, 0); }
static void k_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t key, uint32_t st)
{ int ext, sc = key_scan(key, &ext); if (sc) send_ev(3, sc, (ext ? 1 : 0) | (st == WL_KEYBOARD_KEY_STATE_RELEASED ? 2 : 0), 0); }
static const struct wl_keyboard_listener kl = { k_keymap, k_enter, k_leave, k_key, p_noop, p_noop };
static void s_caps(void *d, struct wl_seat *s, uint32_t c)
{
    if ((c & WL_SEAT_CAPABILITY_POINTER) && !ptr) { ptr = wl_seat_get_pointer(s); wl_pointer_add_listener(ptr, &pl, NULL); }
    if ((c & WL_SEAT_CAPABILITY_KEYBOARD) && !kbd) { kbd = wl_seat_get_keyboard(s); wl_keyboard_add_listener(kbd, &kl, NULL); }
}
static const struct wl_seat_listener sl = { s_caps, p_noop };
static void reg(void *d, struct wl_registry *r, uint32_t id, const char *i, uint32_t v)
{
    if (!strcmp(i, "wl_compositor")) comp = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(i, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(i, "xdg_wm_base")) { wm = wl_registry_bind(r, id, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(wm, &wml, NULL); }
    else if (!strcmp(i, "zxdg_decoration_manager_v1")) deco = wl_registry_bind(r, id, &zxdg_decoration_manager_v1_interface, 1);
    else if (!strcmp(i, "zwp_relative_pointer_manager_v1")) relmgr = wl_registry_bind(r, id, &zwp_relative_pointer_manager_v1_interface, 1);
    else if (!strcmp(i, "zwp_pointer_constraints_v1")) pcons = wl_registry_bind(r, id, &zwp_pointer_constraints_v1_interface, 1);
    else if (!strcmp(i, "wl_seat")) { seat = wl_registry_bind(r, id, &wl_seat_interface, 5); wl_seat_add_listener(seat, &sl, NULL); }
}
static const struct wl_registry_listener rl = { reg, p_noop };
/* ---- frame pacing + tear-free copy (desktop mode) ----
   ntlayer copies each finished frame to scan-out inside a seqlock (cursor-block word [14]: odd while it writes) and FUTEX_WAKEs that word
   after every frame, cursor change and relative-mode change. A waiter thread sleeps on it and pokes an eventfd, so the main loop sleeps in
   poll() on {wayland fd, eventfd} with no polling. Commits are paced by wl_surface_frame: one commit per compositor refresh, each one the
   latest whole frame, copied straight from the memfd into a free wl_shm buffer (copy, then recheck [14]; retry if a write overlapped). */
#define FB_SEQ 14
static volatile unsigned *wcur; static int evfd = -1;
static void *waiter(void *a)
{
    unsigned ls = ~0u, lc = ~0u, lr = ~0u;
    for (;;) {
        unsigned s = __atomic_load_n(&wcur[FB_SEQ], __ATOMIC_ACQUIRE), c = wcur[1], r = wcur[10];
        if ((!(s & 1) && s != ls) || c != lc || r != lr) { if (!(s & 1)) ls = s; lc = c; lr = r; uint64_t one = 1; (void)!write(evfd, &one, 8); }
        struct timespec to = { 0, 50000000 };   /* safety only: ntlayer wakes us */
        syscall(SYS_futex, &wcur[FB_SEQ], FUTEX_WAIT, s, &to, NULL, 0);
    }
    return a;
}
static unsigned long st_retry, st_giveup;
/* seqlock copy of n pixels; 1 = whole frame (seq *gen), 0 = writer kept overlapping (retry on the next wake) */
static int fb_snap(unsigned *d, const unsigned *f, size_t n, volatile unsigned *cur, unsigned *gen)
{
    if (!cur) { memcpy(d, f, n * 4); *gen = 0; return 1; }
    for (int k = 0; k < 16; k++) {
        unsigned s1 = __atomic_load_n(&cur[FB_SEQ], __ATOMIC_ACQUIRE);
        if (s1 & 1) { st_retry++; struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL); continue; }
        memcpy(d, f, n * 4);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&cur[FB_SEQ], __ATOMIC_RELAXED) == s1) { *gen = s1; return 1; }
        st_retry++;
    }
    st_giveup++; return 0;
}
static int fcb_pending; static double fcb_t, st_cbt;   /* st_cbt: when the last frame callback arrived (NT_VIEWSTATS latency) */
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void fcb_done(void *d, struct wl_callback *cb, uint32_t t) { wl_callback_destroy(cb); fcb_pending = 0; st_cbt = now_s(); }
static const struct wl_callback_listener fcbl = { fcb_done };
/* NT_VIEWSTATS=1: every 2 s, commits/s, how many carried a new frame, publishes/s (seq [14] advance / 2) and how many were never shown,
   viewer wakeups/s, frame-callback -> commit latency, copy time per commit, commit interval mean/stddev/max, seqlock retries */
static int vstats; static double st_t0, st_last, st_sum, st_sq, st_max, st_lat, st_latmax, st_work; static unsigned long st_n, st_ni, st_new, st_skip, st_nlat, st_wake;
static unsigned st_seq0;
static void stats_commit(int newframe, unsigned gdelta, double work)
{
    if (!vstats) return;
    double t = now_s(); if (!st_t0) { st_t0 = t; st_seq0 = wcur ? wcur[FB_SEQ] : 0; }
    if (st_last) { double dt = (t - st_last) * 1000; st_ni++; st_sum += dt; st_sq += dt * dt; if (dt > st_max) st_max = dt; }
    if (st_cbt) { double l = (t - st_cbt) * 1000; st_lat += l; st_nlat++; if (l > st_latmax) st_latmax = l; st_cbt = 0; }
    st_last = t; st_n++; st_new += newframe; st_work += work; if (newframe && gdelta > 2) st_skip += gdelta / 2 - 1;
    if (t - st_t0 >= 2) {
        double m = st_ni ? st_sum / st_ni : 0, v = st_ni ? st_sq / st_ni - m * m : 0, sd = 0; if (v > 0) { sd = v; for (int i = 0; i < 30; i++) sd = 0.5 * (sd + v / sd); }
        unsigned sq = wcur ? wcur[FB_SEQ] : 0; double dt = t - st_t0;
        fprintf(stderr, "[ntview-wl] %.1f commits/s (%.1f new frames/s, %.1f publishes/s, %lu publishes skipped) wakeups %.1f/s; cb->commit %.2f ms max %.2f; copy %.2f ms/commit;"
                " interval mean %.2f ms sd %.2f max %.2f; seq retries %lu giveups %lu\n",
                st_n / dt, st_new / dt, (sq - st_seq0) / 2 / dt, st_skip, st_wake / dt, st_nlat ? st_lat / st_nlat : 0, st_latmax, st_n ? st_work / st_n * 1000 : 0,
                m, sd, st_max, st_retry, st_giveup);
        st_t0 = t; st_seq0 = sq; st_n = st_ni = st_new = st_skip = st_nlat = st_wake = 0; st_sum = st_sq = st_max = st_lat = st_latmax = st_work = 0; st_retry = st_giveup = 0; st_last = t;
    }
}
/* Mailbox (desktop mode): each new frame / cursor change is copied at once into a free buffer, which becomes the "ready" one (replacing an
   older ready one); the frame callback only attaches and commits it. Copying after the callback instead (Session 8k) left ~1 ms (desktop)
   to ~5 ms (seamless) between callback and commit, which missed the compositor's next refresh about half the time (65-85 commits/s at
   1080p on a 144 Hz output, while tests/wlpace commits 165/s there). */
static int dk_ready = -1, dk_rfull, dk_rx, dk_ry, dk_rw, dk_rh; static unsigned dk_rgen, dk_cgen;   /* ready buffer + its damage, gens */
static int dk_ox, dk_oy, dk_ow, dk_oh;                                                            /* cursor rect in the last commit */
static int dk_commit(void)
{
    if (dk_ready < 0 || (fcb_pending && now_s() - fcb_t < 0.25)) return 0;
    int i = dk_ready; dk_ready = -1; bufs[i].busy = 1;
    wl_surface_attach(surf, bufs[i].b, 0, 0);
    if (dk_rfull) wl_surface_damage_buffer(surf, 0, 0, INT32_MAX, INT32_MAX);
    else { if (dk_ow) wl_surface_damage_buffer(surf, dk_ox, dk_oy, dk_ow, dk_oh); if (dk_rw) wl_surface_damage_buffer(surf, dk_rx, dk_ry, dk_rw, dk_rh); }
    dk_ox = dk_rx; dk_oy = dk_ry; dk_ow = dk_rw; dk_oh = dk_rh;
    struct wl_callback *cb = wl_surface_frame(surf); wl_callback_add_listener(cb, &fcbl, NULL); fcb_pending = 1; fcb_t = now_s();
    wl_surface_commit(surf);
    stats_commit(dk_rfull, dk_rgen - dk_cgen, 0); if (dk_rfull) dk_cgen = dk_rgen; dk_rfull = 0;
    return 1;
}
static int desktop_main(int fd)
{
    struct stat st; size_t fbsz = (size_t)W * H * 4, cursz = 64 + 64 * 64 * 4; int hascur = fstat(fd, &st) == 0 && (size_t)st.st_size >= fbsz + cursz;
    fb = mmap(NULL, fbsz + (hascur ? cursz : 0), PROT_READ, MAP_SHARED, fd, 0); if (fb == MAP_FAILED) { perror("ntview-wl mmap"); return 1; }
    volatile unsigned *cur = hascur ? (volatile unsigned *)((char *)fb + fbsz) : NULL;
    vstats = getenv("NT_VIEWSTATS") && *getenv("NT_VIEWSTATS") != '0';
    struct wl_display *dp = wl_display_connect(NULL); if (!dp) { fprintf(stderr, "ntview-wl: no wayland display\n"); return 1; }
    wl_registry_add_listener(wl_display_get_registry(dp), &rl, NULL); wl_display_roundtrip(dp);
    if (!comp || !shm || !wm) { fprintf(stderr, "ntview-wl: missing globals\n"); return 1; }
    size_t sz = (size_t)W * H * 4; int pf = memfd_create("ntview-pool", 0); ftruncate(pf, sz * NBUF);
    unsigned *pool_px = mmap(NULL, sz * NBUF, PROT_READ | PROT_WRITE, MAP_SHARED, pf, 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, pf, sz * NBUF);
    for (int i = 0; i < NBUF; i++) { bufs[i].px = pool_px + (size_t)i * W * H; bufs[i].b = wl_shm_pool_create_buffer(pool, i * sz, W, H, W * 4, WL_SHM_FORMAT_XRGB8888); wl_buffer_add_listener(bufs[i].b, &bl, &bufs[i].busy); }
    surf = wl_compositor_create_surface(comp);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, surf); xdg_surface_add_listener(xs, &xsl, NULL);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs); xdg_toplevel_add_listener(tl, &tll, NULL);
    xdg_toplevel_set_title(tl, "LiberNT on Linux (ntlayer)"); xdg_toplevel_set_app_id(tl, "ntlayer");
    xdg_toplevel_set_min_size(tl, W, H); xdg_toplevel_set_max_size(tl, W, H);
    wl_surface_commit(surf);
    evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cur) { pthread_t th; wcur = cur; pthread_create(&th, NULL, waiter, NULL); }
    int CW = W, CH = H; int first = 1; unsigned cser = 0, gen = 0;
    while (running) {
        while (wl_display_prepare_read(dp) != 0) wl_display_dispatch_pending(dp);
        wl_display_flush(dp);
        struct pollfd pfd[2] = { { wl_display_get_fd(dp), POLLIN, 0 }, { evfd, POLLIN, 0 } };
        /* sleep until the compositor (input, frame callback, buffer release) or ntlayer (new frame, cursor) wakes us; 100 ms is a safety net
           for getppid (no cursor block: old 8 ms poll, nothing would wake us) */
        if (poll(pfd, 2, cur ? 100 : 8) > 0 && (pfd[0].revents & POLLIN)) wl_display_read_events(dp); else wl_display_cancel_read(dp);
        if (pfd[1].revents & POLLIN) { uint64_t v; (void)!read(evfd, &v, 8); st_wake++; }
        if (wl_display_dispatch_pending(dp) < 0) { fprintf(stderr, "ntview-wl: wayland connection error %d\n", wl_display_get_error(dp)); break; }
        if (getppid() != parent) break;
        relmode_tick(cur);
        if (!configured) continue;
        if (dk_commit()) wl_display_flush(dp);   /* a callback just landed: show the ready frame before doing any copying */
        { unsigned mw = cur && cur[0] == 0x5543544e ? cur[11] : 0, mh = mw ? cur[12] : 0;
          if (mw >= 64 && mh >= 64 && mw <= (unsigned)W && mh <= (unsigned)H && ((int)mw != CW || (int)mh != CH)) {   /* display mode switch: window follows the mode */
            CW = (int)mw; CH = (int)mh; sz = (size_t)CW * CH * 4;
            for (int k = 0; k < NBUF; k++) { wl_buffer_destroy(bufs[k].b); bufs[k].busy = 0; bufs[k].px = pool_px + (size_t)k * W * H; bufs[k].b = wl_shm_pool_create_buffer(pool, (size_t)k * W * H * 4, CW, CH, CW * 4, WL_SHM_FORMAT_XRGB8888); wl_buffer_add_listener(bufs[k].b, &bl, &bufs[k].busy); }
            xdg_toplevel_set_min_size(tl, CW, CH); xdg_toplevel_set_max_size(tl, CW, CH); first = 1; cser = ~0u; dk_ready = -1; dk_ox = dk_oy = dk_ow = dk_oh = 0; } }
        unsigned sq = cur ? __atomic_load_n(&cur[FB_SEQ], __ATOMIC_ACQUIRE) : 0;
        /* no seqlock word (old ntlayer, or NT_SHADOW_STRIPES): the publish generation [7] says "may have changed" */
        unsigned g = sq ? sq : cur ? __atomic_load_n(&cur[7], __ATOMIC_ACQUIRE) : 1;
        int newframe = first || !cur || (sq ? !(sq & 1) && sq != gen : g != gen);
        unsigned ns = cur && cur[0] == 0x5543544e ? __atomic_load_n(&cur[1], __ATOMIC_ACQUIRE) : 0;
        int cmoved = ns != cser;
        /* no seqlock (no cursor block): nothing wakes us, so only fill when the next commit is due, as the old 8 ms poll did */
        if ((!newframe && !cmoved) || (!cur && fcb_pending && now_s() - fcb_t < 0.25)) continue;
        int i = -1; for (int k = 0; k < NBUF; k++) if (!bufs[k].busy && k != dk_ready) { i = k; break; }
        if (i < 0) continue;   /* a release event wakes us */
        unsigned *d = bufs[i].px, got; double w0 = vstats ? now_s() : 0;
        /* the free buffer holds an older frame, so it is always refilled whole (one memcpy, no diff); damage stays coarse */
        if (!fb_snap(d, fb, (size_t)CW * CH, sq ? cur : NULL, &got)) continue;   /* writer kept overlapping: its seq_end wakes us */
        if (sq) gen = got; else gen = g;
        int nx = 0, ny = 0, nw = 0, nh = 0;
        if (ns && cur[2]) {
            nx = (int)cur[3]; ny = (int)cur[4]; nw = cur[5] > 64 ? 64 : cur[5]; nh = cur[6] > 64 ? 64 : cur[6];
            const volatile unsigned *cp = cur + 16;
            for (int cy = 0; cy < nh; cy++) { int yy = ny + cy; if (yy < 0 || yy >= CH) continue;
                for (int cx = 0; cx < nw; cx++) { int xx = nx + cx; if (xx < 0 || xx >= CW) continue;
                    unsigned s = cp[cy * 64 + cx], a = s >> 24; if (!a) continue; unsigned *o = d + (size_t)yy * CW + xx;
                    if (a == 255) *o = s; else { unsigned b = *o, r = (((s >> 16) & 255) * a + ((b >> 16) & 255) * (255 - a)) / 255, g = (((s >> 8) & 255) * a + ((b >> 8) & 255) * (255 - a)) / 255, bl = ((s & 255) * a + (b & 255) * (255 - a)) / 255; *o = r << 16 | g << 8 | bl; } } }
        }
        cser = ns; dk_ready = i; dk_rfull |= newframe; dk_rgen = got; dk_rx = nx; dk_ry = ny; dk_rw = nw; dk_rh = nh; first = 0;
        if (vstats) st_work += now_s() - w0;
        dk_commit();
    }
    kill(parent, SIGTERM);
    return 0;
}

/* ------------------------------------------------------------------ seamless mode ------------------------------------------------------------------ */
struct wle { unsigned hwnd; int x, y, w, h; unsigned style, exstyle, owner, pad[4]; char title[128]; };
#define WL_MAX 32
struct win {
    unsigned hwnd; int used, popup, configured, cx, cy, cw, ch;        /* crop rect (clipped to the framebuffer) */
    int nx, ny;                                                        /* raw NT origin */
    struct wl_surface *s; struct xdg_surface *xs; struct xdg_toplevel *tl; struct xdg_popup *pp; struct zxdg_toplevel_decoration_v1 *dec;
    struct wl_shm_pool *pool; int pfd; unsigned *px; size_t psz; int bw, bh; struct { struct wl_buffer *b; int busy; } buf[NBUF];
    int dirty, ocx, ocy, ocw, och, cur_drawn; int pend_w, pend_h; long last_req; int req_w, req_h, maxed, req_max, ntmax; char title[128]; struct win *parent;
    struct wl_callback *fcb; double fcb_t;                             /* frame callback of the last commit (pacing) */
    int rdy, rfull, ry0, ry1, rc[4], kc[4];                            /* mailbox: ready buffer, its damage since the last commit (full or
                                                                          window rows ry0..ry1), its cursor rect, cursor rect last committed */
};
static struct win wins[WL_MAX]; static struct wle wl[WL_MAX]; static int nwl;
static volatile unsigned *wlh; static const unsigned *fbp; static unsigned *snap;
static struct win *win_by_surf(struct wl_surface *f) { for (int i = 0; i < WL_MAX; i++) if (wins[i].used && wins[i].s == f) return &wins[i]; return NULL; }
static struct win *win_by_hwnd(unsigned h) { for (int i = 0; i < WL_MAX; i++) if (wins[i].used && wins[i].hwnd == h) return &wins[i]; return NULL; }
static void sm_pointer_enter(struct wl_surface *f) { struct win *w = win_by_surf(f); if (w) { pofx = w->cx; pofy = w->cy; } }
static void sm_kbd_enter(struct wl_surface *f) { struct win *w = win_by_surf(f); if (w && !w->popup) send_ev(20, (int)w->hwnd, 0, 0); }
static void sxs_conf(void *d, struct xdg_surface *x, uint32_t s) { struct win *w = d; xdg_surface_ack_configure(x, s); w->configured = 1; w->dirty = 1; }
static const struct xdg_surface_listener sxsl = { sxs_conf };
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }
/* host size changes arrive as a flood while dragging; keep only the latest and send it at most every 120 ms, once NT caught up */
static void flush_resize(void)
{
    long t = now_ms();
    for (int i = 0; i < WL_MAX; i++) { struct win *w = &wins[i];
        if (!w->used || w->pend_w <= 0 || t - w->last_req < 120) continue;
        if (w->pend_w == w->cw && w->pend_h == w->ch) { w->pend_w = 0; continue; }
        w->req_w = w->pend_w; w->req_h = w->pend_h; w->pend_w = 0; w->last_req = t; send_ev(21, (int)w->hwnd, w->req_w, w->req_h); }
}
static void stl_conf(void *d, struct xdg_toplevel *t, int32_t cw, int32_t ch, struct wl_array *st)
{
    struct win *w = d; int mx = 0; uint32_t *p; wl_array_for_each(p, st) if (*p == XDG_TOPLEVEL_STATE_MAXIMIZED || *p == XDG_TOPLEVEL_STATE_FULLSCREEN) mx = 1;
    w->maxed = mx;   /* maximize = fit NT client to the host content size (never the 4K NT screen) */
    if (cw > 0 && ch > 0 && (cw != w->cw || ch != w->ch) && (cw != w->req_w || ch != w->req_h)) { w->pend_w = cw; w->pend_h = ch; }
}
static void stl_close(void *d, struct xdg_toplevel *t) { struct win *w = d; send_ev(18, (int)w->hwnd, 0, 0); }
static const struct xdg_toplevel_listener stll = { stl_conf, stl_close };
static void spp_conf(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h) {}
static void spp_done(void *d, struct xdg_popup *p) {}
static const struct xdg_popup_listener sppl = { spp_conf, spp_done };
static void win_free_bufs(struct win *w)
{
    for (int i = 0; i < NBUF; i++) if (w->buf[i].b) { wl_buffer_destroy(w->buf[i].b); w->buf[i].b = NULL; w->buf[i].busy = 0; }
    w->rdy = -1;
    if (w->pool) { wl_shm_pool_destroy(w->pool); w->pool = NULL; } if (w->px) { munmap(w->px, w->psz); w->px = NULL; } if (w->pfd >= 0) { close(w->pfd); w->pfd = -1; }
}
static void win_destroy(struct win *w)
{
    win_free_bufs(w);
    if (w->dec) zxdg_toplevel_decoration_v1_destroy(w->dec); if (w->pp) xdg_popup_destroy(w->pp); if (w->tl) xdg_toplevel_destroy(w->tl);
    if (w->fcb) wl_callback_destroy(w->fcb);
    if (w->xs) xdg_surface_destroy(w->xs); if (w->s) wl_surface_destroy(w->s);
    if (psurf == w->s) psurf = NULL;
    memset(w, 0, sizeof *w); w->pfd = -1;
}
static void win_bufs(struct win *w)
{
    if (w->px && w->bw == w->cw && w->bh == w->ch) return;
    win_free_bufs(w); w->bw = w->cw; w->bh = w->ch; size_t one = (size_t)w->bw * w->bh * 4; w->psz = one * NBUF;
    w->pfd = memfd_create("ntview-win", 0); ftruncate(w->pfd, w->psz); w->px = mmap(NULL, w->psz, PROT_READ | PROT_WRITE, MAP_SHARED, w->pfd, 0);
    w->pool = wl_shm_create_pool(shm, w->pfd, w->psz);
    for (int i = 0; i < NBUF; i++) { w->buf[i].b = wl_shm_pool_create_buffer(w->pool, i * one, w->bw, w->bh, w->bw * 4, WL_SHM_FORMAT_XRGB8888); wl_buffer_add_listener(w->buf[i].b, &bl, &w->buf[i].busy); }
    w->dirty = 1;
}
static int is_toplevel(const struct wle *e) { return (e->style & 0xC00000) == 0xC00000 || (!(e->style & 0x80000000u) && !e->owner && !(e->exstyle & 0x80)); }
static int inside(const struct wle *a, const struct win *p) { return a->x >= p->nx && a->y >= p->ny && a->x + a->w <= p->nx + p->cw + (p->cx - p->nx) && a->y + a->h <= p->ny + p->ch + (p->cy - p->ny); }
static void clip(const struct wle *e, int *x, int *y, int *w, int *h)
{ int x0 = e->x < 0 ? 0 : e->x, y0 = e->y < 0 ? 0 : e->y, x1 = e->x + e->w > W ? W : e->x + e->w, y1 = e->y + e->h > H ? H : e->y + e->h; *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0; }
/* toplevels show only the NT client area (pad[] = client rect in screen coords): the host decoration replaces the NT caption and frame */
static void clipc(const struct wle *e, int *x, int *y, int *w, int *h)
{ struct wle c = *e; if ((int)e->pad[2] > 0 && (int)e->pad[3] > 0) { c.x = (int)e->pad[0]; c.y = (int)e->pad[1]; c.w = (int)e->pad[2]; c.h = (int)e->pad[3]; } clip(&c, x, y, w, h); }
static void host_title(const char *t, char *o, size_t n)
{
    static const char *suf[] = { " \xe2\x80\x94 Mozilla Firefox", " - Mozilla Firefox", " \xe2\x80\x93 Mozilla Firefox" };
    snprintf(o, n, "%s", t[0] ? t : "ntlayer"); size_t l = strlen(o);
    for (int i = 0; i < 3; i++) { size_t k = strlen(suf[i]); if (l > k && !strcmp(o + l - k, suf[i])) { o[l - k] = 0; break; } }
}
static int read_winlist(void)
{
    static unsigned lastseq = ~0u; unsigned s1 = __atomic_load_n(&wlh[1], __ATOMIC_ACQUIRE);
    if (wlh[0] != 0x4c57544e || (s1 & 1) || s1 == lastseq) return 0;
    struct wle tmp[WL_MAX]; unsigned n = wlh[2]; if (n > WL_MAX) n = WL_MAX; memcpy(tmp, (const void *)(wlh + 4), sizeof tmp);
    if (__atomic_load_n(&wlh[1], __ATOMIC_ACQUIRE) != s1) return 0;
    lastseq = s1; memcpy(wl, tmp, sizeof tmp); nwl = (int)n; for (int i = 0; i < nwl; i++) wl[i].title[127] = 0; return 1;
}
static struct win *win_new(unsigned h) { for (int i = 0; i < WL_MAX; i++) if (!wins[i].used) { struct win *w = &wins[i]; memset(w, 0, sizeof *w); w->pfd = -1; w->rdy = -1; w->ry0 = 1 << 30; w->ry1 = -1; w->used = 1; w->hwnd = h; return w; } return NULL; }
/* reconcile host surfaces with the NT window list */
static void sync_windows(void)
{
    static int had_windows; static unsigned popsig;
    /* toplevels first (create/update), then popups (all recreated whenever the popup set or geometry changes) */
    int keep[WL_MAX] = { 0 };
    for (int i = 0; i < nwl; i++) {
        struct wle *e = &wl[i]; int cx, cy, cw, ch; clipc(e, &cx, &cy, &cw, &ch); if (cw < 2 || ch < 2) continue;
        int top = is_toplevel(e); if (!top) { int anytop = 0; for (int j = 0; j < nwl; j++) if (is_toplevel(&wl[j])) anytop = 1; if (anytop) continue; }
        struct win *w = win_by_hwnd(e->hwnd);
        if (w && w->popup) { win_destroy(w); w = NULL; }
        if (!w) {
            w = win_new(e->hwnd); if (!w) continue;
            w->s = wl_compositor_create_surface(comp); w->xs = xdg_wm_base_get_xdg_surface(wm, w->s); xdg_surface_add_listener(w->xs, &sxsl, w);
            w->tl = xdg_surface_get_toplevel(w->xs); xdg_toplevel_add_listener(w->tl, &stll, w); xdg_toplevel_set_app_id(w->tl, "ntlayer");
            if (deco) { w->dec = zxdg_decoration_manager_v1_get_toplevel_decoration(deco, w->tl); zxdg_toplevel_decoration_v1_set_mode(w->dec, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE); }
            xdg_toplevel_set_max_size(w->tl, W, H); w->title[0] = 1;
            wl_surface_commit(w->s);
        }
        if (strcmp(w->title, e->title)) { snprintf(w->title, sizeof w->title, "%s", e->title); char ht[128]; host_title(e->title, ht, sizeof ht); xdg_toplevel_set_title(w->tl, ht); }
        if (cw != w->cw || ch != w->ch || cx != w->cx || cy != w->cy) w->dirty = 1;
        /* NT moved the window while the user holds the left button on it: that is a caption drag; end NT's move loop and let the host move it */
        if ((btn_held & 1 << (BTN_LEFT & 7)) && psurf == w->s && cw == w->cw && ch == w->ch && (e->x != w->nx || e->y != w->ny) && w->configured && seat) {
            send_ev(2, 0x4, 0, 0); btn_held = 0; xdg_toplevel_move(w->tl, seat, press_serial); }
        w->cx = cx; w->cy = cy; w->cw = cw; w->ch = ch; w->nx = e->x; w->ny = e->y;
        int mx = (e->style & 0x01000000) != 0;   /* follow NT's maximize state only when it changes on the NT side */
        if (mx != w->ntmax) { w->ntmax = mx; w->req_max = mx; if (mx != w->maxed) { if (mx) xdg_toplevel_set_maximized(w->tl); else xdg_toplevel_unset_maximized(w->tl); } }
        if (psurf == w->s && !btn_held) { pofx = cx; pofy = cy; }
        keep[w - wins] = 1;
    }
    /* popups: owned/tool/popup windows that stick out of their parent's crop */
    unsigned sig = 2166136261u; struct { int i; struct win *p; } pl_[WL_MAX]; int npl = 0;
    for (int i = nwl - 1; i >= 0; i--) {                                   /* bottom-up, so later popups stack above */
        struct wle *e = &wl[i]; if (is_toplevel(e)) continue; int cx, cy, cw, ch; clip(e, &cx, &cy, &cw, &ch); if (cw < 2 || ch < 2) continue;
        struct win *p = win_by_hwnd(e->owner); if (!p || p->popup || !keep[p - wins]) { p = NULL; for (int j = 0; j < nwl && !p; j++) if (is_toplevel(&wl[j])) { struct win *q = win_by_hwnd(wl[j].hwnd); if (q && keep[q - wins]) p = q; } }
        if (!p) continue;                                                  /* no toplevel at all: shown as a toplevel above */
        if (cx >= p->cx && cy >= p->cy && cx + cw <= p->cx + p->cw && cy + ch <= p->cy + p->ch) continue;   /* already visible in the owner's crop */
        pl_[npl].i = i; pl_[npl].p = p; npl++;
        unsigned v[6] = { e->hwnd, (unsigned)cx, (unsigned)cy, (unsigned)cw, (unsigned)ch, (unsigned)(p - wins) }; for (int k = 0; k < 6; k++) sig = (sig ^ v[k]) * 16777619u;
    }
    for (int i = 0; i < WL_MAX; i++) if (wins[i].used && wins[i].popup && sig != popsig) win_destroy(&wins[i]);   /* (reverse order not needed without grabs) */
    if (sig != popsig) for (int k = 0; k < npl; k++) {
        struct wle *e = &wl[pl_[k].i]; struct win *p = pl_[k].p; if (!p->configured) { sig = 0; continue; }
        int cx, cy, cw, ch; clip(e, &cx, &cy, &cw, &ch);
        struct win *w = win_new(e->hwnd); if (!w) break; w->popup = 1; w->parent = p; w->cx = cx; w->cy = cy; w->cw = cw; w->ch = ch; w->nx = e->x; w->ny = e->y;
        w->s = wl_compositor_create_surface(comp); w->xs = xdg_wm_base_get_xdg_surface(wm, w->s); xdg_surface_add_listener(w->xs, &sxsl, w);
        struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm); xdg_positioner_set_size(pos, cw, ch);
        xdg_positioner_set_anchor_rect(pos, cx - p->cx, cy - p->cy, 1, 1); xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT); xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        w->pp = xdg_surface_get_popup(w->xs, p->xs, pos); xdg_positioner_destroy(pos); xdg_popup_add_listener(w->pp, &sppl, w);
        wl_surface_commit(w->s);
    }
    if (sig != popsig) popsig = sig;
    for (int i = 0; i < WL_MAX; i++) if (wins[i].used && wins[i].popup) keep[i] = 1;
    for (int i = 0; i < WL_MAX; i++) if (wins[i].used && wins[i].popup && (!wins[i].parent || !keep[wins[i].parent - wins])) { win_destroy(&wins[i]); }
    for (int i = 0; i < WL_MAX; i++) if (wins[i].used && !wins[i].popup && !keep[i]) {
        for (int j = 0; j < WL_MAX; j++) if (wins[j].used && wins[j].popup && wins[j].parent == &wins[i]) win_destroy(&wins[j]);
        win_destroy(&wins[i]); popsig = 0; }
    int any = 0; for (int i = 0; i < WL_MAX; i++) if (wins[i].used) any = 1; if (any) had_windows = 1;
}
static void blend_cursor(unsigned *d, int bw, int bh, int ox, int oy, volatile unsigned *cur, int nx, int ny, int nw, int nh)
{
    const volatile unsigned *cp = cur + 16;
    for (int cy = 0; cy < nh; cy++) { int yy = ny + cy - oy; if (yy < 0 || yy >= bh) continue;
        for (int cx = 0; cx < nw; cx++) { int xx = nx + cx - ox; if (xx < 0 || xx >= bw) continue;
            unsigned s = cp[cy * 64 + cx], a = s >> 24; if (!a) continue; unsigned *o = d + (size_t)yy * bw + xx;
            if (a == 255) *o = s; else { unsigned b = *o, r = (((s >> 16) & 255) * a + ((b >> 16) & 255) * (255 - a)) / 255, g = (((s >> 8) & 255) * a + ((b >> 8) & 255) * (255 - a)) / 255, bl2 = ((s & 255) * a + (b & 255) * (255 - a)) / 255; *o = r << 16 | g << 8 | bl2; } } }
}
static void sfcb_done(void *d, struct wl_callback *cb, uint32_t t) { struct win *w = d; wl_callback_destroy(cb); if (w->fcb == cb) w->fcb = NULL; st_cbt = now_s(); }
static const struct wl_callback_listener sfcbl = { sfcb_done };
/* mailbox, as in desktop mode: every pass diffs and fills a free buffer at once (it becomes the window's ready buffer, replacing an older
   ready one); a window waiting for its last commit's frame callback only defers the commit, which then is just attach + damage + commit.
   Hidden surfaces may never get a callback: 250 ms. */
static int win_waiting(struct win *w) { return w->fcb && now_s() - w->fcb_t < 0.25; }
static int rect_in(const int *r, const struct win *w) { return r[2] && r[0] < w->cx + w->cw && r[0] + r[2] > w->cx && r[1] < w->cy + w->ch && r[1] + r[3] > w->cy; }
static int win_commit_ready(void)
{
    int n = 0, nnew = 0;
    for (int i = 0; i < WL_MAX; i++) { struct win *w = &wins[i];
        if (!w->used || !w->configured || w->rdy < 0 || win_waiting(w)) continue;
        int b = w->rdy; w->rdy = -1; w->buf[b].busy = 1; wl_surface_attach(w->s, w->buf[b].b, 0, 0);
        if (w->rfull) wl_surface_damage_buffer(w->s, 0, 0, w->bw, w->bh);
        else {   /* relative to the last committed buffer: rows changed since, the cursor where it was shown and where it is now */
            if (w->ry1 >= w->ry0) wl_surface_damage_buffer(w->s, 0, w->ry0, w->bw, w->ry1 - w->ry0 + 1);
            if (rect_in(w->kc, w)) wl_surface_damage_buffer(w->s, w->kc[0] - w->cx, w->kc[1] - w->cy, w->kc[2], w->kc[3]);
            if (rect_in(w->rc, w)) wl_surface_damage_buffer(w->s, w->rc[0] - w->cx, w->rc[1] - w->cy, w->rc[2], w->rc[3]);
        }
        nnew += w->rfull || w->ry1 >= w->ry0; memcpy(w->kc, w->rc, sizeof w->kc); w->rfull = 0; w->ry0 = 1 << 30; w->ry1 = -1;
        if (w->fcb) wl_callback_destroy(w->fcb);
        w->fcb = wl_surface_frame(w->s); wl_callback_add_listener(w->fcb, &sfcbl, w); w->fcb_t = now_s();
        wl_surface_commit(w->s); n++;
    }
    if (n) stats_commit(nnew > 0, 0, 0);
    return n;
}
static int seamless_main(int fd, volatile unsigned *cur, volatile unsigned *wlhdr, struct wl_display *dp)
{
    wlh = wlhdr; seamless = 1; fbp = fb;
    for (int i = 0; i < WL_MAX; i++) wins[i].pfd = -1;
    unsigned cser = 0, last_pg = 0; int lcx = 0, lcy = 0, lcw = 0, lch = 0, first = 1, ever = 0, quiet_ticks = 0; double idle_t = 0;
    vstats = getenv("NT_VIEWSTATS") && *getenv("NT_VIEWSTATS") != '0';
    evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cur) { pthread_t th; wcur = cur; pthread_create(&th, NULL, waiter, NULL); }
    while (running) {
        while (wl_display_prepare_read(dp) != 0) wl_display_dispatch_pending(dp);
        wl_display_flush(dp);
        /* a new frame / cursor change (eventfd from the waiter) or a frame callback / input (wayland fd) wakes us at once; the 8 ms tick
           stays for window-list changes and the resize debounce */
        struct pollfd pfd[2] = { { wl_display_get_fd(dp), POLLIN, 0 }, { evfd, POLLIN, 0 } };
        if (poll(pfd, 2, 8) > 0 && (pfd[0].revents & POLLIN)) wl_display_read_events(dp); else wl_display_cancel_read(dp);
        if (pfd[1].revents & POLLIN) { uint64_t v; (void)!read(evfd, &v, 8); st_wake++; }
        if (wl_display_dispatch_pending(dp) < 0) { fprintf(stderr, "ntview-wl: wayland connection error %d\n", wl_display_get_error(dp)); break; }
        if (win_commit_ready()) wl_display_flush(dp);   /* a callback just landed: show the ready buffers before any diffing or copying */
        flush_resize(); double w0 = vstats ? now_s() : 0;
        if (getppid() != parent) break;
        relmode_tick(cur);
        if (read_winlist()) sync_windows();
        int any = 0; for (int i = 0; i < WL_MAX; i++) if (wins[i].used) any = 1;
        if (any) ever = 1, idle_t = 0; else if (ever) { if (!idle_t) idle_t = now_s(); else if (now_s() - idle_t > 30) break; }   /* all NT windows gone for 30 s */
        /* changed rows inside each shown window's crop since the last pass. Only the window rects are compared/copied (the NT screen is
           large, e.g. 3840x2160, and mostly empty desktop): all bands are found first, then copied into prev, so overlapping windows all
           see a change. A window that is (re)configured, moved or resized (dirty) re-copies its whole rect, since prev is stale outside
           the rects scanned so far. */
        /* ntlayer bumps the publish generation (cursor header word [7]) after anything that may have written the frame; unchanged means
           nothing to diff (a full pass still runs every ~100 ms as a safety net). Read before scanning, so a write during the pass shows up
           as a new generation on the next tick. */
        unsigned pg = cur ? __atomic_load_n(&cur[7], __ATOMIC_ACQUIRE) : 0; int scan = first || !cur || pg != last_pg || ++quiet_ticks >= 12;
        int wy0[WL_MAX], wy1[WL_MAX], want[WL_MAX], nwant = 0;
        /* seqlock (word [14], odd while ntlayer copies a frame to scan-out): the rects to diff are first snapshotted out of the memfd with
           the same copy/recheck as desktop mode (a plain row copy is short enough to fit between two 175 Hz frame writes; the diff below is
           not), then diffed and copied from the snapshot. A writer that keeps overlapping: show nothing now, its seq_end wakes us again. */
        for (int i = 0; i < WL_MAX; i++) { struct win *w = &wins[i]; want[i] = w->used && w->configured && w->cw > 0 && w->ch > 0 && (first || w->dirty || scan); nwant += want[i]; }
        const unsigned *src = fbp;
        if (nwant && cur && __atomic_load_n(&cur[FB_SEQ], __ATOMIC_ACQUIRE)) {
            if (!snap) snap = malloc((size_t)W * H * 4);
            int ok = 0;
            for (int k = 0; k < 16 && !ok; k++) {
                unsigned s1 = __atomic_load_n(&cur[FB_SEQ], __ATOMIC_ACQUIRE);
                if (s1 & 1) { st_retry++; struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL); continue; }
                for (int i = 0; i < WL_MAX; i++) if (want[i]) { struct win *w = &wins[i];
                    for (int y = w->cy; y < w->cy + w->ch; y++) memcpy(snap + (size_t)y * W + w->cx, fbp + (size_t)y * W + w->cx, (size_t)w->cw * 4); }
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&cur[FB_SEQ], __ATOMIC_RELAXED) == s1) ok = 1; else st_retry++;
            }
            if (!ok) { st_giveup++; continue; }   /* last_pg untouched: this generation is diffed on the next pass */
            src = snap;
        }
        if (scan) last_pg = pg, quiet_ticks = 0;
        for (int i = 0; i < WL_MAX; i++) {
            struct win *w = &wins[i]; wy0[i] = H; wy1[i] = -1; if (!w->used || !w->configured || w->cw <= 0 || w->ch <= 0) continue;
            if (first || w->dirty) { wy0[i] = w->cy; wy1[i] = w->cy + w->ch - 1; continue; }
            if (!scan) continue;
            const unsigned *p = prev + (size_t)w->cy * W + w->cx, *f = src + (size_t)w->cy * W + w->cx; size_t n = (size_t)w->cw * 4;
            int a = 0, b = w->ch - 1;
            while (a <= b && !memcmp(p + (size_t)a * W, f + (size_t)a * W, n)) a++;
            if (a > b) continue;
            while (b > a && !memcmp(p + (size_t)b * W, f + (size_t)b * W, n)) b--;
            wy0[i] = w->cy + a; wy1[i] = w->cy + b;
        }
        for (int i = 0; i < WL_MAX; i++) if (wy1[i] >= 0) { struct win *w = &wins[i];
            for (int y = wy0[i]; y <= wy1[i]; y++) memcpy(prev + (size_t)y * W + w->cx, src + (size_t)y * W + w->cx, (size_t)w->cw * 4); }
        first = 0;
        unsigned ns = cur && cur[0] == 0x5543544e ? __atomic_load_n(&cur[1], __ATOMIC_ACQUIRE) : 0;
        int ncx = 0, ncy = 0, ncw = 0, nch = 0; if (ns && cur[2]) { ncx = (int)cur[3]; ncy = (int)cur[4]; ncw = cur[5] > 64 ? 64 : cur[5]; nch = cur[6] > 64 ? 64 : cur[6]; }
        int cmoved = ns != cser || ncx != lcx || ncy != lcy;
        int nfill = 0;
        for (int i = 0; i < WL_MAX; i++) {
            struct win *w = &wins[i]; if (!w->used || !w->configured) continue;
            int y0 = wy0[i], y1 = wy1[i], band = y1 >= 0;
            int cin = cmoved && ((lcw && lcx < w->cx + w->cw && lcx + lcw > w->cx && lcy < w->cy + w->ch && lcy + lch > w->cy) || (ncw && ncx < w->cx + w->cw && ncx + ncw > w->cx && ncy < w->cy + w->ch && ncy + nch > w->cy));
            if (!band && !cin && !w->dirty) continue;
            win_bufs(w);
            int b = -1; for (int k = 0; k < NBUF; k++) if (!w->buf[k].busy && k != w->rdy) { b = k; break; }
            if (b < 0) { w->dirty = 1; continue; }   /* rare (the compositor holds two): redraw it whole on a later pass */
            unsigned *d = w->px + (size_t)b * w->bw * w->bh;
            for (int y = 0; y < w->ch; y++) memcpy(d + (size_t)y * w->bw, prev + (size_t)(w->cy + y) * W + w->cx, (size_t)w->cw * 4);
            if (ncw) blend_cursor(d, w->bw, w->bh, w->cx, w->cy, cur, ncx, ncy, ncw, nch);
            w->rdy = b; w->rfull |= w->dirty; w->dirty = 0;
            if (band) { int a0 = y0 < w->cy ? 0 : y0 - w->cy, a1 = (y1 >= w->cy + w->ch ? w->ch - 1 : y1 - w->cy); if (a0 < w->ry0) w->ry0 = a0; if (a1 > w->ry1) w->ry1 = a1; }
            w->rc[0] = ncx; w->rc[1] = ncy; w->rc[2] = ncw; w->rc[3] = nch; nfill++;
        }
        if (vstats && nfill) st_work += now_s() - w0;
        win_commit_ready();
        cser = ns; lcx = ncx; lcy = ncy; lcw = ncw; lch = nch;
    }
    kill(parent, SIGTERM);
    return 0;
}
int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    int fd = atoi(argv[1]); W = atoi(argv[2]); H = atoi(argv[3]); if (argc > 4) ifd = atoi(argv[4]);
    parent = getppid(); prctl(PR_SET_PDEATHSIG, SIGTERM); if (getppid() != parent) return 0;
    struct stat st; size_t fbsz = (size_t)W * H * 4, cursz = 64 + 64 * 64 * 4, wlsz = 16 + WL_MAX * sizeof(struct wle);
    int hascur = fstat(fd, &st) == 0 && (size_t)st.st_size >= fbsz + cursz, haswl = hascur && (size_t)st.st_size >= fbsz + cursz + wlsz;
    const char *dm = getenv("NT_VIEW_DESKTOP"); if (dm && *dm && *dm != '0') haswl = 0;
    if (!haswl) return desktop_main(fd);
    fb = mmap(NULL, fbsz + cursz + wlsz, PROT_READ, MAP_SHARED, fd, 0); if (fb == MAP_FAILED) { perror("ntview-wl mmap"); return 1; }
    prev = calloc((size_t)W * H, 4);
    struct wl_display *dp = wl_display_connect(NULL); if (!dp) { fprintf(stderr, "ntview-wl: no wayland display\n"); return 1; }
    wl_registry_add_listener(wl_display_get_registry(dp), &rl, NULL); wl_display_roundtrip(dp);
    if (!comp || !shm || !wm) { fprintf(stderr, "ntview-wl: missing globals\n"); return 1; }
    return seamless_main(fd, (volatile unsigned *)((char *)fb + fbsz), (volatile unsigned *)((char *)fb + fbsz + cursz), dp);
}
