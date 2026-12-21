/* audiodev.inc - virtual wdmaud audio device (KSCATEGORY_WDMAUD interface), the single entry point mmdevapi/winmm/DirectSound/WASAPI go through.
   Registered the way a PnP driver would (DeviceClasses interface key + Enum instance) so setupapi's enumeration finds it. */
#define AUD_GUID "{3e227e76-690d-11d2-8161-0000f8775bf1}"
#define AUD_LINK "\\\\?\\ROOT#MEDIA#0000#" AUD_GUID
static void aud_reg_seed(void)
{
    const char *cc = "\\Registry\\Machine\\System\\CurrentControlSet";
    char p[1200];
    snprintf(p, sizeof p, "%s\\Enum\\ROOT\\MEDIA\\0000", cc);
    reg_set_str(p, "ClassGUID", "{4d36e96c-e325-11ce-bfc1-08002be10318}", 1); reg_set_str(p, "Class", "MEDIA", 1);
    reg_set_str(p, "DeviceDesc", "ntlayer virtual audio", 1); reg_set_str(p, "Service", "wdmaud", 1);
    snprintf(p, sizeof p, "%s\\Control\\DeviceClasses\\" AUD_GUID "\\##?#ROOT#MEDIA#0000#" AUD_GUID, cc);
    reg_set_str(p, "DeviceInstance", "ROOT\\MEDIA\\0000", 1);
    strcat(p, "\\#"); reg_set_str(p, "SymbolicLink", AUD_LINK, 1);
    strcat(p, "\\Control"); reg_set_dword(p, "Linked", 1);
}
static int aud_kind_of(struct handle *h) { return h && h->type == H_FILE && !strncasecmp(h->path, "\\??\\ROOT#MEDIA#0000#", 20); }
static int aud_open(const char *n, u64 *ph, u64 iosb)
{
    if (strncasecmp(n, "\\??\\ROOT#MEDIA#0000#", 20)) return 0;
    int i = h_alloc(H_FILE); htab[i].fd = open("/dev/null", O_RDWR); snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
    *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; }
    fprintf(stderr, "[aud] opened %s\n", n); return 1;
}

/* ---- streams, packets, host sink ---- */
#define AUD_MAXS 8
#define AUD_MAXP 64
#define AUD_INFO_SZ 376
/* WDMAUD_DEVICE_INFO layouts: native 64-bit (376) and WoW64 x86 (352: 48-byte KSSTREAM_HEADER, 4-byte pointers/handles, union at 72) */
struct aud_lay { u32 sz, dused, data, type, idx, hdev, cnt, u, p4; };
static const struct aud_lay aud_l64 = { 376, 36, 40, 56, 64, 72, 80, 88, 0 }, aud_l32 = { 352, 36, 40, 48, 52, 56, 60, 72, 1 };
static const struct aud_lay *aud_lay_for(u32 len) { return len >= 376 ? &aud_l64 : len >= 352 ? &aud_l32 : NULL; }
static u64 aud_rdp(const struct aud_lay *L, u8 *b, u32 off) { return L->p4 ? *(u32 *)(b + off) : *(u64 *)(b + off); }
static void aud_wrp(const struct aud_lay *L, u8 *b, u32 off, u64 v) { if (L->p4) *(u32 *)(b + off) = (u32)v; else *(u64 *)(b + off) = v; }
struct aud_str { int used; u64 hdev; u32 rate, ch, bits, flt; int state; i64 play_end; u64 done; int fd; int wav; pid_t pid; u32 wavbytes;
                 int cap, tone; double ph; };   /* cap: a capture (wave-in) stream: fd reads the host microphone; tone: NT_AUDIO_IN=tone */
struct aud_pkt { int active, sched, str, cap; u32 isz; u64 iosb, evt; u8 *info, *data; u32 bytes; u64 seq; i64 start, end; };
static struct aud_str aud_s[AUD_MAXS];
static struct aud_pkt aud_p[AUD_MAXP];
static int aud_nactive;   /* active packets: aud_poll runs on every wait and wake */
static u64 aud_seq, aud_nhdev = 0x5000;
static i64 aud_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (i64)t.tv_sec * 10000000 + t.tv_nsec / 100; }
static u32 aud_bps(struct aud_str *s) { return s->rate * s->ch * (s->bits / 8); }
static void aud_wavhdr(struct aud_str *s)
{
    u8 h[44]; u32 br = aud_bps(s), ds = s->wavbytes; u16 ba = s->ch * (s->bits / 8), tag = s->flt ? 3 : 1, ch = s->ch, bits = s->bits; u32 v;
    memcpy(h, "RIFF", 4); v = 36 + ds; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8); v = 16; memcpy(h + 16, &v, 4);
    memcpy(h + 20, &tag, 2); memcpy(h + 22, &ch, 2); memcpy(h + 24, &s->rate, 4); memcpy(h + 28, &br, 4); memcpy(h + 32, &ba, 2); memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &ds, 4); pwrite(s->wav, h, 44, 0);
}
static void aud_sink_open(struct aud_str *s)
{
    const char *mode = getenv("NT_AUDIO"), *wp = getenv("NT_AUDIO_WAV"); s->fd = -1; s->wav = -1;
    if (wp && *wp) { char f[600]; snprintf(f, sizeof f, "%s", wp); int n = 0; while (n < 100 && access(f, F_OK) == 0 && getenv("NT_AUDIO_WAV_MULTI")) snprintf(f, sizeof f, "%s.%d", wp, ++n);
        s->wav = open(f, O_RDWR | O_CREAT | O_TRUNC, 0644); if (s->wav >= 0) aud_wavhdr(s); return; }
    if (mode && !strcmp(mode, "none")) return;
    signal(SIGPIPE, SIG_IGN);
    int pf[2]; if (pipe(pf)) return;
    const char *pwf = s->flt ? "f32" : s->bits == 8 ? "u8" : s->bits == 16 ? "s16" : s->bits == 24 ? "s24" : "s32";
    const char *apf = s->flt ? "FLOAT_LE" : s->bits == 8 ? "U8" : s->bits == 16 ? "S16_LE" : s->bits == 24 ? "S24_3LE" : "S32_LE";
    char r[16], c[16]; snprintf(r, sizeof r, "%u", s->rate); snprintf(c, sizeof c, "%u", s->ch);
    pid_t pid = fork();
    if (pid == 0) { dup2(pf[0], 0); close(pf[0]); close(pf[1]); int dn = open("/dev/null", O_RDWR); dup2(dn, 1); dup2(dn, 2);
        execlp("pw-cat", "pw-cat", "-p", "--raw", "--rate", r, "--channels", c, "--format", pwf, "-", (char *)0);
        execlp("aplay", "aplay", "-q", "-t", "raw", "-f", apf, "-r", r, "-c", c, "-", (char *)0); _exit(127); }
    close(pf[0]); if (pid < 0) { close(pf[1]); return; }
    fcntl(pf[1], F_SETFL, O_NONBLOCK); s->fd = pf[1]; s->pid = pid;
}
static void aud_sink_write(struct aud_str *s, u8 *d, u32 n)
{
    if (s->wav >= 0) { pwrite(s->wav, d, n, 44 + s->wavbytes); s->wavbytes += n; aud_wavhdr(s); }
    else if (s->fd >= 0) { ssize_t w = write(s->fd, d, n); (void)w; }
}
static void aud_sink_close(struct aud_str *s)
{
    if (s->wav >= 0) close(s->wav); if (s->fd >= 0) { close(s->fd); if (s->pid > 0) { kill(s->pid, SIGTERM); waitpid(s->pid, NULL, WNOHANG); } } s->fd = s->wav = -1; s->pid = 0;
}
/* ---- capture: the host microphone ----
   A wave-in stream reads the default PipeWire source through pw-cat --record (arecord without PipeWire), started when the app opens the
   stream and stopped when it closes it, so the microphone is only in use while an app records. NT_AUDIO_IN=tone gives a 440 Hz test tone
   instead, NT_AUDIO_IN=none silence. A read packet completes when its span of real time has passed, filled with what the source has
   produced by then (silence for any shortfall, e.g. while pw-cat starts); a backlog beyond ~200 ms is dropped so latency stays bounded. */
static void aud_src_open(struct aud_str *s)
{
    const char *in = getenv("NT_AUDIO_IN"); s->fd = s->wav = -1;
    if (in && !strcmp(in, "tone")) { s->tone = 1; return; }
    if (in && !strcmp(in, "none")) return;
    int pf[2]; if (pipe(pf)) return;
    const char *pwf = s->flt ? "f32" : s->bits == 8 ? "u8" : s->bits == 16 ? "s16" : s->bits == 24 ? "s24" : "s32";
    const char *apf = s->flt ? "FLOAT_LE" : s->bits == 8 ? "U8" : s->bits == 16 ? "S16_LE" : s->bits == 24 ? "S24_3LE" : "S32_LE";
    char r[16], c[16]; snprintf(r, sizeof r, "%u", s->rate); snprintf(c, sizeof c, "%u", s->ch);
    pid_t pid = fork();
    if (pid == 0) { dup2(pf[1], 1); close(pf[0]); close(pf[1]); int dn = open("/dev/null", O_RDWR); dup2(dn, 0); dup2(dn, 2);
        execlp("pw-cat", "pw-cat", "-r", "--raw", "--rate", r, "--channels", c, "--format", pwf, "--latency", "20ms", "-", (char *)0);
        execlp("arecord", "arecord", "-q", "-t", "raw", "-f", apf, "-r", r, "-c", c, "-", (char *)0); _exit(127); }
    close(pf[1]); if (pid < 0) { close(pf[0]); return; }
    fcntl(pf[0], F_SETFL, O_NONBLOCK); fcntl(pf[0], F_SETFD, FD_CLOEXEC); s->fd = pf[0]; s->pid = pid;
    if (getenv("NT_AUDIO_TRACE")) fprintf(stderr, "[aud] capture %u Hz %u ch %u bits%s from the host microphone\n", s->rate, s->ch, s->bits, s->flt ? " float" : "");
}
static void aud_src_fill(struct aud_str *s, u8 *d, u32 n)
{
    u32 fs = s->ch * (s->bits / 8), got = 0; if (!fs) { memset(d, 0, n); return; }
    if (s->tone) {   /* 440 Hz triangle at about -10 dBFS, every channel (no libm in the static build) */
        for (u32 f = 0; f + fs <= n; f += fs) { s->ph += 440.0 / s->rate; if (s->ph >= 1) s->ph -= 1;
            double v = 0.3 * (4 * (s->ph < 0.5 ? s->ph : 1 - s->ph) - 1);
            for (u32 c = 0; c < s->ch; c++) { u8 *o = d + f + c * (s->bits / 8);
                if (s->flt) { float x = (float)v; memcpy(o, &x, 4); }
                else if (s->bits == 16) { int16_t x = (int16_t)(v * 32767); memcpy(o, &x, 2); }
                else if (s->bits == 32) { i32 x = (i32)(v * 2147483647.0); memcpy(o, &x, 4); }
                else if (s->bits == 24) { i32 x = (i32)(v * 8388607); o[0] = x; o[1] = x >> 8; o[2] = x >> 16; }
                else *o = (u8)(128 + v * 127); } }
        return;
    }
    if (s->fd >= 0) {
        int avail = 0; if (!ioctl(s->fd, FIONREAD, &avail) && (u32)avail > n + s->rate * fs / 5) {   /* > 200 ms behind: drop the excess */
            u32 drop = ((u32)avail - n) / fs * fs; u8 junk[4096]; while (drop) { ssize_t r = read(s->fd, junk, drop < sizeof junk ? drop : sizeof junk); if (r <= 0) break; drop -= (u32)r; } }
        while (got < n) { ssize_t r = read(s->fd, d + got, n - got); if (r <= 0) break; got += (u32)r; }
    }
    if (got < n) memset(d + got, s->bits == 8 && !s->flt ? 128 : 0, n - got);
}
static struct aud_str *aud_find(u64 hdev) { for (int i = 0; i < AUD_MAXS; i++) if (aud_s[i].used && aud_s[i].hdev == hdev) return &aud_s[i]; return NULL; }
static void aud_complete(struct aud_pkt *p, NTSTATUS st)
{
    if (getenv("NT_AUDIO_TRACE")) fprintf(stderr, "[aud] complete st=%#x evt=%#llx\n", st, (unsigned long long)p->evt);
    *(u32 *)(p->info + 36) = st == 0 ? p->bytes : 0;
    put_iosb(p->iosb, st, st == 0 ? p->isz : 0);
    struct handle *e = h_get(p->evt); if (e && e->type == H_EVENT) { *ev_sig(e) = 1; ntk_kick(ev_sig(e)); }
    if (p->active) aud_nactive--; p->active = 0;
}
static void aud_cancel_str(struct aud_str *s) { for (int i = 0; i < AUD_MAXP; i++) if (aud_p[i].active && &aud_s[aud_p[i].str] == s) aud_complete(&aud_p[i], (NTSTATUS)0xC0000120); }
static void aud_sched(struct aud_str *s)
{
    if (s->state != 3) return;
    for (;;) {
        struct aud_pkt *b = NULL; for (int i = 0; i < AUD_MAXP; i++) { struct aud_pkt *p = &aud_p[i]; if (p->active && !p->sched && &aud_s[p->str] == s && (!b || p->seq < b->seq)) b = p; }
        if (!b) return;
        i64 now = aud_now(), st = s->play_end > now ? s->play_end : now; u32 bps = aud_bps(s);
        b->start = st; b->end = st + (i64)((double)b->bytes * 1e7 / bps); s->play_end = b->end; b->sched = 1;
        if (!b->cap) aud_sink_write(s, b->data, b->bytes);
    }
}
static void aud_poll(void)
{
    if (!aud_nactive) return;
    i64 now = 0;
    for (int i = 0; i < AUD_MAXP; i++) { struct aud_pkt *p = &aud_p[i]; if (!p->active) continue;
        if (!p->sched) aud_sched(&aud_s[p->str]);
        if (p->sched) { if (!now) now = aud_now(); if (now >= p->end) { if (p->cap) aud_src_fill(&aud_s[p->str], p->data, p->bytes); aud_s[p->str].done += p->bytes; aud_complete(p, 0); } } }
}
static NTSTATUS aud_write(struct handle *h, u64 evt, u64 iosb, u8 *buf, u32 len)
{
    const struct aud_lay *L = aud_lay_for(len); if (!L) return (NTSTATUS)0xC000000D;
    struct aud_str *s = aud_find(aud_rdp(L, buf, L->hdev)); if (!s) return (NTSTATUS)0xC0000008;
    u32 bytes = *(u32 *)(buf + L->dused); u8 *data = (u8 *)(uintptr_t)aud_rdp(L, buf, L->data);
    for (int i = 0; i < AUD_MAXP; i++) if (!aud_p[i].active) {
        struct aud_pkt *p = &aud_p[i]; memset(p, 0, sizeof *p); p->active = 1; aud_nactive++; p->str = (int)(s - aud_s); p->iosb = iosb_async(iosb); p->evt = evt; p->info = buf; p->isz = L->sz; p->data = data; p->bytes = bytes; p->seq = ++aud_seq;
        if (s->state == 3 && getenv("NT_AUDIO_TRACE")) fprintf(stderr, "[aud] write %u bytes\n", bytes);
        put_iosb(p->iosb, 0x103, 0); aud_sched(s); return 0x103; }
    return (NTSTATUS)0xC000009A;
}
/* NtReadFile on the device: a capture packet (WDMAUD_DEVICE_INFO whose header's FrameExtent is the buffer size) */
static NTSTATUS aud_read(struct handle *h, u64 evt, u64 iosb, u8 *buf, u32 len)
{
    const struct aud_lay *L = aud_lay_for(len); if (!L) return (NTSTATUS)0xC000000D;
    struct aud_str *s = aud_find(aud_rdp(L, buf, L->hdev)); if (!s || !s->cap) return (NTSTATUS)0xC0000008;
    u32 bytes = *(u32 *)(buf + L->dused - 4); u8 *data = (u8 *)(uintptr_t)aud_rdp(L, buf, L->data);
    u32 fs = s->ch * (s->bits / 8); if (fs) bytes = bytes / fs * fs;
    if (!bytes || !data) return (NTSTATUS)0xC000000D;
    for (int i = 0; i < AUD_MAXP; i++) if (!aud_p[i].active) {
        struct aud_pkt *p = &aud_p[i]; memset(p, 0, sizeof *p); p->active = 1; p->cap = 1; aud_nactive++; p->str = (int)(s - aud_s); p->iosb = iosb_async(iosb); p->evt = evt; p->info = buf; p->isz = L->sz; p->data = data; p->bytes = bytes; p->seq = ++aud_seq;
        put_iosb(p->iosb, 0x103, 0); aud_sched(s); return 0x103; }
    return (NTSTATUS)0xC000009A;
}
static NTSTATUS aud_cancel(struct handle *h, u64 iosb_ptr)
{
    int n = 0; for (int i = 0; i < AUD_MAXP; i++) if (aud_p[i].active && (!iosb_ptr || iosb_same(aud_p[i].iosb, iosb_ptr))) { aud_complete(&aud_p[i], (NTSTATUS)0xC0000120); n++; }
    return n ? 0 : (NTSTATUS)0xC0000225; }
static NTSTATUS aud_ioctl(struct handle *h, u64 event, u64 iosb, u32 code, u8 *in, u32 inlen, u8 *out, u32 outlen, u64 *info)
{
    const struct aud_lay *L = aud_lay_for(inlen < outlen ? inlen : outlen);
    *info = 0; if ((code >> 16) != 0x3d || !L) { fprintf(stderr, "[aud] bad ioctl %#x in=%u out=%u\n", code, inlen, outlen); return (NTSTATUS)0xC0000010; }
    u32 fn = (code >> 2) & 0xfff; u8 *o = out; if (o != in) memmove(o, in, L->sz);
    u32 type = *(u32 *)(in + L->type); u64 idx = aud_rdp(L, in, L->idx); u8 *u = o + L->u; NTSTATUS st = 0; *info = L->sz;
    if (getenv("NT_AUDIO_TRACE")) fprintf(stderr, "[aud] ioctl fn=%u type=%u idx=%llu sz=%u\n", fn, type, (unsigned long long)idx, L->sz);
    switch (fn) {
    case 2: *(u32 *)(o + L->cnt) = type == 2 || type == 1 ? 1 : 0; break;            /* GETNUMDEVS_TYPE: one wave-out, one wave-in */
    case 7: if ((type != 2 && type != 1) || idx != 0) { st = (NTSTATUS)0xC0000010; break; }   /* GETCAPABILITIES: WAVEOUTCAPSW / WAVEINCAPSW */
        memset(u, 0, 84); *(u16 *)u = 1; *(u16 *)(u + 2) = 1; *(u32 *)(u + 4) = 0x100;
        { const char *nm = type == 1 ? "Microphone (nekoNT)" : "ntlayer virtual audio"; for (int i = 0; nm[i]; i++) *(u16 *)(u + 8 + 2 * i) = nm[i]; }
        *(u32 *)(u + 72) = 0xfff; *(u16 *)(u + 76) = 2; if (type == 2) *(u32 *)(u + 80) = 0x2c; break;
    case 19: if (type != 2 && type != 1) { st = (NTSTATUS)0xC0000010; break; }    /* GETPREFERRED_WAVE_FORMAT */
        memset(u, 0, 40); *(u16 *)u = 0xFFFE; *(u16 *)(u + 2) = 2; *(u32 *)(u + 4) = 48000; *(u32 *)(u + 8) = 192000; *(u16 *)(u + 12) = 4; *(u16 *)(u + 14) = 16;
        *(u16 *)(u + 16) = 22; *(u16 *)(u + 18) = 16; *(u32 *)(u + 20) = 3; { static const u8 g[16] = {1,0,0,0,0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71}; memcpy(u + 24, g, 16); } break;
    case 21: *(u32 *)u = (type == 2 || type == 1) && idx == 0 ? 1 : 4; break;     /* GETENDPOINT_STATE */
    case 0: { /* OPEN */
        if (type != 2 && type != 1) { st = (NTSTATUS)0xC0000010; break; }
        u16 tag = *(u16 *)u, ch = *(u16 *)(u + 2), bits = *(u16 *)(u + 14); u32 rate = *(u32 *)(u + 4), flt = tag == 3;
        if (tag == 0xFFFE) flt = *(u32 *)(u + 24) == 3;
        if (ch < 1 || ch > 8 || rate < 1000 || rate > 400000 || (bits != 8 && bits != 16 && bits != 24 && bits != 32) || (flt && bits != 32)) { st = (NTSTATUS)0xC00000E3; break; }
        struct aud_str *s = NULL; for (int i = 0; i < AUD_MAXS; i++) if (!aud_s[i].used) { s = &aud_s[i]; break; }
        if (!s) { st = (NTSTATUS)0xC000009A; break; }
        memset(s, 0, sizeof *s); s->used = 1; s->hdev = ++aud_nhdev; s->rate = rate; s->ch = ch; s->bits = bits; s->flt = flt; s->fd = s->wav = -1; s->cap = type == 1;
        if (s->cap) aud_src_open(s); else aud_sink_open(s);
        aud_wrp(L, o, L->hdev, s->hdev); break; }
    case 1: { struct aud_str *s = aud_find(aud_rdp(L, in, L->hdev)); if (!s) break; aud_cancel_str(s); aud_sink_close(s); s->used = 0; break; }
    case 3: { struct aud_str *s = aud_find(aud_rdp(L, in, L->hdev)); if (!s) { st = (NTSTATUS)0xC0000008; break; } s->state = *(u32 *)(in + L->u); aud_sched(s); break; }
    case 17: { struct aud_str *s = aud_find(aud_rdp(L, in, L->hdev)); if (!s) { st = (NTSTATUS)0xC0000008; break; }
        if (*(u32 *)(in + L->u) == 0) { aud_cancel_str(s); s->play_end = 0; s->done = 0; } break; }
    case 9: { struct aud_str *s = aud_find(aud_rdp(L, in, L->hdev)); if (!s) { st = (NTSTATUS)0xC0000008; break; }
        u64 pos = s->done; i64 now = aud_now();
        for (int i = 0; i < AUD_MAXP; i++) { struct aud_pkt *p = &aud_p[i]; if (p->active && p->sched && &aud_s[p->str] == s && now > p->start && now < p->end) pos += (u64)((double)(now - p->start) * aud_bps(s) / 1e7); }
        *(u64 *)u = pos; break; }
    case 18: st = (NTSTATUS)0xC00000BB; break;                                    /* DUPLICATE_WDMAUD_PIN: no WaveRT -> packet path */
    default: fprintf(stderr, "[aud] unhandled ioctl fn=%u\n", fn); st = (NTSTATUS)0xC0000010; *info = 0; break;
    }
    if (st) *info = 0;
    { struct handle *e = h_get(event); if (e && e->type == H_EVENT) { *ev_sig(e) = 1; ntk_kick(ev_sig(e)); } }
    return st;
}
