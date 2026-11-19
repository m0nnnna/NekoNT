/* Console: a host-tty backed implementation of the Wine/LiberNT ConDrv ioctl protocol (sdk/include/wine/condrv.h), enough for kernelbase's
   GetConsoleMode/ReadConsole/WriteConsole/GetConsoleScreenBufferInfo/SetConsoleCursorPosition/cls/title.
   A handle is a console handle when its host fd is a tty (stdin/stdout/stderr on a terminal); redirected stdio stays a plain file, as on Windows.
   The NULL / ProcessParameters->ConsoleHandle value (title, input code pages, beep) maps to the first tty among fds 1, 0, 2. */
#include <termios.h>
#include <sys/ioctl.h>
static struct { u32 in_mode, out_mode, in_cp, out_cp; int cx, cy, cursor_vis; u16 attr; u8 pend[8192]; int npend; struct termios saved; int saved_ok; char title[256]; } con = { 0x7, 0x3, 65001, 65001, 0, 0, 1, 7 };
static void con_restore(void) { if (con.saved_ok) { for (int fd = 0; fd < 3; fd++) if (isatty(fd)) { tcsetattr(fd, TCSANOW, &con.saved); break; } } }
static int con_fd(u64 h)
{
    if (h == 0) { for (int i = 0; i < 3; i++) { int fd = i == 0 ? 1 : i == 1 ? 0 : 2; if (isatty(fd)) return fd; } return -1; }
    struct handle *p = h_get(h); if (!p || p->type != H_FILE || p->fd < 0 || p->fd > 2) return -1;
    return isatty(p->fd) ? p->fd : -1;
}
static void con_w(int fd, const void *b, size_t n) { const u8 *p = b; while (n) { ssize_t k = write(fd, p, n); if (k <= 0) return; p += k; n -= k; } }
static int con_out_fd(void) { return isatty(1) ? 1 : isatty(2) ? 2 : -1; }
static void con_track(const u8 *s, size_t n)
{
    struct winsize ws; int cols = 80; if (ioctl(con_out_fd() < 0 ? 0 : con_out_fd(), TIOCGWINSZ, &ws) == 0 && ws.ws_col) cols = ws.ws_col;
    for (size_t i = 0; i < n; i++) { u8 c = s[i]; if (c == '\n') con.cy++; else if (c == '\r') con.cx = 0; else if (c == '\b') { if (con.cx) con.cx--; } else if (c == '\t') con.cx = (con.cx + 8) & ~7; else if (c >= 0x20 && (c & 0xc0) != 0x80) { if (++con.cx >= cols) { con.cx = 0; con.cy++; } } }
}
static size_t con_utf16_to_utf8(const u16 *s, size_t n, u8 *o)
{
    size_t k = 0; for (size_t i = 0; i < n; i++) { u32 c = s[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (s[++i] - 0xdc00);
        if (c < 0x80) o[k++] = c; else if (c < 0x800) { o[k++] = 0xc0 | c >> 6; o[k++] = 0x80 | (c & 63); }
        else if (c < 0x10000) { o[k++] = 0xe0 | c >> 12; o[k++] = 0x80 | ((c >> 6) & 63); o[k++] = 0x80 | (c & 63); }
        else { o[k++] = 0xf0 | c >> 18; o[k++] = 0x80 | ((c >> 12) & 63); o[k++] = 0x80 | ((c >> 6) & 63); o[k++] = 0x80 | (c & 63); } }
    return k;
}
static size_t con_utf8_to_utf16(const u8 *s, size_t n, u16 *o, size_t max)
{
    size_t k = 0; for (size_t i = 0; i < n && k < max; ) { u32 c = s[i]; int l = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        if (l == 1) c &= 0x7f; else { if (i + l > n) break; c &= 0xff >> (l + 1); for (int j = 1; j < l; j++) c = (c << 6) | (s[i + j] & 63); }
        i += l; if (c >= 0x10000 && k + 1 < max) { c -= 0x10000; o[k++] = 0xd800 + (c >> 10); o[k++] = 0xdc00 + (c & 0x3ff); } else o[k++] = c; }
    return k;
}
static void con_sgr(u16 a)
{
    int fd = con_out_fd(); if (fd < 0) return; char b[64];
    static const int m[8] = { 0, 4, 2, 6, 1, 5, 3, 7 }; /* windows B,G,R bits -> ANSI index */
    int fg = m[a & 7] + ((a & 8) ? 90 : 30), bg = m[(a >> 4) & 7] + ((a & 0x80) ? 100 : 40);
    con_w(fd, b, snprintf(b, sizeof b, "\033[%d;%dm", fg, bg));
}
static void con_apply_mode(int fd)
{
    struct termios t; if (tcgetattr(fd, &t)) return; if (!con.saved_ok) { con.saved = t; con.saved_ok = 1; atexit(con_restore); }
    if (con.in_mode & 2) t.c_lflag |= ICANON | ISIG; else t.c_lflag &= ~(ICANON | ISIG);
    if (con.in_mode & 4) t.c_lflag |= ECHO; else t.c_lflag &= ~ECHO;
    if (con.in_mode & 2) t.c_iflag |= ICRNL; else t.c_iflag &= ~ICRNL;
    t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0; tcsetattr(fd, TCSANOW, &t);
}
static size_t con_fill_pending(int fd)    /* blocking read of host bytes into con.pend (CRLF-normalised); returns bytes now pending */
{
    if (con.npend) return con.npend;
    u8 raw[2048]; ssize_t n = read(fd, raw, sizeof raw); if (n <= 0) return 0;
    for (ssize_t i = 0; i < n && con.npend < (int)sizeof con.pend - 2; i++) { if (raw[i] == '\n' && (con.in_mode & 2)) con.pend[con.npend++] = '\r'; con.pend[con.npend++] = raw[i]; }
    return con.npend;
}
static void con_take(size_t n) { memmove(con.pend, con.pend + n, con.npend - n); con.npend -= n; }
#define CIO(c, n) ((c) == (0x00500000u | ((n) << 2)))
static NTSTATUS console_ioctl(u64 h, u32 code, u8 *in, u32 inlen, u8 *out, u32 outlen, u64 *info)
{
    int fd = con_fd(h); if (fd < 0) return ST_NOTIMPL;
    u32 fn = (code >> 2) & 0xfff; if ((code >> 16) != 0x50) return ST_NOTIMPL;
    int is_in = (h != 0 && fd == 0);
    *info = 0;
    struct winsize ws; if (ioctl(fd, TIOCGWINSZ, &ws) || !ws.ws_col) { ws.ws_col = 80; ws.ws_row = 25; }
    switch (fn) {
    case 0: if (outlen < 4) return ST_BUF_TOO_SMALL; *(u32 *)out = (h == 0 || is_in) ? con.in_mode : con.out_mode; if (h == 0) *(u32 *)out = con.out_mode; *info = 4; return 0;
    case 1: if (inlen < 4) return ST_INVALID_PARAM; if (is_in) { con.in_mode = *(u32 *)in; con_apply_mode(fd); } else con.out_mode = *(u32 *)in; return 0;
    case 10: case 24: { /* READ_CONSOLE[_CONTROL]: UTF-16 text; 24 prefixes the output with the control key state */
        u32 hdr = fn == 24 ? 4 : 0; if (outlen < hdr + 2) return ST_BUF_TOO_SMALL; if (hdr) *(u32 *)out = 0;
        if (!con_fill_pending(fd)) return 0;
        size_t take = con.npend; u16 *w = (u16 *)(out + hdr); size_t k = con_utf8_to_utf16(con.pend, take, w, (outlen - hdr) / 2);
        /* consume as many bytes as were converted: re-encode length */
        size_t used = con_utf16_to_utf8(w, k, (u8 *)alloca(k * 4 + 4)); if (used > (size_t)con.npend) used = con.npend;
        con_take(used); *info = hdr + k * 2; return 0; }
    case 11: { if (!con_fill_pending(fd)) return 0; size_t n = con.npend < outlen ? con.npend : outlen; memcpy(out, con.pend, n); con_take(n); *info = n; return 0; }
    case 12: { /* READ_INPUT: key-down records synthesised from host bytes */
        u32 maxrec = outlen / 20; if (!maxrec) return ST_BUF_TOO_SMALL; if (!con_fill_pending(fd)) return 0; u32 n = 0;
        while (n < maxrec && con.npend) { u8 c = con.pend[0]; con_take(1); u8 *r = out + n * 20; memset(r, 0, 20); *(u16 *)r = 1; *(u32 *)(r + 4) = 1; *(u16 *)(r + 8) = 1;
            *(u16 *)(r + 10) = (c >= 'a' && c <= 'z') ? c - 32 : (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ? c : c == '\r' ? 0x0d : c == ' ' ? 0x20 : 0; *(u16 *)(r + 14) = c; n++; }
        *info = n * 20; return 0; }
    case 14: *info = 0; return 0;                                   /* PEEK: nothing buffered (the host tty owns the queue) */
    case 25: { int av = 0; ioctl(fd, FIONREAD, &av); if (outlen >= 4) *(u32 *)out = con.npend ? 1 : (av > 0); *info = 4; return 0; }
    case 15: if (outlen < 8) return ST_BUF_TOO_SMALL; ((u32 *)out)[0] = con.in_cp; ((u32 *)out)[1] = con.out_cp; *info = 8; return 0;
    case 16: if (inlen >= 12) { u32 m = ((u32 *)in)[0]; if (m & 1) con.in_cp = ((u32 *)in)[1]; if (m & 2) con.out_cp = ((u32 *)in)[2]; } return 0;
    case 17: { u16 w[256]; size_t n = con_utf8_to_utf16((u8 *)con.title, strlen(con.title), w, 255); if (outlen < 4) return ST_BUF_TOO_SMALL; size_t room = (outlen - 4) / 2; size_t c = n < room ? n : room;
        *(u32 *)out = (u32)(n * 2); memcpy(out + 4, w, c * 2); *info = 4 + c * 2; return 0; }
    case 18: { u8 t[1100]; size_t n = con_utf16_to_utf8((u16 *)in, inlen / 2 > 255 ? 255 : inlen / 2, t); memcpy(con.title, t, n); con.title[n] = 0;
        int ofd = con_out_fd(); if (ofd >= 0) { con_w(ofd, "\033]0;", 4); con_w(ofd, con.title, n); con_w(ofd, "\a", 1); } return 0; }
    case 19: return 0;
    case 20: { int ofd = con_out_fd(); if (ofd >= 0) con_w(ofd, "\a", 1); return 0; }
    case 21: tcflush(fd, TCIFLUSH); con.npend = 0; return 0;
    case 30: case 31: { int ofd = con_out_fd(); if (ofd < 0) ofd = fd; u8 *t = (u8 *)alloca(inlen * 2 + 8); size_t n;
        if (fn == 30) n = con_utf16_to_utf8((u16 *)in, inlen / 2, t); else { memcpy(t, in, inlen); n = inlen; }
        con_w(ofd, t, n); con_track(t, n); return 0; }
    case 34: { if (outlen < 100) return ST_BUF_TOO_SMALL; memset(out, 0, 100); short *s = (short *)out;
        s[0] = 25; s[1] = con.cursor_vis; s[2] = con.cx; s[3] = con.cy; s[4] = ws.ws_col; s[5] = ws.ws_row; s[6] = con.attr; s[7] = 0xf5;
        s[8] = 0; s[9] = 0; s[10] = ws.ws_col - 1; s[11] = ws.ws_row - 1; s[12] = ws.ws_col; s[13] = ws.ws_row; s[14] = 8; s[15] = 16; s[16] = 400; s[17] = 0x36;
        static const u32 cm[16] = { 0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xc0c0c0, 0x808080, 0xff0000, 0x00ff00, 0xffff00, 0x0000ff, 0xff00ff, 0x00ffff, 0xffffff };
        memcpy(out + 36, cm, 64); *info = 100; return 0; }
    case 35: { if (inlen < 4 + 100) return ST_INVALID_PARAM; u32 mask = *(u32 *)in; short *s = (short *)(in + 4); int ofd = con_out_fd(); char b[64];
        if ((mask & 0x2) && ofd >= 0) { con.cx = s[2]; con.cy = s[3]; con_w(ofd, b, snprintf(b, sizeof b, "\033[%d;%dH", con.cy + 1, con.cx + 1)); }
        if (mask & 0x1) { con.cursor_vis = s[1]; if (ofd >= 0) con_w(ofd, con.cursor_vis ? "\033[?25h" : "\033[?25l", 6); }
        if (mask & 0x8) { con.attr = s[6]; con_sgr(con.attr); }
        return 0; }
    case 36: return 0;
    case 37: { if (inlen < 24) return ST_INVALID_PARAM; int *p = (int *)in; int x = p[0], y = p[1], mode = p[2], count = p[3]; u16 ch = *(u16 *)(in + 20); u16 at = *(u16 *)(in + 22); int ofd = con_out_fd(); char b[64];
        if (ofd < 0) return 0; (void)at;
        if (mode == 1) return 0;
        if (x == 0 && y == 0 && ch == ' ' && count >= (int)ws.ws_col * (int)ws.ws_row) { con_w(ofd, "\033[2J\033[H", 7); con.cx = con.cy = 0; }
        else { con_w(ofd, b, snprintf(b, sizeof b, "\0337\033[%d;%dH", y + 1, x + 1)); u8 u[8]; size_t ul = con_utf16_to_utf8(&ch, 1, u);
            for (int i = 0; i < count && i < 100000; i++) con_w(ofd, u, ul); con_w(ofd, "\0338", 2); }
        return 0; }
    case 38: return 0;
    default: return ST_NOTIMPL;
    }
}
