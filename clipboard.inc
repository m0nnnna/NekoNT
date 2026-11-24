/* ---- Shared clipboard ----
   Each ntlayer GUI process runs its own in-process win32k, so its WinSta0 clipboard is private to it. This file shares text between
   them and with the host. It watches the app's clipboard syscalls in ntk_syscall:
   - export: when a NtUserSetClipboardData(CF_UNICODETEXT / CF_TEXT / CF_OEMTEXT) is followed by a successful NtUserCloseClipboard,
     the text goes to $XDG_RUNTIME_DIR/nekont-clipboard.txt (UTF-8, LF line ends, tmp + rename), and wl-copy (or xclip / xsel under X)
     puts it on the host clipboard. A delayed-rendered text format (SetClipboardData(fmt, NULL), which OLE and some toolkits use) is
     rendered at the owning thread's next message-retrieval call, where Windows would also run its WM_RENDERFORMAT.
   - import: when the app opens the clipboard or asks what it holds, first pull the host clipboard (wl-paste, rate-limited). If it holds
     new text, that text goes into the shared file. If the shared file then has text this process has not seen, the text is set into
     the local win32k as CF_UNICODETEXT (with CRLF line ends) before the app's call runs.
   A small ".host" side file remembers the last host text seen, so a host pull that runs before our own wl-copy has taken the selection
   does not undo the export. NT_HOSTCLIP=0 keeps the sharing between nekoNT processes and turns off the host bridge. NT_CLIPLOG=1 logs. */
enum { CB_OPEN = 1, CB_CLOSE, CB_EMPTY, CB_SET, CB_GET, CB_CONV, CB_LOCAL, CB_AVAIL, CB_COUNT, CB_PRIO, CB_SEQ, CB_MSG };
static u8 *cb_op;                                    /* syscall id -> CB_* */
static kfn16 cb_f[CB_MSG];
static int cb_log = -1, cb_host = -1;                /* host tool: 0 none, 1 wl-clipboard, 2 xclip, 3 xsel */
static char cb_path[600], cb_hpath[600];
static u64 cb_seen_hash; static struct stat cb_seen_st; static int cb_seen_valid;
static char *cb_pend; static size_t cb_pend_n; static int cb_pend_fmt;     /* text set since the last EmptyClipboard (UTF-8) */
static struct nthread *cb_open_by;                   /* the app thread that has the clipboard open (ours too) */
static struct nthread *cb_delay_by; static int cb_delay_fmt, cb_delay_due;
static i64 cb_last_pull, cb_pull_backoff; static int cb_busy;

static u64 cb_hash(const char *s, size_t n) { u64 h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= (u8)s[i]; h *= 1099511628211ull; } return h ^ n; }
static int cb_which(const char *tool)
{
    const char *p = getenv("PATH"); if (!p) p = "/usr/bin:/bin"; char b[700];
    while (*p) { const char *e = strchr(p, ':'); size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l && l < 600) { snprintf(b, sizeof b, "%.*s/%s", (int)l, p, tool); if (!access(b, X_OK)) return 1; }
        if (!e) break; p = e + 1; }
    return 0;
}
static int cb_init(void)
{
    if (cb_op) return 1;
    cb_op = calloc(8192, 1); if (!cb_op) return 0;
    static const struct { const char *n; int op; } t[] = { { "NtUserOpenClipboard", CB_OPEN }, { "NtUserCloseClipboard", CB_CLOSE }, { "NtUserEmptyClipboard", CB_EMPTY },
        { "NtUserSetClipboardData", CB_SET }, { "NtUserGetClipboardData", CB_GET }, { "NtUserConvertMemHandle", CB_CONV }, { "NtUserCreateLocalMemHandle", CB_LOCAL },
        { "NtUserIsClipboardFormatAvailable", CB_AVAIL }, { "NtUserCountClipboardFormats", CB_COUNT }, { "NtUserGetPriorityClipboardFormat", CB_PRIO },
        { "NtUserGetClipboardSequenceNumber", CB_SEQ }, { "NtUserPeekMessage", CB_MSG }, { "NtUserGetMessage", CB_MSG }, { "NtUserRealInternalGetMessage", CB_MSG },
        { "NtUserMsgWaitForMultipleObjectsEx", CB_MSG }, { "NtUserWaitMessage", CB_MSG }, { "NtUserRealWaitMessageEx", CB_MSG }, { "NtUserWaitForMsgAndEvent", CB_MSG } };
    for (u32 i = 0x1000; i < 0x1000 + ntk_ssdt_limit && i < 8192; i++) if (sysnames[i]) for (unsigned j = 0; j < sizeof t / sizeof *t; j++) if (!strcmp(sysnames[i], t[j].n)) {
        cb_op[i] = (u8)t[j].op; if (t[j].op < CB_MSG) cb_f[t[j].op] = (kfn16)ntk_ssdt[i - 0x1000]; }
    cb_log = getenv("NT_CLIPLOG") != NULL;
    const char *rd = getenv("XDG_RUNTIME_DIR");
    if (rd && *rd && !access(rd, W_OK)) snprintf(cb_path, sizeof cb_path, "%s/nekont-clipboard.txt", rd);
    else snprintf(cb_path, sizeof cb_path, "/tmp/nekont-clipboard-%u.txt", (unsigned)getuid());
    snprintf(cb_hpath, sizeof cb_hpath, "%s.host", cb_path);
    const char *hc = getenv("NT_HOSTCLIP"); cb_host = 0;
    if (!hc || strcmp(hc, "0")) {
        if (getenv("WAYLAND_DISPLAY") && cb_which("wl-paste") && cb_which("wl-copy")) cb_host = 1;
        else if (getenv("DISPLAY") && cb_which("xclip")) cb_host = 2;
        else if (getenv("DISPLAY") && cb_which("xsel")) cb_host = 3;
    }
    if (cb_log) fprintf(stderr, "[clip] shared file %s, host tool %s\n", cb_path, (const char *[]){ "none", "wl-clipboard", "xclip", "xsel" }[cb_host]);
    return 1;
}

/* fork + exec of a host tool. Only async-signal-safe calls between fork and exec (other threads may hold malloc / stdio locks). */
static void cb_child_exec(int in, int out, char *const argv[])
{
    sigset_t s; sigemptyset(&s); sigprocmask(SIG_SETMASK, &s, NULL);
    for (int i = 1; i < 32; i++) signal(i, SIG_DFL);
    int dn = open("/dev/null", O_RDWR);
    dup2(in >= 0 ? in : dn, 0); dup2(out >= 0 ? out : dn, 1); dup2(dn, 2);
    if (syscall(SYS_close_range, 3, ~0u, 0)) for (int i = 3; i < 4096; i++) close(i);
    execvp(argv[0], argv); _exit(127);
}

/* Read the host clipboard as UTF-8. Returns a malloc'd buffer (len in *n) or NULL: no host tool, no text on it, or the tool is stuck. */
static char *cb_host_read(size_t *n)
{
    char *wl[] = { "wl-paste", "-n", "-t", "text", NULL }, *xc[] = { "xclip", "-selection", "clipboard", "-o", NULL }, *xs[] = { "xsel", "-b", "-o", NULL };
    char **argv = cb_host == 1 ? wl : cb_host == 2 ? xc : xs;
    int pf[2]; if (pipe2(pf, O_CLOEXEC)) return NULL;
    pid_t pid = fork();
    if (pid == 0) cb_child_exec(-1, pf[1], argv);
    close(pf[1]); if (pid < 0) { close(pf[0]); return NULL; }
    size_t cap = 4096, len = 0; char *b = malloc(cap); int ok = 1; i64 t0 = ntk_now100();
    for (;;) {
        i64 left = 3000000 - (ntk_now100() - t0); if (left <= 0) { ok = 0; break; }          /* 300 ms */
        struct pollfd p = { pf[0], POLLIN, 0 }; int r = poll(&p, 1, (int)(left / 10000) + 1);
        if (r < 0 && errno == EINTR) continue; if (r <= 0) { ok = 0; break; }
        if (len + 4096 > cap) { if (cap >= (16u << 20)) { ok = 0; break; } cap *= 2; char *nb = realloc(b, cap); if (!nb) { ok = 0; break; } b = nb; }
        ssize_t k = read(pf[0], b + len, cap - len); if (k < 0 && errno == EINTR) continue; if (k <= 0) break; len += (size_t)k;
    }
    close(pf[0]);
    int st = 0; if (!ok) { kill(pid, SIGKILL); cb_pull_backoff = ntk_now100() + 300000000LL; if (cb_log) fprintf(stderr, "[clip] host read timed out; not asking for 30 s\n"); }
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) ;
    if (!ok || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { free(b); return NULL; }
    *n = len; return b;
}
static void cb_host_write(void)
{
    if (!cb_host) return;
    char *wl[] = { "wl-copy", NULL }, *xc[] = { "xclip", "-selection", "clipboard", "-i", NULL }, *xs[] = { "xsel", "-b", "-i", NULL };
    char **argv = cb_host == 1 ? wl : cb_host == 2 ? xc : xs;
    int fd = open(cb_path, O_RDONLY | O_CLOEXEC); if (fd < 0) return;
    pid_t pid = fork();                                       /* double fork: the tool keeps serving the selection after we exit */
    if (pid == 0) { setsid(); if (fork() == 0) cb_child_exec(fd, -1, argv); _exit(0); }
    close(fd); if (pid > 0) while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) ;
}
static int cb_write_file(const char *path, const char *s, size_t n)
{
    char tmp[700]; snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); if (fd < 0) return -1;
    size_t o = 0; while (o < n) { ssize_t k = write(fd, s + o, n - o); if (k < 0 && errno == EINTR) continue; if (k <= 0) break; o += (size_t)k; }
    close(fd); if (o != n || rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}
static char *cb_read_file(const char *path, size_t *n, struct stat *st)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return NULL;
    if (fstat(fd, st) || st->st_size > (16 << 20)) { close(fd); return NULL; }
    size_t cap = (size_t)st->st_size, len = 0; char *b = malloc(cap + 1);
    while (b && len < cap) { ssize_t k = read(fd, b + len, cap - len); if (k < 0 && errno == EINTR) continue; if (k <= 0) break; len += (size_t)k; }
    close(fd); if (!b) return NULL; b[len] = 0; *n = len; return b;
}
static int cb_same_st(const struct stat *a, const struct stat *b)
{ return a->st_ino == b->st_ino && a->st_dev == b->st_dev && a->st_size == b->st_size && a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec; }

/* UTF-16 (wide = 1) or 8-bit (CP-1252 read as Latin-1) clipboard text -> UTF-8 with LF line ends, cut at the first NUL. malloc'd. */
static char *cb_to_utf8(const u8 *d, size_t bytes, int wide, size_t *outn)
{
    size_t cnt = wide ? bytes / 2 : bytes; char *o = malloc(cnt * 3 + 4), *p = o; if (!o) return NULL;
    for (size_t i = 0; i < cnt; i++) {
        u32 c = wide ? (u32)d[2 * i] | (u32)d[2 * i + 1] << 8 : d[i]; if (!c) break;
        if (c == '\r') { u32 nx = i + 1 < cnt ? (wide ? (u32)d[2 * i + 2] | (u32)d[2 * i + 3] << 8 : d[i + 1]) : 0; if (nx == '\n') continue; c = '\n'; }
        if (wide && c >= 0xd800 && c < 0xdc00 && i + 1 < cnt) { u32 lo = (u32)d[2 * i + 2] | (u32)d[2 * i + 3] << 8; if (lo >= 0xdc00 && lo < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00); i++; } }
        if (c >= 0xd800 && c < 0xe000) c = 0xfffd;
        if (c < 0x80) *p++ = (char)c; else if (c < 0x800) { *p++ = 0xc0 | c >> 6; *p++ = 0x80 | (c & 63); }
        else if (c < 0x10000) { *p++ = 0xe0 | c >> 12; *p++ = 0x80 | ((c >> 6) & 63); *p++ = 0x80 | (c & 63); }
        else { *p++ = 0xf0 | c >> 18; *p++ = 0x80 | ((c >> 12) & 63); *p++ = 0x80 | ((c >> 6) & 63); *p++ = 0x80 | (c & 63); }
    }
    *outn = (size_t)(p - o); return o;
}
/* UTF-8 -> NUL-terminated UTF-16 with CRLF line ends (bad bytes are taken as Latin-1). malloc'd; *bytes includes the NUL. */
static u16 *cb_to_utf16(const char *s, size_t n, size_t *bytes)
{
    u16 *o = malloc((n * 2 + 1) * 2), *p = o; if (!o) return NULL; const u8 *u = (const u8 *)s;
    for (size_t i = 0; i < n; ) {
        u32 c = u[i], k = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 9;
        if (k == 9 || i + k >= n + (k ? 0 : 1)) { k = 0; } else if (k) { u32 v = c & (0x3f >> k); int bad = 0;
            for (u32 j = 1; j <= k; j++) { if ((u[i + j] & 0xc0) != 0x80) { bad = 1; break; } v = v << 6 | (u[i + j] & 0x3f); }
            if (bad) k = 0; else c = v; }
        i += k + 1; if (!c) break;
        if (c == '\n' && (p == o || p[-1] != '\r')) *p++ = '\r';
        if (c >= 0x10000) { c -= 0x10000; *p++ = 0xd800 | c >> 10; *p++ = 0xdc00 | (c & 0x3ff); } else *p++ = (u16)c;
    }
    *p++ = 0; *bytes = (size_t)(p - o) * 2; return o;
}

/* Text behind a clipboard data handle (one SetClipboardData took or GetClipboardData returned), as UTF-8. */
static char *cb_handle_text(u64 h, int fmt, size_t *n)
{
    if (!h || !cb_f[CB_LOCAL]) return NULL;
    u32 need = 0; cb_f[CB_LOCAL](h, 0, 0, (u64)&need, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    if (!need || need > (32u << 20)) return NULL;
    u8 *b = malloc(need + 2); if (!b) return NULL; u32 got = 0;
    if ((u32)cb_f[CB_LOCAL](h, (u64)b, need, (u64)&got, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) { free(b); return NULL; }
    char *r = cb_to_utf8(b, need, fmt == 13, n); free(b); return r;
}
static void cb_publish(char *t, size_t n)
{
    if (!t) return;
    u64 h = cb_hash(t, n);
    if (h == cb_seen_hash && cb_seen_valid) { free(t); return; }      /* what we imported, given back unchanged */
    if (!cb_write_file(cb_path, t, n)) { cb_seen_hash = h; cb_seen_valid = stat(cb_path, &cb_seen_st) == 0; cb_host_write(); }
    if (cb_log) fprintf(stderr, "[clip] export %zu bytes: \"%.60s\"\n", n, t);
    free(t);
}

/* Pull host -> shared file -> this process's win32k. Runs where the app is about to look at the clipboard and has it closed. */
static void cb_sync(int want_host)
{
    if (cb_open_by || cb_busy) return;
    i64 now = ntk_now100();
    if (want_host && cb_host && now >= cb_pull_backoff && now - cb_last_pull >= (want_host > 1 ? 5000000 : 20000000)) {  /* 0.5 s on Open, 2 s on queries */
        cb_last_pull = now; size_t n = 0; char *t = cb_host_read(&n);
        if (t) { u64 h = cb_hash(t, n); size_t on = 0; struct stat ost; char *old = cb_read_file(cb_hpath, &on, &ost); u64 seen = 0;
            if (old) { seen = strtoull(old, NULL, 16); free(old); }
            if (h != seen) {                                                /* the host selection changed since anyone last looked */
                char hx[32]; int hl = snprintf(hx, sizeof hx, "%llx\n", (unsigned long long)h); cb_write_file(cb_hpath, hx, (size_t)hl);
                size_t fn = 0; struct stat fst; char *cur = cb_read_file(cb_path, &fn, &fst);
                if (n && (!cur || cb_hash(cur, fn) != h)) { cb_write_file(cb_path, t, n); if (cb_log) fprintf(stderr, "[clip] host text changed (%zu bytes)\n", n); }
                free(cur); }
            free(t); }
    }
    struct stat st; if (stat(cb_path, &st)) return;
    if (cb_seen_valid && cb_same_st(&st, &cb_seen_st)) return;
    size_t n = 0; char *t = cb_read_file(cb_path, &n, &st); if (!t) return;
    u64 h = cb_hash(t, n);
    if (cb_seen_valid && h == cb_seen_hash) { cb_seen_st = st; free(t); return; }
    size_t wb = 0; u16 *w = cb_to_utf16(t, n, &wb); free(t); if (!w) return;
    cb_busy = 1;
    if (cb_f[CB_OPEN] && (u32)cb_f[CB_OPEN](0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) {
        cb_f[CB_EMPTY](0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        u64 hm = cb_f[CB_CONV]((u64)w, wb, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        static u32 scd[2] = { 1, 1 };                                       /* SETCLIPBDATA { fGlobalHandle, fIncSerialNumber } */
        u64 r = hm ? cb_f[CB_SET](13, hm, (u64)scd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) : 0;
        cb_f[CB_CLOSE](0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        cb_seen_hash = h; cb_seen_st = st; cb_seen_valid = 1;
        if (cb_log) fprintf(stderr, "[clip] import %zu bytes -> %s\n", wb, r ? "ok" : "SetClipboardData failed");
    } else if (cb_log) fprintf(stderr, "[clip] import deferred: clipboard busy\n");
    cb_busy = 0; free(w);
}

/* ntk_syscall hooks: before the service runs, and after it with its result. */
static int ntk_clip_pre(u32 id, u64 *a)
{
    if (id >= 8192 || !ntk_session_done || (!cb_op && !cb_init())) return 0;
    int op = cb_op[id]; if (!op || cb_busy) return 0;
    if (op == CB_MSG) {
        if (cb_delay_due && cb_delay_by == ntk_tls_me && !cb_open_by && cb_f[CB_GET]) {   /* render a delayed text format now */
            cb_delay_due = 0; cb_busy = 1; char *t = NULL; size_t n = 0;
            if ((u32)cb_f[CB_OPEN](0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) {
                struct { u32 fmtret, global; u64 hloc; } gcd = { 0 };
                u64 h = cb_f[CB_GET](13, (u64)&gcd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
                if (h) t = cb_handle_text(h, gcd.fmtret ? (int)gcd.fmtret : 13, &n);
                cb_f[CB_CLOSE](0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0); }
            cb_busy = 0; if (cb_log) fprintf(stderr, "[clip] rendered delayed format %d -> %s\n", cb_delay_fmt, t ? "text" : "nothing");
            cb_publish(t, n); }
        return 0;
    }
    if (op == CB_OPEN || op == CB_AVAIL || op == CB_COUNT || op == CB_PRIO || op == CB_SEQ) cb_sync(op == CB_OPEN ? 2 : 1);
    return op;
}
static void ntk_clip_post(int op, u64 *a, u64 ret)
{
    switch (op) {
    case CB_OPEN: if ((u32)ret) cb_open_by = ntk_tls_me; break;
    case CB_EMPTY: if ((u32)ret) { free(cb_pend); cb_pend = NULL; cb_pend_n = 0; cb_pend_fmt = 0; cb_delay_by = NULL; cb_delay_due = 0; } break;
    case CB_SET: { int fmt = (int)(u32)a[0]; if (fmt != 13 && fmt != 1 && fmt != 7) break;
        /* delayed rendering: SetClipboardData(fmt, NULL) returns NULL on success too */
        if (!a[1]) { if (cb_open_by == ntk_tls_me && (!cb_delay_by || fmt == 13)) { cb_delay_by = ntk_tls_me; cb_delay_fmt = fmt; } break; }
        if (!ret) break;
        if (cb_pend && cb_pend_fmt == 13 && fmt != 13) break;                                                        /* Unicode text wins */
        size_t n = 0; char *t = cb_handle_text(a[1], fmt, &n); if (!t) break;
        free(cb_pend); cb_pend = t; cb_pend_n = n; cb_pend_fmt = fmt; cb_delay_by = NULL; break; }
    case CB_CLOSE: if (!(u32)ret) break; cb_open_by = NULL;
        if (cb_pend) { char *t = cb_pend; cb_pend = NULL; cb_publish(t, cb_pend_n); }
        else if (cb_delay_by) cb_delay_due = 1;
        break;
    }
}
