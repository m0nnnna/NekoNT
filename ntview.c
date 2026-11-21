/* ntview: host-window presenter for ntlayer. Maps the framebuffer memfd inherited from ntlayer (fd in argv[1], WxH in argv[2],
   argv[3]) and blits it into an X11 window (XWayland on Wayland sessions) at ~60 Hz. Exits when the window is closed, and
   ntlayer exits with it (parent is signalled). Build: gcc -O2 -o ntview ntview.c -lX11 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
struct ev { unsigned type; int a, b, c; };
static int ifd = -1;
static void send_ev(unsigned t, int a, int b, int c) { struct ev e = { t, a, b, c }; if (ifd >= 0) (void)!write(ifd, &e, sizeof e); }
/* X11 (evdev) keycode - 8 = PC set-1 scancode for the main block; the grey/extended keys are remapped below */
static int key_scan(unsigned kc, int *ext)
{
    *ext = 0;
    switch (kc) { case 104: *ext = 1; return 0x1c; case 105: *ext = 1; return 0x1d; case 106: *ext = 1; return 0x35; case 108: *ext = 1; return 0x38;
        case 110: *ext = 1; return 0x47; case 111: *ext = 1; return 0x48; case 112: *ext = 1; return 0x49; case 113: *ext = 1; return 0x4b; case 114: *ext = 1; return 0x4d;
        case 115: *ext = 1; return 0x4f; case 116: *ext = 1; return 0x50; case 117: *ext = 1; return 0x51; case 118: *ext = 1; return 0x52; case 119: *ext = 1; return 0x53;
        case 133: *ext = 1; return 0x5b; case 134: *ext = 1; return 0x5c; case 135: *ext = 1; return 0x5d; }
    return kc >= 9 && kc < 8 + 0x59 ? (int)kc - 8 : 0;
}
int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    int fd = atoi(argv[1]), w = atoi(argv[2]), h = atoi(argv[3]); if (argc > 4) ifd = atoi(argv[4]);
    int w0 = w, h0 = h; pid_t parent = getppid();
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != parent) return 0;
    struct stat st; size_t fbsz = (size_t)w * h * 4, cursz = 64 + 64 * 64 * 4; int hascur = fstat(fd, &st) == 0 && (size_t)st.st_size >= fbsz + cursz;
    unsigned *fb = mmap(NULL, fbsz + (hascur ? cursz : 0), PROT_READ, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("ntview mmap"); return 1; }
    const volatile unsigned *cur = hascur ? (const volatile unsigned *)((char *)fb + fbsz) : NULL;
    Display *d = XOpenDisplay(NULL); if (!d) { fprintf(stderr, "ntview: cannot open X display\n"); return 1; }
    int s = DefaultScreen(d);
    Window win = XCreateSimpleWindow(d, RootWindow(d, s), 0, 0, w, h, 0, 0, BlackPixel(d, s));
    XStoreName(d, win, "LiberNT on Linux (ntlayer)");
    XSizeHints sh = { .flags = PMinSize | PMaxSize, .min_width = w, .max_width = w, .min_height = h, .max_height = h };
    XSetWMNormalHints(d, win, &sh);
    Atom del = XInternAtom(d, "WM_DELETE_WINDOW", False); XSetWMProtocols(d, win, &del, 1);
    XSelectInput(d, win, ExposureMask | StructureNotifyMask | PointerMotionMask | ButtonPressMask | ButtonReleaseMask | KeyPressMask | KeyReleaseMask | FocusChangeMask);
    XMapWindow(d, win);
    GC gc = XCreateGC(d, win, 0, NULL);
    char *buf = malloc((size_t)w * h * 4);
    XImage *img = XCreateImage(d, DefaultVisual(d, s), DefaultDepth(d, s), ZPixmap, 0, buf, w, h, 32, w * 4);
    unsigned *prev = calloc((size_t)w * h, 4), lastseq = 0;
    /* Relative (captured) mouse for games: Right Ctrl toggles. The pointer is grabbed, hidden and re-centred after every motion event; the
       displacement goes to the guest as a type-4 event (the class driver's MOUSE_MOVE_RELATIVE record -> WM_INPUT lLastX/lLastY). */
    int cap = 0, cx = w / 2, cy = h / 2; Cursor blank; { char z[8] = {0}; Pixmap pm = XCreateBitmapFromData(d, win, z, 8, 8); XColor c = {0}; blank = XCreatePixmapCursor(d, pm, pm, &c, &c, 0, 0); }
    #define CAPTURE(on) do { cap = (on); if (cap) { XGrabPointer(d, win, True, PointerMotionMask | ButtonPressMask | ButtonReleaseMask, GrabModeAsync, GrabModeAsync, win, blank, CurrentTime); XWarpPointer(d, None, win, 0, 0, 0, 0, cx, cy); } else XUngrabPointer(d, CurrentTime); XFlush(d); } while (0)
    if (getenv("NT_MOUSE_CAPTURE")) CAPTURE(1);
    for (;;) {
        while (XPending(d)) { XEvent e; XNextEvent(d, &e);
            if (e.type == MotionNotify) { if (!cap) send_ev(1, e.xmotion.x, e.xmotion.y, 0); else { int dx = e.xmotion.x - cx, dy = e.xmotion.y - cy; if (dx || dy) { send_ev(4, dx, dy, 0); XWarpPointer(d, None, win, 0, 0, 0, 0, cx, cy); } } }
            else if (e.type == ButtonPress || e.type == ButtonRelease) { int dn = e.type == ButtonPress; if (!cap) send_ev(1, e.xbutton.x, e.xbutton.y, 0); unsigned bt = e.xbutton.button;
                if (bt == 1) send_ev(2, dn ? 0x2 : 0x4, 0, 0); else if (bt == 2) send_ev(2, dn ? 0x20 : 0x40, 0, 0); else if (bt == 3) send_ev(2, dn ? 0x8 : 0x10, 0, 0);
                else if (dn && (bt == 4 || bt == 5)) send_ev(2, 0x800, 0, bt == 4 ? 120 : -120); }
            else if ((e.type == KeyPress || e.type == KeyRelease) && e.xkey.keycode == 105) { if (e.type == KeyPress) CAPTURE(!cap); }   /* Right Ctrl: host key */
            else if (e.type == KeyPress || e.type == KeyRelease) { int ext, sc = key_scan(e.xkey.keycode, &ext), up = e.type == KeyRelease;
                if (up && XPending(d)) { XEvent n; XPeekEvent(d, &n); if (n.type == KeyPress && n.xkey.time == e.xkey.time && n.xkey.keycode == e.xkey.keycode) continue; } /* autorepeat */
                if (sc) send_ev(3, sc, (ext ? 1 : 0) | (up ? 2 : 0), 0); }
            if (e.type == ClientMessage && (Atom)e.xclient.data.l[0] == del) { kill(parent, SIGTERM); return 0; } if (e.type == Expose) prev[0] = ~fb[0], lastseq = 0; }
        { unsigned mw = cur && cur[0] == 0x5543544e ? cur[11] : 0, mh = mw ? cur[12] : 0;   /* display mode switch: window follows the mode */
          if (mw >= 64 && mh >= 64 && (int)mw <= w0 && (int)mh <= h0 && ((int)mw != w || (int)mh != h)) {
            w = (int)mw; h = (int)mh; XSetWMNormalHints(d, win, &(XSizeHints){ .flags = PMinSize | PMaxSize, .min_width = w, .max_width = w, .min_height = h, .max_height = h });
            XResizeWindow(d, win, w, h); img->data = NULL; XFree(img); img = XCreateImage(d, DefaultVisual(d, s), DefaultDepth(d, s), ZPixmap, 0, buf, w, h, 32, w * 4);
            memset(prev, 0, (size_t)w0 * h0 * 4); lastseq = 0; cx = w / 2; cy = h / 2; } }
        const unsigned *src = fb; int dirty = 0;
        /* seqlock on cursor-block word [14] (ntlayer keeps it odd while it copies a frame to scan-out): a changed even value is a new whole
           frame; copy it and keep it only if the value held across the copy. 0 = old ntlayer without it: diff against prev as before. */
        unsigned s1 = cur && cur[0] == 0x5543544e ? __atomic_load_n(&cur[14], __ATOMIC_ACQUIRE) : 0;
        if (s1) {
            if (!(s1 & 1) && s1 != lastseq) {
                for (size_t i = 0; i < (size_t)w * h; i++) ((unsigned *)buf)[i] = src[i] & 0xffffff;
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&cur[14], __ATOMIC_RELAXED) == s1) { lastseq = s1; XPutImage(d, win, gc, img, 0, 0, 0, 0, w, h); XFlush(d); }
            }
            usleep(s1 & 1 ? 1000 : 8000);
            if (getppid() != parent) return 0;
            continue;
        }
        for (int y = 0; y < h && !dirty; y++) if (memcmp(prev + (size_t)y * w, src + (size_t)y * w, (size_t)w * 4)) dirty = 1;
        if (dirty) { for (size_t i = 0; i < (size_t)w * h; i++) ((unsigned *)buf)[i] = src[i] & 0xffffff; memcpy(prev, src, (size_t)w * h * 4); XPutImage(d, win, gc, img, 0, 0, 0, 0, w, h); XFlush(d); }
        usleep(16000);
        if (getppid() != parent) return 0;
    }
}
