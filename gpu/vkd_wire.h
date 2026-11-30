/* What the Windows side (gpu/nekovk.c) and ntlayer-direct (gpu/vkd_host.inc) share for direct driver calls (NT_VKD). */
#ifndef VKD_WIRE_H
#define VKD_WIRE_H
#include <stdint.h>
/* Wrapper of a dispatchable handle. Both Vulkan loaders write their dispatch pointer into a handle's first word, so the program never sees the
   host driver's own handle. The first five fields are nekovk.c's struct vkb_obj (asserted there): the guest's window code reads pd / qfam. */
struct vkd_disp;
struct vkd_obj { void *loader_data; uint64_t host; struct vkd_obj *next; void *pd; uint32_t qfam; struct vkd_disp *disp; };
#define VKD_LOADER_MAGIC 0x01CDC0DEu
/* service 0xFEE op VKD_OP_OPEN, rdx = struct vkd_open *: gipa = address of a Windows-callable  void *gipa(const char *name)  that returns the
   address of the driver function of that name (or of a private "nkd_" function), NULL if there is none */
#define VKD_OP_OPEN 5
#define VKD_OPEN_VERSION 1
struct vkd_open { uint32_t version, pad; uint64_t gipa; };
/* zero-copy present, the private functions behind gipa (gpu/vk_dmabuf.inc runs them in this process):
     int  nkd_dmaCreate(void *device, struct vkd_dma_create *)     -> VkResult
     void nkd_dmaDestroy(uint32_t slot)
     int  nkd_dmaPresent(void *queue, const struct vkd_dma_present *)   -> VkResult
     void nkd_dmaWait(volatile uint32_t *word, uint32_t expect, uint32_t ms)   futex wait on a slot's control word, at most 1000 ms */
struct vkd_dma_create {
    uint32_t n, width, height, format, usage, flags, nviewfmts, pad; const uint32_t *viewfmts;
    uint32_t slot, gdi_ms; uint64_t images[8]; volatile uint32_t *words;   /* results; words: the slot's control words (vkb_wire.h VKB_DMA_OFF) */
};
struct vkd_dma_present { uint32_t slot, image, hwnd; int32_t x, y; uint32_t w, h, nwait; const uint64_t *waits; };
#endif
