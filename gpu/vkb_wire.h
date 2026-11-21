/* NekoNT GPU bridge: wire primitives shared by the guest ICD (nekovk.dll) and the host replayer (ntgpu). Ours.
   A call is one request in the shared memfd's request area ([u32 len][u32 cmd][params]; void input-only commands queue up as such records
   ahead of the next synchronous one) and one reply in the reply area ([ret][outputs]);
   the encoders/decoders for every Vulkan struct and command are generated from vk.xml by gen_vkbridge.py into vkb_gen.h.
   Pointers travel as [u32 n][n elements] (n = ~0 for NULL, high bit = "no data, zero-filled": skeletons of output arrays);
   handles and size_t as u64; pointer-free structs (the same layout on x86_64 and Win32/i686) as raw bytes. */
#ifndef VKB_WIRE_H
#define VKB_WIRE_H
#include <stdint.h>

/* shared memory layout (offsets in the memfd); the heap backs every HOST_VISIBLE allocation (imported on the host with VK_EXT_external_memory_host) */
#define VKB_CTL_OFF   0x0
#define VKB_REQ_OFF   0x10000
#define VKB_REQ_SIZE  0x2000000
#define VKB_REP_OFF   (VKB_REQ_OFF + VKB_REQ_SIZE)
#define VKB_REP_SIZE  0x2000000
#define VKB_HEAP_OFF  (VKB_REP_OFF + VKB_REP_SIZE)
#define VKB_MAGIC     0x4b47454eu   /* 'NEGK' */
struct vkb_ctl { uint32_t magic, req_len, rep_len, pad; uint64_t heap_off, heap_size, total; };

/* bridge-private commands (ids above the generated range) */
#define VKB_CMD_MAPINFO 0x7ffffff0u   /* (u64 memory) -> (u64 heap offset or ~0) */
/* (u64 device, u32 queued, VkDescriptorSetAllocateInfo, u32 ids[descriptorSetCount]) -> (u32 VkResult). Descriptor sets are guest-assigned
   ids (1, 2, ...) that the host maps to its sets on decode; the guest queues the call (queued = 1) when the pool provably has room */
#define VKB_CMD_ALLOCDS 0x7ffffff1u
/* zero-copy present (dmabuf swapchain; Session 8m). ntgpu allocates the swapchain images itself as exportable dmabufs (DRM format modifier
   tiling) and hands their fds to the Wayland viewer (ntview-wl), which shows them on a subsurface through zwp_linux_dmabuf_v1.
   DMASC: (u64 device, u32 n, w, h, format, usage, flags, nviewfmts, viewfmts[]) -> (u32 VkResult, u32 slot, u32 gdi_ms, u64 images[n]);
   n = 0 with the slot in w destroys it. gdi_ms: how often the guest still mirrors a presented image into the win32k window (0: never).
   DMAPRESENT: (u64 queue, u32 slot, image, hwnd, i32 x, y, u32 w, h, nwait, u64 waits[]) -> (u32 VkResult): queue the image's present (after
   the waits); ntgpu waits for its fence and passes it to the viewer. Per slot, in the CTL page at VKB_DMA_OFF + slot * VKB_DMA_STRIDE:
   u32 freemask (ntgpu sets bit k and FUTEX_WAKEs the word when image k is free again, i.e. the viewer released it; the guest clears the bit
   on acquire and futex-waits through 0xFEE op 2 while it is 0), u32 flags (VKB_DMAF_*, set by ntgpu), u32 retired (PRESENTs the compositor
   has drawn or that were dropped, ntgpu FUTEX_WAKEs it) and u32 pace (NT_VKPACE, set by ntgpu: acquire waits while that many presents are
   not retired yet; 0 = never, the latest-wins mailbox of Session 8m). */
#define VKB_CMD_DMASC      0x7ffffff2u
#define VKB_CMD_DMAPRESENT 0x7ffffff3u
#define VKB_DMA_OFF        0x1000
#define VKB_DMA_MAX        16
#define VKB_DMA_STRIDE     64
#define VKB_DMA_IMAGES     8
#define VKB_DMAF_MIRROR    1u   /* no viewer shows the images (it went away, or the window is covered): mirror every present into GDI */
/* ntgpu <-> viewer: SOCK_SEQPACKET on the abstract socket "\0ntview-dmabuf-<pid of the ntlayer that spawned both>"; slot = index | gen << 8 */
enum { VKB_VM_ADD = 1, VKB_VM_DEL, VKB_VM_PRESENT, VKB_VM_RELEASE, VKB_VM_MODS, VKB_VM_FLAGS, VKB_VM_FRAME };
struct vkb_vm_mod { uint32_t fourcc, pad; uint64_t mod; };
struct vkb_vm_mods { uint32_t type, n; struct vkb_vm_mod m[]; };   /* viewer -> ntgpu on connect: what the compositor imports */
struct vkb_vm_add { uint32_t type, slot, n, w, h, fourcc; uint64_t mod; uint32_t offset, stride; };   /* + n dmabuf fds (SCM_RIGHTS), one plane each */
struct vkb_vm_del { uint32_t type, slot; };
struct vkb_vm_present { uint32_t type, slot, image, hwnd; int32_t x, y; uint32_t w, h; };   /* hwnd: root window; x, y, w, h: client area, screen */
struct vkb_vm_release { uint32_t type, slot, image; };   /* viewer -> ntgpu: exactly one per PRESENT */
struct vkb_vm_flags { uint32_t type, slot, flags; };     /* viewer -> ntgpu: VKB_DMAF_MIRROR while the window is covered */
struct vkb_vm_frame { uint32_t type, slot, seq; };       /* viewer -> ntgpu: the first seq PRESENTs of the slot are retired (the frame callback of
                                                            the commit after the seq-th one came, or they were not shown): pacing, NT_VKPACE */

#ifndef VKB_LAYOUT_ONLY   /* ntlayer (gpu.inc) needs only the layout above */
#include <string.h>
#include <stddef.h>
#include <vulkan/vulkan.h>

typedef struct { uint8_t *p, *end; int err; } W;
typedef struct { const uint8_t *p, *end; int err; } R;

static inline void w_put(W *w, const void *s, size_t n) { if (w->err || (size_t)(w->end - w->p) < n) { w->err = 1; return; } if (n) memcpy(w->p, s, n); w->p += n; }
static inline void r_get(R *r, void *d, size_t n) { if (r->err || (size_t)(r->end - r->p) < n) { r->err = 1; memset(d, 0, n); return; } if (n) memcpy(d, r->p, n); r->p += n; }
static inline void w_u32(W *w, uint32_t v) { w_put(w, &v, 4); }
static inline void w_u64(W *w, uint64_t v) { w_put(w, &v, 8); }
static inline uint32_t r_u32(R *r) { uint32_t v; r_get(r, &v, 4); return v; }
static inline uint64_t r_u64(R *r) { uint64_t v; r_get(r, &v, 8); return v; }

/* per-call scratch arena for decoded data (reset at the start of every call; zero-filled) */
void *vkb_alloc(size_t n);

static inline void w_str(W *w, const char *s) { if (!s) { w_u32(w, ~0u); return; } uint32_t n = (uint32_t)strlen(s); w_u32(w, n); w_put(w, s, n); }
static inline const char *r_str(R *r) { uint32_t n = r_u32(r); if (n == ~0u || r->err) return NULL; char *s = (char *)vkb_alloc((size_t)n + 1); r_get(r, s, n); s[n] = 0; return s; }
static inline void w_strv(W *w, const char *const *v, uint32_t n, int sk) { if (!v || sk) { w_u32(w, ~0u); return; } w_u32(w, n); for (uint32_t i = 0; i < n; i++) w_str(w, v[i]); }
static inline const char **r_strv(R *r) { uint32_t n = r_u32(r); if (n == ~0u || r->err) return NULL; const char **v = (const char **)vkb_alloc((size_t)(n ? n : 1) * sizeof *v); for (uint32_t i = 0; i < n && !r->err; i++) v[i] = r_str(r); return v; }

#define VKB_TERM 0x7fffffffu   /* pNext chain terminator (sType 0 is VK_STRUCTURE_TYPE_APPLICATION_INFO) */
#endif
#endif
