/* Experimental windows.ui.composition.dll, with a small software compositor.  A desktop window target on a layered window is drawn: its
 * tree of container and sprite visuals (offset, size, relative adjustments, scale, opacity, visibility) filled with color, surface and mask
 * brushes, the surfaces being drawing surfaces the app draws into with Direct2D.  The result goes to the window with UpdateLayeredWindow
 * after a change, and again whenever the window is painted, resized or shown.  A target on any other window is not drawn: there the app's
 * own GDI or swap chain content is what shows.  Animations, clips, effects and transforms other than scale are not drawn.
 * A layered child window is drawn over a backdrop copied from the screen column just left of it: there is no compositor to show what lies
 * beneath (a child clips its siblings away), and in the title bars this is for (Teams' caption buttons) that column is the same strip.
 * Anything not implemented returns E_NOTIMPL and logs a "WUC:" line, so a trace shows what an app needs next.
 * x86_64 only: the generic stubs rely on the caller cleaning up arguments.
 *
 * x86_64-w64-mingw32-gcc -O2 -s -shared -nostdlib -e DllMain \
 *   -fno-tree-loop-distribute-patterns -o windows.ui.composition.dll wuc.c wuc.def -lkernel32 -luser32 -lgdi32 -lntdll
 */
#include <windows.h>
#include <stdint.h>
#include <d2d1_1.h>   /* types only: its C vtables are incomplete, so Direct2D is called by vtable slot, as everything else here */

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
IDDEF(id_maskbrush, 0x522cf09e,0xbe6b,0x4f41, 0xbe,0x49,0xf9,0x22,0x6d,0x47,0x1b,0x4a);

struct obj;
struct itf { void **vtbl; struct obj *obj; const char *name; const ID_ *iid; };
struct v2 { float x, y; };
struct v3 { float x, y, z; };
struct obj {
    LONG ref; const char *cls; int nif; struct itf itf[MAXIF];
    struct obj *compositor;
    void *held;                      /* target root, sprite brush, rendering device, surface brush's surface, mask brush's mask */
    void *held2;                     /* mask brush's source */
    void *dc;                        /* a drawing surface between BeginDraw and EndDraw */
    void **kids; int nkids, capkids; /* visual collection */
    struct obj *collection, *owner;
    uint32_t color; BOOL topmost; HWND window;
    struct size_f { float w, h; } size;
    struct itf *fallback;            /* answers a QueryInterface for an interface not implemented: accepts every call */
    /* visual */
    struct v3 offset, roffset, scale, center; struct v2 vsize, rsize; float opacity; BOOL hidden;
    /* surface brush: stretch (None, Fill, Uniform, UniformToFill) and alignment ratios */
    int stretch; float halign, valign;
    /* drawing surface: its Direct2D target, a CPU-readable copy and the pixels (premultiplied BGRA) */
    void *target, *readback; BYTE *px; int pw, ph;     /* ID2D1Bitmap1 */
    /* desktop window target */
    WNDPROC oldproc; LONG pending; HBITMAP dib; HDC memdc; BYTE *bits; int bw, bh; BOOL drawn;
};
static struct obj *itf_obj(void *p);
static void request_present(void);

/* built with -nostdlib: the compiler's own calls for struct copies and zeroing */
void *memcpy(void *d, const void *s, size_t n) { BYTE *a = d; const BYTE *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, size_t n) { BYTE *a = d; while (n--) *a++ = (BYTE)c; return d; }

/* Direct2D by vtable slot */
#define VT(p, n) (((void **)*(void **)(p))[n])
#define D2D_Release(p) ((ULONG (*)(void *))VT(p, 2))(p)
#define D2DDevice_CreateDeviceContext(d, o, out) ((HRESULT (*)(void *, int, void **))VT(d, 4))(d, o, out)
#define D2DDC_BeginDraw(dc) ((void (*)(void *))VT(dc, 48))(dc)
#define D2DDC_EndDraw(dc) ((HRESULT (*)(void *, void *, void *))VT(dc, 49))(dc, NULL, NULL)
#define D2DDC_CreateBitmap1(dc, sz, p, out) ((HRESULT (*)(void *, D2D1_SIZE_U, const void *, UINT32, const D2D1_BITMAP_PROPERTIES1 *, void **))VT(dc, 57))(dc, sz, NULL, 0, p, out)
#define D2DDC_SetTarget(dc, t) ((void (*)(void *, void *))VT(dc, 74))(dc, t)
#define D2DBitmap_CopyFromBitmap(b, src) ((HRESULT (*)(void *, const void *, void *, const void *))VT(b, 8))(b, NULL, src, NULL)
#define D2DBitmap1_Map(b, o, m) ((HRESULT (*)(void *, int, D2D1_MAPPED_RECT *))VT(b, 14))(b, o, m)
#define D2DBitmap1_Unmap(b) ((HRESULT (*)(void *))VT(b, 15))(b)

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
        LOG("QI %s on %s: {%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\n", o->fallback ? "answered by the sink" : "missing", o->cls,
            iid->a, iid->b, iid->c, iid->d[0], iid->d[1], iid->d[2], iid->d[3],
            iid->d[4], iid->d[5], iid->d[6], iid->d[7]);
        if (!o->fallback) return E_NOINTERFACE;
        *out = o->fallback;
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
    release(o->held2);
    release(o->dc);
    if (o->target) D2D_Release(o->target);
    if (o->readback) D2D_Release(o->readback);
    if (o->px) HeapFree(GetProcessHeap(), 0, o->px);
    if (o->memdc) DeleteDC(o->memdc);
    if (o->dib) DeleteObject(o->dib);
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
    o->opacity = 1.0f; o->scale.x = o->scale.y = o->scale.z = 1.0f; o->stretch = 1; o->halign = o->valign = 0.5f;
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


/* shared getter/setter for the one object an object holds */
static HRESULT held_get(struct itf *i, void **out)
{ addref(i->obj->held); *out = i->obj->held; return S_OK; }
static HRESULT held_put(struct itf *i, void *v)
{
    addref(v); release(i->obj->held); i->obj->held = v;
    request_present();
    return S_OK;
}
static HRESULT held2_get(struct itf *i, void **out) { addref(i->obj->held2); *out = i->obj->held2; return S_OK; }
static HRESULT held2_put(struct itf *i, void *v) { addref(v); release(i->obj->held2); i->obj->held2 = v; request_present(); return S_OK; }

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
    request_present();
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
    o->nkids--; release(v); request_present(); return S_OK;
}
static HRESULT vc_RemoveAll(struct itf *i)
{ struct obj *o = i->obj; while (o->nkids) release(o->kids[--o->nkids]); request_present(); return S_OK; }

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
static HRESULT v_get_IsVisible(struct itf *i, BYTE *b) { *b = !i->obj->hidden; return S_OK; }
static HRESULT v_put_IsVisible(struct itf *i, BYTE b) { i->obj->hidden = !b; request_present(); return S_OK; }
static HRESULT v_get_Offset(struct itf *i, struct v3 *v) { *v = i->obj->offset; return S_OK; }
static HRESULT v_put_Offset(struct itf *i, struct v3 v) { i->obj->offset = v; request_present(); return S_OK; }
static HRESULT v_get_Opacity(struct itf *i, float *f) { *f = i->obj->opacity; return S_OK; }
static HRESULT v_put_Opacity(struct itf *i, float f) { i->obj->opacity = f; request_present(); return S_OK; }
static HRESULT v_get_CenterPoint(struct itf *i, struct v3 *v) { *v = i->obj->center; return S_OK; }
static HRESULT v_put_CenterPoint(struct itf *i, struct v3 v) { i->obj->center = v; request_present(); return S_OK; }
static HRESULT v_get_Scale(struct itf *i, struct v3 *v) { *v = i->obj->scale; return S_OK; }
static HRESULT v_put_Scale(struct itf *i, struct v3 v) { i->obj->scale = v; request_present(); return S_OK; }
static HRESULT v_get_Size(struct itf *i, struct v2 *v) { *v = i->obj->vsize; return S_OK; }
static HRESULT v_put_Size(struct itf *i, struct v2 v) { i->obj->vsize = v; request_present(); return S_OK; }
static HRESULT v_get_Parent(struct itf *i, void **out) { *out = NULL; return S_OK; }
static HRESULT v_get_RelativeOffset(struct itf *i, struct v3 *v) { *v = i->obj->roffset; return S_OK; }
static HRESULT v_put_RelativeOffset(struct itf *i, struct v3 v) { i->obj->roffset = v; request_present(); return S_OK; }
static HRESULT v_get_RelativeSize(struct itf *i, struct v2 *v) { *v = i->obj->rsize; return S_OK; }
static HRESULT v_put_RelativeSize(struct itf *i, struct v2 v) { i->obj->rsize = v; request_present(); return S_OK; }
/* writes that are kept nowhere, by slot, so a trace says which property an app relies on */
#define AP(n) static HRESULT accept##n(struct itf *i) \
    { LOG("accepted and ignored: %s %s slot %d write\n", i->obj->cls, i->name, n); return S_OK; }
AP(7) AP(9) AP(11) AP(15) AP(17) AP(25) AP(28) AP(30) AP(32) AP(38)
static void add_visual(struct obj *o)
{
    void **v = add_itf(o, &id_visual, "IVisual", TRUE);
    /* AnchorPoint, BackfaceVisibility, BorderMode, Clip, CompositeMode, Orientation, RotationAngle(InDegrees), RotationAxis,
       TransformMatrix */
    v[7] = (void *)accept7; v[9] = (void *)accept9; v[11] = (void *)accept11; v[15] = (void *)accept15; v[17] = (void *)accept17;
    v[25] = (void *)accept25; v[28] = (void *)accept28; v[30] = (void *)accept30; v[32] = (void *)accept32; v[38] = (void *)accept38;
    v[12] = (void *)v_get_CenterPoint; v[13] = (void *)v_put_CenterPoint;
    v[18] = (void *)v_get_IsVisible; v[19] = (void *)v_put_IsVisible;
    v[20] = (void *)v_get_Offset; v[21] = (void *)v_put_Offset;
    v[22] = (void *)v_get_Opacity; v[23] = (void *)v_put_Opacity;
    v[26] = (void *)v_get_Parent;
    v[33] = (void *)v_get_Scale; v[34] = (void *)v_put_Scale;
    v[35] = (void *)v_get_Size; v[36] = (void *)v_put_Size;
    /* ParentForTransform (ignored), RelativeOffsetAdjustment, RelativeSizeAdjustment */
    v = add_itf(o, &id_visual2, "IVisual2", TRUE);
    v[7] = (void *)accept7;
    v[8] = (void *)v_get_RelativeOffset; v[9] = (void *)v_put_RelativeOffset;
    v[10] = (void *)v_get_RelativeSize; v[11] = (void *)v_put_RelativeSize;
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
static HRESULT cb_put_Color(struct itf *i, uint32_t c) { i->obj->color = c; request_present(); return S_OK; }
static HRESULT make_color_brush(struct obj *compositor, uint32_t color, void **out)
{
    struct obj *o = new_obj("Windows.UI.Composition.CompositionColorBrush", compositor);
    void **v;
    if (!o) return E_OUTOFMEMORY;
    v = add_itf(o, &id_colorbrush, "ICompositionColorBrush", TRUE);
    v[6] = (void *)cb_get_Color; v[7] = (void *)cb_put_Color; o->color = color;
    add_itf(o, &id_brush, "ICompositionBrush", TRUE);
    add_composition_object(o);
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
/* ICompositionDrawingSurfaceInterop.  BeginDraw hands out a Direct2D device context from the app's device, drawing into a target bitmap
   the size of the surface that keeps its content between draws; EndDraw copies the pixels out for the compositor.  Only
   ID2D1DeviceContext is offered, and only 32-bit BGRA surfaces are drawn. */
static void surface_drop(struct obj *o)
{
    if (o->target) { D2D_Release(o->target); o->target = NULL; }
    if (o->readback) { D2D_Release(o->readback); o->readback = NULL; }
    if (o->px) { HeapFree(GetProcessHeap(), 0, o->px); o->px = NULL; }
    o->pw = o->ph = 0;
}
static HRESULT si_BeginDraw(struct itf *i, const RECT *r, const ID_ *iid, void **update, POINT *offset)
{
    struct obj *o = i->obj; void *dev = NULL, *dc = NULL; HRESULT hr;
    if (!update || !offset) return E_POINTER;
    *update = NULL; offset->x = offset->y = 0;
    if (!same(iid, &id_d2dcontext) || !o->held || o->dc) {
        LOG("BeginDraw refused: {%08x-%04x-%04x} device %p already drawing %d\n", iid->a, iid->b, iid->c, o->held, o->dc != NULL);
        return E_NOTIMPL;
    }
    hr = ((HRESULT (*)(void *, const ID_ *, void **))((unk *)o->held)->vtbl[0])(o->held, &id_d2ddevice, (void **)&dev);
    if (FAILED(hr)) { LOG("the rendering device is not an ID2D1Device (%08lx)\n", hr); return hr; }
    hr = D2DDevice_CreateDeviceContext(dev, 0, &dc);
    release(dev);
    if (FAILED(hr)) { LOG("CreateDeviceContext failed %08lx\n", hr); return hr; }
    if (!o->target && o->color == 87 /* DXGI_FORMAT_B8G8R8A8_UNORM */ && o->size.w >= 1 && o->size.h >= 1) {
        D2D1_BITMAP_PROPERTIES1 p = {{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96.0f, 96.0f,
                                     D2D1_BITMAP_OPTIONS_TARGET, NULL};
        D2D1_SIZE_U sz = {(UINT32)o->size.w, (UINT32)o->size.h};
        if (FAILED(hr = D2DDC_CreateBitmap1(dc, sz, &p, &o->target))) {
            LOG("surface %dx%d: no target bitmap (%08lx), nothing drawn\n", (int)sz.width, (int)sz.height, hr);
            o->target = NULL;
        } else {
            p.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
            if (FAILED(hr = D2DDC_CreateBitmap1(dc, sz, &p, &o->readback))) {
                LOG("surface %dx%d: no readable copy (%08lx), nothing drawn\n", (int)sz.width, (int)sz.height, hr);
                o->readback = NULL;
            }
        }
    }
    if (o->target) D2DDC_SetTarget(dc, o->target);
    D2DDC_BeginDraw(dc);
    /* the update rectangle's origin is where it is in the surface: the target is the whole surface */
    if (r) { offset->x = r->left; offset->y = r->top; }
    o->dc = dc; addref(dc); *update = dc;
    return S_OK;
}
static void surface_read(struct obj *o)
{
    D2D1_MAPPED_RECT m; int w = (int)o->size.w, h = (int)o->size.h, y;
    if (!o->target || !o->readback) return;
    if (FAILED(D2DBitmap_CopyFromBitmap(o->readback, o->target))) return;
    if (FAILED(D2DBitmap1_Map(o->readback, D2D1_MAP_OPTIONS_READ, &m))) return;
    if (!o->px || o->pw != w || o->ph != h) {
        if (o->px) HeapFree(GetProcessHeap(), 0, o->px);
        o->px = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)w * h * 4); o->pw = o->px ? w : 0; o->ph = o->px ? h : 0;
    }
    if (o->px) for (y = 0; y < h; y++) CopyMemory(o->px + (SIZE_T)y * w * 4, m.bits + (SIZE_T)y * m.pitch, (SIZE_T)w * 4);
    D2DBitmap1_Unmap(o->readback);
}
static HRESULT si_EndDraw(struct itf *i)
{
    struct obj *o = i->obj; void *dc = o->dc; HRESULT hr;
    if (!dc) return E_UNEXPECTED;
    hr = D2DDC_EndDraw(dc);
    D2DDC_SetTarget(dc, NULL);
    release(dc); o->dc = NULL;
    if (FAILED(hr)) LOG("surface EndDraw failed %08lx\n", hr);
    surface_read(o);
    request_present();
    return S_OK;
}
static HRESULT si_Resize(struct itf *i, SIZE size)
{ surface_drop(i->obj); i->obj->size.w = size.cx; i->obj->size.h = size.cy; request_present(); return S_OK; }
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
    if (format != 87) LOG("drawing surface %dx%d format %d: only BGRA (87) is drawn\n", (int)size.w, (int)size.h, format);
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
    LOG("graphics device for %p\n", rendering_device);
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
/* the fallback interface of a real object: every call S_OK, a QueryInterface answered by the object */
static void add_fallback(struct obj *o, const char *name)
{
    void **v = add_itf(o, NULL, name, TRUE); int n;
    for (n = 6; n < SLOTS; n++) v[n] = (void *)sink_ok;
    v[6] = (void *)co_get_Compositor;
    o->fallback = &o->itf[o->nif - 1];
}
#define SINKF(name, cls) static HRESULT name(struct itf *i, void **out) { return make_sink(i->obj, cls, out); }
SINKF(c2_AmbientLight, "Windows.UI.Composition.AmbientLight")
SINKF(c2_AnimationGroup, "Windows.UI.Composition.CompositionAnimationGroup")
SINKF(c2_BackdropBrush, "Windows.UI.Composition.CompositionBackdropBrush")
SINKF(c2_DistantLight, "Windows.UI.Composition.DistantLight")
SINKF(c2_DropShadow, "Windows.UI.Composition.DropShadow")
SINKF(c2_ImplicitAnimations, "Windows.UI.Composition.ImplicitAnimationCollection")
SINKF(c2_LayerVisual, "Windows.UI.Composition.LayerVisual")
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

/* surface brushes: Surface, Stretch and the alignment ratios are drawn; interpolation is nearest.  Other interfaces (CenterPoint, Scale,
   ... of ICompositionSurfaceBrush2) are accepted and ignored. */
static HRESULT sb_get_Interp(struct itf *i, int *v) { *v = 0; return S_OK; }
static HRESULT sb_get_HAlign(struct itf *i, float *v) { *v = i->obj->halign; return S_OK; }
static HRESULT sb_put_HAlign(struct itf *i, float v) { i->obj->halign = v; request_present(); return S_OK; }
static HRESULT sb_get_Stretch(struct itf *i, int *v) { *v = i->obj->stretch; return S_OK; }
static HRESULT sb_put_Stretch(struct itf *i, int v) { i->obj->stretch = v; request_present(); return S_OK; }
static HRESULT sb_get_VAlign(struct itf *i, float *v) { *v = i->obj->valign; return S_OK; }
static HRESULT sb_put_VAlign(struct itf *i, float v) { i->obj->valign = v; request_present(); return S_OK; }
static HRESULT make_surface_brush(struct obj *compositor, void *surface, void **out)
{
    struct obj *o; void **v;
    if (!out) return E_POINTER;
    if (!(o = new_obj("Windows.UI.Composition.CompositionSurfaceBrush", compositor))) return E_OUTOFMEMORY;
    v = add_itf(o, &id_surfbrush, "ICompositionSurfaceBrush", TRUE);
    v[6] = (void *)sb_get_Interp; v[7] = (void *)sink_ok; v[8] = (void *)sb_get_HAlign; v[9] = (void *)sb_put_HAlign;
    v[10] = (void *)sb_get_Stretch; v[11] = (void *)sb_put_Stretch; v[12] = (void *)held_get; v[13] = (void *)held_put;
    v[14] = (void *)sb_get_VAlign; v[15] = (void *)sb_put_VAlign;
    add_itf(o, &id_brush, "ICompositionBrush", TRUE);
    add_composition_object(o);
    add_fallback(o, "CompositionSurfaceBrush (other)");
    addref(surface); o->held = surface;
    *out = &o->itf[0]; return S_OK;
}
static HRESULT c_CreateSurfaceBrush(struct itf *i, void **out) { return make_surface_brush(i->obj, NULL, out); }
static HRESULT c_CreateSurfaceBrushWithSurface(struct itf *i, void *surface, void **out) { return make_surface_brush(i->obj, surface, out); }

/* mask brushes: Source drawn through the alpha of Mask */
static HRESULT c2_MaskBrush(struct itf *i, void **out)
{
    struct obj *o; void **v;
    if (!out) return E_POINTER;
    if (!(o = new_obj("Windows.UI.Composition.CompositionMaskBrush", i->obj))) return E_OUTOFMEMORY;
    v = add_itf(o, &id_maskbrush, "ICompositionMaskBrush", TRUE);
    v[6] = (void *)held_get; v[7] = (void *)held_put; v[8] = (void *)held2_get; v[9] = (void *)held2_put;
    add_itf(o, &id_brush, "ICompositionBrush", TRUE);
    add_composition_object(o);
    add_fallback(o, "CompositionMaskBrush (other)");
    *out = &o->itf[0]; return S_OK;
}

/* the compositor */
static struct obj *itf_obj(void *p)
{
    struct itf *i = p;
    return i && i->vtbl && (i->vtbl[0] == (void *)obj_QueryInterface || i->vtbl[0] == (void *)sink_QI) ? i->obj : NULL;
}
struct canvas { BYTE *bits; int w, h; };
struct rectf { float x, y, w, h; };
/* a brush's premultiplied color at a canvas pixel of the rectangle it fills */
static uint32_t brush_at(struct obj *b, const struct rectf *r, int px, int py)
{
    if (!b) return 0;
    if (b->itf[0].iid == &id_colorbrush) {          /* Windows.UI.Color: A, R, G, B bytes */
        uint32_t c = b->color, a = c & 0xff, rr = (c >> 8) & 0xff, g = (c >> 16) & 0xff, bl = c >> 24;
        return a << 24 | (rr * a / 255) << 16 | (g * a / 255) << 8 | (bl * a / 255);
    }
    if (b->itf[0].iid == &id_maskbrush) {
        uint32_t src = brush_at(itf_obj(b->held2), r, px, py), m = brush_at(itf_obj(b->held), r, px, py) >> 24, out = 0; int k;
        for (k = 0; k < 32; k += 8) out |= ((src >> k & 0xff) * m / 255) << k;
        return out;
    }
    if (b->itf[0].iid == &id_surfbrush) {
        struct obj *sf = itf_obj(b->held); float sx, sy, ox, oy, u, v; int x, y;
        if (!sf || !sf->px) return 0;
        sx = r->w / sf->pw; sy = r->h / sf->ph;
        switch (b->stretch) {
        case 0: sx = sy = 1.0f; break;                                   /* None */
        case 2: sx = sy = sx < sy ? sx : sy; break;                      /* Uniform */
        case 3: sx = sy = sx > sy ? sx : sy; break;                      /* UniformToFill */
        }
        ox = r->x + (r->w - sf->pw * sx) * b->halign; oy = r->y + (r->h - sf->ph * sy) * b->valign;
        u = (px + 0.5f - ox) / sx; v = (py + 0.5f - oy) / sy;
        if (u < 0 || v < 0) return 0;
        x = (int)u; y = (int)v;
        if (x >= sf->pw || y >= sf->ph) return 0;
        return *(uint32_t *)(sf->px + ((SIZE_T)y * sf->pw + x) * 4);
    }
    return 0;
}
static void fill(struct canvas *c, struct obj *brush, const struct rectf *r, float opacity)
{
    int x0 = (int)(r->x + 0.5f), y0 = (int)(r->y + 0.5f), x1 = (int)(r->x + r->w + 0.5f), y1 = (int)(r->y + r->h + 0.5f), x, y, k;
    unsigned op = (unsigned)(opacity * 255.0f + 0.5f);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > c->w) x1 = c->w; if (y1 > c->h) y1 = c->h;
    for (y = y0; y < y1; y++) for (x = x0; x < x1; x++) {
        uint32_t s = brush_at(brush, r, x, y), *d = (uint32_t *)(c->bits + ((SIZE_T)y * c->w + x) * 4), o = 0, a;
        if (op < 255) { uint32_t t = 0; for (k = 0; k < 32; k += 8) t |= ((s >> k & 0xff) * op / 255) << k; s = t; }
        if (!(a = s >> 24)) continue;
        for (k = 0; k < 32; k += 8) o |= ((s >> k & 0xff) + (*d >> k & 0xff) * (255 - a) / 255) << k;   /* source over */
        *d = o;
    }
}
static void draw_visual(struct canvas *c, struct obj *v, float px, float py, float pw, float ph, float opacity, int depth)
{
    struct rectf r; int n;
    if (!v || v->hidden || depth > 32) return;
    opacity *= v->opacity;
    if (opacity <= 0.0f) return;
    r.w = v->vsize.x + v->rsize.x * pw; r.h = v->vsize.y + v->rsize.y * ph;
    r.x = px + v->offset.x + v->roffset.x * pw; r.y = py + v->offset.y + v->roffset.y * ph;
    if (v->scale.x != 1.0f || v->scale.y != 1.0f) {         /* scale about the center point */
        r.x += v->center.x * (1.0f - v->scale.x); r.y += v->center.y * (1.0f - v->scale.y);
        r.w *= v->scale.x; r.h *= v->scale.y;
    }
    if (v->itf[0].iid == &id_sprite && v->held) fill(c, itf_obj(v->held), &r, opacity);
    if (v->collection)
        for (n = 0; n < v->collection->nkids; n++) draw_visual(c, itf_obj(v->collection->kids[n]), r.x, r.y, r.w, r.h, opacity, depth + 1);
}

/* window targets: drawn into their window (only a layered one) with UpdateLayeredWindow */
#define MAXTARGETS 16
static struct obj *targets[MAXTARGETS];
static UINT wm_present;
static const WCHAR prop_name[] = L"nekoNT.WUC.target";
/* A child's backdrop is other windows' content, painted with no notice to this one (the page under Teams' caption buttons is another
   process's): it is taken again every half second. */
#define BACKDROP_TIMER 0x4e4b5755
#define BACKDROP_MS 500
/* A child's backdrop.  What lies beneath a child window is not drawn (it clips its siblings and parent away), so what shows of the window
   (its window region, else all of it) is filled from the screen pixels nearest to it that it does not cover: in its row, just left or just
   right of each covered span (outside the window if need be), else in its column.  For a caption-button overlay these are the title bar
   strip it sits in. */
static void backdrop(struct obj *t, HWND hwnd, int w, int h)
{
    int W = w + 2, H = h + 2, x, y, d; uint32_t *px = NULL; BYTE *in, *done; HRGN rgn = CreateRectRgn(0, 0, 0, 0);
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB}}; HBITMAP bmp; HDC mdc, sdc; POINT o = {0, 0};
    if (!(in = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)W * H * 2))) { if (rgn) DeleteObject(rgn); return; }
    done = in + (SIZE_T)W * H;
    /* the covered pixels, in the frame one pixel larger all round */
    if (rgn && GetWindowRgn(hwnd, rgn) > NULLREGION) {
        DWORD n = GetRegionData(rgn, 0, NULL); RGNDATA *rd = n ? HeapAlloc(GetProcessHeap(), 0, n) : NULL;
        if (rd && GetRegionData(rgn, n, rd)) {
            RECT *r = (RECT *)rd->Buffer; DWORD k;
            for (k = 0; k < rd->rdh.nCount; k++)
                for (y = r[k].top < 0 ? 0 : r[k].top; y < r[k].bottom && y < h; y++)
                    for (x = r[k].left < 0 ? 0 : r[k].left; x < r[k].right && x < w; x++) in[(SIZE_T)(y + 1) * W + x + 1] = 1;
        }
        if (rd) HeapFree(GetProcessHeap(), 0, rd);
    } else for (y = 1; y <= h; y++) FillMemory(in + (SIZE_T)y * W + 1, w, 1);
    if (rgn) DeleteObject(rgn);
    bmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    mdc = CreateCompatibleDC(NULL);
    if (!bmp || !mdc) { if (bmp) DeleteObject(bmp); if (mdc) DeleteDC(mdc); HeapFree(GetProcessHeap(), 0, in); return; }
    SelectObject(mdc, bmp);
    sdc = GetDC(NULL);
    ClientToScreen(hwnd, &o);
    BitBlt(mdc, 0, 0, W, H, sdc, o.x - 1, o.y - 1, SRCCOPY);
    ReleaseDC(NULL, sdc);
    GdiFlush();
    for (y = 0; y < H; y++) {
        BYTE *mi = in + (SIZE_T)y * W; uint32_t *row = px + (SIZE_T)y * W;
        for (x = 0; x < W; ) {
            int x1 = x; uint32_t c; BOOL have = TRUE;
            if (!mi[x]) { x++; continue; }
            while (x1 < W && mi[x1]) x1++;
            if (x > 0) c = row[x - 1]; else if (x1 < W) c = row[x1]; else { c = 0; have = FALSE; }
            for (; x < x1; x++) { row[x] = c; done[(SIZE_T)y * W + x] = have; }
        }
    }
    for (y = 0; y < H; y++) for (x = 0; x < W; x++) {
        SIZE_T i = (SIZE_T)y * W + x;
        if (!in[i] || done[i]) continue;
        for (d = 1; d < H; d++) {
            if (y + d < H && (!in[i + (SIZE_T)d * W] || done[i + (SIZE_T)d * W])) { px[i] = px[i + (SIZE_T)d * W]; break; }
            if (y - d >= 0 && (!in[i - (SIZE_T)d * W] || done[i - (SIZE_T)d * W])) { px[i] = px[i - (SIZE_T)d * W]; break; }
        }
    }
    for (y = 0; y < h; y++) for (x = 0; x < w; x++)
        ((uint32_t *)t->bits)[(SIZE_T)y * w + x] = px[(SIZE_T)(y + 1) * W + x + 1] | 0xff000000;
    DeleteDC(mdc); DeleteObject(bmp);
    HeapFree(GetProcessHeap(), 0, in);
}
static void present(struct obj *t)
{
    HWND hwnd = t->window; RECT rc; int w, h; struct canvas c; SIZE sz; POINT zero = {0, 0};
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || !GetClientRect(hwnd, &rc)) return;
    w = rc.right; h = rc.bottom;
    if (w <= 0 || h <= 0) return;
    if (!t->dib || t->bw != w || t->bh != h) {
        BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB}};
        if (t->dib) DeleteObject(t->dib);
        if (!t->memdc) t->memdc = CreateCompatibleDC(NULL);
        t->dib = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&t->bits, NULL, 0);
        if (!t->dib || !t->memdc) { LOG("target %p: no %dx%d bitmap\n", hwnd, w, h); t->dib = NULL; return; }
        SelectObject(t->memdc, t->dib); t->bw = w; t->bh = h;
    }
    ZeroMemory(t->bits, (SIZE_T)w * h * 4);
    if (GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) backdrop(t, hwnd, w, h);
    c.bits = t->bits; c.w = w; c.h = h;
    draw_visual(&c, itf_obj(t->held), 0.0f, 0.0f, (float)w, (float)h, 1.0f, 0);
    /* A child's image is opaque (it has its backdrop): it is copied into the window.  So is a window the app gave layered attributes
       (SetLayeredWindowAttributes), which UpdateLayeredWindow refuses; on Windows the compositor draws the target over it all the same. */
    sz.cx = w; sz.cy = h;
    if ((GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) || !UpdateLayeredWindow(hwnd, NULL, NULL, &sz, t->memdc, &zero, 0, &bf, ULW_ALPHA)) {
        HDC dc = GetDC(hwnd);
        BOOL ok = dc && BitBlt(dc, 0, 0, w, h, t->memdc, 0, 0, SRCCOPY);
        if (dc) ReleaseDC(hwnd, dc);
        if (!ok) { LOG("target %p: not drawn (%lu)\n", hwnd, GetLastError()); return; }
    }
    if (!t->drawn) { t->drawn = TRUE; LOG("target %p: drawn, %dx%d\n", hwnd, w, h); }
}
static void request_present(void)
{
    int n;
    for (n = 0; n < MAXTARGETS; n++) {
        struct obj *t = targets[n];
        if (t && t->oldproc && !InterlockedExchange(&t->pending, 1)) PostMessageW(t->window, wm_present, 0, 0);
    }
}
static LRESULT CALLBACK target_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    struct obj *t = GetPropW(hwnd, prop_name); WNDPROC old; LRESULT r;
    if (!t) return DefWindowProcW(hwnd, msg, wp, lp);
    old = t->oldproc;
    if (msg == wm_present) { t->pending = 0; present(t); return 0; }
    if (msg == WM_TIMER && wp == BACKDROP_TIMER) { present(t); return 0; }
    if (msg == WM_NCDESTROY) {
        KillTimer(hwnd, BACKDROP_TIMER);
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)old); RemovePropW(hwnd, prop_name); t->oldproc = NULL;
        return CallWindowProcW(old, hwnd, msg, wp, lp);
    }
    r = CallWindowProcW(old, hwnd, msg, wp, lp);
    switch (msg) {
    case WM_PAINT: ValidateRect(hwnd, NULL); /* fall through */
    case WM_SIZE: case WM_SHOWWINDOW: case WM_WINDOWPOSCHANGED:
        if (!InterlockedExchange(&t->pending, 1)) PostMessageW(hwnd, wm_present, 0, 0);
    }
    return r;
}
static HRESULT dt_put_Root(struct itf *i, void *v)
{
    struct obj *t = i->obj; int n;
    held_put(i, v);
    if (t->oldproc || !v || !(GetWindowLongW(t->window, GWL_EXSTYLE) & WS_EX_LAYERED)) {
        if (v && !t->oldproc) LOG("target %p: not a layered window, not drawn\n", t->window);
        return S_OK;
    }
    for (n = 0; n < MAXTARGETS && targets[n] != t; n++) ;
    if (n == MAXTARGETS) for (n = 0; n < MAXTARGETS && targets[n]; n++) ;
    if (n == MAXTARGETS) { LOG("target %p: too many targets, not drawn\n", t->window); return S_OK; }
    if (!wm_present) wm_present = RegisterWindowMessageW(L"nekoNT.WUC.present");
    SetPropW(t->window, prop_name, t);
    t->oldproc = (WNDPROC)SetWindowLongPtrW(t->window, GWLP_WNDPROC, (LONG_PTR)target_proc);
    targets[n] = t;
    if (GetWindowLongW(t->window, GWL_STYLE) & WS_CHILD) SetTimer(t->window, BACKDROP_TIMER, BACKDROP_MS, NULL);
    request_present();
    return S_OK;
}
static ULONG dt_Release(struct itf *i)
{
    struct obj *t = i->obj; int n;
    if (t->ref == 1) {
        for (n = 0; n < MAXTARGETS; n++) if (targets[n] == t) targets[n] = NULL;
        if (t->oldproc && (WNDPROC)GetWindowLongPtrW(t->window, GWLP_WNDPROC) == target_proc) {
            KillTimer(t->window, BACKDROP_TIMER);
            SetWindowLongPtrW(t->window, GWLP_WNDPROC, (LONG_PTR)t->oldproc); RemovePropW(t->window, prop_name);
        }
    }
    return obj_Release(i);
}

/* ICompositorDesktopInterop::CreateDesktopWindowTarget */
static HRESULT dt_get_IsTopmost(struct itf *i, BYTE *b) { *b = i->obj->topmost; return S_OK; }
static HRESULT di_CreateDesktopWindowTarget(struct itf *i, HWND hwnd, BOOL topmost, void **out)
{
    struct obj *o; void **v; int n;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsWindow(hwnd)) return E_INVALIDARG;
    if (!(o = new_obj("Windows.UI.Composition.Desktop.DesktopWindowTarget", i->obj)))
        return E_OUTOFMEMORY;
    o->window = hwnd; o->topmost = topmost;
    add_itf(o, &id_desktarget, "IDesktopWindowTarget", TRUE)[6] = (void *)dt_get_IsTopmost;
    v = add_itf(o, &id_target, "ICompositionTarget", TRUE);
    v[6] = (void *)held_get; v[7] = (void *)dt_put_Root;
    add_composition_object(o);
    for (n = 0; n < o->nif; n++) o->itf[n].vtbl[2] = (void *)dt_Release;
    LOG("window target for hwnd %p topmost %d%s\n", hwnd, topmost,
        GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED ? "" : " (not layered: not drawn)");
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
