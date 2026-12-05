/* Experimental windows.ui.composition.dll: objects can be created, linked and
 * bound to a window, but NOTHING IS DRAWN.  Anything not implemented returns
 * E_NOTIMPL and logs a "WUC:" line, so a trace shows what an app needs next.
 * x86_64 only: the generic stubs rely on the caller cleaning up arguments.
 *
 * x86_64-w64-mingw32-gcc -O2 -s -shared -nostdlib -e DllMain \
 *   -o windows.ui.composition.dll wuc.c wuc.def -lkernel32 -luser32 -lntdll
 */
#include <windows.h>
#include <stdint.h>

ULONG __cdecl DbgPrint(const char *fmt, ...);
#define LOG(...) DbgPrint("WUC: " __VA_ARGS__)
#define SLOTS 48
#define MAXIF 6

typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } ID_;
#define IDDEF(n,a,b,c,...) static const ID_ n = {a,b,c,{__VA_ARGS__}}
IDDEF(id_unknown,   0x00000000,0,0, 0xc0,0,0,0,0,0,0,0x46);
IDDEF(id_inspect,   0xaf86e2e0,0xb12d,0x4c6a, 0x9c,0x5a,0xd7,0xaa,0x65,0x10,0x1e,0x90);
IDDEF(id_agile,     0x94ea2b94,0xe9cc,0x49e0, 0xc0,0xff,0xee,0x64,0xca,0x8f,0x5b,0x90);
IDDEF(id_coreapp,   0x0aacf7a4,0x5e1d,0x49df, 0x80,0x34,0xfb,0x6a,0x68,0xbc,0x5e,0xd1);
IDDEF(id_actfac,    0x00000035,0,0, 0xc0,0,0,0,0,0,0,0x46);
IDDEF(id_compositor,0xb403ca50,0x7f8c,0x4e83, 0x98,0x5f,0xcc,0x45,0x06,0x00,0x36,0xd8);
IDDEF(id_object,    0xbcb4ad45,0x7609,0x4550, 0x93,0x4f,0x16,0x00,0x2a,0x68,0xfd,0xed);
IDDEF(id_visual,    0x117e202d,0xa859,0x4c89, 0x87,0x3b,0xc2,0xaa,0x56,0x67,0x88,0xe3);
IDDEF(id_visual2,   0x3052b611,0x56c3,0x4c3e, 0x8b,0xf3,0xf6,0xe1,0xad,0x47,0x3f,0x06);
IDDEF(id_container, 0x02f6bc74,0xed20,0x4773, 0xaf,0xe6,0xd4,0x9b,0x4a,0x93,0xdb,0x32);
IDDEF(id_sprite,    0x08e05581,0x1ad1,0x4f97, 0x97,0x57,0x40,0x2d,0x76,0xe4,0x23,0x3b);
IDDEF(id_collection,0x8b745505,0xfd3e,0x4a98, 0x84,0xa8,0xe9,0x49,0x46,0x8c,0x6b,0xcb);
IDDEF(id_target,    0xa1bea8ba,0xd726,0x4663, 0x81,0x29,0x6b,0x5e,0x79,0x27,0xff,0xa6);
IDDEF(id_brush,     0xab0d7608,0x30c0,0x40e9, 0xb5,0x68,0xb6,0x0a,0x6b,0xd1,0xfb,0x46);
IDDEF(id_colorbrush,0x2b264c5e,0xbf35,0x4831, 0x86,0x42,0xcf,0x70,0xc2,0x0f,0xff,0x2f);
IDDEF(id_surfbrush, 0xad016d79,0x1e4c,0x4c0d, 0x9c,0x29,0x83,0x33,0x8c,0x87,0xc1,0x62);
IDDEF(id_deskinterop,0x29e691fa,0x4567,0x4dca, 0xb3,0x19,0xd0,0xf2,0x07,0xeb,0x68,0x07);
IDDEF(id_interop,   0x25297d5c,0x3ad4,0x4c9c, 0xb5,0xcf,0xe3,0x6a,0x38,0x51,0x23,0x30);
IDDEF(id_gfxdevice, 0xfb22c6e1,0x80a2,0x4667, 0x99,0x36,0xdb,0xea,0xf6,0xee,0xfe,0x95);
IDDEF(id_compositor2,0x735081dc,0x5e24,0x45da, 0xa3,0x8f,0xe3,0x2c,0xc3,0x49,0xa9,0xa0);
IDDEF(id_drawsurface,0xa166c300,0xfad0,0x4d11, 0x9e,0x67,0xe4,0x33,0x16,0x2f,0xf4,0x9e);
IDDEF(id_surface,   0x1527540d,0x42c7,0x47a6, 0xa4,0x08,0x66,0x8f,0x79,0xa9,0x0d,0xfb);
IDDEF(id_surfinterop,0xfd04e6e3,0xfe0c,0x4c3c, 0xab,0x19,0xa0,0x76,0x01,0xa5,0x76,0xee);
IDDEF(id_d2ddevice, 0x47dd575d,0xac05,0x4cdd, 0x80,0x49,0x9b,0x02,0xcd,0x16,0xf4,0x4c);
IDDEF(id_d2dcontext,0xe8f7fe7a,0x191c,0x466d, 0xad,0x95,0x97,0x56,0x78,0xbd,0xa9,0x98);
IDDEF(id_desktarget,0x6329d6ca,0x3366,0x490e, 0x9d,0xb3,0x25,0x31,0x29,0x29,0xac,0x51);

struct obj;
struct itf { void **vtbl; struct obj *obj; const char *name; const ID_ *iid; };
struct obj {
    LONG ref; const char *cls; int nif; struct itf itf[MAXIF];
    struct obj *compositor;
    void *held;                      /* target root, sprite brush or rendering device */
    void *dc;                        /* a drawing surface between BeginDraw and EndDraw */
    void **kids; int nkids, capkids; /* visual collection */
    struct obj *collection, *owner;
    uint32_t color; BOOL topmost; HWND window;
    struct size_f { float w, h; } size;
};

static int same(const void *x, const ID_ *y)
{ const uint64_t *a = x, *b = (const void *)y; return a[0] == b[0] && a[1] == b[1]; }

typedef struct { void **vtbl; } unk;
static void addref(void *p) { if (p) ((ULONG (*)(void *))((unk *)p)->vtbl[1])(p); }
static void release(void *p) { if (p) ((ULONG (*)(void *))((unk *)p)->vtbl[2])(p); }

/* one distinct stub per vtable slot, so the log names the slot */
static HRESULT unimpl(struct itf *i, int slot)
{ LOG("NOTIMPL %s %s slot %d\n", i->obj->cls, i->name, slot); return E_NOTIMPL; }
#define S(n) static HRESULT stub##n(struct itf *i) { return unimpl(i, n); }
#define ALL(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) \
 X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) \
 X(25) X(26) X(27) X(28) X(29) X(30) X(31) X(32) X(33) X(34) X(35) X(36) X(37) \
 X(38) X(39) X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47)
ALL(S)
#define P(n) (void *)stub##n,
static void *const stubs[SLOTS] = { ALL(P) };

static HRESULT obj_QueryInterface(struct itf *i, const ID_ *iid, void **out)
{
    struct obj *o = i->obj; int n;
    if (!out) return E_POINTER;
    *out = NULL;
    if (same(iid, &id_unknown) || same(iid, &id_inspect) || same(iid, &id_agile))
        *out = &o->itf[0];
    else for (n = 0; n < o->nif; n++)
        if (o->itf[n].iid && same(iid, o->itf[n].iid)) { *out = &o->itf[n]; break; }
    if (!*out) {
        LOG("QI missing on %s: {%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\n", o->cls,
            iid->a, iid->b, iid->c, iid->d[0], iid->d[1], iid->d[2], iid->d[3],
            iid->d[4], iid->d[5], iid->d[6], iid->d[7]);
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&o->ref);
    return S_OK;
}
static ULONG obj_AddRef(struct itf *i) { return InterlockedIncrement(&i->obj->ref); }
static ULONG obj_Release(struct itf *i)
{
    struct obj *o = i->obj; ULONG r = InterlockedDecrement(&o->ref); int n;
    if (r) return r;
    release(o->held);
    release(o->dc);
    for (n = 0; n < o->nkids; n++) release(o->kids[n]);
    if (o->kids) HeapFree(GetProcessHeap(), 0, o->kids);
    if (o->collection) obj_Release(&o->collection->itf[0]);
    if (o->compositor) obj_Release(&o->compositor->itf[0]);
    for (n = 0; n < o->nif; n++) HeapFree(GetProcessHeap(), 0, o->itf[n].vtbl);
    HeapFree(GetProcessHeap(), 0, o);
    return 0;
}
static HRESULT obj_GetIids(struct itf *i, ULONG *n, void **ids) { return unimpl(i, 3); }
static HRESULT obj_GetRuntimeClassName(struct itf *i, void **out)
{
    static HRESULT (WINAPI *create)(const WCHAR *, UINT32, void **);
    WCHAR w[128]; int n = 0;
    while (i->obj->cls[n] && n < 127) { w[n] = i->obj->cls[n]; n++; }
    if (!create) create = (void *)GetProcAddress(LoadLibraryA("combase.dll"), "WindowsCreateString");
    return create ? create(w, n, out) : E_FAIL;
}
static HRESULT obj_GetTrustLevel(struct itf *i, int *level) { *level = 0; return S_OK; }

static struct obj *new_obj(const char *cls, struct obj *compositor)
{
    struct obj *o = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*o));
    if (!o) return NULL;
    o->ref = 1; o->cls = cls;
    if (compositor) { InterlockedIncrement(&compositor->ref); o->compositor = compositor; }
    return o;
}
/* inspectable = FALSE for classic COM interfaces, whose methods start at slot 3 */
static void **add_itf(struct obj *o, const ID_ *iid, const char *name, BOOL inspectable)
{
    void **v = HeapAlloc(GetProcessHeap(), 0, SLOTS * sizeof(*v));
    struct itf *i = &o->itf[o->nif++];
    CopyMemory(v, stubs, sizeof(stubs));
    v[0] = (void *)obj_QueryInterface; v[1] = (void *)obj_AddRef; v[2] = (void *)obj_Release;
    if (inspectable) {
        v[3] = (void *)obj_GetIids; v[4] = (void *)obj_GetRuntimeClassName;
        v[5] = (void *)obj_GetTrustLevel;
    }
    i->vtbl = v; i->obj = o; i->name = name; i->iid = iid;
    return v;
}

/* ICompositionObject */
static HRESULT co_get_Compositor(struct itf *i, void **out)
{
    struct obj *c = i->obj->compositor ? i->obj->compositor : i->obj;
    InterlockedIncrement(&c->ref); *out = &c->itf[0]; return S_OK;
}
static void add_composition_object(struct obj *o)
{ add_itf(o, &id_object, "ICompositionObject", TRUE)[6] = (void *)co_get_Compositor; }

/* property setters we accept and ignore (nothing is drawn) */
static HRESULT accept_put(struct itf *i)
{ LOG("accepted and ignored: %s %s property write\n", i->obj->cls, i->name); return S_OK; }

/* shared getter/setter for the one object an object holds */
static HRESULT held_get(struct itf *i, void **out)
{ addref(i->obj->held); *out = i->obj->held; return S_OK; }
static HRESULT held_put(struct itf *i, void *v)
{
    addref(v); release(i->obj->held); i->obj->held = v;
    LOG("%s %s set to %p (not drawn)\n", i->obj->cls, i->name, v);
    return S_OK;
}

/* IVisualCollection */
static HRESULT vc_get_Count(struct itf *i, INT32 *n) { *n = i->obj->nkids; return S_OK; }
static int vc_find(struct obj *o, void *v)
{ int n; for (n = 0; n < o->nkids; n++) if (o->kids[n] == v) return n; return -1; }
static HRESULT vc_insert(struct obj *o, void *v, int at)
{
    int n;
    if (!v || at < 0) return E_INVALIDARG;
    if (o->nkids == o->capkids) {
        int cap = o->capkids ? o->capkids * 2 : 8;
        void **k = o->kids ? HeapReAlloc(GetProcessHeap(), 0, o->kids, cap * sizeof(*k))
                           : HeapAlloc(GetProcessHeap(), 0, cap * sizeof(*k));
        if (!k) return E_OUTOFMEMORY;
        o->kids = k; o->capkids = cap;
    }
    for (n = o->nkids; n > at; n--) o->kids[n] = o->kids[n - 1];
    addref(v); o->kids[at] = v; o->nkids++;
    return S_OK;
}
static HRESULT vc_InsertAtTop(struct itf *i, void *v) { return vc_insert(i->obj, v, i->obj->nkids); }
static HRESULT vc_InsertAtBottom(struct itf *i, void *v) { return vc_insert(i->obj, v, 0); }
static HRESULT vc_InsertAbove(struct itf *i, void *v, void *sib)
{ int n = vc_find(i->obj, sib); return n < 0 ? E_INVALIDARG : vc_insert(i->obj, v, n + 1); }
static HRESULT vc_InsertBelow(struct itf *i, void *v, void *sib)
{ return vc_insert(i->obj, v, vc_find(i->obj, sib)); }
static HRESULT vc_Remove(struct itf *i, void *v)
{
    struct obj *o = i->obj; int n = vc_find(o, v);
    if (n < 0) return E_INVALIDARG;
    for (; n + 1 < o->nkids; n++) o->kids[n] = o->kids[n + 1];
    o->nkids--; release(v); return S_OK;
}
static HRESULT vc_RemoveAll(struct itf *i)
{ struct obj *o = i->obj; while (o->nkids) release(o->kids[--o->nkids]); return S_OK; }

static HRESULT cv_get_Children(struct itf *i, void **out)
{
    struct obj *o = i->obj;
    if (!o->collection) {
        struct obj *c = new_obj("Windows.UI.Composition.VisualCollection", o->compositor);
        void **v = add_itf(c, &id_collection, "IVisualCollection", TRUE);
        v[6] = (void *)vc_get_Count; v[7] = (void *)vc_InsertAbove;
        v[8] = (void *)vc_InsertAtBottom; v[9] = (void *)vc_InsertAtTop;
        v[10] = (void *)vc_InsertBelow; v[11] = (void *)vc_Remove; v[12] = (void *)vc_RemoveAll;
        add_composition_object(c);
        o->collection = c;
    }
    obj_AddRef(&o->collection->itf[0]); *out = &o->collection->itf[0]; return S_OK;
}

/* visuals: the returned pointer is the runtime class's default interface */
static void add_visual(struct obj *o)
{
    static const int puts[] = {7,9,11,13,15,17,19,21,23,25,28,30,32,34,36,38};
    void **v = add_itf(o, &id_visual, "IVisual", TRUE); unsigned n;
    for (n = 0; n < sizeof(puts) / sizeof(*puts); n++) v[puts[n]] = (void *)accept_put;
    /* ParentForTransform, RelativeOffsetAdjustment, RelativeSizeAdjustment */
    v = add_itf(o, &id_visual2, "IVisual2", TRUE);
    for (n = 7; n <= 11; n += 2) v[n] = (void *)accept_put;
}
static HRESULT make_visual(struct obj *compositor, BOOL sprite, void **out)
{
    struct obj *o = new_obj(sprite ? "Windows.UI.Composition.SpriteVisual"
                                   : "Windows.UI.Composition.ContainerVisual", compositor);
    if (!o) return E_OUTOFMEMORY;
    if (sprite) {
        void **v = add_itf(o, &id_sprite, "ISpriteVisual", TRUE);
        v[6] = (void *)held_get; v[7] = (void *)held_put;
    }
    add_itf(o, &id_container, "IContainerVisual", TRUE)[6] = (void *)cv_get_Children;
    add_visual(o);
    add_composition_object(o);
    LOG("created %s %p\n", o->cls, o);
    *out = &o->itf[0];
    return S_OK;
}

/* brushes */
static HRESULT cb_get_Color(struct itf *i, uint32_t *c) { *c = i->obj->color; return S_OK; }
static HRESULT cb_put_Color(struct itf *i, uint32_t c) { i->obj->color = c; return S_OK; }
static HRESULT make_color_brush(struct obj *compositor, uint32_t color, void **out)
{
    struct obj *o = new_obj("Windows.UI.Composition.CompositionColorBrush", compositor);
    void **v;
    if (!o) return E_OUTOFMEMORY;
    v = add_itf(o, &id_colorbrush, "ICompositionColorBrush", TRUE);
    v[6] = (void *)cb_get_Color; v[7] = (void *)cb_put_Color; o->color = color;
    add_itf(o, &id_brush, "ICompositionBrush", TRUE);
    add_composition_object(o);
    LOG("created color brush %08x\n", color);
    *out = &o->itf[0];
    return S_OK;
}

static HRESULT ca_add_event(struct itf *i, void *handler, int64_t *token);
static HRESULT ca_remove_event(struct itf *i, int64_t token);
/* ICompositionGraphicsDevice::CreateDrawingSurface: a surface that knows its size and format.  Nothing can be drawn into it yet: a QI for
   the drawing interop is logged as missing. */
typedef struct size_f size_f;
static HRESULT ds_get_AlphaMode(struct itf *i, int *v) { *v = (int)i->obj->topmost; return S_OK; }
static HRESULT ds_get_PixelFormat(struct itf *i, int *v) { *v = (int)i->obj->color; return S_OK; }
static HRESULT ds_get_Size(struct itf *i, size_f *v) { *v = i->obj->size; return S_OK; }
/* ICompositionDrawingSurfaceInterop.  BeginDraw hands out a real Direct2D device context from the app's device, with no target bound: its
   drawing calls are harmless and nothing reaches a surface.  Only ID2D1DeviceContext is offered. */
static HRESULT si_BeginDraw(struct itf *i, const RECT *r, const ID_ *iid, void **update, POINT *offset)
{
    struct obj *o = i->obj; void *dev = NULL, *dc = NULL; HRESULT hr;
    if (!update || !offset) return E_POINTER;
    *update = NULL; offset->x = offset->y = 0;
    if (!same(iid, &id_d2dcontext) || !o->held || o->dc) {
        LOG("BeginDraw refused: {%08x-%04x-%04x} device %p already drawing %d\n", iid->a, iid->b, iid->c, o->held, o->dc != NULL);
        return E_NOTIMPL;
    }
    hr = ((HRESULT (*)(void *, const ID_ *, void **))((unk *)o->held)->vtbl[0])(o->held, &id_d2ddevice, &dev);
    if (FAILED(hr)) { LOG("the rendering device is not an ID2D1Device (%08lx)\n", hr); return hr; }
    hr = ((HRESULT (*)(void *, int, void **))((unk *)dev)->vtbl[4])(dev, 0, &dc);     /* ID2D1Device::CreateDeviceContext */
    release(dev);
    if (FAILED(hr)) { LOG("CreateDeviceContext failed %08lx\n", hr); return hr; }
    ((void (*)(void *))((unk *)dc)->vtbl[48])(dc);                                    /* ID2D1RenderTarget::BeginDraw */
    addref(dc); o->dc = dc; *update = dc;
    return S_OK;
}
static HRESULT si_EndDraw(struct itf *i)
{
    struct obj *o = i->obj;
    if (!o->dc) return E_UNEXPECTED;
    ((HRESULT (*)(void *, void *, void *))((unk *)o->dc)->vtbl[49])(o->dc, NULL, NULL);   /* fails for want of a target: expected */
    release(o->dc); o->dc = NULL;
    return S_OK;
}
static HRESULT si_Resize(struct itf *i, SIZE size) { i->obj->size.w = size.cx; i->obj->size.h = size.cy; return S_OK; }
static HRESULT gd_CreateDrawingSurface(struct itf *i, size_f size, int format, int alpha, void **out)
{
    struct obj *o; void **v;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(o = new_obj("Windows.UI.Composition.CompositionDrawingSurface", i->obj->compositor))) return E_OUTOFMEMORY;
    o->size = size; o->color = format; o->topmost = alpha;
    v = add_itf(o, &id_drawsurface, "ICompositionDrawingSurface", TRUE);
    v[6] = (void *)ds_get_AlphaMode; v[7] = (void *)ds_get_PixelFormat; v[8] = (void *)ds_get_Size;
    add_itf(o, &id_surface, "ICompositionSurface", TRUE);
    { void **si = add_itf(o, &id_surfinterop, "ICompositionDrawingSurfaceInterop", FALSE);
      si[3] = (void *)si_BeginDraw; si[4] = (void *)si_EndDraw; si[5] = (void *)si_Resize; }
    addref(i->obj->held); o->held = i->obj->held;
    add_composition_object(o);
    LOG("drawing surface %dx%d format %d (nothing drawn)\n", (int)size.w, (int)size.h, format);
    *out = &o->itf[0];
    return S_OK;
}

/* ICompositorInterop::CreateGraphicsDevice: an ICompositionGraphicsDevice that accepts nothing yet (its methods log E_NOTIMPL) */
static HRESULT ci_CreateGraphicsDevice(struct itf *i, void *rendering_device, void **out)
{
    struct obj *o;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(o = new_obj("Windows.UI.Composition.CompositionGraphicsDevice", i->obj))) return E_OUTOFMEMORY;
    { void **v = add_itf(o, &id_gfxdevice, "ICompositionGraphicsDevice", TRUE);
      v[6] = (void *)gd_CreateDrawingSurface;
      v[7] = (void *)ca_add_event; v[8] = (void *)ca_remove_event;   /* RenderingDeviceReplaced: the device is never replaced */
      v[9] = (void *)held_get; }
    addref(rendering_device); o->held = rendering_device;
    add_composition_object(o);
    LOG("graphics device for %p (nothing drawn)\n", rendering_device);
    *out = &o->itf[0];
    return S_OK;
}


/* A class nothing is drawn for and nothing reads from: its default interface accepts every call (S_OK, outputs untouched) and it answers
   every QueryInterface with itself.  Only for the ICompositor2 factory methods an app may call while setting a window up. */
static HRESULT sink_ok(struct itf *i) { return S_OK; }
static HRESULT sink_QI(struct itf *i, const ID_ *iid, void **out)
{
    if (!out) return E_POINTER; *out = &i->obj->itf[0]; InterlockedIncrement(&i->obj->ref); return S_OK;
}
static HRESULT make_sink(struct obj *compositor, const char *cls, void **out)
{
    struct obj *o; void **v; int n;
    if (!out) return E_POINTER;
    if (!(o = new_obj(cls, compositor))) return E_OUTOFMEMORY;
    v = add_itf(o, &id_object, cls, TRUE);
    for (n = 6; n < SLOTS; n++) v[n] = (void *)sink_ok;
    v[0] = (void *)sink_QI; v[6] = (void *)co_get_Compositor;
    LOG("created %s %p (accepts everything, draws nothing)\n", cls, o);
    *out = &o->itf[0]; return S_OK;
}
#define SINKF(name, cls) static HRESULT name(struct itf *i, void **out) { return make_sink(i->obj, cls, out); }
SINKF(c2_AmbientLight, "Windows.UI.Composition.AmbientLight")
SINKF(c2_AnimationGroup, "Windows.UI.Composition.CompositionAnimationGroup")
SINKF(c2_BackdropBrush, "Windows.UI.Composition.CompositionBackdropBrush")
SINKF(c2_DistantLight, "Windows.UI.Composition.DistantLight")
SINKF(c2_DropShadow, "Windows.UI.Composition.DropShadow")
SINKF(c2_ImplicitAnimations, "Windows.UI.Composition.ImplicitAnimationCollection")
SINKF(c2_LayerVisual, "Windows.UI.Composition.LayerVisual")
SINKF(c2_MaskBrush, "Windows.UI.Composition.CompositionMaskBrush")
SINKF(c2_NineGridBrush, "Windows.UI.Composition.CompositionNineGridBrush")
SINKF(c2_PointLight, "Windows.UI.Composition.PointLight")
SINKF(c2_SpotLight, "Windows.UI.Composition.SpotLight")
SINKF(c2_StepEasing, "Windows.UI.Composition.StepEasingFunction")

/* ICompositor */
static HRESULT c_CreateColorBrush(struct itf *i, void **out) { return make_color_brush(i->obj, 0, out); }
static HRESULT c_CreateColorBrushWithColor(struct itf *i, uint32_t c, void **out)
{ return make_color_brush(i->obj, c, out); }
static HRESULT c_CreateContainerVisual(struct itf *i, void **out) { return make_visual(i->obj, FALSE, out); }
static HRESULT c_CreateSpriteVisual(struct itf *i, void **out) { return make_visual(i->obj, TRUE, out); }

/* surface brushes: nothing is painted, so the surface is not kept */
static HRESULT c_CreateSurfaceBrush(struct itf *i, void **out) { return make_sink(i->obj, "Windows.UI.Composition.CompositionSurfaceBrush", out); }
static HRESULT c_CreateSurfaceBrushWithSurface(struct itf *i, void *surface, void **out) { return c_CreateSurfaceBrush(i, out); }

/* ICompositorDesktopInterop::CreateDesktopWindowTarget */
static HRESULT dt_get_IsTopmost(struct itf *i, BYTE *b) { *b = i->obj->topmost; return S_OK; }
static HRESULT di_CreateDesktopWindowTarget(struct itf *i, HWND hwnd, BOOL topmost, void **out)
{
    struct obj *o; void **v;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsWindow(hwnd)) return E_INVALIDARG;
    if (!(o = new_obj("Windows.UI.Composition.Desktop.DesktopWindowTarget", i->obj)))
        return E_OUTOFMEMORY;
    o->window = hwnd; o->topmost = topmost;
    add_itf(o, &id_desktarget, "IDesktopWindowTarget", TRUE)[6] = (void *)dt_get_IsTopmost;
    v = add_itf(o, &id_target, "ICompositionTarget", TRUE);
    v[6] = (void *)held_get; v[7] = (void *)held_put;
    add_composition_object(o);
    LOG("window target for hwnd %p topmost %d (not drawn)\n", hwnd, topmost);
    *out = &o->itf[0];
    return S_OK;
}

static HRESULT make_compositor(void **out)
{
    struct obj *o = new_obj("Windows.UI.Composition.Compositor", NULL);
    void **v;
    if (!o) return E_OUTOFMEMORY;
    v = add_itf(o, &id_compositor, "ICompositor", TRUE);
    v[7] = (void *)c_CreateColorBrush; v[8] = (void *)c_CreateColorBrushWithColor;
    v[9] = (void *)c_CreateContainerVisual; v[22] = (void *)c_CreateSpriteVisual;
    v[23] = (void *)c_CreateSurfaceBrush; v[24] = (void *)c_CreateSurfaceBrushWithSurface;
    /* ICompositorInterop (CreateCompositionSurfaceForHandle, ...ForSwapChain, CreateGraphicsDevice): known, not implemented yet, so that a
       trace names the first call an app makes on it */
    { void **c2 = add_itf(o, &id_compositor2, "ICompositor2", TRUE);
      c2[6] = (void *)c2_AmbientLight; c2[7] = (void *)c2_AnimationGroup; c2[8] = (void *)c2_BackdropBrush; c2[9] = (void *)c2_DistantLight;
      c2[10] = (void *)c2_DropShadow; c2[11] = (void *)c2_ImplicitAnimations; c2[12] = (void *)c2_LayerVisual; c2[13] = (void *)c2_MaskBrush;
      c2[14] = (void *)c2_NineGridBrush; c2[15] = (void *)c2_PointLight; c2[16] = (void *)c2_SpotLight; c2[17] = (void *)c2_StepEasing; }
    add_itf(o, &id_interop, "ICompositorInterop", FALSE)[5] = (void *)ci_CreateGraphicsDevice;
    add_itf(o, &id_deskinterop, "ICompositorDesktopInterop", FALSE)[3] =
        (void *)di_CreateDesktopWindowTarget;
    add_composition_object(o);
    LOG("created Compositor %p\n", o);
    *out = &o->itf[0];
    return S_OK;
}

static HRESULT f_ActivateInstance(struct itf *i, void **out) { return make_compositor(out); }

/* Windows.ApplicationModel.Core.CoreApplication, same experiment DLL.  Desktop
 * processes here are never suspended, so a subscription is accepted and its
 * handler is never called (or kept).  Everything else stays E_NOTIMPL. */
static HRESULT ca_add_event(struct itf *i, void *handler, int64_t *token)
{
    static LONG next;
    if (!handler || !token) return E_POINTER;
    *token = InterlockedIncrement(&next);
    LOG("CoreApplication event subscription accepted (never fires)\n");
    return S_OK;
}
static HRESULT ca_remove_event(struct itf *i, int64_t token) { return S_OK; }
/* CoreApplication.Properties: one process-wide PropertySet, wintypes' own */
static HRESULT ca_get_Properties(struct itf *i, void **out)
{
    static const ID_ id_propset = {0x8a43ed9f,0xf4e6,0x4421,{0xac,0xf9,0x1d,0xab,0x29,0x86,0x82,0x0c}};
    static const WCHAR cls[] = L"Windows.Foundation.Collections.PropertySet";
    static void *shared;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!shared) {
        HMODULE cb = LoadLibraryA("combase.dll");
        HRESULT (WINAPI *create)(const WCHAR *, UINT32, void **) = (void *)GetProcAddress(cb, "WindowsCreateString");
        HRESULT (WINAPI *activate)(void *, void **) = (void *)GetProcAddress(cb, "RoActivateInstance");
        HRESULT (WINAPI *del)(void *) = (void *)GetProcAddress(cb, "WindowsDeleteString");
        void *name = NULL, *inst = NULL, *set = NULL; HRESULT hr;
        if (FAILED(hr = create(cls, lstrlenW(cls), &name))) return hr;
        hr = activate(name, &inst); del(name);
        if (SUCCEEDED(hr)) {
            hr = ((HRESULT (*)(void *, const ID_ *, void **))((unk *)inst)->vtbl[0])(inst, &id_propset, &set);
            release(inst);
        }
        if (FAILED(hr)) { LOG("PropertySet failed %08lx\n", hr); return hr; }
        if (InterlockedCompareExchangePointer(&shared, set, NULL)) release(set);
    }
    addref(shared); *out = shared; return S_OK;
}
static HRESULT make_coreapp(void **out)
{
    struct obj *o = new_obj("Windows.ApplicationModel.Core.CoreApplication", NULL);
    void **v;
    if (!o) return E_OUTOFMEMORY;
    add_itf(o, &id_actfac, "IActivationFactory", TRUE);
    v = add_itf(o, &id_coreapp, "ICoreApplication", TRUE);
    v[7] = v[9] = (void *)ca_add_event; v[8] = v[10] = (void *)ca_remove_event;
    v[11] = (void *)ca_get_Properties;
    *out = &o->itf[0];
    return S_OK;
}

HRESULT WINAPI DllGetActivationFactory(void *classid, void **out)
{
    static const WCHAR *(WINAPI *raw)(void *, UINT32 *);
    const WCHAR *name; struct obj *o;
    if (!raw) raw = (void *)GetProcAddress(LoadLibraryA("combase.dll"), "WindowsGetStringRawBuffer");
    *out = NULL;
    name = raw ? raw(classid, NULL) : NULL;
    if (name && !lstrcmpW(name, L"Windows.ApplicationModel.Core.CoreApplication"))
        return make_coreapp(out);
    if (!name || lstrcmpW(name, L"Windows.UI.Composition.Compositor")) {
        LOG("no factory for %ls\n", name ? name : L"?");
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    if (!(o = new_obj("CompositorFactory", NULL))) return E_OUTOFMEMORY;
    add_itf(o, &id_actfac, "IActivationFactory", TRUE)[6] = (void *)f_ActivateInstance;
    *out = &o->itf[0];
    return S_OK;
}
HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, void *r) { return TRUE; }
