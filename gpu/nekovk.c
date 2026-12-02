/* nekovk.dll - NekoNT guest Vulkan ICD (ours). Loaded by LiberNT's vulkan-1.dll like any Windows ICD (registry
   HKLM\SOFTWARE\Khronos\Vulkan\Drivers -> nekovk_icd.json); every Vulkan command is serialized by the generated thunks in
   vkb_gen.h into the shared memfd that ntlayer maps (private service 0xFEE, gpu.inc) and replayed by the host ntgpu process
   on the real Linux Vulkan driver. HOST_VISIBLE memory lives in the memfd heap, so vkMapMemory is a pointer into it.
   Build: x86_64-w64-mingw32-gcc -O2 -shared -I/usr/include -o nekovk.dll nekovk.c (see gpu/build.sh). */
#include <windows.h>
#include <stdlib.h>
#include <x86intrin.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VKB_GUEST
#include "vkb_wire.h"

/* ---- transport ---- */
#ifdef __i386__
/* WoW64 (ours): far call into a 64-bit stub (cs 0x33) that issues the same 64-bit syscall 0xFEE that ntlayer traps; the
   arguments come in ecx/edx, the stub zero-extends edx and esp, and a 32-bit far return goes back to cs 0x23. Same idea as
   wow64cpu's own gate. Stub bytes: mov r10d,ecx; mov edx,edx; mov esp,esp; mov eax,0xFEE; syscall; retf */
__asm__(".text\n.p2align 4\nnekovk_gate64:\n.byte 0x41,0x89,0xCA, 0x89,0xD2, 0x89,0xE4, 0xB8,0xEE,0x0F,0x00,0x00, 0x0F,0x05, 0xCB\n");
static long nt_gpu(long op, void *arg)
{
    long r;
    asm volatile("lcall $0x33, $nekovk_gate64" : "=a"(r), "+c"(op), "+d"(arg) : : "memory");
    return r;
}
#else
static long nt_gpu(long op, void *arg)
{
    long r; register long r10 asm("r10") = op;
    asm volatile("syscall" : "=a"(r) : "a"(0xFEEL), "r"(r10), "d"(arg) : "rcx", "r11", "memory");
    return r;
}
#endif
static uint8_t *shm;   /* the memfd mapping (same address in ntlayer, which is this process) */
static CRITICAL_SECTION cs;
static __thread R tr;  /* the reply reader stays valid after vkb_end (thunks test r->err after it) */
static W tw;

/* per-call scratch arena (decoded outputs whose destination pointer the app did not supply) */
static uint8_t arena[1 << 24]; static size_t arena_used;
void *vkb_alloc(size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (arena_used + n > sizeof arena) { void *p = calloc(1, n ? n : 1); return p; }   /* leaks; only for huge outputs */
    void *p = arena + arena_used; arena_used += n; memset(p, 0, n); return p;
}

/* ---- dispatchable handles: the loader stores its dispatch pointer at offset 0, so each host handle gets a guest wrapper ---- */
struct vkb_obj { void *loader_data; uint64_t host; struct vkb_obj *next; void *pd; uint32_t qfam; };   /* pd, qfam: devices only (WSI) */
#ifdef _WIN64
/* direct driver calls (ntlayer-direct, gpu/vkd_wire.h): the host driver runs in this process, the wrappers are made there with this layout */
#include <stddef.h>
#include "vkd_wire.h"
_Static_assert(offsetof(struct vkb_obj, loader_data) == offsetof(struct vkd_obj, loader_data) && offsetof(struct vkb_obj, host) == offsetof(struct vkd_obj, host) &&
               offsetof(struct vkb_obj, pd) == offsetof(struct vkd_obj, pd) && offsetof(struct vkb_obj, qfam) == offsetof(struct vkd_obj, qfam), "wrapper layout");
static int vkd_on; static void *(*vkd_gipa)(const char *);   /* set once, as the driver loads */
#else
#include "vkd_wire.h"
enum { vkd_on = 0 };   /* 32-bit programs always use the bridge */
#endif
static struct {   /* direct mode's zero-copy present (gpu/vkd_wire.h) */
    int (*create)(void *, struct vkd_dma_create *); void (*destroy)(uint32_t);
    int (*present)(void *, const struct vkd_dma_present *); void (*wait)(volatile uint32_t *, uint32_t, uint32_t);
} nkd;
#define NB 1024
static struct vkb_obj *hb[NB];
static uint64_t dh2u(const void *h) { return h ? ((const struct vkb_obj *)h)->host : 0; }
static void *u2dh(uint64_t u)
{
    if (!u) return NULL;
    struct vkb_obj **b = &hb[(u >> 4) % NB], *o;
    for (o = *b; o; o = o->next) if (o->host == u) return o;
    o = calloc(1, sizeof *o); o->loader_data = (void *)(uintptr_t)0x01CDC0DE; o->host = u; o->next = *b; *b = o;
    return o;
}
static void dh_free(const void *h)   /* the host object is gone: drop its wrapper (the host may reuse the handle value) */
{
    if (!h) return;
    EnterCriticalSection(&cs);
    for (struct vkb_obj **b = &hb[(((const struct vkb_obj *)h)->host >> 4) % NB]; *b; b = &(*b)->next)
        if (*b == h) { struct vkb_obj *o = *b; *b = o->next; free(o); break; }
    LeaveCriticalSection(&cs);
}
#define VKB_DH2U(h) dh2u((const void *)(h))
#define VKB_U2DH(u) u2dh(u)
#define VKB_SKIPPED(t) ((void)(t))   /* unknown pNext node: dropped from the chain (the host never sees it) */

/* The request area holds records [u32 len][u32 cmd][params]. vkb_call sends every queued record plus its own and returns the
   reply of its own (the last); vkb_post (void input-only commands: vkCmd*, vkUpdateDescriptorSets) only queues, so a recorded
   command buffer costs one round trip at the next synchronous call (vkEndCommandBuffer, vkQueueSubmit, ...). One global queue
   under cs keeps the host's execution order equal to the guest's call order across threads. */
#define VKB_QFLUSH (1u << 20)   /* flush the queue past 1 MB, so a single request can still use the rest of the area */
#define VKB_QKICK (256u << 10)  /* async (vkb_wire.h VKB_ASYNC_OFF): hand the queue to ntgpu past 256 KB, so it replays while the app records */
#define VKB_QWRAP (12u << 20)   /* async: batches in flight take the request area up to here (then a drain); a request still has 20 MB */
static uint32_t qlen;           /* bytes of queued records, at qbase in the request area */
static uint32_t qbase;          /* async: start of the open batch (earlier batches before it may still be replaying); 0 otherwise */
static uint32_t as_head;        /* async: batches sent */
static int as_ok = 1;           /* 0: ntlayer has no op 4 */
static volatile struct vkb_async *as_ring(void) { return (volatile struct vkb_async *)(shm + VKB_ASYNC_OFF); }
static int as_on(void) { return as_ok && (((volatile struct vkb_ctl *)shm)->pad & VKB_CTLF_ASYNC); }
static W *vkb_begin(uint32_t id)
{
    EnterCriticalSection(&cs);
    arena_used = 0;
    if (qbase && !qlen && as_ring()->done == as_head) qbase = 0;   /* nothing in flight: start over */
    tw.p = shm + VKB_REQ_OFF + qbase + qlen + 4; tw.end = shm + VKB_REQ_OFF + VKB_REQ_SIZE; tw.err = 0;
    w_u32(&tw, id);
    return &tw;
}
/* NEKOVK_STATS=1 (guest env; NTENV_NEKOVK_STATS=1 from the host): every ~2 s, OutputDebugString a line with presents/s, bridge
   round trips per frame and where the time goes (round trips, present GPU copy + fence wait, GDI blit). Timed with rdtsc. */
static int st_on = -1; static uint64_t st_t0, st_q0, st_calls, st_call_tsc, st_frames, st_copy_tsc, st_blit_tsc, st_kicks;
#define ST_NH 1024   /* round trips by the command that forced them (the last record; ST_NH-5: DMAPRESENT, -4: DMASC, -3: MAPINFO, -2: ALLOCDS, -1: a queue flush) */
static uint32_t st_hist[ST_NH];
static int stats_on(void)
{
    if (st_on < 0) { char b[8]; st_on = GetEnvironmentVariableA("NEKOVK_STATS", b, sizeof b) > 0 && b[0] != '0'; }
    return st_on;
}
static long vkb_send(uint32_t len, uint32_t id)
{
    struct vkb_ctl *ctl = (struct vkb_ctl *)shm;
    ctl->req_off = qbase; ctl->req_len = len; ctl->rep_len = 0; qlen = 0;
    uint64_t t = st_on > 0 ? __rdtsc() : 0;
    long st = nt_gpu(1, NULL);
    qbase = 0;   /* replayed after every batch in flight: the whole area is free again */
    if (t) { st_calls++; st_call_tsc += __rdtsc() - t; st_hist[id < ST_NH - 5 ? id : id == VKB_CMD_MAPINFO ? ST_NH - 3 : id == VKB_CMD_ALLOCDS ? ST_NH - 2 : id == VKB_CMD_DMASC ? ST_NH - 4 :
                                                 id == VKB_CMD_DMAPRESENT ? ST_NH - 5 : ST_NH - 1]++; }
    return st;
}
static uint32_t vkb_seal(W *w)   /* close the record being written: its length in the slot before it; returns the record's size */
{
    uint32_t n = (uint32_t)(w->p - (shm + VKB_REQ_OFF + qbase + qlen + 4));
    memcpy(shm + VKB_REQ_OFF + qbase + qlen, &n, 4); return n + 4;
}
static R *vkb_call(W *w)
{
    struct vkb_ctl *ctl = (struct vkb_ctl *)shm;
    tr.err = 1; tr.p = tr.end = shm + VKB_REP_OFF;
    uint32_t id; memcpy(&id, shm + VKB_REQ_OFF + qbase + qlen + 4, 4);
    if (w->err) { if (qlen) vkb_send(qlen, ST_NH - 1); return &tr; }   /* request did not fit (queued records still go) */
    long st = vkb_send(qlen + vkb_seal(w), id);
    if (st != 0 || !ctl->rep_len) return &tr;
    tr.err = 0; tr.end = shm + VKB_REP_OFF + ctl->rep_len;
    return &tr;
}
/* under cs: hand the queued records to ntgpu. Async (vkb_wire.h VKB_ASYNC_OFF): as a batch it replays while this thread goes on, the next
   batch starts after it; else (or no ring slot free) a synchronous flush */
static void vkb_kick(void)
{
    if (!qlen) return;
    volatile struct vkb_async *a = as_ring();
    if (as_on() && as_head - a->done < VKB_ASYNC_N) {
        a->ent[as_head % VKB_ASYNC_N].off = qbase; a->ent[as_head % VKB_ASYNC_N].len = qlen; a->head = as_head + 1;
        long st = nt_gpu(4, NULL);
        if (!st) {
            as_head++; if (st_on > 0) st_kicks++;
            qbase = (qbase + qlen + 15) & ~15u; qlen = 0;
            if (qbase >= VKB_QWRAP) vkb_send(0, ST_NH - 1);   /* drain (an empty synchronous request), the area starts over */
            return;
        }
        if (st == (long)0xC000000D) as_ok = 0;   /* an ntlayer without op 4 */
    }
    vkb_send(qlen, ST_NH - 1);
}
static R *vkb_post(W *w)
{
    tr.err = 0; tr.p = tr.end = shm + VKB_REP_OFF;   /* no outputs */
    if (w->err) return &tr;                          /* did not fit: dropped, as a failed void call was before */
    qlen += vkb_seal(w);
    if (qlen >= (as_on() ? VKB_QKICK : VKB_QFLUSH)) vkb_kick();
    return &tr;
}
/* queue submissions: queued (VK_SUCCESS at once, gen_vkbridge.py KICKED) and handed over at once, so the GPU gets the work now */
static R *vkb_postk(W *w)
{
    R *r = vkb_post(w);
    if (!w->err) vkb_kick();
    return r;
}
static void vkb_end(R *r) { (void)r; LeaveCriticalSection(&cs); }

/* ---- queued commands are encoded outside cs (docs/superpowers/specs/2026-11-29-nekovk-lock-design.md) ----
   The generated thunks of queued commands (vkCmd*, vkUpdateDescriptorSets, the QUEUED set) write their record [u32 len][u32 cmd][params]
   into a buffer of the calling thread and take cs only to append it, so the queue's append order is still the host's replay order: a thread's
   records go in call order, and a call the program ordered before another one has already been appended when the other starts. A record that
   does not fit the private buffer is encoded again on the locked path. NEKOVK_LOCKENC=1: encode under cs, as before. NEKOVK_PRIVBUF=<bytes>:
   the private buffer's size (tests use a tiny one to exercise the locked path). */
#define VKB_PRIVBUF (128u << 10)
struct qbuf { W w; uint32_t size; uint8_t data[]; };
/* a Win32 TLS slot, not __thread: mingw's emulated TLS is already torn down when DllMain sees DLL_THREAD_DETACH, and freeing the
   pointer it handed back there corrupted the heap */
static DWORD q_tls = TLS_OUT_OF_INDEXES;
static int q_lockenc = -1; static uint32_t q_size = VKB_PRIVBUF;
static void q_config(void)
{
    char b[16];
    if (GetEnvironmentVariableA("NEKOVK_PRIVBUF", b, sizeof b) > 0 && atoi(b) >= 8) q_size = (uint32_t)atoi(b);
    q_lockenc = GetEnvironmentVariableA("NEKOVK_LOCKENC", b, sizeof b) > 0 && b[0] == '1' && !b[1];
}
static W *vkb_begin_q(uint32_t id)
{
    if (q_lockenc < 0) q_config();
    if (q_lockenc) return vkb_begin(id);
    if (q_tls == TLS_OUT_OF_INDEXES) return vkb_begin(id);
    struct qbuf *q = TlsGetValue(q_tls);
    if (!q) {
        q = malloc(sizeof *q + q_size); if (!q) return vkb_begin(id);
        q->size = q_size; TlsSetValue(q_tls, q);
    }
    q->w.p = q->data + 4; q->w.end = q->data + q->size; q->w.err = 0;
    w_u32(&q->w, id);
    return &q->w;
}
/* 1: *w was a private writer the record did not fit in; *w is now the locked writer and the caller encodes the record again */
static int vkb_retry_locked(W **w, uint32_t id)
{
    if (*w == &tw || !(*w)->err) return 0;
    *w = vkb_begin(id);
    return 1;
}
static R *vkb_post_q(W *w, int kick)
{
    if (w == &tw) return kick ? vkb_postk(w) : vkb_post(w);
    tr.err = 0; tr.p = tr.end = shm + VKB_REP_OFF;   /* no outputs */
    uint8_t *rec = ((struct qbuf *)w)->data; uint32_t n = (uint32_t)(w->p - (rec + 4)), len = n + 4;   /* w is the qbuf's first member */
    memcpy(rec, &n, 4);
    EnterCriticalSection(&cs);
    if (qbase && !qlen && as_ring()->done == as_head) qbase = 0;   /* nothing in flight: start over (as vkb_begin) */
    if (len <= VKB_REQ_SIZE - qbase - qlen) {   /* else dropped, as a record that does not fit the shared area is on the locked path */
        memcpy(shm + VKB_REQ_OFF + qbase + qlen, rec, len);
        qlen += len;
        if (kick || qlen >= (as_on() ? VKB_QKICK : VKB_QFLUSH)) vkb_kick();
    }
    LeaveCriticalSection(&cs);
    return &tr;
}
static void vkb_end_q(W *w, R *r) { if (w == &tw) vkb_end(r); }

#include "vkb_gen.h"
_Static_assert(VKB_NCMD < ST_NH - 3, "ST_NH");

/* ---- guest-only commands ---- */
/* The few driver functions the guest's own code (instance / device creation, extension lists) calls: the bridge thunks, or in direct mode
   the host driver's (so that code is shared) */
#define VKD_CALLS(X) \
    X(GetDeviceQueue, G_) \
    X(CreateImage, G_) \
    X(DestroyImage, G_) \
    X(GetImageMemoryRequirements, G_) \
    X(AllocateMemory, G_) \
    X(FreeMemory, G_) \
    X(BindImageMemory, G_) \
    X(CreateBuffer, G_) \
    X(DestroyBuffer, G_) \
    X(GetBufferMemoryRequirements, G_) \
    X(BindBufferMemory, G_) \
    X(MapMemory, G_) \
    X(CreateCommandPool, G_) \
    X(DestroyCommandPool, G_) \
    X(AllocateCommandBuffers, G_) \
    X(BeginCommandBuffer, G_) \
    X(EndCommandBuffer, G_) \
    X(CmdPipelineBarrier, G_) \
    X(CmdCopyImageToBuffer, G_) \
    X(CreateFence, G_) \
    X(DestroyFence, G_) \
    X(ResetFences, G_) \
    X(GetFenceStatus, G_) \
    X(QueueSubmit, G_) \
    X(QueueWaitIdle, G_) \
    X(DeviceWaitIdle, G_) \
    X(GetPhysicalDeviceMemoryProperties, G_) \
    X(GetPhysicalDeviceProperties2, G_) \
    X(CreateInstance, G_) \
    X(CreateDevice, G_) \
    X(EnumerateInstanceExtensionProperties, G_) \
    X(EnumerateDeviceExtensionProperties, G_) \
    X(FreeCommandBuffers, W_) X(WaitForFences, G_)
#define VKD_FIELD(n, b) PFN_vk##n n;
#define VKD_BRIDGE(n, b) b##vk##n,
static struct vkd_calls { VKD_CALLS(VKD_FIELD) } D = { VKD_CALLS(VKD_BRIDGE) };
#ifdef _WIN64
/* in direct mode these stay the guest's own functions (window system, and what wraps it); every other name is the host driver's */
static int guest_own(const char *n)
{
    static const char *const own[] = { "vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkEnumerateInstanceLayerProperties", "vkEnumerateDeviceLayerProperties",
        "vkCreateInstance", "vkCreateDevice", "vkEnumerateInstanceExtensionProperties", "vkEnumerateDeviceExtensionProperties",
        "vkCreateWin32SurfaceKHR", "vkDestroySurfaceKHR", "vkGetPhysicalDeviceWin32PresentationSupportKHR", "vkGetPhysicalDeviceSurfaceSupportKHR",
        "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", "vkGetPhysicalDeviceSurfaceFormatsKHR", "vkGetPhysicalDeviceSurfacePresentModesKHR",
        "vkGetPhysicalDevicePresentRectanglesKHR", "vkGetDeviceGroupPresentCapabilitiesKHR", "vkGetDeviceGroupSurfacePresentModesKHR",
        "vkGetPhysicalDeviceSurfaceCapabilities2KHR", "vkGetPhysicalDeviceSurfaceFormats2KHR", "vkCreateSwapchainKHR", "vkDestroySwapchainKHR",
        "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR", "vkAcquireNextImage2KHR", "vkQueuePresentKHR", "vkQueueWaitIdle", "vkDeviceWaitIdle",
        "vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceProperties2KHR" };
    for (size_t i = 0; i < sizeof own / sizeof *own; i++) if (!strcmp(n, own[i])) return 1;
    return 0;
}
static int vkd_open_direct(void)   /* 1: this process goes direct. 0 (static ntlayer, not wanted, or the driver does not load): the bridge */
{
    struct vkd_open o = { VKD_OPEN_VERSION, 0, 0 };
    if (nt_gpu(VKD_OP_OPEN, &o) != 0 || !o.gipa) return 0;
    vkd_gipa = (void *(*)(const char *))(uintptr_t)o.gipa;
#define VKD_DIRECT(n, b) D.n = (PFN_vk##n)vkd_gipa("vk" #n);
    VKD_CALLS(VKD_DIRECT)
    nkd.create = (int (*)(void *, struct vkd_dma_create *))vkd_gipa("nkd_dmaCreate"); nkd.destroy = (void (*)(uint32_t))vkd_gipa("nkd_dmaDestroy");
    nkd.present = (int (*)(void *, const struct vkd_dma_present *))vkd_gipa("nkd_dmaPresent"); nkd.wait = (void (*)(volatile uint32_t *, uint32_t, uint32_t))vkd_gipa("nkd_dmaWait");
    return vkd_on = 1;
}
#endif
static int gcmp(const void *k, const void *e) { return strcmp((const char *)k, ((const struct vkb_gent *)e)->name); }
static PFN_vkVoidFunction lookup(const char *n)
{
    if (!n) return NULL;
#ifdef _WIN64
    if (vkd_on && !guest_own(n)) return (PFN_vkVoidFunction)vkd_gipa(n);
#endif
    const struct vkb_gent *e = bsearch(n, vkb_gtab, sizeof vkb_gtab / sizeof *vkb_gtab, sizeof *vkb_gtab, gcmp);
    return e ? e->fn : NULL;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL G_vkGetInstanceProcAddr(VkInstance instance, const char *pName) { (void)instance; return lookup(pName); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL G_vkGetDeviceProcAddr(VkDevice device, const char *pName) { (void)device; return lookup(pName); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount, VkLayerProperties *pProperties) { (void)pProperties; *pPropertyCount = 0; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkEnumerateDeviceLayerProperties(VkPhysicalDevice pd, uint32_t *pPropertyCount, VkLayerProperties *pProperties) { (void)pd; (void)pProperties; *pPropertyCount = 0; return VK_SUCCESS; }

static uint64_t mapinfo(VkDeviceMemory m)
{
    W *w = vkb_begin(VKB_CMD_MAPINFO); w_u64(w, (uint64_t)m);   /* non-dispatchable: uint64_t on i686, a pointer on x86_64 */
    R *r = vkb_call(w); uint64_t off = r_u64(r); if (r->err) off = ~0ull;
    vkb_end(r); return off;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **ppData)
{
    (void)device; (void)size; (void)flags;
    uint64_t off = mapinfo(memory);
    if (off == ~0ull) { *ppData = NULL; return VK_ERROR_MEMORY_MAP_FAILED; }
    if (off & VKB_MAPINFO_ABS) { *ppData = (void *)(uintptr_t)((off & ~VKB_MAPINFO_ABS) + offset); return VK_SUCCESS; }   /* ReBAR, mapped by ntlayer */
    *ppData = shm + VKB_HEAP_OFF + off + offset; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL G_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) { (void)device; (void)memory; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkMapMemory2(VkDevice device, const VkMemoryMapInfo *i, void **ppData) { return G_vkMapMemory(device, i->memory, i->offset, i->size, i->flags, ppData); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkUnmapMemory2(VkDevice device, const VkMemoryUnmapInfo *i) { (void)device; (void)i; return VK_SUCCESS; }

/* GPU waits off ntgpu's replay loop (gpu/vkb_wire.h VKB_WAIT_OFF): a blocking wait sent as an ordinary call would hold cs and the host
   loop for its whole duration, stalling every other thread's Vulkan calls (DXVK records and submits while its queue thread waits).
   The queued records go first (a queued vkResetFences / the submit must precede the wait), then the wait runs on a slot of its own
   without cs. Polls (timeout 0), pNext chains, large counts, no free slot or an ntgpu/ntlayer without the channel: the ordinary call. */
static volatile LONG wslot[VKB_WAIT_N];
static int gw_slot(uint32_t n, uint64_t timeout)
{
    if (!timeout || !n || n > VKB_WAIT_MAXN || !(((volatile struct vkb_ctl *)shm)->pad & VKB_CTLF_WAIT)) return -1;
    for (int k = 0; k < VKB_WAIT_N; k++) if (!InterlockedCompareExchange(&wslot[k], 1, 0)) return k;
    return -1;
}
static int gw_run(int k, VkResult *res)   /* slot k is filled: 0 = done (*res), -1 = no channel (fall back) */
{
    /* the wait must see every command sent before it (a queued vkResetFences, the submit): hand the queue over, then wait until ntgpu
       replayed it, without cs (the other threads go on recording meanwhile); not done within a second: a synchronous drain under cs */
    EnterCriticalSection(&cs);
    vkb_kick(); uint32_t tgt = as_head;
    LeaveCriticalSection(&cs);
    volatile struct vkb_async *a = as_ring();
    if (a->done != tgt) {
        struct { uint64_t addr; uint32_t expect, ms; } fw = { (uint64_t)(uintptr_t)&a->done, 0, 1000 };
        for (int idle = 0; idle < 2 && (int32_t)(a->done - tgt) < 0; ) {
            fw.expect = a->done; if (nt_gpu(2, &fw)) break;
            if (a->done == fw.expect) idle++;   /* a second without progress twice: drain instead */
        }
        if ((int32_t)(a->done - tgt) < 0) { EnterCriticalSection(&cs); vkb_send(qlen, ST_NH - 1); LeaveCriticalSection(&cs); }
    }
    struct vkb_wait *h = (struct vkb_wait *)(shm + VKB_WAIT_OFF + (size_t)k * VKB_WAIT_STRIDE);
    long st = nt_gpu(3, h);
    int r = 0;
    if (st == (long)0xC000000D) r = -1;                      /* an ntlayer without op 3 */
    else *res = st ? VK_ERROR_DEVICE_LOST : (VkResult)(int32_t)h->result;
    InterlockedExchange(&wslot[k], 0);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence *pFences, VkBool32 waitAll, uint64_t timeout)
{
    int k = gw_slot(fenceCount, timeout); VkResult res;
    if (k >= 0) {
        struct vkb_wait *h = (struct vkb_wait *)(shm + VKB_WAIT_OFF + (size_t)k * VKB_WAIT_STRIDE);
        h->cmd = VKB_WAIT_FENCES; h->n = fenceCount; h->device = dh2u(device); h->timeout = timeout; h->flags = waitAll;
        _Static_assert(sizeof(VkFence) == 8, "VkFence");
        memcpy((uint8_t *)h + sizeof *h, pFences, (size_t)fenceCount * 8);
        if (!gw_run(k, &res)) return res;
    }
    return G_vkWaitForFences(device, fenceCount, pFences, waitAll, timeout);
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
    int k = wi && !wi->pNext ? gw_slot(wi->semaphoreCount, timeout) : -1; VkResult res;
    if (k >= 0) {
        struct vkb_wait *h = (struct vkb_wait *)(shm + VKB_WAIT_OFF + (size_t)k * VKB_WAIT_STRIDE); uint32_t n = wi->semaphoreCount;
        h->cmd = VKB_WAIT_SEMS; h->n = n; h->device = dh2u(device); h->timeout = timeout; h->flags = wi->flags;
        _Static_assert(sizeof(VkSemaphore) == 8, "VkSemaphore");
        memcpy((uint8_t *)h + sizeof *h, wi->pSemaphores, (size_t)n * 8); memcpy((uint8_t *)h + sizeof *h + (size_t)n * 8, wi->pValues, (size_t)n * 8);
        if (!gw_run(k, &res)) return res;
    }
    return G_vkWaitSemaphores(device, wi, timeout);
}

/* extension lists: only extensions the bridge can marshal (vkb_exts, generated) are reported; direct mode adds those it can carry without marshalling (vkd_exts) */
static int is_ext(const char *n, const char *x) { return !strcmp(n, x); }
static int ecmp(const void *k, const void *e) { return strcmp((const char *)k, *(const char *const *)e); }
#define EXT_BODY(CALL) \
    uint32_t n = 0; VkResult res = CALL(&n, NULL); if (res != VK_SUCCESS) return res; \
    VkExtensionProperties *all = calloc(n + 2, sizeof *all); res = CALL(&n, all); \
    uint32_t k = 0, surf = 0; \
    const char *const *xl = vkd_on ? vkd_exts : vkb_exts; size_t nx = 0; while (xl[nx]) nx++; \
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) { free(all); return res; } \
    for (uint32_t i = 0; i < n; i++) { /* WSI: the host's surface/swapchain names are passed through; win32_surface is the guest's own */ \
        int s_ = is_ext(all[i].extensionName, VK_KHR_SURFACE_EXTENSION_NAME); surf |= s_; \
        if (s_ || is_ext(all[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) || \
            bsearch(all[i].extensionName, xl, nx, sizeof *xl, ecmp)) all[k++] = all[i]; \
    } \
    if (surf) { VkExtensionProperties w_ = { VK_KHR_WIN32_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_SPEC_VERSION }; all[k++] = w_; \
        VkExtensionProperties c_ = { VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_KHR_GET_SURFACE_CAPABILITIES_2_SPEC_VERSION }; all[k++] = c_; } \
    if (!pProperties) { *pPropertyCount = k; free(all); return VK_SUCCESS; } \
    uint32_t c = *pPropertyCount < k ? *pPropertyCount : k; memcpy(pProperties, all, c * sizeof *all); *pPropertyCount = c; free(all); \
    return c < k ? VK_INCOMPLETE : VK_SUCCESS;
#define I_CALL(pc, pp) D.EnumerateInstanceExtensionProperties(pLayerName, pc, pp)
#define D_CALL(pc, pp) D.EnumerateDeviceExtensionProperties(physicalDevice, pLayerName, pc, pp)
VKAPI_ATTR VkResult VKAPI_CALL W_vkEnumerateInstanceExtensionProperties(const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) { EXT_BODY(I_CALL) }
VKAPI_ATTR VkResult VKAPI_CALL W_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice, const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) { EXT_BODY(D_CALL) }

/* A Windows driver gives every adapter a LUID; the Linux driver gives none (Proton's winevulkan adds one). Without it nvapi cannot say which
   DXGI adapter a GPU is, so a game cannot identify its card. Derived from the device UUID: every process reports the same one per GPU */
/* the Windows kernel's adapter for this GPU, as a Windows driver would know it: Direct3D (DXGI) takes its LUID from here, so a program can
   open the same adapter through D3DKMT. Asked once; 0 when D3DKMT offers none with these PCI numbers (the LUID is then made up below). */
static int kmt_adapter_luid(uint32_t vendor, uint32_t device, uint8_t *luid)
{
    static volatile LONG state; static uint32_t k_vendor, k_device; static LUID k_luid;
    if (!state) {
        struct { UINT h; LUID luid; ULONG sources; BOOL precise; } list[8]; struct { ULONG n; void *a; } en = { 8, list };
        HMODULE g = LoadLibraryA("gdi32.dll");
        LONG (WINAPI *Enum)(void *) = g ? (void *)GetProcAddress(g, "D3DKMTEnumAdapters2") : 0, (WINAPI *Query)(void *) = g ? (void *)GetProcAddress(g, "D3DKMTQueryAdapterInfo") : 0,
             (WINAPI *Close)(void *) = g ? (void *)GetProcAddress(g, "D3DKMTCloseAdapter") : 0;
        int found = 0;
        memset(list, 0, sizeof list);
        if (Enum && Query && Close && !Enum(&en))
            for (ULONG i = 0; i < en.n && i < 8; i++) {
                struct { UINT index, vendor, dev, subvendor, subsystem, revision, bus; } ids = { 0 };
                struct { UINT h, type; void *data; UINT size; } q = { list[i].h, 31 /* KMTQAITYPE_PHYSICALADAPTERDEVICEIDS */, &ids, sizeof ids };
                if (!found && !Query(&q)) { k_vendor = ids.vendor; k_device = ids.dev; k_luid = list[i].luid; found = 1; }
                Close(&list[i].h);
            }
        InterlockedExchange(&state, found ? 1 : 2);
    }
    if (state != 1 || k_vendor != vendor || k_device != device) return 0;
    memcpy(luid, &k_luid, VK_LUID_SIZE); return 1;
}
static void luid_fill(uint32_t vendor, uint32_t device, const uint8_t *uuid, VkBool32 *valid, uint8_t *luid, uint32_t *nodemask)
{
    if (*valid) return;
    if (kmt_adapter_luid(vendor, device, luid)) { *nodemask = 1; *valid = VK_TRUE; return; }
    uint32_t lo; memcpy(&lo, uuid, 4); lo |= 0x80000000u;   /* never zero, and apart from the small numbers DXVK invents */
    memset(luid, 0, VK_LUID_SIZE); memcpy(luid, &lo, 4); *nodemask = 1; *valid = VK_TRUE;
}
VKAPI_ATTR void VKAPI_CALL W_vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties)
{
    D.GetPhysicalDeviceProperties2(physicalDevice, pProperties);
    for (VkBaseOutStructure *s = pProperties->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES) { VkPhysicalDeviceIDProperties *i = (void *)s; luid_fill(pProperties->properties.vendorID, pProperties->properties.deviceID, i->deviceUUID, &i->deviceLUIDValid, i->deviceLUID, &i->deviceNodeMask); }
        else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES) { VkPhysicalDeviceVulkan11Properties *v = (void *)s; luid_fill(pProperties->properties.vendorID, pProperties->properties.deviceID, v->deviceUUID, &v->deviceLUIDValid, v->deviceLUID, &v->deviceNodeMask); }
    }
}

/* wrapper lifetime (queues and command buffers freed with their pool or device keep their wrapper until the handle value is reused) */
VKAPI_ATTR void VKAPI_CALL W_vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a) { G_vkDestroyInstance(i, a); dh_free(i); }
VKAPI_ATTR void VKAPI_CALL W_vkDestroyDevice(VkDevice d, const VkAllocationCallbacks *a) { G_vkDestroyDevice(d, a); dh_free(d); }
VKAPI_ATTR void VKAPI_CALL W_vkFreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cb)
{
    G_vkFreeCommandBuffers(d, p, n, cb);
    for (uint32_t i = 0; i < n; i++) dh_free(cb[i]);
}

/* ---- descriptor sets (ours): the guest assigns the handles (ids 1, 2, ...; the host maps them to its sets, ntgpu.c vkb_xds), so an
   allocation needs no reply when it cannot fail. The spec guarantees that: an allocation within the pool's maxSets and per-type counts
   does not fail with OUT_OF_POOL_MEMORY / FRAGMENTED_POOL if no set was freed from the pool since its creation or last reset. So the
   guest mirrors each pool's usage (core descriptor types, per-type counts from each layout) and queues such allocations (VKB_CMD_ALLOCDS
   with queued = 1). Over the limits (DXVK finds out a pool is full that way) with an exact mirror the guest fails it itself
   (Session 8r); anything else (unknown pool/layout, a pNext, variable counts, non-core types, a freed-from pool) is a synchronous call
   with the host's result. A queued allocation that still fails (out of
   host/device memory) is logged by ntgpu and its ids map to VK_NULL_HANDLE. Everything under cs (one order with the queue). ---- */
#define DS_SCALE 4
#define DS_PERSET 16   /* host pools hold at least maxSets x this many of each type the app lists (see W_vkCreateDescriptorPool) */
#define DS_NT 11   /* VK_DESCRIPTOR_TYPE_SAMPLER .. VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT */
static uint32_t ds_maxper[DS_NT];   /* largest per-set count of each type among the layouts created so far */
struct dspool { struct dspool *next; uint64_t h; uint32_t max, used, freed, cap[DS_NT], use[DS_NT], nid, aid, *ids; };
struct dslay { struct dslay *next; uint64_t h; int ok; uint32_t cnt[DS_NT]; };
#define DS_NB 256
static struct dspool *dsp[DS_NB]; static struct dslay *dsl[DS_NB];
static uint32_t *ds_free, ds_nfree, ds_afree, ds_next = 1;   /* recycled ids; next fresh id */
#define DS_B(h) ((uint32_t)(((uint64_t)(h) >> 4) ^ ((uint64_t)(h) >> 12)) % DS_NB)
static struct dspool *ds_pool(uint64_t h) { struct dspool *p = dsp[DS_B(h)]; while (p && p->h != h) p = p->next; return p; }
static struct dslay *ds_lay(uint64_t h) { struct dslay *l = dsl[DS_B(h)]; while (l && l->h != h) l = l->next; return l; }
static void ds_putid(uint32_t id)
{
    if (ds_nfree == ds_afree) { uint32_t n = ds_afree ? ds_afree * 2 : 1024, *f = realloc(ds_free, n * sizeof *f); if (!f) return; ds_free = f; ds_afree = n; }
    ds_free[ds_nfree++] = id;
}
static void ds_release(struct dspool *p) { for (uint32_t i = 0; i < p->nid; i++) ds_putid(p->ids[i]); p->nid = 0; p->used = 0; p->freed = 0; memset(p->use, 0, sizeof p->use); }
VKAPI_ATTR VkResult VKAPI_CALL W_vkCreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *pp)
{
    /* the host pool gets, per type the app lists, max(DS_SCALE x its count, maxSets x the largest per-set count of that type (at least
       DS_PERSET)): apps size pools by an expected type mix (DXVK d3d9: 512 sampled images for 1024 sets, but 8 per set in its fixed-function
       layout) and run over it; on a lenient driver that succeeds but leaves the pool outside the guarantee (synchronous from then on); with
       the headroom maxSets runs out first. A pool holding more than asked is legal (any driver may) */
    VkDescriptorPoolSize *ps = ci->poolSizeCount ? malloc(ci->poolSizeCount * sizeof *ps) : NULL;
    if (ci->poolSizeCount && !ps) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkDescriptorPoolCreateInfo c2 = *ci; c2.pPoolSizes = ps;
    for (uint32_t i = 0; i < ci->poolSizeCount; i++) {
        ps[i] = ci->pPoolSizes[i];
        if ((uint32_t)ps[i].type >= DS_NT || !ps[i].descriptorCount) continue;
        uint64_t per = ds_maxper[ps[i].type] > DS_PERSET ? ds_maxper[ps[i].type] : DS_PERSET, a = (uint64_t)ps[i].descriptorCount * DS_SCALE, b = (uint64_t)ci->maxSets * per;
        if (b > a) a = b;
        ps[i].descriptorCount = a > 0x1000000 ? (ps[i].descriptorCount > 0x1000000 ? ps[i].descriptorCount : 0x1000000) : (uint32_t)a;   /* sanity cap 16M */
    }
    EnterCriticalSection(&cs);
    VkResult r = G_vkCreateDescriptorPool(d, &c2, a, pp);
    struct dspool *p = r == VK_SUCCESS ? calloc(1, sizeof *p) : NULL;
    if (p) {
        p->h = (uint64_t)*pp; p->max = ci->maxSets;
        for (uint32_t i = 0; i < ci->poolSizeCount; i++)   /* other types (inline uniform blocks, mutable, ...) only make allocations synchronous */
            if ((uint32_t)ps[i].type < DS_NT) p->cap[ps[i].type] += ps[i].descriptorCount;
        p->next = dsp[DS_B(p->h)]; dsp[DS_B(p->h)] = p;
    }
    LeaveCriticalSection(&cs); free(ps); return r;
}
VKAPI_ATTR void VKAPI_CALL W_vkDestroyDescriptorPool(VkDevice d, VkDescriptorPool h, const VkAllocationCallbacks *a)
{
    EnterCriticalSection(&cs);
    G_vkDestroyDescriptorPool(d, h, a);
    for (struct dspool **pp = &dsp[DS_B(h)]; h && *pp; pp = &(*pp)->next)
        if ((*pp)->h == (uint64_t)h) { struct dspool *p = *pp; *pp = p->next; ds_release(p); free(p->ids); free(p); break; }
    LeaveCriticalSection(&cs);
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkResetDescriptorPool(VkDevice d, VkDescriptorPool h, VkDescriptorPoolResetFlags f)
{
    EnterCriticalSection(&cs);
    VkResult r = G_vkResetDescriptorPool(d, h, f);
    struct dspool *p = ds_pool((uint64_t)h); if (p) ds_release(p);
    LeaveCriticalSection(&cs); return r;
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkCreateDescriptorSetLayout(VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorSetLayout *pl)
{
    EnterCriticalSection(&cs);
    VkResult r = G_vkCreateDescriptorSetLayout(d, ci, a, pl);
    struct dslay *l = r == VK_SUCCESS ? calloc(1, sizeof *l) : NULL;
    if (l) {
        l->h = (uint64_t)*pl; l->ok = 1;
        for (uint32_t i = 0; i < ci->bindingCount; i++) {
            const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
            if ((uint32_t)b->descriptorType < DS_NT) l->cnt[b->descriptorType] += b->descriptorCount; else if (b->descriptorCount) l->ok = 0;
        }
        for (const VkBaseInStructure *x = ci->pNext; x; x = x->pNext)   /* variable-count bindings: sizes come with the allocation */
            if (x->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) {
                const VkDescriptorSetLayoutBindingFlagsCreateInfo *bf = (const void *)x;
                for (uint32_t i = 0; i < bf->bindingCount; i++) if (bf->pBindingFlags[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) l->ok = 0;
            }
        for (int t = 0; t < DS_NT; t++) if (l->cnt[t] > ds_maxper[t]) ds_maxper[t] = l->cnt[t];
        l->next = dsl[DS_B(l->h)]; dsl[DS_B(l->h)] = l;
    }
    LeaveCriticalSection(&cs); return r;
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkAllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out)
{
    uint32_t n = ai->descriptorSetCount, need[DS_NT] = { 0 }, *ids = n ? malloc(n * sizeof *ids) : NULL;
    if (n && !ids) return VK_ERROR_OUT_OF_HOST_MEMORY;
    EnterCriticalSection(&cs);
    struct dspool *p = ds_pool((uint64_t)ai->descriptorPool);
    int fits = p && !p->freed && !ai->pNext && p->used + n <= p->max;
    for (uint32_t i = 0; i < n && fits; i++) {
        struct dslay *l = ds_lay((uint64_t)ai->pSetLayouts[i]);
        if (!l || !l->ok) fits = 0; else for (int t = 0; t < DS_NT; t++) need[t] += l->cnt[t];
    }
    for (int t = 0; t < DS_NT && fits; t++) if (p->use[t] + need[t] > p->cap[t]) fits = 0;
    int lays = 1;   /* every layout known: need[] is exact */
    for (uint32_t i = 0; i < n && lays; i++) { struct dslay *l = ds_lay((uint64_t)ai->pSetLayouts[i]); if (!l || !l->ok) lays = 0; }
    if (!fits && lays && p && !p->freed && !ai->pNext) {
        /* the mirror is exact and the pool is out of sets or of a type's descriptors: the allocation "may fail" (VK_ERROR_OUT_OF_POOL_MEMORY),
           so fail it here instead of a synchronous round trip (DXVK fills each pool until that, then takes the next: ~4 a frame) */
        LeaveCriticalSection(&cs); free(ids);
        for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_POOL_MEMORY;
    }
    for (uint32_t i = 0; i < n; i++) ids[i] = ds_nfree ? ds_free[--ds_nfree] : ds_next++;
    W *w = vkb_begin(VKB_CMD_ALLOCDS);
    w_u64(w, VKB_DH2U(d)); w_u32(w, (uint32_t)fits); EF_VkDescriptorSetAllocateInfo(w, ai, 0); w_put(w, ids, (size_t)n * 4);
    VkResult ret = VK_SUCCESS; R *r;
    if (fits) r = vkb_post(w);
    else { r = vkb_call(w); ret = (VkResult)r_u32(r); }
    if (r->err) ret = VK_ERROR_DEVICE_LOST;
    vkb_end(r);
    if (ret == VK_SUCCESS && p && n) {
        uint32_t *x = p->nid + n > p->aid ? realloc(p->ids, (p->aid = (p->nid + n) * 2) * sizeof *x) : p->ids;
        if (x) { p->ids = x; memcpy(p->ids + p->nid, ids, n * sizeof *ids); p->nid += n; }
        p->used += n; for (int t = 0; t < DS_NT; t++) p->use[t] += need[t];
        if (!fits) p->freed = 1;   /* usage no longer exact (unknown layouts or types): stay synchronous until a reset */
    }
    if (ret == VK_SUCCESS) for (uint32_t i = 0; i < n; i++) out[i] = (VkDescriptorSet)(uintptr_t)ids[i];
    else { for (uint32_t i = 0; i < n; i++) { ds_putid(ids[i]); out[i] = VK_NULL_HANDLE; } }
    LeaveCriticalSection(&cs); free(ids);
    return ret;
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkFreeDescriptorSets(VkDevice d, VkDescriptorPool h, uint32_t n, const VkDescriptorSet *sets)
{
    EnterCriticalSection(&cs);
    VkResult r = G_vkFreeDescriptorSets(d, h, n, sets);
    struct dspool *p = ds_pool((uint64_t)h);
    if (p) {
        p->freed = 1;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t id = (uint32_t)(uintptr_t)sets[i]; if (!id) continue;
            for (uint32_t k = 0; k < p->nid; k++) if (p->ids[k] == id) { p->ids[k] = p->ids[--p->nid]; ds_putid(id); break; }
        }
    }
    LeaveCriticalSection(&cs); return r;
}

/* ---- descriptor update templates (ours). pData of a template update is laid out by the template's entries (offset, stride), which only the
   create info describes, so the guest keeps the entries and replays the update as a VkWriteDescriptorSet list (vkUpdateDescriptorSets /
   vkCmdPushDescriptorSet[2]), which the wire carries; the host template is created too (harmless) but never used for updates. ---- */
struct tmpl { struct tmpl *next; uint64_t h; VkPipelineBindPoint bp; uint32_t n; VkDescriptorUpdateTemplateEntry e[]; };
static struct tmpl *tmpll; static CRITICAL_SECTION tcs;
VKAPI_ATTR VkResult VKAPI_CALL W_vkCreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *pt)
{
    VkResult r = G_vkCreateDescriptorUpdateTemplate(d, ci, a, pt); if (r != VK_SUCCESS) return r;
    struct tmpl *t = malloc(sizeof *t + ci->descriptorUpdateEntryCount * sizeof *t->e); if (!t) return VK_ERROR_OUT_OF_HOST_MEMORY;
    t->h = (uint64_t)*pt; t->bp = ci->pipelineBindPoint; t->n = ci->descriptorUpdateEntryCount; memcpy(t->e, ci->pDescriptorUpdateEntries, t->n * sizeof *t->e);
    EnterCriticalSection(&tcs); t->next = tmpll; tmpll = t; LeaveCriticalSection(&tcs);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL W_vkDestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate h, const VkAllocationCallbacks *a)
{
    EnterCriticalSection(&tcs);
    for (struct tmpl **pp = &tmpll; *pp; pp = &(*pp)->next) if ((*pp)->h == (uint64_t)h) { struct tmpl *t = *pp; *pp = t->next; free(t); break; }
    LeaveCriticalSection(&tcs);
    G_vkDestroyDescriptorUpdateTemplate(d, h, a);
}
/* the writes for one template update, in one allocation (caller frees); NULL if the template is unknown */
static VkWriteDescriptorSet *tmpl_writes(VkDescriptorUpdateTemplate h, VkDescriptorSet set, const void *data, uint32_t *pn, VkPipelineBindPoint *bp)
{
    EnterCriticalSection(&tcs); struct tmpl *t = tmpll; while (t && t->h != (uint64_t)h) t = t->next; LeaveCriticalSection(&tcs);
    if (!t) return NULL;
    size_t sz = t->n * (sizeof(VkWriteDescriptorSet) + sizeof(VkWriteDescriptorSetInlineUniformBlock) + sizeof(VkWriteDescriptorSetAccelerationStructureKHR)) + 16;
    for (uint32_t i = 0; i < t->n; i++) sz += t->e[i].descriptorCount * sizeof(VkDescriptorImageInfo) + 8;   /* largest element kind */
    uint8_t *m = calloc(1, sz); if (!m) return NULL;
    VkWriteDescriptorSet *w = (VkWriteDescriptorSet *)m; uint8_t *x = m + t->n * sizeof *w; uint32_t k = 0; const uint8_t *src = data;
    for (uint32_t i = 0; i < t->n; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &t->e[i]; VkWriteDescriptorSet *o = &w[k];
        o->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; o->dstSet = set; o->dstBinding = e->dstBinding; o->dstArrayElement = e->dstArrayElement;
        o->descriptorCount = e->descriptorCount; o->descriptorType = e->descriptorType;
        size_t es; void **dst;
        switch (e->descriptorType) {
        case VK_DESCRIPTOR_TYPE_SAMPLER: case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: es = sizeof(VkDescriptorImageInfo); dst = (void **)&o->pImageInfo; break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: es = sizeof(VkDescriptorBufferInfo); dst = (void **)&o->pBufferInfo; break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: es = sizeof(VkBufferView); dst = (void **)&o->pTexelBufferView; break;
        case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: {   /* descriptorCount is a byte count, the bytes are contiguous at offset */
            VkWriteDescriptorSetInlineUniformBlock *u = (void *)x; x += sizeof *u;
            u->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK; u->dataSize = e->descriptorCount; u->pData = src + e->offset; o->pNext = u; k++; continue; }
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: {
            VkWriteDescriptorSetAccelerationStructureKHR *u = (void *)x; x += sizeof *u; x = (uint8_t *)(((uintptr_t)x + 7) & ~(uintptr_t)7);
            VkAccelerationStructureKHR *as = (void *)x; x += e->descriptorCount * sizeof *as;
            for (uint32_t j = 0; j < e->descriptorCount; j++) memcpy(&as[j], src + e->offset + j * e->stride, sizeof *as);
            u->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR; u->accelerationStructureCount = e->descriptorCount; u->pAccelerationStructures = as; o->pNext = u; k++; continue; }
        default: continue;   /* not carried */
        }
        x = (uint8_t *)(((uintptr_t)x + 7) & ~(uintptr_t)7); *dst = x;
        for (uint32_t j = 0; j < e->descriptorCount; j++) memcpy(x + j * es, src + e->offset + j * e->stride, es);
        x += e->descriptorCount * es; k++;
    }
    *pn = k; if (bp) *bp = t->bp; return w;
}
VKAPI_ATTR void VKAPI_CALL G_vkUpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet set, VkDescriptorUpdateTemplate h, const void *data)
{
    uint32_t n; VkWriteDescriptorSet *w = tmpl_writes(h, set, data, &n, NULL); if (!w) return;
    if (n) G_vkUpdateDescriptorSets(d, n, w, 0, NULL);
    free(w);
}
VKAPI_ATTR void VKAPI_CALL G_vkCmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate h, VkPipelineLayout l, uint32_t set, const void *data)
{
    uint32_t n; VkPipelineBindPoint bp; VkWriteDescriptorSet *w = tmpl_writes(h, VK_NULL_HANDLE, data, &n, &bp); if (!w) return;
    if (n) G_vkCmdPushDescriptorSet(cb, bp, l, set, n, w);
    free(w);
}
VKAPI_ATTR void VKAPI_CALL G_vkCmdPushDescriptorSetWithTemplate2(VkCommandBuffer cb, const VkPushDescriptorSetWithTemplateInfo *i)
{
    uint32_t n; VkPipelineBindPoint bp; VkWriteDescriptorSet *w = tmpl_writes(i->descriptorUpdateTemplate, VK_NULL_HANDLE, i->pData, &n, &bp); if (!w) return;
    VkPushDescriptorSetInfo p = { VK_STRUCTURE_TYPE_PUSH_DESCRIPTOR_SET_INFO, i->pNext,
        bp == VK_PIPELINE_BIND_POINT_COMPUTE ? VK_SHADER_STAGE_COMPUTE_BIT : bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? VK_SHADER_STAGE_ALL_GRAPHICS : VK_SHADER_STAGE_ALL,
        i->layout, i->set, n, w };
    if (n) G_vkCmdPushDescriptorSet2(cb, &p);
    free(w);
}

/* ---- WSI (ours; design after Mesa's software win32 WSI, src/vulkan/wsi/wsi_common_win32.cpp). The host instance/device enable
   VK_KHR_surface/VK_KHR_swapchain (so PRESENT_SRC_KHR is a legal layout there) but never create a host surface: swapchain images are plain
   bridge VkImages; vkQueuePresentKHR copies the image into a HOST_VISIBLE buffer (the shared heap) and blits it with GDI into the window's
   DC, so win32k clips and composites it like any other window content. ---- */
VKAPI_ATTR VkResult VKAPI_CALL W_vkCreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *pi)
{
    VkInstanceCreateInfo c = *ci; const char **en = calloc(ci->enabledExtensionCount + 1, sizeof *en); c.enabledExtensionCount = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)   /* the host has no win32 surface: guest-only, as is caps2 (G_ below) */
        if (!is_ext(ci->ppEnabledExtensionNames[i], VK_KHR_WIN32_SURFACE_EXTENSION_NAME) &&
            !is_ext(ci->ppEnabledExtensionNames[i], VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) en[c.enabledExtensionCount++] = ci->ppEnabledExtensionNames[i];
    c.ppEnabledExtensionNames = en;
    VkResult r = D.CreateInstance(&c, a, pi); free(en); return r;
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkCreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *pDevice)
{
    VkResult r = D.CreateDevice(pd, ci, a, pDevice);
    if (r == VK_SUCCESS) { struct vkb_obj *o = (struct vkb_obj *)*pDevice; o->pd = pd; o->qfam = ci->queueCreateInfoCount ? ci->pQueueCreateInfos[0].queueFamilyIndex : 0; }
    return r;
}
struct wsurf { HINSTANCE inst; HWND hwnd; };
VKAPI_ATTR VkResult VKAPI_CALL G_vkCreateWin32SurfaceKHR(VkInstance i, const VkWin32SurfaceCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSurfaceKHR *ps)
{
    (void)i; (void)a; struct wsurf *s = calloc(1, sizeof *s); if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->inst = ci->hinstance; s->hwnd = ci->hwnd; *ps = (VkSurfaceKHR)s; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL G_vkDestroySurfaceKHR(VkInstance i, VkSurfaceKHR s, const VkAllocationCallbacks *a) { (void)i; (void)a; free((void *)s); }
VKAPI_ATTR VkBool32 VKAPI_CALL G_vkGetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice pd, uint32_t q) { (void)pd; (void)q; return VK_TRUE; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice pd, uint32_t q, VkSurfaceKHR s, VkBool32 *ok) { (void)pd; (void)q; (void)s; *ok = VK_TRUE; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice pd, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c)
{
    (void)pd; RECT r; if (!GetClientRect(((struct wsurf *)s)->hwnd, &r)) return VK_ERROR_SURFACE_LOST_KHR;
    memset(c, 0, sizeof *c);
    c->minImageCount = 2; c->maxImageCount = 8;
    c->currentExtent.width = r.right - r.left; c->currentExtent.height = r.bottom - r.top;
    c->minImageExtent.width = c->minImageExtent.height = 1; c->maxImageExtent.width = c->maxImageExtent.height = 16384;
    c->maxImageArrayLayers = 1;
    c->supportedTransforms = c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    c->supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    return VK_SUCCESS;
}
#define WSI_LIST(T, src, cnt, out) do { uint32_t k_ = sizeof src / sizeof *src; if (!out) { *cnt = k_; return VK_SUCCESS; } \
    uint32_t c_ = *cnt < k_ ? *cnt : k_; memcpy(out, src, c_ * sizeof(T)); *cnt = c_; return c_ < k_ ? VK_INCOMPLETE : VK_SUCCESS; } while (0)
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkSurfaceFormatKHR *f)
{   /* BGRA: the byte order of a 32 bpp BI_RGB DIB, so present needs no swizzle */
    (void)pd; (void)s; static const VkSurfaceFormatKHR fm[] = { { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR }, { VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } };
    WSI_LIST(VkSurfaceFormatKHR, fm, n, f);
}
/* caps2: vkd3d-proton calls these without looking for the extension. No extension structs are filled in. */
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *i, VkSurfaceCapabilities2KHR *c)
{
    return G_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, i->surface, &c->surfaceCapabilities);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *i, uint32_t *n, VkSurfaceFormat2KHR *f)
{
    VkSurfaceFormatKHR fm[8]; uint32_t k = 8; VkResult r = G_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, i->surface, &k, fm); if (r) return r;
    if (!f) { *n = k; return VK_SUCCESS; }
    uint32_t c = *n < k ? *n : k; for (uint32_t j = 0; j < c; j++) f[j].surfaceFormat = fm[j];
    *n = c; return c < k ? VK_INCOMPLETE : VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkPresentModeKHR *m)
{
    (void)pd; (void)s; static const VkPresentModeKHR pm[] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR };
    WSI_LIST(VkPresentModeKHR, pm, n, m);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice pd, VkSurfaceKHR s, uint32_t *n, VkRect2D *rc)
{
    VkSurfaceCapabilitiesKHR c; VkResult r = G_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, s, &c); if (r) return r;
    VkRect2D one[1] = { { { 0, 0 }, c.currentExtent } }; WSI_LIST(VkRect2D, one, n, rc);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetDeviceGroupPresentCapabilitiesKHR(VkDevice d, VkDeviceGroupPresentCapabilitiesKHR *c)
{
    (void)d; memset(c->presentMask, 0, sizeof c->presentMask); c->presentMask[0] = 1; c->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR; return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetDeviceGroupSurfacePresentModesKHR(VkDevice d, VkSurfaceKHR s, VkDeviceGroupPresentModeFlagsKHR *m) { (void)d; (void)s; *m = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR; return VK_SUCCESS; }

#define SC_MAX 8
/* Present is pipelined: vkQueuePresentKHR submits the copy of the image into its readback slot (fence per slot) and returns; the swapchain's
   present thread (sc_thread) polls the fence, copies the slot into the DIB section and blits it to the window, in present order. So the
   app's next frame overlaps the GPU finishing this one and the blit. A slot is reused (next present of that image) and an image is handed
   out again (acquire) only once its slot is idle; vkQueueWaitIdle / vkDeviceWaitIdle / swapchain destruction wait until every slot is
   (presents are queue operations, so "idle" includes them; tests read the window right after a wait). One readback buffer per image
   (shared heap), or one for all (nrb = 1, effectively synchronous) if the heap has no room for more. */
struct wswap {
    struct wswap *link; VkDevice dev; HWND hwnd; uint32_t n, w, h, next, nrb; VkQueue q;
    VkImage img[SC_MAX]; VkDeviceMemory imem[SC_MAX];
    VkBuffer rb[SC_MAX]; VkDeviceMemory rbmem[SC_MAX]; void *map[SC_MAX];
    VkCommandPool pool; VkCommandBuffer cb[SC_MAX]; VkFence fence[SC_MAX];
    HBITMAP dib; HDC mdc; void *bits;   /* persistent DIB section the readback is copied into, BitBlt'd to the window (see sc_thread) */
    HANDLE thr, work, idle[SC_MAX];   /* work: auto-reset, a slot was queued; idle[k]: manual-reset, set while slot k has no present in flight */
    CRITICAL_SECTION qcs; uint32_t fifo[SC_MAX], qh, qt; volatile LONG quit, err;
    /* zero-copy (dma = 1, Session 8m): the images are ntgpu's exportable dmabufs, shown by the viewer on a subsurface; fm: the slot's freemask
       and flags words in the shared memory (vkb_wire.h). The readback path above stays as the GDI mirror: every gdi_ms (win32k's copy of the
       window stays current for GDI readers and whatever the subsurface does not cover), every present while ntgpu sets VKB_DMAF_MIRROR (no
       viewer, window covered), and once gdi_ms after the last present (trail: the image last presented and not mirrored, -1: none) */
    int dma, trail; uint32_t slot, gdi_ms, acq, npres; volatile LONG *fm; ULONGLONG lastmir, lastpres; VkQueue pq; CRITICAL_SECTION pcs;
};
static struct wswap *sclist; static CRITICAL_SECTION sccs;   /* live swapchains (for the wait-idle drains) */
static void sc_drain(struct wswap *s) { for (uint32_t k = 0; k < s->nrb; k++) if (s->idle[k]) WaitForSingleObject(s->idle[k], INFINITE); }
static void sc_drain_all(VkDevice d)
{
    EnterCriticalSection(&sccs);
    for (struct wswap *s = sclist; s; s = s->link) if (!d || s->dev == d) sc_drain(s);
    LeaveCriticalSection(&sccs);
}
VKAPI_ATTR VkResult VKAPI_CALL W_vkQueueWaitIdle(VkQueue q) { VkResult r = D.QueueWaitIdle(q); sc_drain_all(NULL); return r; }
VKAPI_ATTR VkResult VKAPI_CALL W_vkDeviceWaitIdle(VkDevice d) { VkResult r = D.DeviceWaitIdle(d); sc_drain_all(d); return r; }
static void stats_blit(uint64_t t);
/* wait while a slot's control word equals expect: ntlayer's futex wait on the bridge's shared memory, or on direct mode's own words */
static void slot_wait(volatile LONG *word, uint32_t expect, uint32_t ms)
{
    if (vkd_on) { nkd.wait((volatile uint32_t *)word, expect, ms); return; }
    struct { uint64_t addr; uint32_t expect, ms; } wa = { (uintptr_t)word, expect, ms };
    nt_gpu(2, &wa);
}
/* dma: the app stopped presenting (gdi_ms ago) and its last image was not mirrored: mirror it now, unless it was acquired again since. The copy
   goes on the presenting queue after that present's submit; ntgpu's own fence wait for it ordinarily ended long before gdi_ms */
static void sc_trail(struct wswap *s)
{
    EnterCriticalSection(&s->pcs);
    int i = s->trail; ULONGLONG now = GetTickCount64();
    if (i >= 0 && !(s->acq & (1u << i)) && now - s->lastpres >= s->gdi_ms) {
        uint32_t k = (uint32_t)i % s->nrb;
        if (WaitForSingleObject(s->idle[k], 0) == WAIT_OBJECT_0) {
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &s->cb[i], 0, NULL };
            ResetEvent(s->idle[k]);
            if (D.QueueSubmit(s->pq, 1, &si, s->fence[k]) == VK_SUCCESS) { EnterCriticalSection(&s->qcs); s->fifo[s->qt++ % SC_MAX] = k; LeaveCriticalSection(&s->qcs); }
            else SetEvent(s->idle[k]);
            s->trail = -1; s->lastmir = now;
        }
    }
    LeaveCriticalSection(&s->pcs);
}
static DWORD WINAPI sc_thread(void *arg)
{
    struct wswap *s = arg;
    for (;;) {
        EnterCriticalSection(&s->qcs);
        int have = s->qh != s->qt; uint32_t k = have ? s->fifo[s->qh % SC_MAX] : 0;
        LeaveCriticalSection(&s->qcs);
        if (!have) {
            if (s->quit) return 0;
            if (WaitForSingleObject(s->work, s->dma && s->gdi_ms ? s->gdi_ms : INFINITE) == WAIT_TIMEOUT) sc_trail(s);
            continue;
        }
        /* a wait on ntgpu's wait channel (off its replay loop); without it a poll: the host replays one call at a time, a blocked wait
           there would stall the app's calls (the poll was ~4 round trips a frame) */
        VkResult r; int spins = 0;
        for (;;) {
            if (vkd_on) { r = D.WaitForFences(s->dev, 1, &s->fence[k], VK_TRUE, 1000000000ull); if (r == VK_TIMEOUT) continue; break; }
            int w = gw_slot(1, 1000000000ull);
            if (w >= 0) {
                struct vkb_wait *h = (struct vkb_wait *)(shm + VKB_WAIT_OFF + (size_t)w * VKB_WAIT_STRIDE);
                h->cmd = VKB_WAIT_FENCES; h->n = 1; h->device = dh2u(s->dev); h->timeout = 1000000000ull; h->flags = 1;
                memcpy((uint8_t *)h + sizeof *h, &s->fence[k], 8);
                if (!gw_run(w, &r)) { if (r == VK_TIMEOUT) continue; break; }
            }
            if ((r = D.GetFenceStatus(s->dev, s->fence[k])) != VK_NOT_READY) break;   /* no channel or no free slot: poll */
            Sleep(++spins < 4 ? 0 : 1);
        }
        uint64_t t0 = stats_on() ? __rdtsc() : 0;
        if (r == VK_SUCCESS) {
            /* memcpy into the swapchain's DIB section + BitBlt, not SetDIBitsToDevice(s->map): win32k's SetDIBitsToDevice wraps the caller's
               bits in a temporary surface every call and costs ~4x a plain memcpy + surface-to-surface blit (1920x1080: ~6 ms vs ~1.5 ms) */
            HDC dc = GetDC(s->hwnd);
            if (dc) { GdiFlush(); memcpy(s->bits, s->map[k], (size_t)s->w * s->h * 4); BitBlt(dc, 0, 0, s->w, s->h, s->mdc, 0, 0, SRCCOPY); GdiFlush(); ReleaseDC(s->hwnd, dc); }
            else InterlockedExchange(&s->err, VK_ERROR_SURFACE_LOST_KHR);
        } else InterlockedExchange(&s->err, r);
        D.ResetFences(s->dev, 1, &s->fence[k]);
        if (t0) stats_blit(__rdtsc() - t0);
        EnterCriticalSection(&s->qcs); s->qh++; LeaveCriticalSection(&s->qcs);
        SetEvent(s->idle[k]);
    }
}
static int memtype(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp; D.GetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}
static void sc_free(struct wswap *s)
{
    VkDevice d = s->dev;
    if (s->thr) {
        sc_drain(s); InterlockedExchange(&s->quit, 1); SetEvent(s->work); WaitForSingleObject(s->thr, INFINITE); CloseHandle(s->thr);
        EnterCriticalSection(&sccs); for (struct wswap **pp = &sclist; *pp; pp = &(*pp)->link) if (*pp == s) { *pp = s->link; break; } LeaveCriticalSection(&sccs);
    }
    if (s->work) CloseHandle(s->work);
    for (uint32_t k = 0; k < SC_MAX; k++) { if (s->idle[k]) CloseHandle(s->idle[k]); if (s->fence[k]) D.DestroyFence(d, s->fence[k], NULL); }
    DeleteCriticalSection(&s->qcs); DeleteCriticalSection(&s->pcs);
    if (s->dma) {   /* ntgpu owns the images: it waits for its last fences, tells the viewer and frees them */
        if (vkd_on) nkd.destroy(s->slot);
        else { W *w = vkb_begin(VKB_CMD_DMASC); w_u64(w, dh2u(d)); w_u32(w, 0); w_u32(w, s->slot); vkb_end(vkb_call(w)); }
        memset(s->img, 0, sizeof s->img);
    }
    if (s->mdc) DeleteDC(s->mdc);
    if (s->dib) DeleteObject(s->dib);
    if (s->pool) { D.FreeCommandBuffers(d, s->pool, s->n, s->cb); D.DestroyCommandPool(d, s->pool, NULL); }
    for (uint32_t k = 0; k < SC_MAX; k++) { if (s->rb[k]) D.DestroyBuffer(d, s->rb[k], NULL); if (s->rbmem[k]) D.FreeMemory(d, s->rbmem[k], NULL); }
    for (uint32_t i = 0; i < s->n; i++) { if (s->img[i]) D.DestroyImage(d, s->img[i], NULL); if (s->imem[i]) D.FreeMemory(d, s->imem[i], NULL); }
    free(s);
}
#define SCK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { sc_free(s); return r_; } } while (0)
VKAPI_ATTR VkResult VKAPI_CALL G_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a, VkSwapchainKHR *psc)
{
    (void)a; struct vkb_obj *dv = (struct vkb_obj *)d; VkPhysicalDevice pd = dv->pd;
    struct wswap *s = calloc(1, sizeof *s); if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    InitializeCriticalSection(&s->qcs); InitializeCriticalSection(&s->pcs); s->trail = -1; s->dev = d; s->hwnd = ((struct wsurf *)ci->surface)->hwnd; s->w = ci->imageExtent.width; s->h = ci->imageExtent.height;
    s->n = ci->minImageCount < 2 ? 2 : ci->minImageCount > SC_MAX ? SC_MAX : ci->minImageCount;
    D.GetDeviceQueue(d, dv->qfam, 0, &s->q);
    /* the images: plain host images (the app renders into them directly) */
    const void *fl = NULL;   /* keep only VkImageFormatListCreateInfo from the swapchain's chain */
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext) if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) fl = p;
    VkImageFormatListCreateInfo fli; if (fl) { fli = *(const VkImageFormatListCreateInfo *)fl; fli.pNext = NULL; fl = &fli; }
    VkImageCreateInfo ic = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, fl, 0, VK_IMAGE_TYPE_2D, ci->imageFormat, { s->w, s->h, 1 }, 1, ci->imageArrayLayers,
                             VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, ci->imageSharingMode,
                             ci->queueFamilyIndexCount, ci->pQueueFamilyIndices, VK_IMAGE_LAYOUT_UNDEFINED };
    if (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ic.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    /* zero-copy first: ntgpu's dmabuf images (2 more than asked: the viewer holds one on screen and may have one queued); it fails (GDI
       present below) without a viewer that imports dmabufs, with NT_DMABUF=0 on the host, or for a format/usage the driver cannot export */
    if (ci->imageArrayLayers == 1 && ci->imageSharingMode == VK_SHARING_MODE_EXCLUSIVE) {
        uint32_t n = s->n + 2 > SC_MAX ? SC_MAX : s->n + 2, nvf = fl ? fli.viewFormatCount : 0;
        if (vkd_on) {
            struct vkd_dma_create c = { n, s->w, s->h, ci->imageFormat, ic.usage, ic.flags, nvf, 0, nvf ? (const uint32_t *)fli.pViewFormats : NULL };
            if (nkd.create(d, &c) == VK_SUCCESS) { s->dma = 1; s->n = n; s->slot = c.slot; s->gdi_ms = c.gdi_ms; s->fm = (volatile LONG *)c.words;
                for (uint32_t i = 0; i < n; i++) s->img[i] = (VkImage)c.images[i]; }
        } else {
        W *w = vkb_begin(VKB_CMD_DMASC); w_u64(w, dh2u(d)); w_u32(w, n); w_u32(w, s->w); w_u32(w, s->h); w_u32(w, ci->imageFormat);
        w_u32(w, ic.usage); w_u32(w, ic.flags); w_u32(w, nvf); for (uint32_t j = 0; j < nvf; j++) w_u32(w, fli.pViewFormats[j]);
        R *r = vkb_call(w); VkResult res = (VkResult)r_u32(r); uint32_t slot = r_u32(r), gms = r_u32(r);
        for (uint32_t i = 0; i < n; i++) s->img[i] = (VkImage)r_u64(r);
        if (!r->err && res == VK_SUCCESS) { s->dma = 1; s->n = n; s->slot = slot; s->gdi_ms = gms; s->fm = (volatile LONG *)(shm + VKB_DMA_OFF + (slot & 0xff) * VKB_DMA_STRIDE); }
        else memset(s->img, 0, sizeof s->img);
        vkb_end(r);
        }
    }
    for (uint32_t i = 0; i < s->n && !s->dma; i++) {
        SCK(D.CreateImage(d, &ic, NULL, &s->img[i]));
        VkMemoryRequirements mr; D.GetImageMemoryRequirements(d, s->img[i], &mr);
        int t = memtype(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); if (t < 0) t = memtype(pd, mr.memoryTypeBits, 0);
        VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t };
        SCK(D.AllocateMemory(d, &ma, NULL, &s->imem[i])); SCK(D.BindImageMemory(d, s->img[i], s->imem[i], 0));
    }
    /* readback buffers (HOST_VISIBLE: allocated from the shared heap, so mapped here without a copy): one per image, else one */
    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)s->w * s->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE };
    uint32_t nrb = s->dma ? 2 : s->n;   /* dma: the GDI mirror is occasional, two slots are plenty */
    for (uint32_t k = 0; k < nrb; k++) {
        VkResult r = D.CreateBuffer(d, &bc, NULL, &s->rb[k]);
        VkMemoryRequirements mr; if (r == VK_SUCCESS) D.GetBufferMemoryRequirements(d, s->rb[k], &mr);
        int t = r ? -1 : memtype(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (t < 0 && r == VK_SUCCESS) t = memtype(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (t < 0 && r == VK_SUCCESS) r = VK_ERROR_OUT_OF_HOST_MEMORY;
        VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r ? 0 : mr.size, (uint32_t)t };
        if (r == VK_SUCCESS) r = D.AllocateMemory(d, &ma, NULL, &s->rbmem[k]);
        if (r == VK_SUCCESS) r = D.BindBufferMemory(d, s->rb[k], s->rbmem[k], 0);
        if (r == VK_SUCCESS) r = D.MapMemory(d, s->rbmem[k], 0, VK_WHOLE_SIZE, 0, &s->map[k]);
        if (r != VK_SUCCESS) {   /* out of heap: keep what fits (the first is required) */
            if (s->rb[k]) D.DestroyBuffer(d, s->rb[k], NULL);
            if (s->rbmem[k]) D.FreeMemory(d, s->rbmem[k], NULL);
            s->rb[k] = VK_NULL_HANDLE; s->rbmem[k] = VK_NULL_HANDLE;
            if (!k) { sc_free(s); return r; }
            break;
        }
    }
    s->nrb = s->rb[nrb - 1] ? nrb : 1;
    for (uint32_t k = s->nrb; k < s->n; k++) if (s->rb[k]) { D.DestroyBuffer(d, s->rb[k], NULL); D.FreeMemory(d, s->rbmem[k], NULL); s->rb[k] = VK_NULL_HANDLE; s->rbmem[k] = VK_NULL_HANDLE; }
    /* one pre-recorded copy per image: PRESENT_SRC -> TRANSFER_SRC, copy to its readback slot (image i -> slot i % nrb), back to PRESENT_SRC */
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, dv->qfam };
    SCK(D.CreateCommandPool(d, &pc, NULL, &s->pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, s->n };
    SCK(D.AllocateCommandBuffers(d, &ca, s->cb));
    for (uint32_t i = 0; i < s->n; i++) {
        VkCommandBuffer cb = s->cb[i]; VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        SCK(D.BeginCommandBuffer(cb, &bi));
        VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                    s->img[i], { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        D.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        VkBufferImageCopy rg = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { s->w, s->h, 1 } };
        VkBuffer rb = s->rb[i % s->nrb];
        D.CmdCopyImageToBuffer(cb, s->img[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &rg);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; ib.dstAccessMask = 0; ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; ib.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkBufferMemoryBarrier bb = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                     VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, rb, 0, VK_WHOLE_SIZE };
        D.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 1, &bb, 1, &ib);
        SCK(D.EndCommandBuffer(cb));
    }
    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (uint32_t k = 0; k < s->nrb; k++) {
        SCK(D.CreateFence(d, &fc, NULL, &s->fence[k]));
        if (!(s->idle[k] = CreateEventA(NULL, TRUE, TRUE, NULL))) { sc_free(s); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    }
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), (LONG)s->w, -(LONG)s->h, 1, 32, BI_RGB } };
    s->dib = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &s->bits, NULL, 0); s->mdc = CreateCompatibleDC(NULL);
    if (!s->dib || !s->mdc || !SelectObject(s->mdc, s->dib)) { sc_free(s); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    if (!(s->work = CreateEventA(NULL, FALSE, FALSE, NULL)) || !(s->thr = CreateThread(NULL, 0, sc_thread, s, 0, NULL))) { sc_free(s); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    EnterCriticalSection(&sccs); s->link = sclist; sclist = s; LeaveCriticalSection(&sccs);
    *psc = (VkSwapchainKHR)s; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL G_vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) { (void)d; (void)a; if (sc) sc_free((struct wswap *)sc); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *im)
{
    (void)d; struct wswap *s = (struct wswap *)sc;
    if (!im) { *n = s->n; return VK_SUCCESS; }
    uint32_t c = *n < s->n ? *n : s->n; memcpy(im, s->img, c * sizeof *im); *n = c; return c < s->n ? VK_INCOMPLETE : VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkAcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence f, uint32_t *idx)
{   /* round robin; the image is handed out once its last present's copy is done (its slot idle), then sem/fence signal with an empty submit */
    (void)d; struct wswap *s = (struct wswap *)sc;
    if (s->dma) {   /* any image ntgpu marked free (the viewer released it); none: futex-wait on the freemask in ntlayer (0xFEE op 2) */
        ULONGLONG t0 = GetTickCount64(), ms = timeout == UINT64_MAX ? ~0ull : timeout / 1000000; uint32_t i;
        /* NT_VKPACE (Session 8n): wait until fewer than pace of our presents are still to be drawn by the compositor (the viewer's frame
           callback retires them), so the app's next frame starts on the compositor's beat instead of racing it for the GPU. Not while
           the subsurface is hidden (no callbacks come), and never longer than 50 ms. */
        for (LONG pace = s->fm[3]; pace > 0 && timeout && !(s->fm[1] & VKB_DMAF_MIRROR); ) {
            LONG rt = s->fm[2]; if ((LONG)(s->npres - (uint32_t)rt) < pace) break;
            ULONGLONG el = GetTickCount64() - t0; if (el >= 50 || el >= ms) break;
            slot_wait(&s->fm[2], (uint32_t)rt, (uint32_t)(50 - el));
        }
        for (;;) {
            LONG v = *s->fm;
            if (v) { i = (uint32_t)__builtin_ctz((unsigned)v); if (InterlockedCompareExchange(s->fm, v & ~(LONG)(1u << i), v) == v) break; continue; }
            if (!timeout) return VK_NOT_READY;
            ULONGLONG el = GetTickCount64() - t0; if (el >= ms) return VK_TIMEOUT;
            slot_wait(s->fm, 0, (uint32_t)(ms - el < 100 ? ms - el : 100));
        }
        EnterCriticalSection(&s->pcs); s->acq |= 1u << i; LeaveCriticalSection(&s->pcs);
        WaitForSingleObject(s->idle[i % s->nrb], INFINITE);   /* a GDI mirror copy of it may still run */
        *idx = i;
        if (!sem && !f) return VK_SUCCESS;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, sem ? 1 : 0, &sem };
        return D.QueueSubmit(s->q, 1, &si, f);
    }
    uint32_t i = s->next, k = i % s->nrb;
    if (WaitForSingleObject(s->idle[k], timeout == UINT64_MAX ? INFINITE : (DWORD)(timeout / 1000000 > 0xfffffffe ? 0xfffffffe : timeout / 1000000)) != WAIT_OBJECT_0)
        return timeout ? VK_TIMEOUT : VK_NOT_READY;
    *idx = i; s->next = (s->next + 1) % s->n;
    if (!sem && !f) return VK_SUCCESS;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, sem ? 1 : 0, &sem };
    return D.QueueSubmit(s->q, 1, &si, f);
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkAcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR *i, uint32_t *idx)
{
    return G_vkAcquireNextImageKHR(d, i->swapchain, i->timeout, i->semaphore, i->fence, idx);
}
static void stats_blit(uint64_t t) { st_blit_tsc += t; }   /* present thread (racy with the reset below: statistics only) */
static void stats_frame(uint64_t t0, uint64_t t1, uint64_t t2)
{
    (void)t2; uint64_t now = t1; st_frames++; st_copy_tsc += t1 - t0;
    LARGE_INTEGER q, f; QueryPerformanceCounter(&q);
    if (!st_q0) { st_q0 = q.QuadPart; st_t0 = now; st_frames = st_calls = st_call_tsc = st_copy_tsc = st_blit_tsc = st_kicks = 0; memset(st_hist, 0, sizeof st_hist); return; }
    QueryPerformanceFrequency(&f);
    double sec = (double)(q.QuadPart - st_q0) / (double)f.QuadPart; if (sec < 2.0) return;
    uint64_t tpus = (now - st_t0) / (uint64_t)(sec * 1e6) + 1, fr = st_frames;   /* tsc ticks per us */
    char b[1024];   /* wsprintfA (user32): no float formatting, so fps in tenths and times in us */
    wsprintfA(b, "[nekovk] fps x10 %u | per frame: %u round trips %u us, %u async batches x10, present submit %u us, blit (present thread) %u us, frame %u us\n",
              (unsigned)(fr * 10 / sec), (unsigned)(st_calls / fr), (unsigned)(st_call_tsc / tpus / fr), (unsigned)(st_kicks * 10 / fr), (unsigned)(st_copy_tsc / tpus / fr),
              (unsigned)(st_blit_tsc / tpus / fr), (unsigned)(sec * 1e6 / fr));
    OutputDebugStringA(b);
    /* the top round-trip causes (per frame, x10) */
    int n = wsprintfA(b, "[nekovk] round trips/frame x10:");
    for (int k = 0; k < 8; k++) {
        uint32_t best = 0; int bi = -1;
        for (int i = 0; i < ST_NH; i++) if (st_hist[i] > best) { best = st_hist[i]; bi = i; }
        if (bi < 0) break;
        n += wsprintfA(b + n, " %s %u", bi == ST_NH - 1 ? "(flush)" : bi == ST_NH - 2 ? "ALLOCDS" : bi == ST_NH - 3 ? "MAPINFO" : bi == ST_NH - 4 ? "DMASC" : bi == ST_NH - 5 ? "DMAPRESENT" : bi < VKB_NCMD ? vkb_cmdname[bi] + 2 : "?",
                       (unsigned)(best * 10 / fr));
        st_hist[bi] = 0;
    }
    lstrcatA(b + n, "\n"); OutputDebugStringA(b); memset(st_hist, 0, sizeof st_hist);
    st_q0 = q.QuadPart; st_t0 = now; st_frames = st_calls = st_call_tsc = st_copy_tsc = st_blit_tsc = st_kicks = 0;
}
static VkResult present_dma(VkQueue q, struct wswap *s, uint32_t i, const VkPresentInfoKHR *pi, uint64_t t0)
{
    VkResult r = (VkResult)InterlockedExchange(&s->err, 0); if (r < 0) return r;
    EnterCriticalSection(&s->pcs);
    ULONGLONG now = GetTickCount64(); uint32_t nw = pi->waitSemaphoreCount;
    int mir = (s->fm[1] & VKB_DMAF_MIRROR) || (s->gdi_ms && now - s->lastmir >= s->gdi_ms);
    s->acq &= ~(1u << i); s->trail = -1; s->pq = q;
    if (mir) {   /* the readback copy waits for the app's semaphores; the dmabuf present after it on the same queue needs no waits */
        uint32_t k = i % s->nrb;
        WaitForSingleObject(s->idle[k], INFINITE);
        VkPipelineStageFlags *st = calloc(nw + 1, sizeof *st);
        for (uint32_t j = 0; j < nw; j++) st[j] = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, nw, pi->pWaitSemaphores, st, 1, &s->cb[i], 0, NULL };
        ResetEvent(s->idle[k]);
        r = D.QueueSubmit(q, 1, &si, s->fence[k]); free(st);
        if (r == VK_SUCCESS) { EnterCriticalSection(&s->qcs); s->fifo[s->qt++ % SC_MAX] = k; LeaveCriticalSection(&s->qcs); SetEvent(s->work); nw = 0; s->lastmir = now; }
        else SetEvent(s->idle[k]);
    }
    LeaveCriticalSection(&s->pcs);
    RECT rc; POINT o = { 0, 0 }; HWND root = GetAncestor(s->hwnd, GA_ROOT);
    if (!GetClientRect(s->hwnd, &rc)) rc.right = rc.bottom = rc.left = rc.top = 0;
    ClientToScreen(s->hwnd, &o);
    if (r == VK_SUCCESS && vkd_on) {
        uint64_t ws[64]; for (uint32_t j = 0; j < nw && j < 64; j++) ws[j] = (uint64_t)pi->pWaitSemaphores[j];
        struct vkd_dma_present p = { s->slot, i, (uint32_t)(uintptr_t)(root ? root : s->hwnd), o.x, o.y, (uint32_t)(rc.right - rc.left), (uint32_t)(rc.bottom - rc.top), nw, ws };
        r = (VkResult)nkd.present(q, &p);
    } else if (r == VK_SUCCESS) {
        W *w = vkb_begin(VKB_CMD_DMAPRESENT); w_u64(w, dh2u(q)); w_u32(w, s->slot); w_u32(w, i); w_u32(w, (uint32_t)(uintptr_t)(root ? root : s->hwnd));
        w_u32(w, (uint32_t)o.x); w_u32(w, (uint32_t)o.y); w_u32(w, (uint32_t)(rc.right - rc.left)); w_u32(w, (uint32_t)(rc.bottom - rc.top));
        w_u32(w, nw); for (uint32_t j = 0; j < nw; j++) w_u64(w, (uint64_t)pi->pWaitSemaphores[j]);
        R *rr = vkb_call(w); r = rr->err ? VK_ERROR_DEVICE_LOST : (VkResult)r_u32(rr); vkb_end(rr);
    }
    EnterCriticalSection(&s->pcs);
    if (r == VK_SUCCESS) { s->lastpres = GetTickCount64(); if (!mir) s->trail = (int)i; s->npres++; }
    else InterlockedOr(s->fm, (LONG)(1u << i));   /* not queued: the image is free again */
    LeaveCriticalSection(&s->pcs);
    if (t0) stats_frame(t0, __rdtsc(), 0);
    if (r == VK_SUCCESS && ((uint32_t)(rc.right - rc.left) != s->w || (uint32_t)(rc.bottom - rc.top) != s->h)) return VK_SUBOPTIMAL_KHR;
    return r;
}
static VkResult present1(VkQueue q, struct wswap *s, uint32_t i, const VkPresentInfoKHR *pi)
{
    uint64_t t0 = stats_on() ? __rdtsc() : 0;
    if (s->dma) return present_dma(q, s, i, pi, t0);
    VkResult r = (VkResult)InterlockedExchange(&s->err, 0); if (r < 0) return r;   /* a failure of an earlier present's blit */
    uint32_t k = i % s->nrb;
    WaitForSingleObject(s->idle[k], INFINITE);   /* nrb = 1: the previous present's blit; else free already (acquire waited) */
    VkPipelineStageFlags *st = calloc(pi->waitSemaphoreCount + 1, sizeof *st);
    for (uint32_t j = 0; j < pi->waitSemaphoreCount; j++) st[j] = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, pi->waitSemaphoreCount, pi->pWaitSemaphores, st, 1, &s->cb[i], 0, NULL };
    ResetEvent(s->idle[k]);
    r = D.QueueSubmit(q, 1, &si, s->fence[k]); free(st);
    if (r != VK_SUCCESS) { SetEvent(s->idle[k]); return r; }
    EnterCriticalSection(&s->qcs); s->fifo[s->qt++ % SC_MAX] = k; LeaveCriticalSection(&s->qcs);
    SetEvent(s->work);
    if (t0) stats_frame(t0, __rdtsc(), 0);
    RECT rc; if (GetClientRect(s->hwnd, &rc) && ((uint32_t)(rc.right - rc.left) != s->w || (uint32_t)(rc.bottom - rc.top) != s->h)) return VK_SUBOPTIMAL_KHR;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi)
{
    VkResult all = VK_SUCCESS;
    for (uint32_t k = 0; k < pi->swapchainCount; k++) {
        VkPresentInfoKHR one = *pi; if (k) one.waitSemaphoreCount = 0;   /* the semaphores are waited on once, by the first copy */
        VkResult r = present1(q, (struct wswap *)pi->pSwapchains[k], pi->pImageIndices[k], &one);
        if (pi->pResults) pi->pResults[k] = r;
        if (r < 0 ? all >= 0 : all == VK_SUCCESS) all = r;
    }
    return all;
}

/* ---- ICD interface (Khronos loader-ICD contract, as LiberNT's vulkan-1 loader implements it) ---- */
__declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pVersion)
{
#ifdef _WIN64
    if (!shm && !vkd_on) vkd_open_direct();
    if (!shm && !vkd_on) {
#else
    if (!shm) {
#endif
        uint64_t m = 0; if (nt_gpu(0, &m) != 0 || !m) return VK_ERROR_INCOMPATIBLE_DRIVER; shm = (uint8_t *)(uintptr_t)m;
#ifdef _WIN64
        __atomic_or_fetch(&((struct vkb_ctl *)shm)->pad, VKB_CTLF_GBAR, __ATOMIC_SEQ_CST);   /* this nekovk maps VKB_MAPINFO_ABS (ReBAR) */
#endif
    }
    if (*pVersion > 5) *pVersion = 5;
    return VK_SUCCESS;
}
__declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) { return G_vkGetInstanceProcAddr(instance, pName); }

/* How often cs is retried before a thread sleeps on it (LiberNT's RtlEnterCriticalSection, on machines with more than one CPU). Off by
   default: with 4000, tests/vkmt showed no gain in waits, run time or CPU with private encoding (and 7.5% slower with NEKOVK_LOCKENC=1
   in the replay-bound run). NEKOVK_SPIN=<n> turns it on. */
static DWORD cs_spin(void)
{
    char b[16];
    return GetEnvironmentVariableA("NEKOVK_SPIN", b, sizeof b) > 0 ? (DWORD)atoi(b) : 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
    (void)h; (void)r;
    if (why == DLL_PROCESS_ATTACH) { InitializeCriticalSectionAndSpinCount(&cs, cs_spin()); InitializeCriticalSection(&tcs); InitializeCriticalSection(&sccs); q_tls = TlsAlloc(); }
    else if (why == DLL_THREAD_DETACH && q_tls != TLS_OUT_OF_INDEXES) { free(TlsGetValue(q_tls)); TlsSetValue(q_tls, NULL); }
    return TRUE;
}
