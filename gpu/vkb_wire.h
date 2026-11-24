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
struct vkb_ctl { uint32_t magic, req_len, rep_len, pad; uint64_t heap_off, heap_size, total; uint32_t req_off, pad2; };   /* req_off: VKB_CTLF_ASYNC only */

/* bridge-private commands (ids above the generated range) */
#define VKB_CMD_MAPINFO 0x7ffffff0u   /* (u64 memory) -> (u64 heap offset, VKB_MAPINFO_ABS | address, or ~0) */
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
/* GPU waits off the replay loop: a vkWaitForFences / vkWaitSemaphores would block ntgpu's single replay loop (and the guest's global queue
   lock) for the whole wait, so no other guest thread could record or submit meanwhile (DXVK's submit thread waits on its timeline semaphore
   while the CS thread keeps recording: 30% of the wall time was spent so). Instead the guest flushes its queued records, then fills one of
   VKB_WAIT_N slots of the CTL page (VKB_WAIT_OFF + k * VKB_WAIT_STRIDE) and issues 0xFEE op 3 (rdx = the slot's address): ntlayer sets
   state = 1, FUTEX_WAKEs it and FUTEX_WAITs (baton released) until it changes; ntgpu's wait thread k (FUTEX_WAITing on the word) runs the wait
   on the driver, stores the VkResult and sets state = 2 + FUTEX_WAKE. ntgpu sets VKB_CTLF_WAIT in ctl->pad once the threads run (else the
   guest uses the ordinary synchronous call). Slot: struct vkb_wait, then u64 handles[n] and (semaphores) u64 values[n]. */
#define VKB_WAIT_OFF    0x8000
#define VKB_WAIT_N      8
#define VKB_WAIT_STRIDE 0x1000
#define VKB_WAIT_MAXN   ((VKB_WAIT_STRIDE - 48) / 16)
#define VKB_CTLF_WAIT   1u
enum { VKB_WAIT_FENCES = 1, VKB_WAIT_SEMS = 2 };
/* asynchronous batches (Session 8r): the guest hands queued records to ntgpu without waiting (0xFEE op 4: ntlayer writes the byte 2 to the
   socket and returns), so the app records the next commands while ntgpu replays the previous ones. A batch is ent[seq % VKB_ASYNC_N] =
   { offset in the request area, length }, written before op 4; ntgpu takes them in socket order, replays them with replies discarded, then
   sets done = number of batches finished and FUTEX_WAKEs it. Later batches and the next synchronous request (ctl->req_off, req_len; byte 1)
   go after them in the request area, which restarts at 0 once nothing is in flight; a synchronous request is replayed after every batch sent
   before it. The guest keeps at most VKB_ASYNC_N batches in flight. ntgpu sets VKB_CTLF_ASYNC in ctl->pad (else: offsets 0, no op 4). */
#define VKB_ASYNC_OFF   0x2000
#define VKB_ASYNC_N     64
#define VKB_CTLF_ASYNC  2u
struct vkb_async { uint32_t head, done, pad[2]; struct { uint32_t off, len; } ent[VKB_ASYNC_N]; };
/* ReBAR memory (Session 8s): the driver's DEVICE_LOCAL|HOST_VISIBLE type cannot import host memory, so it used to lose HOST_VISIBLE and DXVK put
   its dynamic/constant buffers in system memory, which the GPU reads over PCIe every frame. NVIDIA maps such memory at vkAllocateMemory with
   mmap(/dev/nvidiaN fd); ntgpu interposes that mmap and, while it replays the synchronous call that allocates, writes struct vkb_barmsg
   (op VKB_BAR_MAP, the device fd attached with SCM_RIGHTS) to the socket: ntlayer does the same mmap in the guest's address space and answers
   u64 address (0: failed). Unmaps (vkFreeMemory, which may be replayed asynchronously) are sent as op VKB_BAR_UNMAP before the reply byte of
   the next synchronous call; no answer. ntlayer sets VKB_CTLF_LBAR when it serves these (64-bit only), the guest ICD VKB_CTLF_GBAR when it
   understands VKB_MAPINFO_ABS (MAPINFO answers bit 63 | the absolute address instead of a heap offset); ntgpu exposes the type only with both. */
#define VKB_CTLF_LBAR   4u
#define VKB_CTLF_GBAR   8u
#define VKB_MAPINFO_ABS (1ull << 63)
enum { VKB_BAR_MAP = 3, VKB_BAR_UNMAP = 4 };
struct vkb_barmsg { uint8_t op, pad[7]; uint64_t addr, len, off; uint32_t prot, flags; };
_Static_assert(sizeof(struct vkb_barmsg) == 40, "vkb_barmsg");
struct vkb_wait { uint32_t state, cmd, result, n; uint64_t device, timeout; uint32_t flags, pad; uint64_t pad2; };   /* flags: waitAll / VkSemaphoreWaitFlags */
_Static_assert(sizeof(struct vkb_wait) == 48, "vkb_wait");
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
