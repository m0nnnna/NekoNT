/* inputdev.inc - virtual input class devices for win32k's raw input thread.
   win32k opens \Device\KeyboardClass0 and \Device\PointerClass0, issues IOCTL_*_QUERY_ATTRIBUTES etc. and keeps one asynchronous
   ZwReadFile pending per device, waiting on FILE_OBJECT.Event (offset 0x98). The host side (ntview / NT_INJECT_TEST) delivers 16-byte
   events {type,a,b,c}; they are queued here as KEYBOARD_INPUT_DATA (12 bytes) / MOUSE_INPUT_DATA (24 bytes) and completed into the pending read.
   type 1 absolute move (a=x,b=y fb pixels) 2 button/wheel (a=MOUSEEVENTF_*, c=data) 3 key (a=scancode,b=KEYEVENTF_ UP=2/EXT=1)
   4 relative move (a=dx,b=dy; what games/RawInput want)                                                                              */
struct ntin { u32 type; i32 a, b, c; };
#define IDEV_KBD 1
#define IDEV_MOU 2
#define IDEV_Q 512
static int idev_on = -1;                       /* raw input thread mode (default on; NT_LEGACY_INPUT=1 -> old SendInput injection) */
static int idev_opened;                        /* IDEV_KBD|IDEV_MOU once opened; ntk_rit_restart clears it */
static int idev_w = 1024, idev_h = 768;          /* set from the NT screen size by ntk_screen_cfg (ntk.inc) */
static u8 idev_kq[IDEV_Q][12], idev_mq[IDEV_Q][24]; static int idev_kh, idev_kt, idev_mh, idev_mt;
struct idev_pend { int active; u8 *buf; u32 len; u64 *iosb; u8 *evt; };
static struct idev_pend idev_pend[3];
/* Seamless (per-window) viewer control records, type >= 16: queued here and executed on the app's main thread from ntk_syscall
   (they call NtUserSetWindowPos & co., which need the window's own thread). 16 move(a=hwnd,b=x,c=y) 17 resize(a=hwnd,b=w,c=h)
   18 close(a=hwnd) 19 maximize(a=hwnd,b=1 max / 0 restore) 20 activate(a=hwnd) */
static struct ntin ntk_ctlq[64]; static int ntk_ctl_h, ntk_ctl_t;
static void ntk_ctl_push(struct ntin *e) { int n = (ntk_ctl_t + 1) % 64; if (n == ntk_ctl_h) return; ntk_ctlq[ntk_ctl_t] = *e; ntk_ctl_t = n; }
static int idev_enabled(void) { if (idev_on < 0) idev_on = getenv("NT_LEGACY_INPUT") == NULL; return idev_on; }
static int idev_kind_of(struct handle *h) { if (!h || h->type != H_FILE) return 0; if (!strcasecmp(h->path, "\\Device\\KeyboardClass0")) return IDEV_KBD; if (!strcasecmp(h->path, "\\Device\\PointerClass0")) return IDEV_MOU; return 0; }
static int idev_open(const char *n, u64 *ph, u64 iosb)
{
    int k = !strcasecmp(n, "\\Device\\KeyboardClass0") ? IDEV_KBD : !strcasecmp(n, "\\Device\\PointerClass0") ? IDEV_MOU : 0;
    if (!k || !idev_enabled()) return 0;
    int i = h_alloc(H_FILE); htab[i].fd = open("/dev/null", O_RDWR); snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
    u8 *fo = calloc(1, 0x100); *(u32 *)fo = 0x4B46494C; *(int *)(fo + 8) = dup(htab[i].fd);
    fo[0x98] = 0; fo[0x9a] = 6;                 /* FILE_OBJECT.Event: notification event, unsignalled */
    htab[i].base = fo; *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; }
    idev_opened |= k; if (trace) fprintf(stderr, "[idev] opened %s\n", n);
    return 1;
}
static void lp_tick(void); static void lp_rit(int kind);
static void idev_complete(int kind, struct idev_pend *p)
{
    lp_rit(kind);
    u32 n = 0;
    if (kind == IDEV_KBD) { while (idev_kh != idev_kt && n + 12 <= p->len) { memcpy(p->buf + n, idev_kq[idev_kh], 12); idev_kh = (idev_kh + 1) % IDEV_Q; n += 12; } }
    else { while (idev_mh != idev_mt && n + 24 <= p->len) { memcpy(p->buf + n, idev_mq[idev_mh], 24); idev_mh = (idev_mh + 1) % IDEV_Q; n += 24; } }
    if (getenv("NT_INPUTLOG")) fprintf(stderr, "[idev] completed %s read: %u bytes\n", kind == IDEV_KBD ? "keyboard" : "pointer", n);
    if (p->iosb) { p->iosb[0] = 0; p->iosb[1] = n; }
    *(u32 *)(p->evt + 4) = 1; ntk_kick(p->evt + 4); p->active = 0;
}
static int idev_have(int kind) { return kind == IDEV_KBD ? idev_kh != idev_kt : idev_mh != idev_mt; }
/* A full ring is never wrapped: tail catching up with head would make the queue look empty and silently drop all 512 records (a
   mouse-look "position reset" when the raw input thread lags behind a 1000 Hz mouse). The record is dropped instead. */
static int idev_drops;
static void idev_push(int kind, const u8 *rec)
{
    int *t = kind == IDEV_KBD ? &idev_kt : &idev_mt, h = kind == IDEV_KBD ? idev_kh : idev_mh, n = (*t + 1) % IDEV_Q;
    if (n == h) { if (!(idev_drops++ & 255) && getenv("NT_INPUTLOG")) fprintf(stderr, "[idev] %s queue full, record dropped (%d)\n", kind == IDEV_KBD ? "keyboard" : "pointer", idev_drops); return; }
    if (kind == IDEV_KBD) memcpy(idev_kq[*t], rec, 12); else memcpy(idev_mq[*t], rec, 24);
    *t = n;
}
/* One relative move. win32k (LiberNT mouse.c IntApplyMouseAcceleration, MouseSpeed 1 / MouseThreshold1 6 by default) doubles each
   record whose |dx| or |dy| exceeds 6, per record and per axis. Host deltas of a 1000 Hz mouse sit right around that, and how many
   of them land in one record depends on timing, so mouse-look speed and direction jumped from record to record (Windows' own curve is
   smooth; Wine/Proton apply none). So moves are split into records of at most NT_RELSPLIT (default 6; 0 = off) per axis, and a new
   move is first merged into the last still-unread pure-move record while that stays within the limit (fewer records for the RIT).
   With the ring nearly full the chunks get larger (acceleration may apply) rather than motion being lost. */
static void idev_rel_move(int dx, int dy)
{
    static int lim = -1; if (lim < 0) { const char *s = getenv("NT_RELSPLIT"); lim = s ? atoi(s) : 6; if (lim < 0) lim = 0; }
    if (!dx && !dy) return;
    u8 *last = idev_mh != idev_mt ? idev_mq[(idev_mt + IDEV_Q - 1) % IDEV_Q] : NULL;
    if (last && (*(u16 *)(last + 2) || *(u16 *)(last + 4))) last = NULL;          /* absolute move or button record: leave it alone */
    int fr = (idev_mh - idev_mt - 1 + 2 * IDEV_Q) % IDEV_Q;
    if (last) { i32 *lx = (i32 *)(last + 12), *ly = (i32 *)(last + 16);
        if (!lim || !fr || (abs(*lx + dx) <= lim && abs(*ly + dy) <= lim)) { *lx += dx; *ly += dy; return; } }
    if (!fr) { idev_push(IDEV_MOU, (u8[24]){0}); return; }                       /* full, last record not mergeable: counted as a drop */
    int n = 1; if (lim) { int m = abs(dx) > abs(dy) ? abs(dx) : abs(dy); n = (m + lim - 1) / lim; if (n < 1) n = 1; }
    if (n > fr) n = fr;
    for (int i = 0; i < n; i++) { u8 r[24]; memset(r, 0, sizeof r);
        *(i32 *)(r + 12) = (int)((long)dx * (i + 1) / n - (long)dx * i / n); *(i32 *)(r + 16) = (int)((long)dy * (i + 1) / n - (long)dy * i / n);
        idev_push(IDEV_MOU, r); }
}
/* Mouse-look / relative mode (ours; the policy is Wine winewayland's: while the app keeps the cursor hidden and warps or clips it, the
   host pointer is locked and only relative motion reaches the app). Without it the host pointer, which Wayland cannot warp, keeps sending
   absolute positions, so each SetCursorPos(centre) is undone by the next host move and the camera sees (host - centre) every frame: it spins.
   Cursor block words (layout in ntk.inc): [2] guest pointer enabled, [8] ms of the app's last SetCursorPos (|1; 0 never), [9] ClipCursor
   active, [10] relative mode, published for ntview-wl (it then locks the host pointer and sends type 4). While relative, an absolute host
   move (type 1: an unlocked viewer, ntview X11, NT_INJECT_*) is turned into the delta from the previous host position.
   NT_RELMOUSE=0 disables. */
static u32 *idev_curblk(void); static u32 ntk_shared_warp_prev(void); static void ntk_view_wake(void); static void ntk_input_lost(void);
static int idev_btns, idev_rel, idev_ax = -1, idev_ay;
static u32 idev_warp_prev;   /* ms|1 of the SetCursorPos before the latest one (ntk.inc): two within 250 ms = a centre-warp loop */
static u32 idev_rel_off_ms;  /* when relative mode last went off (|1) */
static u32 idev_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (u32)((u64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000); }
static void idev_relmode_update(void)
{
    { u32 sw = ntk_shared_warp_prev(); if (sw) idev_warp_prev = sw; }   /* warps may come from another process of the session */
    static int off = -1; if (off < 0) { const char *s = getenv("NT_RELMOUSE"); off = s && *s == '0'; }
    u32 *c = idev_curblk(); if (off || !c || c[0] != 0x5543544e) { idev_rel = 0; return; }
    u32 w = c[8], age = w ? idev_ms() - w : 0xffffffffu;
    /* enter: hidden and clipped, or hidden and warping in a loop (two SetCursorPos within 250 ms); stay while a button is held
       (mouse-look holding still warps nothing) or warps go on. A single warp is not enough: WoW ends a mouse-look by restoring the
       cursor (one SetCursorPos while still hidden, clip already released), which used to flap relative mode back ON for a few ms
       and move the restored cursor by the deltas that arrived meanwhile. */
    int loop = age < 250 && idev_warp_prev && w - idev_warp_prev < 250;
    int rel = !c[2] && (c[9] || loop || (idev_rel && (idev_btns || (age < 2000 && idev_warp_prev && w - idev_warp_prev < 2000))));
    if (rel != idev_rel && getenv("NT_INPUTLOG")) fprintf(stderr, "[idev] relative mode %s (hidden=%d warp_age=%u clip=%u btns=%#x)\n", rel ? "ON" : "off", !c[2], age, c[9], idev_btns);
    if (idev_rel && !rel) idev_rel_off_ms = idev_ms() | 1;
    idev_rel = rel; if (c[10] != (u32)rel) { c[10] = rel; ntk_view_wake(); }
}
/* translate one host event into class-driver records */
static void idev_feed(struct ntin *e)
{
    u8 r[24]; memset(r, 0, sizeof r);
    if (e->type >= 16) { ntk_ctl_push(e); return; }
    if (e->type == 3) { *(u16 *)(r + 2) = (u16)e->a; *(u16 *)(r + 4) = (e->b & 2 ? 1 : 0) | (e->b & 1 ? 2 : 0); idev_push(IDEV_KBD, r); return; }
    idev_relmode_update();
    /* With a button held, host moves also go out as relative records (split <= 6 per axis, so win32k applies no acceleration and the
       cursor still follows the host 1:1). Between a click and the app hiding/clipping the cursor (a few ms, before relative mode is
       ON) the absolute records otherwise reached raw input as MOUSE_MOVE_ABSOLUTE, which a physical mouse never sends and a camera that
       reads lLastX as a delta turns into a jerk on press. The release resyncs: the next host move is absolute again. NT_BTNREL=0 off. */
    static int btnrel = -1; if (btnrel < 0) { const char *s = getenv("NT_BTNREL"); btnrel = !(s && *s == '0'); }
    if (e->type == 1) { int dx = e->a - idev_ax, dy = e->b - idev_ay, rel = (idev_rel || (btnrel && idev_btns)) && idev_ax >= 0; idev_ax = e->a; idev_ay = e->b;
        if (rel) { idev_rel_move(dx, dy); return; }
        *(u16 *)(r + 2) = 1 /*MOUSE_MOVE_ABSOLUTE*/; *(i32 *)(r + 12) = e->a * 65535 / (idev_w - 1); *(i32 *)(r + 16) = e->b * 65535 / (idev_h - 1); idev_push(IDEV_MOU, r); return; }
    /* Deltas that trail the end of a look (the viewer unlocks on its next tick): the host pointer is still locked where the look began,
       so they would only push the cursor away from the app's restore point and be snapped back by the next absolute move. Dropped
       when no button is held and relative mode went off within the last second; while a button is held they are kept (blip). */
    if (e->type == 4) { if (!idev_rel && !idev_btns && idev_rel_off_ms && idev_ms() - idev_rel_off_ms < 1000) return; idev_rel_move(e->a, e->b); return; }
    if (e->type == 2) {
        u32 b = (u32)e->a; idev_btns |= (b & 0x2 ? 1 : 0) | (b & 0x8 ? 2 : 0) | (b & 0x20 ? 4 : 0); idev_btns &= ~((b & 0x4 ? 1 : 0) | (b & 0x10 ? 2 : 0) | (b & 0x40 ? 4 : 0));
        static const struct { u32 ev, bf; } mp[] = { {0x2, 0x1}, {0x4, 0x2}, {0x8, 0x4}, {0x10, 0x8}, {0x20, 0x10}, {0x40, 0x20}, {0x800, 0x400}, {0x1000, 0x800} };
        u16 bf = 0, bd = 0; u32 a = (u32)e->a;
        for (unsigned i = 0; i < sizeof mp / sizeof *mp; i++) if (a & mp[i].ev) bf |= mp[i].bf;
        if (a & 0x80) { bf |= e->c == 2 ? 0x100 : 0x40; } if (a & 0x100) { bf |= e->c == 2 ? 0x200 : 0x80; }
        if (a & (0x800 | 0x1000)) bd = (u16)e->c;
        *(u16 *)(r + 4) = bf; *(u16 *)(r + 6) = bd; idev_push(IDEV_MOU, r);
    }
}
static void idev_poll(int input_fd)
{
    if (!idev_enabled()) return;
    lp_tick();
    static i64 t0; static int stage;
    if (getenv("NT_INJECT_TEST")) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); i64 n = (i64)ts.tv_sec * 10000000 + ts.tv_nsec / 100; if (!t0) t0 = n; i64 dt = n - t0;
        struct ntin seq[] = { {1, 300, 250, 0}, {2, 0x2, 0, 0}, {2, 0x4, 0, 0}, {3, 0x1e, 0, 0}, {3, 0x1e, 0x2, 0}, {1, 700, 500, 0}, {4, 5, -3, 0} };
        static const i64 at[] = { 30000000, 31000000, 32000000, 33000000, 34000000, 35000000, 36000000 };
        while (stage < 7 && dt > at[stage]) idev_feed(&seq[stage++]); }
    /* NT_INJECT_KEYS="23,12,..." taps these scancodes (hex; 0xNN with high bit-free, "+38" holds, "-38" releases) from 6 s on, one every 80 ms */
    { static const char *kl; static int ki; static i64 kt; if (!kl) { kl = getenv("NT_INJECT_KEYS"); if (!kl) kl = ""; }
      if (*kl && ki >= 0) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); i64 n = ((i64)ts.tv_sec * 10000000 + ts.tv_nsec / 100); if (!t0) t0 = n;
        if (n - t0 > 60000000 && n - kt > 800000) { kt = n; const char *p = kl + ki; char mode = 0; if (*p == 'M' || *p == 'L' || *p == 'R') {   /* M<x>:<y> absolute mouse move, L left click, R right click (tokens separated by commas) */
            if (*p == 'M') { int x = (int)strtol(p + 1, (char **)&p, 10); int y = 0; if (*p == ':') y = (int)strtol(p + 1, (char **)&p, 10); struct ntin e = { 1, x, y, 0 }; idev_feed(&e); }
            else { int left = *p == 'L'; p++; struct ntin d = { 2, left ? 0x2 : 0x8, 0, 0 }, u = { 2, left ? 0x4 : 0x10, 0, 0 }; idev_feed(&d); idev_feed(&u); }
            if (*p == ',') p++; ki = (int)(p - kl); kt = n - 400000; }
        else if (*p == 'w') { kt = n + 20000000; ki = (int)(p + 1 - kl); if (kl[ki] == ',') ki++; return_after_wait: ; } else {
            if (*p == '+' || *p == '-') mode = *p++; if (*p == 'E') p++, mode |= 0x40;   /* E prefix = extended key */
            if (!*p) ki = -1; else { int sc = (int)strtol(p, (char **)&p, 16), ext = (mode & 0x40) ? 1 : 0; if (*p == ',') p++;
                if (mode != '-') { struct ntin e = { 3, sc, ext, 0 }; idev_feed(&e); } if (mode == 0 || (mode & 0x3f) == '-') { struct ntin e = { 3, sc, ext | 2, 0 }; idev_feed(&e); }
                ki = (int)(p - kl); } } } } }
    idev_relmode_update();
    if (input_fd >= 0) { struct ntin e; ssize_t r; while ((r = read(input_fd, &e, sizeof e)) == sizeof e) { if (getenv("NT_INPUTLOG")) fprintf(stderr, "[idev] host event type=%u a=%d b=%d c=%d\n", e.type, e.a, e.b, e.c); idev_feed(&e); }
        if (!r || (r < 0 && errno != EAGAIN && errno != EINTR)) ntk_input_lost(); }
    for (int k = IDEV_KBD; k <= IDEV_MOU; k++) if (idev_pend[k].active && idev_have(k)) idev_complete(k, &idev_pend[k]);
}
/* NtReadFile on an input device: returns 0 if not ours, else the NTSTATUS in *st */
static int idev_read(struct handle *h, u64 iosb, u8 *buf, u32 len, NTSTATUS *st)
{
    int k = idev_kind_of(h); if (!k) return 0;
    struct idev_pend *p = &idev_pend[k]; p->buf = buf; p->len = len; p->iosb = (u64 *)iosb; p->evt = h->base + 0x98;
    *(u32 *)(p->evt + 4) = 0;
    if (idev_have(k)) { idev_complete(k, p); *st = ST_OK; return 1; }
    p->active = 1; *st = 0x103; return 1;       /* STATUS_PENDING; completed from idev_poll */
}
static int idev_ioctl(struct handle *h, u32 code, u8 *out, u32 outlen, u64 *info, NTSTATUS *st)
{
    int k = idev_kind_of(h); if (!k) return 0;
    *info = 0; *st = ST_OK;
    switch (code) {
    case 0x000B0000: if (outlen >= 0x1c) { memset(out, 0, 0x1c); out[0] = 4; *(u16 *)(out + 2) = 1; *(u16 *)(out + 4) = 12; *(u16 *)(out + 6) = 3; *(u16 *)(out + 8) = 101; *(u32 *)(out + 12) = 100; *(u16 *)(out + 18) = 2; *(u16 *)(out + 20) = 500; *(u16 *)(out + 24) = 30; *(u16 *)(out + 26) = 1000; *info = 0x1c; } break;   /* KEYBOARD_ATTRIBUTES */
    case 0x000F0000: if (outlen >= 12) { memset(out, 0, 12); *(u16 *)(out + 0) = 2; *(u16 *)(out + 2) = 3; *(u16 *)(out + 4) = 60; *(u32 *)(out + 8) = 100; *info = 12; } break;                                              /* MOUSE_ATTRIBUTES: 3 buttons */
    case 0x000B0040: if (outlen >= 4) { memset(out, 0, 4); *info = 4; } break;                                                                                                                                                    /* indicators: all LEDs off */
    default: break;                              /* SET_INDICATORS / SET_TYPEMATIC / ...: accepted and ignored */
    }
    return 1;
}
