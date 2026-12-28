/* camdev.inc - virtual kernel-streaming cameras backed by the host's V4L2 capture devices (/dev/video*).
   LiberNT's Media Foundation camera source (mf/ksvideo.c: MFEnumDeviceSources / MFCreateDeviceSource) and the camera queries of
   SetupAPI and Windows.Devices.Enumeration look for KSCATEGORY_VIDEO_CAMERA interfaces, open the filter, read its pin's data ranges
   (IOCTL_KS_PROPERTY), create a capture pin (KsCreatePin: NtCreateFile relative to the filter, the KSPIN_CONNECT + data format in the
   name), set it running and read frames with IOCTL_KS_READ_STREAM. This file is that driver: each host capture device is registered
   as ROOT\IMAGE\000N (DeviceClasses interface key + Enum instance, as a PnP driver would); a pin streams the host device through
   V4L2 mmap buffers (MJPEG, YUYV as YUY2, NV12), opened only while an app is capturing.
   NT_CAMERA=pattern: one test camera (640x480 YUY2 color bars) instead of the host's; NT_CAMERA=none: no cameras. */
#include <linux/videodev2.h>
#define CAM_GUID "{e5323777-f976-4f5b-9b55-b94699c46e44}"   /* KSCATEGORY_VIDEO_CAMERA */
#define CAM_PREFIX "\\??\\ROOT#IMAGE#000"
#define CAM_MAX 4
#define CAM_MAXR 48
struct cam_range { u32 v4l, win, w, h, size; i64 imin, imax; };   /* host pixel format, Windows fourcc, frame size, interval range (100 ns) */
struct cam_dev { char dev[32], name[64]; int pattern, nr; struct cam_range r[CAM_MAXR]; };
static struct cam_dev cam_devs[CAM_MAX]; static int cam_n = -1;
struct cam_pin { int used, hidx, cam, fd, streaming, nbuf; struct cam_range fmt; i64 interval, t0, next; u64 pic; void *mm[4]; u32 mmlen[4]; };
static struct cam_pin cam_pins[8];

static int cam_xioctl(int fd, unsigned long req, void *arg) { int r; do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR); return r; }
static u32 cam_win_fourcc(u32 v4l) { return v4l == V4L2_PIX_FMT_YUYV ? 0x32595559u /* YUY2 */ : v4l; }
static u32 cam_frame_size(u32 v4l, u32 w, u32 h) { return v4l == V4L2_PIX_FMT_NV12 ? w * h * 3 / 2 : w * h * 2; }   /* MJPEG: room for any frame */
static void cam_add_range(struct cam_dev *c, u32 v4l, u32 w, u32 h, i64 imin, i64 imax)
{
    if (c->nr >= CAM_MAXR || w > 1920 || h > 1080 || !w || !h) return;   /* bigger frames would only cost MJPEG decoding time */
    struct cam_range *r = &c->r[c->nr++]; r->v4l = v4l; r->win = cam_win_fourcc(v4l); r->w = w; r->h = h; r->size = cam_frame_size(v4l, w, h);
    r->imin = imin > 0 ? imin : 333333; r->imax = imax >= r->imin ? imax : r->imin;
}
/* the formats a host device offers, as data ranges */
static void cam_load_ranges(struct cam_dev *c, int fd)
{
    c->nr = 0;
    for (u32 fi = 0;; fi++) {
        struct v4l2_fmtdesc fd_ = { .index = fi, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE }; if (cam_xioctl(fd, VIDIOC_ENUM_FMT, &fd_)) break;
        u32 pf = fd_.pixelformat; if (pf != V4L2_PIX_FMT_MJPEG && pf != V4L2_PIX_FMT_YUYV && pf != V4L2_PIX_FMT_NV12) continue;
        for (u32 si = 0;; si++) {
            struct v4l2_frmsizeenum fs = { .index = si, .pixel_format = pf }; if (cam_xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs)) break;
            u32 w = fs.type == V4L2_FRMSIZE_TYPE_DISCRETE ? fs.discrete.width : fs.stepwise.max_width, h = fs.type == V4L2_FRMSIZE_TYPE_DISCRETE ? fs.discrete.height : fs.stepwise.max_height;
            i64 imin = 0, imax = 0;
            for (u32 ii = 0;; ii++) {
                struct v4l2_frmivalenum fv = { .index = ii, .pixel_format = pf, .width = w, .height = h }; if (cam_xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &fv)) break;
                struct v4l2_fract a = fv.type == V4L2_FRMIVAL_TYPE_DISCRETE ? fv.discrete : fv.stepwise.min, b = fv.type == V4L2_FRMIVAL_TYPE_DISCRETE ? fv.discrete : fv.stepwise.max;
                if (a.denominator) { i64 t = (i64)a.numerator * 10000000 / a.denominator; if (!imin || t < imin) imin = t; if (t > imax) imax = t; }
                if (b.denominator) { i64 t = (i64)b.numerator * 10000000 / b.denominator; if (!imin || t < imin) imin = t; if (t > imax) imax = t; }
                if (fv.type != V4L2_FRMIVAL_TYPE_DISCRETE) break; }
            cam_add_range(c, pf, w, h, imin, imax);
            if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE) break; } }
}
static void cam_scan(void)
{
    if (cam_n >= 0) return; cam_n = 0;
    const char *e = getenv("NT_CAMERA"); if (e && !strcmp(e, "none")) return;
    if (e && !strcmp(e, "pattern")) { struct cam_dev *c = &cam_devs[cam_n++]; memset(c, 0, sizeof *c); c->pattern = 1; snprintf(c->name, sizeof c->name, "nekoNT test camera");
        cam_add_range(c, V4L2_PIX_FMT_YUYV, 640, 480, 333333, 333333); return; }
    for (int i = 0; i < 64 && cam_n < CAM_MAX; i++) {
        char p[32]; snprintf(p, sizeof p, "/dev/video%d", i); int fd = open(p, O_RDWR | O_NONBLOCK | O_CLOEXEC); if (fd < 0) continue;
        struct v4l2_capability cap; memset(&cap, 0, sizeof cap);
        if (!cam_xioctl(fd, VIDIOC_QUERYCAP, &cap)) {
            u32 caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
            if ((caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_STREAMING)) {
                struct cam_dev *c = &cam_devs[cam_n]; memset(c, 0, sizeof *c); snprintf(c->dev, sizeof c->dev, "%s", p);
                snprintf(c->name, sizeof c->name, "%s", (char *)cap.card);
                { char *colon = strstr(c->name, ": "); size_t k = colon ? (size_t)(colon - c->name) : 0;   /* uvcvideo names "V21: V21": keep one */
                  if (colon && strlen(colon + 2) == k && !strncmp(c->name, colon + 2, k)) *colon = 0; }
                cam_load_ranges(c, fd); if (c->nr) cam_n++; } }
        close(fd); }
}
/* the camera's interface classes: KSCATEGORY_VIDEO_CAMERA (Media Foundation, WinRT), KSCATEGORY_CAPTURE and KSCATEGORY_VIDEO (DirectShow;
   Teams' calling engine names a camera from its capture-class interface, "Unknown Camera" without it) */
static const char *const cam_classes[3] = { CAM_GUID, "{65e8773d-8f56-11d0-a3b9-00a0c9223196}", "{6994ad05-93ef-11d0-a3cc-00a0c9223196}" };
static void cam_reg_seed(void)
{
    const char *cc = "\\Registry\\Machine\\System\\CurrentControlSet"; char p[1200];
    cam_scan();
    for (int i = 0; i < CAM_MAX; i++) for (int k = 0; k < 3; k++) {
        const char *g = cam_classes[k];
        snprintf(p, sizeof p, "%s\\Control\\DeviceClasses\\%s\\##?#ROOT#IMAGE#000%d#%s\\#\\Control", cc, g, i, g);
        if (i >= cam_n) { rk_t k; if (!reg_open(p, 0, &k)) reg_set_dword(p, "Linked", 0); continue; }   /* a camera that went away */
        struct cam_dev *c = &cam_devs[i]; char inst[40]; snprintf(inst, sizeof inst, "ROOT\\IMAGE\\000%d", i);
        snprintf(p, sizeof p, "%s\\Enum\\ROOT\\IMAGE\\000%d", cc, i);
        reg_set_str(p, "ClassGUID", "{ca3e7ab9-b4c3-4ae6-8251-579ef933890f}", 1); reg_set_str(p, "Class", "Camera", 1);
        reg_set_str(p, "DeviceDesc", c->name, 1); reg_set_str(p, "FriendlyName", c->name, 1); reg_set_str(p, "Service", "usbvideo", 1); reg_set_str(p, "Mfg", "nekoNT", 1);
        snprintf(p, sizeof p, "%s\\Control\\DeviceClasses\\%s\\##?#ROOT#IMAGE#000%d#%s", cc, g, i, g); reg_set_str(p, "DeviceInstance", inst, 1);
        size_t L = strlen(p); char link[200]; snprintf(link, sizeof link, "\\\\?\\ROOT#IMAGE#000%d#%s", i, g);
        strcat(p, "\\#"); reg_set_str(p, "SymbolicLink", link, 1);
        p[L + 2] = 0; strcat(p, "\\Device Parameters"); reg_set_str(p, "FriendlyName", c->name, 1);
        p[L + 2] = 0; strcat(p, "\\Control"); reg_set_dword(p, "Linked", 1); }
}
static int cam_index_of(const char *path) { return !strncasecmp(path, CAM_PREFIX, sizeof CAM_PREFIX - 1) && isdigit((u8)path[sizeof CAM_PREFIX - 1]) && path[sizeof CAM_PREFIX] == '#' ? path[sizeof CAM_PREFIX - 1] - '0' : -1; }
static int cam_kind_of(struct handle *h) { return h && h->type == H_FILE && cam_index_of(h->path) >= 0; }
static struct cam_pin *cam_pin_of(struct handle *h) { if (!h) return NULL; int ix = (int)(h - htab); for (int i = 0; i < 8; i++) if (cam_pins[i].used && cam_pins[i].hidx == ix) return &cam_pins[i]; return NULL; }
static int cam_open(const char *n, u64 *ph, u64 iosb)
{
    int ci = cam_index_of(n); if (ci < 0) return 0;
    cam_scan(); int known = 0; for (int k = 0; k < 3; k++) if (!strncasecmp(n + sizeof CAM_PREFIX + 1, cam_classes[k], 38)) known = 1;
    if (ci >= cam_n || !known) return -1;   /* "\??\ROOT#IMAGE#000N#{guid}" */
    int i = h_alloc(H_FILE); htab[i].fd = open("/dev/null", O_RDWR | O_CLOEXEC); snprintf(htab[i].path, sizeof htab[i].path, "%s", n);
    *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; }
    fprintf(stderr, "[cam] opened %s (%s)\n", cam_devs[ci].name, cam_devs[ci].pattern ? "test pattern" : cam_devs[ci].dev); return 1;
}
static void cam_stream_off(struct cam_pin *p)
{
    if (p->fd >= 0 && p->streaming) { int t = V4L2_BUF_TYPE_VIDEO_CAPTURE; cam_xioctl(p->fd, VIDIOC_STREAMOFF, &t); }
    p->streaming = 0;
    for (int b = 0; b < p->nbuf; b++) if (p->mm[b] && p->mm[b] != MAP_FAILED) munmap(p->mm[b], p->mmlen[b]);
    p->nbuf = 0;
    if (p->fd >= 0) { struct v4l2_requestbuffers rb = { .count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP }; cam_xioctl(p->fd, VIDIOC_REQBUFS, &rb); }
}
static NTSTATUS cam_stream_on(struct cam_pin *p)
{
    if (p->streaming) return ST_OK;
    p->t0 = p->next = ntk_now100(); p->pic = 0;
    if (cam_devs[p->cam].pattern) { p->streaming = 1; return ST_OK; }
    p->fd = p->fd >= 0 ? p->fd : open(cam_devs[p->cam].dev, O_RDWR | O_NONBLOCK | O_CLOEXEC); if (p->fd < 0) return (NTSTATUS)0xC000000E;   /* STATUS_NO_SUCH_DEVICE */
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE }; f.fmt.pix.width = p->fmt.w; f.fmt.pix.height = p->fmt.h; f.fmt.pix.pixelformat = p->fmt.v4l; f.fmt.pix.field = V4L2_FIELD_NONE;
    if (cam_xioctl(p->fd, VIDIOC_S_FMT, &f)) { fprintf(stderr, "[cam] S_FMT %ux%u: %s\n", p->fmt.w, p->fmt.h, strerror(errno)); return (NTSTATUS)0xC0000185; }   /* STATUS_IO_DEVICE_ERROR */
    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE }; sp.parm.capture.timeperframe.numerator = 1; sp.parm.capture.timeperframe.denominator = (u32)((10000000 + p->interval / 2) / (p->interval ? p->interval : 333333));
    cam_xioctl(p->fd, VIDIOC_S_PARM, &sp);
    struct v4l2_requestbuffers rb = { .count = 4, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (cam_xioctl(p->fd, VIDIOC_REQBUFS, &rb) || rb.count < 2) { fprintf(stderr, "[cam] REQBUFS: %s\n", strerror(errno)); return (NTSTATUS)0xC0000185; }
    p->nbuf = rb.count > 4 ? 4 : (int)rb.count;
    for (int b = 0; b < p->nbuf; b++) {
        struct v4l2_buffer vb = { .index = (u32)b, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (cam_xioctl(p->fd, VIDIOC_QUERYBUF, &vb)) { cam_stream_off(p); return (NTSTATUS)0xC0000185; }
        p->mmlen[b] = vb.length; p->mm[b] = mmap(NULL, vb.length, PROT_READ | PROT_WRITE, MAP_SHARED, p->fd, vb.m.offset);
        if (p->mm[b] == MAP_FAILED || cam_xioctl(p->fd, VIDIOC_QBUF, &vb)) { cam_stream_off(p); return (NTSTATUS)0xC0000185; } }
    int t = V4L2_BUF_TYPE_VIDEO_CAPTURE; if (cam_xioctl(p->fd, VIDIOC_STREAMON, &t)) { fprintf(stderr, "[cam] STREAMON: %s\n", strerror(errno)); cam_stream_off(p); return (NTSTATUS)0xC0000185; }
    p->streaming = 1; fprintf(stderr, "[cam] streaming %s %ux%u %.4s every %lld ns\n", cam_devs[p->cam].dev, p->fmt.w, p->fmt.h, (char *)&p->fmt.v4l, (long long)p->interval * 100);
    return ST_OK;
}
static void cam_close(struct handle *h)
{
    struct cam_pin *p = cam_pin_of(h); if (!p) return;
    cam_stream_off(p); if (p->fd >= 0) close(p->fd); p->used = 0; fprintf(stderr, "[cam] pin closed\n");
}
/* KsCreatePin: NtCreateFile relative to the filter, named "{146F1A80-4791-11D0-A5D6-28DB04C10000}\" + KSPIN_CONNECT + KS_DATAFORMAT_VIDEOINFOHEADER */
static NTSTATUS cam_create_pin(struct handle *filter, struct objattr *oa, u64 *ph, u64 iosb)
{
    static const char tag[] = "{146F1A80-4791-11D0-A5D6-28DB04C10000}\\";
    struct ustr *nm = oa->name; if (!nm || nm->len < 78 + 64 + 64) return ST_INVALID_PARAM;
    for (int i = 0; i < 39; i++) if (toupper(nm->buf[i]) != (u16)toupper((u8)tag[i])) return ST_NOT_FOUND;
    const u8 *b = (const u8 *)(nm->buf + 39); u32 left = nm->len - 78;
    u32 coff = left >= 72 + 64 && *(const u32 *)(b + 72) + 72 == left ? 72 : 64;   /* KSPIN_CONNECT is 72 bytes for a 64-bit caller, 64 for a 32-bit one */
    u32 pinid = *(const u32 *)(b + 48); const u8 *fmt = b + coff;
    if (pinid != 0 || *(const u32 *)fmt < 152) return (NTSTATUS)0xC0000182;   /* STATUS_INVALID_DEVICE_REQUEST */
    u32 sub = *(const u32 *)(fmt + 32); i64 ival = *(const i64 *)(fmt + 64 + 40); i32 w = *(const i32 *)(fmt + 64 + 52), hh = *(const i32 *)(fmt + 64 + 56); if (hh < 0) hh = -hh;
    int ci = cam_index_of(filter->path); if (ci < 0 || ci >= cam_n) return ST_NOT_FOUND;
    struct cam_dev *c = &cam_devs[ci]; struct cam_range *r = NULL;
    for (int i = 0; i < c->nr; i++) if (c->r[i].win == sub && c->r[i].w == (u32)w && c->r[i].h == (u32)hh) { r = &c->r[i]; break; }
    if (!r) { fprintf(stderr, "[cam] no range %.4s %dx%d\n", (char *)&sub, w, hh); return (NTSTATUS)0xC0000182; }
    struct cam_pin *p = NULL; for (int i = 0; i < 8; i++) if (!cam_pins[i].used) { p = &cam_pins[i]; break; }
    if (!p) return (NTSTATUS)0xC000009A;
    for (int i = 0; i < 8; i++) if (cam_pins[i].used && cam_pins[i].cam == ci) return (NTSTATUS)0xC0000043;   /* STATUS_SHARING_VIOLATION: one capture pin per camera */
    int hi = h_alloc(H_FILE); htab[hi].fd = open("/dev/null", O_RDWR | O_CLOEXEC); snprintf(htab[hi].path, sizeof htab[hi].path, "%s\\pin0", filter->path);
    memset(p, 0, sizeof *p); p->used = 1; p->hidx = hi; p->cam = ci; p->fd = -1; p->fmt = *r;
    p->interval = ival >= r->imin && ival <= r->imax ? ival : r->imin;
    *ph = I2H(hi); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; }
    fprintf(stderr, "[cam] pin %ux%u %.4s interval %lld\n", r->w, r->h, (char *)&r->win, (long long)p->interval); return ST_OK;
}
static const u8 cam_set_pin[16] = { 0x60,0x49,0x13,0x8C, 0xAD,0x51, 0xCF,0x11, 0x87,0x8A,0x94,0xF8,0x01,0xC1,0x00,0x00 };        /* KSPROPSETID_Pin */
static const u8 cam_set_conn[16] = { 0x20,0xC9,0x58,0x1D, 0x9B,0xAC, 0xCF,0x11, 0xA5,0xD6,0x28,0xDB,0x04,0xC1,0x00,0x00 };       /* KSPROPSETID_Connection */
static const u8 cam_pin_capture[16] = { 0x81,0x42,0x6C,0xFB, 0x53,0x03, 0xD1,0x11, 0x90,0x5F,0x00,0x00,0xC0,0xCC,0x16,0xBA };    /* PINNAME_VIDEO_CAPTURE */
static const u8 cam_type_video[16] = { 0x76,0x69,0x64,0x73, 0x00,0x00, 0x10,0x00, 0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71 };     /* KSDATAFORMAT_TYPE_VIDEO */
static const u8 cam_spec_vinfo[16] = { 0x80,0x9F,0x58,0x05, 0x56,0xC3, 0xCE,0x11, 0xBF,0x01,0x00,0xAA,0x00,0x55,0x59,0x5A };     /* KSDATAFORMAT_SPECIFIER_VIDEOINFO */
/* KS_DATARANGE_VIDEO (296 bytes, the same for 32- and 64-bit callers) */
static void cam_put_range(u8 *d, const struct cam_range *r)
{
    memset(d, 0, 296);
    u32 bpp = r->v4l == V4L2_PIX_FMT_NV12 ? 12 : r->v4l == V4L2_PIX_FMT_MJPEG ? 24 : 16; u32 bps = (u32)((u64)r->w * r->h * bpp * 10000000 / (u64)r->imin);
    *(u32 *)d = 296; *(u32 *)(d + 8) = r->size; memcpy(d + 16, cam_type_video, 16);
    memcpy(d + 32, cam_type_video, 16); *(u32 *)(d + 32) = r->win; memcpy(d + 48, cam_spec_vinfo, 16);                 /* SubFormat = MEDIASUBTYPE fourcc GUID */
    *(u32 *)(d + 64) = r->v4l != V4L2_PIX_FMT_MJPEG; *(u32 *)(d + 68) = r->v4l == V4L2_PIX_FMT_MJPEG;                  /* bFixedSizeSamples, bTemporalCompression */
    u8 *cc = d + 80; memcpy(cc, cam_spec_vinfo, 16);
    for (int o = 20; o <= 68; o += 8) { if (o == 44 || o == 52) continue; *(u32 *)(cc + o) = r->w; *(u32 *)(cc + o + 4) = r->h; }   /* InputSize, Min/MaxCroppingSize, Min/MaxOutputSize */
    *(i64 *)(cc + 104) = r->imin; *(i64 *)(cc + 112) = r->imax; *(u32 *)(cc + 120) = (u32)((u64)bps * r->imin / r->imax); *(u32 *)(cc + 124) = bps;
    u8 *vi = d + 208; *(u32 *)(vi + 32) = bps; *(i64 *)(vi + 40) = r->imin;
    u8 *bmi = vi + 48; *(u32 *)bmi = 40; *(i32 *)(bmi + 4) = (i32)r->w; *(i32 *)(bmi + 8) = (i32)r->h; *(u16 *)(bmi + 12) = 1; *(u16 *)(bmi + 14) = (u16)bpp; *(u32 *)(bmi + 16) = r->win; *(u32 *)(bmi + 20) = r->size;
}
static NTSTATUS cam_out(u8 *out, u32 outlen, const void *src, u32 n, u64 *info)
{
    *info = n; if (!outlen) return (NTSTATUS)0x80000005;   /* size query: STATUS_BUFFER_OVERFLOW with the size needed */
    if (outlen < n) return (NTSTATUS)0xC0000023; memcpy(out, src, n); return ST_OK;
}
static NTSTATUS cam_property(struct handle *h, u8 *in, u32 inlen, u8 *out, u32 outlen, u64 *info)
{
    if (!in || inlen < 24) return ST_INVALID_PARAM;
    u32 id = *(u32 *)(in + 16), flags = *(u32 *)(in + 20); struct cam_pin *p = cam_pin_of(h);
    int ci = cam_index_of(h->path); struct cam_dev *c = ci >= 0 && ci < cam_n ? &cam_devs[ci] : NULL; if (!c) return (NTSTATUS)0xC000000E;
    if (!p && !memcmp(in, cam_set_pin, 16) && flags == 1) {
        u32 pin = inlen >= 28 ? *(u32 *)(in + 24) : 0;
        if (id == 1) { u32 v = 1; return cam_out(out, outlen, &v, 4, info); }                           /* CTYPES: one pin */
        if (pin != 0) return (NTSTATUS)0xC0000010;
        if (id == 0) { u32 v[2] = { 1, 0 }; for (int i = 0; i < 8; i++) if (cam_pins[i].used && cam_pins[i].cam == ci) v[1] = 1; return cam_out(out, outlen, v, 8, info); }   /* CINSTANCES */
        if (id == 2) { u32 v = 2; return cam_out(out, outlen, &v, 4, info); }                           /* DATAFLOW: KSPIN_DATAFLOW_OUT */
        if (id == 7) { u32 v = 2; return cam_out(out, outlen, &v, 4, info); }                           /* COMMUNICATION: KSPIN_COMMUNICATION_SOURCE */
        if (id == 11) return cam_out(out, outlen, cam_pin_capture, 16, info);                           /* CATEGORY */
        if (id == 3 || id == 13) {                                                                       /* DATARANGES, CONSTRAINEDDATARANGES */
            u32 n = 8 + 296 * (u32)c->nr; *info = n; if (!outlen) return (NTSTATUS)0x80000005; if (outlen < n) return (NTSTATUS)0xC0000023;
            *(u32 *)out = n; *(u32 *)(out + 4) = (u32)c->nr; for (int i = 0; i < c->nr; i++) cam_put_range(out + 8 + 296 * i, &c->r[i]); return ST_OK; }
        return (NTSTATUS)0xC0000225; }
    if (p && !memcmp(in, cam_set_conn, 16) && id == 0) {                                                 /* CONNECTION_STATE */
        if (flags == 1) { u32 v = p->streaming ? 3 : 0; return cam_out(out, outlen, &v, 4, info); }
        if (flags == 2) { u32 st = out && outlen >= 4 ? *(u32 *)out : 0; *info = 0;
            if (st == 3) return cam_stream_on(p);
            if (st == 0) cam_stream_off(p);
            return ST_OK; } }
    return (NTSTATUS)0xC0000225;   /* STATUS_NOT_FOUND: no such property (camera/procamp controls are not offered) */
}
/* test pattern: moving YUY2 color bars */
static void cam_pattern(u8 *d, u32 w, u32 h, u64 pic)
{
    static const u8 Y[8] = { 235, 210, 170, 145, 106, 81, 41, 16 }, U[8] = { 128, 16, 166, 54, 202, 90, 240, 128 }, V[8] = { 128, 146, 16, 34, 222, 240, 110, 128 };
    for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x += 2) { u32 bar = ((x + (u32)pic * 16) * 8 / w) & 7; u8 *q = d + (y * w + x) * 2; q[0] = Y[bar]; q[1] = U[bar]; q[2] = Y[bar]; q[3] = V[bar]; }
}
/* IOCTL_KS_READ_STREAM on a running pin: blocks (the pin handle is synchronous) until the next frame, then fills KSSTREAM_HEADER + KS_FRAME_INFO */
static NTSTATUS cam_read(struct handle *h, u8 *out, u32 outlen, u64 *info)
{
    struct cam_pin *p = cam_pin_of(h); if (!p) return (NTSTATUS)0xC0000010;
    if (!out || outlen < 48) return ST_INVALID_PARAM;
    u32 hsz = *(u32 *)out; int w64 = hsz == 56 || hsz >= 128; if (outlen < (w64 ? 56u : 48u)) return ST_INVALID_PARAM;
    u32 extent = *(u32 *)(out + 32); u8 *data = w64 ? (u8 *)*(u64 *)(out + 40) : (u8 *)(uintptr_t)*(u32 *)(out + 40); u32 hdr = w64 ? 56 : 48;
    if (!p->streaming) return (NTSTATUS)0xC0000184;   /* STATUS_INVALID_DEVICE_STATE */
    u32 used = 0; i64 ts;
    if (cam_devs[p->cam].pattern) {
        i64 due = p->next; for (i64 bo = 0; ntk_now100() < due; ) { if (ut_multi()) { ntk_watch_reset(); ut_sleep_bo(&bo, 1, due, 20000); } else usleep(2000); }
        p->next = due + p->interval; if (p->next < ntk_now100()) p->next = ntk_now100() + p->interval;
        used = p->fmt.size; if (extent < used || !data) return (NTSTATUS)0xC0000023; cam_pattern(data, p->fmt.w, p->fmt.h, p->pic); ts = due;
    } else {
        struct pollfd pf = { p->fd, POLLIN, 0 }; i64 dl = ntk_now100() + 20000000;   /* 2 s */
        for (i64 bo = 0; poll(&pf, 1, 0) == 0; ) { if (ntk_now100() >= dl) { fprintf(stderr, "[cam] no frame for 2 s\n"); return (NTSTATUS)0xC00000B5; }   /* STATUS_IO_TIMEOUT */
            if (ut_multi()) { ntk_watch_reset(); ntk_watch_fd(p->fd); ut_sleep_bo(&bo, 0, 0, 20000); } else usleep(2000); }
        struct v4l2_buffer vb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (cam_xioctl(p->fd, VIDIOC_DQBUF, &vb)) { fprintf(stderr, "[cam] DQBUF: %s\n", strerror(errno)); return errno == EAGAIN ? (NTSTATUS)0xC00000B5 : (NTSTATUS)0xC0000185; }
        used = vb.bytesused; if (used > extent) used = extent;
        if (data && vb.index < (u32)p->nbuf) memcpy(data, p->mm[vb.index], used);
        ts = ntk_now100(); cam_xioctl(p->fd, VIDIOC_QBUF, &vb);
    }
    *(u32 *)(out + 36) = used;                                                     /* DataUsed */
    *(i64 *)(out + 8) = ts - p->t0; *(u32 *)(out + 16) = 1; *(u32 *)(out + 20) = 1; /* PresentationTime */
    *(i64 *)(out + 24) = p->interval;                                              /* Duration */
    *(u32 *)(out + (w64 ? 48 : 44)) = 0x111;                                       /* SPLICEPOINT | TIMEVALID | DURATIONVALID */
    if (hsz >= hdr + 24 && outlen >= hdr + 24) { *(i64 *)(out + hdr + 8) = (i64)p->pic; *(i64 *)(out + hdr + 16) = 0; }   /* KS_FRAME_INFO PictureNumber, DropCount */
    { static int ct = -1; if (ct < 0) ct = getenv("NT_CAMTRACE") != NULL; if (ct) fprintf(stderr, "[cam] frame %llu used=%u extent=%u hsz=%u outlen=%u\n", (unsigned long long)p->pic, used, extent, hsz, outlen); }
    p->pic++; *info = hsz <= outlen ? hsz : outlen; return ST_OK;
}
static NTSTATUS cam_ioctl(struct handle *h, u32 code, u8 *in, u32 inlen, u8 *out, u32 outlen, u64 *info)
{
    *info = 0;
    { static int ct = -1; if (ct < 0) ct = getenv("NT_CAMTRACE") != NULL; if (ct && code == 0x2F0003 && in && inlen >= 24) fprintf(stderr, "[cam] %s property %08x id %u flags %#x out %u\n", cam_pin_of(h) ? "pin" : "filter", *(u32 *)in, *(u32 *)(in + 16), *(u32 *)(in + 20), outlen); }
    if (code == 0x2F0003) return cam_property(h, in, inlen, out, outlen, info);   /* IOCTL_KS_PROPERTY */
    if (code == 0x2F4017) return cam_read(h, out, outlen, info);                   /* IOCTL_KS_READ_STREAM */
    return (NTSTATUS)0xC0000010;                                                    /* STATUS_INVALID_DEVICE_REQUEST (methods, events) */
}
