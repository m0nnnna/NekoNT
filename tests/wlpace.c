/* wlpace: compositor ceiling for wl_shm frame pacing (ours, test tool). Opens one xdg_toplevel of WxH, pre-fills NB shm buffers with
   alternating colours and commits the next free one the moment each wl_surface_frame callback lands (no copy on the critical path), full
   damage, for SECS seconds; prints commits/s and commit->callback mean/max. What ntview-wl can reach at that size is bounded by this.
   Build: gcc -O2 -w -o tests/wlpace tests/wlpace.c xdg-shell-code.c -lwayland-client     Run: tests/wlpace [W H NB SECS [DAMAGE_ROWS]] */
#define _GNU_SOURCE
#include <wayland-client.h>
#include "../xdg-shell-client.h"
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <poll.h>
static struct wl_compositor *comp; static struct wl_shm *shm; static struct xdg_wm_base *wm; static int configured, pending, busy[8];
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void ping(void *d, struct xdg_wm_base *w, uint32_t s) { xdg_wm_base_pong(w, s); }
static const struct xdg_wm_base_listener wml = { ping };
static void xconf(void *d, struct xdg_surface *x, uint32_t s) { xdg_surface_ack_configure(x, s); configured = 1; }
static const struct xdg_surface_listener xsl = { xconf };
static void tconf(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s) {}
static void tclose(void *d, struct xdg_toplevel *t) {}
static const struct xdg_toplevel_listener tll = { tconf, tclose };
static void rel(void *d, struct wl_buffer *b) { *(int *)d = 0; }
static const struct wl_buffer_listener bl = { rel };
static double t_commit, lat, latmax; static long ncb;
static void done(void *d, struct wl_callback *cb, uint32_t t) { wl_callback_destroy(cb); pending = 0; double l = (now_s() - t_commit) * 1000; lat += l; ncb++; if (l > latmax) latmax = l; }
static const struct wl_callback_listener cbl = { done };
static void reg(void *d, struct wl_registry *r, uint32_t id, const char *i, uint32_t v)
{
    if (!strcmp(i, "wl_compositor")) comp = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(i, "wl_shm")) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (!strcmp(i, "xdg_wm_base")) { wm = wl_registry_bind(r, id, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(wm, &wml, NULL); }
}
static const struct wl_registry_listener rl = { reg };
static void wait_ev(struct wl_display *dp)   /* dispatch with a 100 ms cap: a hidden window gets no callbacks, so never hang */
{
    while (wl_display_prepare_read(dp) != 0) wl_display_dispatch_pending(dp);
    wl_display_flush(dp); struct pollfd p = { wl_display_get_fd(dp), POLLIN, 0 };
    if (poll(&p, 1, 100) > 0) wl_display_read_events(dp); else wl_display_cancel_read(dp);
    wl_display_dispatch_pending(dp);
}
int main(int c, char **v)
{
    int W = c > 2 ? atoi(v[1]) : 1920, H = c > 2 ? atoi(v[2]) : 1080, NB = c > 3 ? atoi(v[3]) : 2; double secs = c > 4 ? atof(v[4]) : 5; int DH = c > 5 ? atoi(v[5]) : 0; if (DH <= 0 || DH > H) DH = H; if (NB < 1 || NB > 8) NB = 2;
    struct wl_display *dp = wl_display_connect(NULL); if (!dp) return 1;
    wl_registry_add_listener(wl_display_get_registry(dp), &rl, NULL); wl_display_roundtrip(dp);
    size_t sz = (size_t)W * H * 4; int fd = memfd_create("wlpace", 0); ftruncate(fd, sz * NB);
    unsigned *px = mmap(NULL, sz * NB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, sz * NB);
    struct wl_buffer *b[8];
    for (int i = 0; i < NB; i++) { for (size_t k = 0; k < (size_t)W * H; k++) px[i * (size_t)W * H + k] = i & 1 ? 0x2040c0 : 0xc04020;
        b[i] = wl_shm_pool_create_buffer(pool, i * sz, W, H, W * 4, WL_SHM_FORMAT_XRGB8888); wl_buffer_add_listener(b[i], &bl, &busy[i]); }
    struct wl_surface *s = wl_compositor_create_surface(comp); struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, s); xdg_surface_add_listener(xs, &xsl, NULL);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs); xdg_toplevel_add_listener(tl, &tll, NULL); xdg_toplevel_set_title(tl, "wlpace"); wl_surface_commit(s);
    for (double tc = now_s(); !configured && now_s() - tc < 3; ) wait_ev(dp);
    double t0 = now_s(); long n = 0, nobuf = 0; int k = 0;
    while (now_s() - t0 < secs) {
        if (!pending) {
            int i = -1; for (int j = 0; j < NB; j++) { int q = (k + j) % NB; if (!busy[q]) { i = q; break; } }
            if (i < 0) { nobuf++; wait_ev(dp); continue; }
            busy[i] = 1; k = i + 1; wl_surface_attach(s, b[i], 0, 0); wl_surface_damage_buffer(s, 0, 0, W, DH);
            struct wl_callback *cb = wl_surface_frame(s); wl_callback_add_listener(cb, &cbl, NULL); pending = 1; t_commit = now_s(); wl_surface_commit(s); n++;
        }
        wait_ev(dp);
    }
    double dt = now_s() - t0;
    printf("wlpace %dx%d %d buffers, %d damage rows: %.1f commits/s, commit->callback mean %.2f ms max %.2f, no free buffer %ld\n", W, H, NB, DH, n / dt, ncb ? lat / ncb : 0, latmax, nobuf);
    return 0;
}
