/* nekovk.dll - NekoNT guest Vulkan ICD (ours). Loaded by LiberNT's vulkan-1.dll like any Windows ICD (registry
   HKLM\SOFTWARE\Khronos\Vulkan\Drivers -> nekovk_icd.json); every Vulkan command is serialized by the generated thunks in
   vkb_gen.h into the shared memfd that ntlayer maps (private service 0xFEE, gpu.inc) and replayed by the host ntgpu process
   on the real Linux Vulkan driver. HOST_VISIBLE memory lives in the memfd heap, so vkMapMemory is a pointer into it.
   Build: x86_64-w64-mingw32-gcc -O2 -shared -I/usr/include -o nekovk.dll nekovk.c (see gpu/build.sh). */
#include <windows.h>
#include <stdlib.h>
#define VKB_GUEST
#include "vkb_wire.h"

/* ---- transport ---- */
static long nt_gpu(long op, void *arg)
{
    long r; register long r10 asm("r10") = op;
    asm volatile("syscall" : "=a"(r) : "a"(0xFEEL), "r"(r10), "d"(arg) : "rcx", "r11", "memory");
    return r;
}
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
struct vkb_obj { void *loader_data; uint64_t host; struct vkb_obj *next; };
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
#define VKB_DH2U(h) dh2u((const void *)(h))
#define VKB_U2DH(u) u2dh(u)
#define VKB_SKIPPED(t) ((void)(t))   /* unknown pNext node: dropped from the chain (the host never sees it) */

static W *vkb_begin(uint32_t id)
{
    EnterCriticalSection(&cs);
    arena_used = 0;
    tw.p = shm + VKB_REQ_OFF; tw.end = shm + VKB_REQ_OFF + VKB_REQ_SIZE; tw.err = 0;
    w_u32(&tw, id);
    return &tw;
}
static R *vkb_call(W *w)
{
    struct vkb_ctl *ctl = (struct vkb_ctl *)shm;
    tr.err = 1; tr.p = tr.end = shm + VKB_REP_OFF;
    if (w->err) return &tr;   /* request did not fit */
    ctl->req_len = (uint32_t)(w->p - (shm + VKB_REQ_OFF)); ctl->rep_len = 0;
    if (nt_gpu(1, NULL) != 0 || !ctl->rep_len) return &tr;
    tr.err = 0; tr.end = shm + VKB_REP_OFF + ctl->rep_len;
    return &tr;
}
static void vkb_end(R *r) { (void)r; LeaveCriticalSection(&cs); }

#include "vkb_gen.h"

/* ---- guest-only commands ---- */
static int gcmp(const void *k, const void *e) { return strcmp((const char *)k, ((const struct vkb_gent *)e)->name); }
static PFN_vkVoidFunction lookup(const char *n)
{
    if (!n) return NULL;
    const struct vkb_gent *e = bsearch(n, vkb_gtab, sizeof vkb_gtab / sizeof *vkb_gtab, sizeof *vkb_gtab, gcmp);
    return e ? e->fn : NULL;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL G_vkGetInstanceProcAddr(VkInstance instance, const char *pName) { (void)instance; return lookup(pName); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL G_vkGetDeviceProcAddr(VkDevice device, const char *pName) { (void)device; return lookup(pName); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount, VkLayerProperties *pProperties) { (void)pProperties; *pPropertyCount = 0; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkEnumerateDeviceLayerProperties(VkPhysicalDevice pd, uint32_t *pPropertyCount, VkLayerProperties *pProperties) { (void)pd; (void)pProperties; *pPropertyCount = 0; return VK_SUCCESS; }

static uint64_t mapinfo(VkDeviceMemory m)
{
    W *w = vkb_begin(VKB_CMD_MAPINFO); w_u64(w, (uint64_t)(uintptr_t)m);
    R *r = vkb_call(w); uint64_t off = r_u64(r); if (r->err) off = ~0ull;
    vkb_end(r); return off;
}
VKAPI_ATTR VkResult VKAPI_CALL G_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **ppData)
{
    (void)device; (void)size; (void)flags;
    uint64_t off = mapinfo(memory);
    if (off == ~0ull) { *ppData = NULL; return VK_ERROR_MEMORY_MAP_FAILED; }
    *ppData = shm + VKB_HEAP_OFF + off + offset; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL G_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) { (void)device; (void)memory; }
VKAPI_ATTR VkResult VKAPI_CALL G_vkMapMemory2(VkDevice device, const VkMemoryMapInfo *i, void **ppData) { return G_vkMapMemory(device, i->memory, i->offset, i->size, i->flags, ppData); }
VKAPI_ATTR VkResult VKAPI_CALL G_vkUnmapMemory2(VkDevice device, const VkMemoryUnmapInfo *i) { (void)device; (void)i; return VK_SUCCESS; }

/* extension lists: only extensions the bridge can marshal (vkb_exts, generated) are reported */
static int ecmp(const void *k, const void *e) { return strcmp((const char *)k, *(const char *const *)e); }
#define EXT_BODY(CALL) \
    uint32_t n = 0; VkResult res = CALL(&n, NULL); if (res != VK_SUCCESS) return res; \
    VkExtensionProperties *all = calloc(n ? n : 1, sizeof *all); res = CALL(&n, all); \
    uint32_t k = 0; \
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) { free(all); return res; } \
    for (uint32_t i = 0; i < n; i++) \
        if (bsearch(all[i].extensionName, vkb_exts, sizeof vkb_exts / sizeof *vkb_exts - 1, sizeof *vkb_exts, ecmp)) all[k++] = all[i]; \
    if (!pProperties) { *pPropertyCount = k; free(all); return VK_SUCCESS; } \
    uint32_t c = *pPropertyCount < k ? *pPropertyCount : k; memcpy(pProperties, all, c * sizeof *all); *pPropertyCount = c; free(all); \
    return c < k ? VK_INCOMPLETE : VK_SUCCESS;
#define I_CALL(pc, pp) G_vkEnumerateInstanceExtensionProperties(pLayerName, pc, pp)
#define D_CALL(pc, pp) G_vkEnumerateDeviceExtensionProperties(physicalDevice, pLayerName, pc, pp)
VKAPI_ATTR VkResult VKAPI_CALL W_vkEnumerateInstanceExtensionProperties(const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) { EXT_BODY(I_CALL) }
VKAPI_ATTR VkResult VKAPI_CALL W_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice, const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties) { EXT_BODY(D_CALL) }

/* ---- ICD interface (Khronos loader-ICD contract, as LiberNT's vulkan-1 loader implements it) ---- */
__declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pVersion)
{
    if (!shm) { uint64_t m = 0; if (nt_gpu(0, &m) != 0 || !m) return VK_ERROR_INCOMPATIBLE_DRIVER; shm = (uint8_t *)(uintptr_t)m; }
    if (*pVersion > 5) *pVersion = 5;
    return VK_SUCCESS;
}
__declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) { return G_vkGetInstanceProcAddr(instance, pName); }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
    (void)h; (void)r;
    if (why == DLL_PROCESS_ATTACH) InitializeCriticalSection(&cs);
    return TRUE;
}
