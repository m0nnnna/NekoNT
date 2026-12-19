#!/usr/bin/env python3
# NekoNT GPU bridge: generate the Vulkan call marshalling (vkb_gen.h) from the Khronos registry (vk.xml), using the registry's own parser
# (reg.py + base_generator.py + vulkan_object.py from /usr/share/vulkan/registry, lifted as a library, not copied). Ours: the marshalling rules.
#   VKB_GUEST: G_<cmd> thunks (encode, call the bridge, decode outputs in place), vkb_gtab[] name -> thunk (aliases included)
#   VKB_HOST:  H_<cmd> handlers (decode, call the host loader, encode outputs), vkb_htab[] id -> handler
#   both:      E_/D_ (body) and EF_/DF_ (body + pNext chain) per struct, vkb_chain_enc/dec over every supported sType, vkb_exts[]
import sys, os, re
REG = os.environ.get('VK_REGISTRY', '/usr/share/vulkan/registry')
sys.path.insert(0, REG)
from xml.etree import ElementTree
from reg import Registry
import base_generator as bg

OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vkb_gen.h')
SCALARS = {'uint8_t', 'int8_t', 'uint16_t', 'int16_t', 'uint32_t', 'int32_t', 'uint64_t', 'int64_t', 'float', 'double', 'char', 'int',
           'VkBool32', 'VkDeviceSize', 'VkDeviceAddress', 'VkSampleMask', 'VkFlags', 'VkFlags64'}
# implemented by hand in nekovk.c (guest side only: never sent over the wire as such)
GUEST_ONLY = {'vkGetInstanceProcAddr', 'vkGetDeviceProcAddr', 'vkEnumerateDeviceLayerProperties', 'vkEnumerateInstanceLayerProperties',
              'vkMapMemory', 'vkUnmapMemory', 'vkMapMemory2', 'vkUnmapMemory2',
              # template updates: pData's layout is defined by the template; nekovk.c turns them into VkWriteDescriptorSet lists
              'vkUpdateDescriptorSetWithTemplate', 'vkCmdPushDescriptorSetWithTemplate', 'vkCmdPushDescriptorSetWithTemplate2'}
# window-system integration, implemented in the guest (nekovk.c: Win32 surface, swapchain of bridge images, GDI present)
WSI = {'vkCreateWin32SurfaceKHR', 'vkDestroySurfaceKHR', 'vkGetPhysicalDeviceWin32PresentationSupportKHR', 'vkGetPhysicalDeviceSurfaceSupportKHR',
       'vkGetPhysicalDeviceSurfaceCapabilitiesKHR', 'vkGetPhysicalDeviceSurfaceFormatsKHR', 'vkGetPhysicalDeviceSurfacePresentModesKHR',
       'vkGetPhysicalDevicePresentRectanglesKHR', 'vkGetDeviceGroupPresentCapabilitiesKHR', 'vkGetDeviceGroupSurfacePresentModesKHR',
       'vkGetPhysicalDeviceSurfaceCapabilities2KHR', 'vkGetPhysicalDeviceSurfaceFormats2KHR',
       'vkCreateSwapchainKHR', 'vkDestroySwapchainKHR', 'vkGetSwapchainImagesKHR', 'vkAcquireNextImageKHR', 'vkAcquireNextImage2KHR', 'vkQueuePresentKHR'}
GUEST_ONLY |= WSI
WSI_OTHER = re.compile(r'Surface|Swapchain|Present')   # other WSI commands: not in the name table (their handles are guest objects)
# thunk generated, but the name table points at a hand-written W_<cmd> in nekovk.c that wraps it
GUEST_WRAP = {'vkEnumerateInstanceExtensionProperties', 'vkEnumerateDeviceExtensionProperties', 'vkCreateInstance', 'vkCreateDevice',
              'vkDestroyInstance', 'vkDestroyDevice', 'vkFreeCommandBuffers', 'vkCreateDescriptorUpdateTemplate', 'vkDestroyDescriptorUpdateTemplate',
              # descriptor sets get guest-assigned ids (nekovk.c: pool accounting; ntgpu.c: id -> host set table, VKB_XDS)
              'vkCreateDescriptorPool', 'vkDestroyDescriptorPool', 'vkResetDescriptorPool', 'vkCreateDescriptorSetLayout',
              'vkAllocateDescriptorSets', 'vkFreeDescriptorSets',
              # also wait for the pipelined presents (nekovk.c sc_thread)
              'vkQueueWaitIdle', 'vkDeviceWaitIdle',
              # blocking GPU waits run off the host replay loop (nekovk.c W_vkWaitForFences, vkb_wire.h VKB_WAIT_OFF)
              'vkWaitForFences', 'vkWaitSemaphores',
              # reports an adapter LUID where the Linux driver has none (nekovk.c W_vkGetPhysicalDeviceProperties2)
              'vkGetPhysicalDeviceProperties2'}
# besides void vkCmd*: void input-only commands the guest queues instead of a round trip each (see vkb_post in nekovk.c)
DEFERRED = {'vkUpdateDescriptorSets'}
# VkResult commands without outputs that practically only fail on out-of-memory or device loss: queued like DEFERRED, the guest returns
# VK_SUCCESS at once; a failure is logged by the host (VKB_QRES) and device loss surfaces at the next synchronous call
QUEUED = {'vkBeginCommandBuffer', 'vkEndCommandBuffer', 'vkResetCommandBuffer', 'vkResetCommandPool', 'vkResetFences',
          'vkResetDescriptorPool', 'vkFreeDescriptorSets', 'vkQueueSubmit', 'vkQueueSubmit2', 'vkQueueSubmit2KHR'}
# QUEUED commands that hand the queue to ntgpu at once (nekovk.c vkb_postk: an asynchronous batch when ntgpu offers it, else a flush), so
# the GPU gets the work now; a failed submit is logged (VKB_QRES), device loss shows at the next wait
KICKED = {'vkQueueSubmit', 'vkQueueSubmit2', 'vkQueueSubmit2KHR'}
# host handler calls hk_<cmd> (in ntgpu.c) instead of the driver
HOST_HOOK = {'vkCreateInstance', 'vkDestroyInstance', 'vkCreateDevice', 'vkDestroyDevice', 'vkAllocateMemory', 'vkFreeMemory', 'vkCreateBuffer',
             'vkGetPhysicalDeviceMemoryProperties', 'vkGetPhysicalDeviceMemoryProperties2',
             'vkGetBufferMemoryRequirements', 'vkGetBufferMemoryRequirements2', 'vkGetDeviceBufferMemoryRequirements'}
# never advertised: window-system / host-fd / debug plumbing the bridge does not carry (yet)
DENY = re.compile(r'surface|swapchain|display|_fd|drm|dma_buf|external_memory_host|debug_utils|debug_report|debug_marker|headless|'
                  r'external_(memory|semaphore|fence)_(win32|capabilities)|win32|full_screen|present|video|map_memory_placed', re.I)
# pointers the spec says are ignored (and may be garbage) unless a condition on the struct holds
IMG_DT = ['SAMPLER', 'COMBINED_IMAGE_SAMPLER', 'SAMPLED_IMAGE', 'STORAGE_IMAGE', 'INPUT_ATTACHMENT', 'SAMPLE_WEIGHT_IMAGE_QCOM', 'BLOCK_MATCH_IMAGE_QCOM']
BUF_DT = ['UNIFORM_BUFFER', 'STORAGE_BUFFER', 'UNIFORM_BUFFER_DYNAMIC', 'STORAGE_BUFFER_DYNAMIC']
TEX_DT = ['UNIFORM_TEXEL_BUFFER', 'STORAGE_TEXEL_BUFFER']
def dtin(lst): return '(' + ' || '.join('s->descriptorType == VK_DESCRIPTOR_TYPE_%s' % t for t in lst) + ')'
COND = {('VkWriteDescriptorSet', 'pImageInfo'): dtin(IMG_DT), ('VkWriteDescriptorSet', 'pBufferInfo'): dtin(BUF_DT),
        ('VkWriteDescriptorSet', 'pTexelBufferView'): dtin(TEX_DT),
        ('VkDescriptorSetLayoutBinding', 'pImmutableSamplers'): dtin(['SAMPLER', 'COMBINED_IMAGE_SAMPLER']),
        ('VkBufferCreateInfo', 'pQueueFamilyIndices'): 's->sharingMode == VK_SHARING_MODE_CONCURRENT',
        ('VkImageCreateInfo', 'pQueueFamilyIndices'): 's->sharingMode == VK_SHARING_MODE_CONCURRENT',
        ('VkPhysicalDeviceImageDrmFormatModifierInfoEXT', 'pQueueFamilyIndices'): 's->sharingMode == VK_SHARING_MODE_CONCURRENT',
        ('VkFramebufferCreateInfo', 'pAttachments'): '!(s->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)'}
# extensions only the direct driver carries (see the end of emit): their commands take pointers to pointers or unions of addresses
DIRECT_EXTS = {'VK_KHR_acceleration_structure', 'VK_EXT_descriptor_buffer'}
RET32 = {'VkResult', 'VkBool32', 'uint32_t', 'int32_t'}
RET64 = {'uint64_t', 'VkDeviceAddress', 'VkDeviceSize'}

class Gen(bg.BaseGenerator):
    def generate(self):
        self.vk_ = self.vk
        emit(self.vk)

def emit(vk):
    salias = {}
    for s in vk.structs.values():
        for a in s.aliases: salias[a] = s.name
    enumish = set(vk.enums) | set(vk.bitmasks) | set(vk.flags)
    for e in list(vk.enums.values()) + list(vk.bitmasks.values()) + list(vk.flags.values()):
        for a in getattr(e, 'aliases', []) or []: enumish.add(a)
    hal = {}
    for h in vk.handles.values():
        hal[h.name] = h
        for a in h.aliases: hal[a] = h

    def kind(t):
        if t in SCALARS or t in enumish: return 'scalar'
        if t == 'size_t': return 'size'
        if t == 'void': return 'void'
        if t in hal: return 'dh' if hal[t].dispatchable else 'nh'
        if t in vk.structs or t in salias: return 'struct'
        if t.startswith('PFN_'): return 'pfn'
        return None
    def st(t): return vk.structs[salias.get(t, t)]

    flatm, supm = {}, {}
    def flat(t):
        k = kind(t)
        if k in ('scalar', 'nh'): return True
        if k != 'struct': return False
        s = st(t)
        if s.name in flatm: return flatm[s.name]
        flatm[s.name] = False
        r = not s.protect and all(not m.pointer and kind(m.type) != 'pfn' and flat(m.type) for m in s.members)
        flatm[s.name] = r
        return r
    def stars(m): return m.fullType.count('*')
    def elem_ok(t):
        k = kind(t)
        if k in ('scalar', 'nh', 'dh', 'size'): return True
        if k == 'struct': return sup(t)
        return False
    def mem_ok(m, sname):
        if m.name in ('sType', 'pNext'): return True
        if m.bitFieldWidth: return False
        k = kind(m.type)
        if k == 'pfn': return True
        if k is None: return False
        if m.pointer:
            if m.length and ',' in m.length: return False
            if stars(m) == 2: return m.type == 'char' and m.length is not None
            if stars(m) != 1: return False
            if m.type == 'char': return True
            if m.type == 'void': return True
            return elem_ok(m.type)
        if m.fixedSizeArray:
            if flat(m.type): return True
            return len(m.fixedSizeArray) == 1 and elem_ok(m.type)
        return elem_ok(m.type)
    def sup(t):
        s = st(t)
        if s.name in supm: return supm[s.name]
        supm[s.name] = True   # optimistic for recursion (only pNext-style self references)
        if s.protect: r = False
        elif s.union: r = flat(s.name)
        else: r = all(mem_ok(m, s.name) for m in s.members)
        supm[s.name] = r
        return r

    # ---- element / pointer code ----
    def enc_elem(t, a, sk):
        k = kind(t)
        if flat(t): return 'w_put(w, %s, sizeof(%s));' % (a, t)
        if k == 'size': return 'w_u64(w, (uint64_t)*(%s));' % a
        if k == 'dh': return 'w_u64(w, %s ? 0 : VKB_DH2U(*(%s)));' % (sk, a)
        s = st(t)
        return '%s_%s(w, %s, %s);' % ('EF' if s.sType else 'E', s.name, a, sk)
    def dec_elem(t, a, inpl):
        k = kind(t)
        if t == 'VkDescriptorSet': return 'r_get(r, %s, sizeof(%s)); VKB_XDS(%s, 1);' % (a, t, a)
        if flat(t): return 'r_get(r, %s, sizeof(%s));' % (a, t)
        if k == 'size': return '*(%s) = (size_t)r_u64(r);' % a
        if k == 'dh': return '*(%s) = (%s)VKB_U2DH(r_u64(r));' % (a, t)
        s = st(t)
        return '%s_%s(r, %s, %s);' % ('DF' if s.sType else 'D', s.name, a, inpl)
    def enc_ptr(t, p, n, sk, cond=None):
        if t == 'void': t = 'uint8_t'
        c = '(%s) && (%s)' % (cond, p) if cond else p
        body = ('if (!(%s)) w_put(w, a_, (size_t)n_ * sizeof(%s));' % (sk, t)) if flat(t) else \
               'for (uint32_t i_ = 0; i_ < n_; i_++) { %s }' % enc_elem(t, '&a_[i_]', sk)
        if flat(t): hdr = 'w_u32(w, n_ | ((%s) ? 0x80000000u : 0));' % sk
        else: hdr = 'w_u32(w, n_);'
        return '{ const %s *a_ = (const %s *)(%s ? (const void *)(%s) : NULL); if (!a_) w_u32(w, ~0u); else { uint32_t n_ = (uint32_t)(%s); %s %s } }' % (
            t, t, ('(%s)' % cond) if cond else '1', p, n, hdr, body)
    def dec_ptr(t, lv, inpl, const):
        if t == 'void': t = 'uint8_t'
        body = ('if (!z_) { r_get(r, a_, (size_t)n_ * sizeof(%s)); %s}' % (t, 'VKB_XDS(a_, n_); ' if t == 'VkDescriptorSet' else '')) if flat(t) else \
               '(void)z_; for (uint32_t i_ = 0; i_ < n_ && !r->err; i_++) { %s }' % dec_elem(t, '&a_[i_]', '1' if inpl else '0')
        pre = '{ uint32_t n_ = r_u32(r); if (n_ != ~0u && !r->err) { int z_ = n_ >> 31; n_ &= 0x7fffffffu; '
        if inpl:
            src = '(%s *)vkb_alloc((size_t)n_ * sizeof(%s))' % (t, t)
            a = src if const else '(%s) ? (%s *)(%s) : %s' % (lv, t, lv, src)
            return pre + '%s *a_ = %s; %s } }' % (t, a, body)
        return pre + '%s *a_ = (%s *)vkb_alloc((size_t)(n_ ? n_ : 1) * sizeof(%s)); %s *(void **)&(%s) = (void *)a_; } else *(void **)&(%s) = NULL; }' % (t, t, t, body, lv, lv)

    def lenexpr(e, names, ptrs, pre):
        # identifiers naming a sibling member/param get the prefix; a pointer sibling used as a count is dereferenced
        def rep(mo):
            nm = mo.group(0); st_ = mo.start()
            before = e[:st_].rstrip()
            if before.endswith('->') or before.endswith('.'): return nm
            if nm not in names: return nm
            after = e[mo.end():].lstrip()
            if nm in ptrs and not after.startswith('->'): return '(*%s%s)' % (pre, nm)
            return pre + nm
        return re.sub(r'[A-Za-z_]\w*', rep, e)

    def mem_code(m, s, mode):  # mode: 'e' encode, 'd' decode, 'i' decode in place
        if m.name in ('sType', 'pNext'): return ''
        lv = 's->' + m.name
        k = kind(m.type)
        if k == 'pfn': return ('%s = NULL;' % lv) if mode == 'd' else ''
        names = {x.name for x in s.members}; ptrs = {x.name for x in s.members if x.pointer}
        if m.pointer:
            if m.type == 'char' and stars(m) == 2:
                n = lenexpr(m.length, names, ptrs, 's->')
                return {'e': 'w_strv(w, %s, (uint32_t)(%s), sk);' % (lv, n), 'd': '*(void **)&(%s) = (void *)r_strv(r);' % lv, 'i': '(void)r_strv(r);'}[mode]
            if m.type == 'char' and (not m.length or m.nullTerminated or m.length == 'null-terminated'):
                return {'e': 'w_str(w, sk ? NULL : %s);' % lv, 'd': '%s = r_str(r);' % lv, 'i': '(void)r_str(r);'}[mode]
            if m.type == 'void' and not m.length:
                return {'e': 'w_u64(w, (uint64_t)(uintptr_t)%s);' % lv, 'd': '%s = (void *)(uintptr_t)r_u64(r);' % lv, 'i': '(void)r_u64(r);'}[mode]
            n = lenexpr(m.length, names, ptrs, 's->') if m.length else '1'
            if mode == 'e': return enc_ptr(m.type, lv, n, 'sk', COND.get((s.name, m.name)))
            return dec_ptr(m.type, lv, mode == 'i', m.const)
        if m.fixedSizeArray and not flat(m.type):
            n = 'sizeof(%s) / sizeof(%s[0])' % (lv, lv)
            ed = enc_elem(m.type, '&%s[i_]' % lv, 'sk') if mode == 'e' else dec_elem(m.type, '&%s[i_]' % lv, '1' if mode == 'i' else '0')
            return 'for (uint32_t i_ = 0; i_ < %s; i_++) { %s }' % (n, ed)
        if m.type == 'VkDescriptorSet' and not m.fixedSizeArray and mode != 'e': return 'r_get(r, &%s, sizeof(%s)); VKB_XDS(&%s, 1);' % (lv, lv, lv)
        if flat(m.type) or m.fixedSizeArray:
            return ('w_put(w, &%s, sizeof(%s));' if mode == 'e' else 'r_get(r, &%s, sizeof(%s));') % (lv, lv)
        if mode == 'e': return enc_elem(m.type, '&' + lv, 'sk')
        return dec_elem(m.type, '&' + lv, '1' if mode == 'i' else '0')

    structs = [s for s in vk.structs.values() if not flat(s.name) and sup(s.name)]
    for s in vk.structs.values():   # raw-byte structs would carry descriptor set ids past VKB_XDS
        if flat(s.name) and kind(s.name) == 'struct' and any(m.type == 'VkDescriptorSet' for m in s.members): raise SystemExit('flat struct with VkDescriptorSet: ' + s.name)
    o = []
    P = o.append
    P('/* GENERATED by gpu/gen_vkbridge.py from vk.xml (VK_HEADER_VERSION %s). Do not edit. */' % vk.headerVersion)
    P('#if VK_HEADER_VERSION != %s\n#error "vkb_gen.h was generated for another vulkan.h"\n#endif' % vk.headerVersion)
    P('#define VKB_FN static __attribute__((unused))')
    P('#ifndef VKB_XDS\n#define VKB_XDS(p, n) ((void)0)   /* host: guest descriptor set ids -> host sets, after decoding */\n#endif')
    P('#ifndef VKB_QRES\n#define VKB_QRES(id, ret) ((void)0)   /* host: result of a QUEUED command (nobody waits for it) */\n#endif')
    for s in structs:
        P('VKB_FN void E_%s(W *w, const %s *s, int sk); VKB_FN void D_%s(R *r, %s *s, int inpl);' % (s.name, s.name, s.name, s.name))
        if s.sType: P('VKB_FN void EF_%s(W *w, const %s *s, int sk); VKB_FN void DF_%s(R *r, %s *s, int inpl);' % (s.name, s.name, s.name, s.name))
    P('VKB_FN void vkb_chain_enc(W *w, const void *pn, int sk); VKB_FN void vkb_chain_dec(R *r, void *parent, int inpl);')
    for s in structs:
        P('VKB_FN void E_%s(W *w, const %s *s, int sk) { (void)sk;' % (s.name, s.name))
        for m in s.members: c = mem_code(m, s, 'e'); c and P('    ' + c)
        P('}')
        P('VKB_FN void D_%s(R *r, %s *s, int inpl) {' % (s.name, s.name))
        dm = [mem_code(m, s, 'd') for m in s.members]; im = [mem_code(m, s, 'i') for m in s.members]
        P('    if (inpl) { %s }' % ' '.join(x for x in im if x))
        P('    else { %s }' % ' '.join(x for x in dm if x))
        P('}')
        if s.sType:
            P('VKB_FN void EF_%s(W *w, const %s *s, int sk) { E_%s(w, s, sk); vkb_chain_enc(w, s->pNext, sk); }' % (s.name, s.name, s.name))
            P('VKB_FN void DF_%s(R *r, %s *s, int inpl) { if (!inpl) { s->sType = %s; s->pNext = NULL; } D_%s(r, s, inpl); vkb_chain_dec(r, s, inpl); }' % (s.name, s.name, s.sType, s.name))
    chain = [s for s in structs if s.sType and s.extends]
    P('VKB_FN void vkb_chain_enc(W *w, const void *pn, int sk) {')
    P('    for (const VkBaseInStructure *p = (const VkBaseInStructure *)pn; p; p = p->pNext) switch ((int)p->sType) {')
    for s in chain: P('    case %s: w_u32(w, %s); E_%s(w, (const %s *)p, sk); break;' % (s.sType, s.sType, s.name, s.name))
    P('    default: VKB_SKIPPED(p->sType); break; }')
    P('    w_u32(w, VKB_TERM);\n}')
    P('VKB_FN void vkb_chain_dec(R *r, void *parent, int inpl) {')
    P('    VkBaseOutStructure *tail = (VkBaseOutStructure *)parent;')
    P('    for (;;) { uint32_t t = r_u32(r); if (t == VKB_TERM || r->err) break; VkBaseOutStructure *g = NULL;')
    P('        if (inpl) for (VkBaseOutStructure *q = ((VkBaseOutStructure *)parent)->pNext; q; q = q->pNext) if ((uint32_t)q->sType == t) { g = q; break; }')
    P('        switch ((int)t) {')
    for s in chain:
        P('        case %s: { %s *n = g ? (%s *)g : (%s *)vkb_alloc(sizeof *n); if (!g) n->sType = %s; D_%s(r, n, g != NULL); if (!inpl) { tail->pNext = (VkBaseOutStructure *)n; tail = (VkBaseOutStructure *)n; } } break;' % (
            s.sType, s.name, s.name, s.name, s.sType, s.name))
    P('        default: r->err = 1; return; } }\n}')

    # ---- commands ----
    cmds = []
    aliases = {}
    for c in vk.commands.values():
        if c.alias: aliases.setdefault(c.alias, []).append(c.name)
    def param_ok(p):
        if p.type == 'VkAllocationCallbacks': return True
        k = kind(p.type)
        if k is None or k == 'pfn': return False
        if p.pointer:
            if p.length and ',' in p.length: return False
            if stars(p) == 2: return p.type == 'char' and p.length is not None and p.const
            if stars(p) != 1: return False
            if p.type == 'char': return p.const
            if p.type == 'void': return bool(p.length)
            return elem_ok(p.type)
        if p.fixedSizeArray: return len(p.fixedSizeArray) == 1 and elem_ok(p.type)
        return elem_ok(p.type)
    unsup = []
    for c in vk.commands.values():
        if c.alias: continue
        ok = not c.protect and (c.returnType in RET32 or c.returnType in RET64 or c.returnType == 'void') and all(param_ok(p) for p in c.params)
        # surface and swapchain handles are guest objects: a host command taking one (vkSetLatencySleepModeNV) would crash the driver
        if any(p.type in ('VkSurfaceKHR', 'VkSwapchainKHR') for p in c.params): ok = False
        if c.name in GUEST_ONLY: ok = True
        if ok: cmds.append(c)
        else: unsup.append(c.name)
    cid = {c.name: i for i, c in enumerate(cmds)}
    supported_cmds = set(cid)

    def pdecl(p):
        if p.fixedSizeArray: return '%s %s[%s]' % (p.fullType, p.name, p.fixedSizeArray[0])
        return '%s %s' % (p.fullType, p.name)
    def proto(c, pre):
        return 'VKAPI_ATTR %s VKAPI_CALL %s%s(%s)' % (c.returnType, pre, c.name, ', '.join(pdecl(p) for p in c.params) or 'void')
    def is_out(p): return p.pointer and not p.const and p.type != 'VkAllocationCallbacks'
    def plen(c, p):
        if p.fixedSizeArray: return p.fixedSizeArray[0]
        if not p.length: return '1'
        names = {x.name for x in c.params}; ptrs = {x.name for x in c.params if x.pointer}
        return lenexpr(p.length, names, ptrs, '')
    def enc_param(c, p, mode):  # 'in' request, 'sk' request skeleton for outputs, 'out' host reply
        if p.type == 'VkAllocationCallbacks': return ''
        if p.pointer or p.fixedSizeArray:
            if p.type == 'char' and stars(p) == 2: return 'w_strv(w, %s, (uint32_t)(%s), 0);' % (p.name, plen(c, p))
            if p.type == 'char': return 'w_str(w, %s);' % p.name
            sk = '0' if mode != 'sk' or kind(p.type) == 'scalar' else '1'
            return enc_ptr(p.type, p.name, plen(c, p), sk)
        return enc_elem(p.type, '&' + p.name, '0')
    def dec_param(c, p, inpl):
        if p.type == 'VkAllocationCallbacks': return ''
        if p.pointer or p.fixedSizeArray:
            if p.type == 'char' and stars(p) == 2: return '*(void **)&%s = (void *)r_strv(r);' % p.name
            if p.type == 'char': return '%s = r_str(r);' % p.name
            return dec_ptr(p.type, p.name, inpl, p.const and inpl)
        return dec_elem(p.type, '&' + p.name, '0')
    def rput(c): return 'w_u32(w, (uint32_t)ret);' if c.returnType in RET32 else 'w_u64(w, (uint64_t)ret);'
    def rget(c): return 'r_u32(r)' if c.returnType in RET32 else 'r_u64(r)'

    P('enum { %s, VKB_NCMD };' % ', '.join('VKB_ID_%s = %d' % (c.name, i) for c, i in ((c, cid[c.name]) for c in cmds)))
    # guest
    P('#ifdef VKB_GUEST')
    for c in cmds:
        if c.name in GUEST_ONLY: P('%s;' % proto(c, 'G_')); continue
        if c.name in GUEST_WRAP: P('%s;' % proto(c, 'W_'))
        # void, input-only commands (command recording, descriptor writes) are queued and travel with the next synchronous call
        defer = c.returnType == 'void' and not any(is_out(p) for p in c.params) and (c.name.startswith('vkCmd') or c.name in DEFERRED)
        if c.name in QUEUED: assert c.returnType == 'VkResult' and not any(is_out(p) for p in c.params), c.name
        queued = defer or c.name in QUEUED or c.name in KICKED
        enc = [x for x in (enc_param(c, p, 'sk' if is_out(p) else 'in') for p in c.params) if x]
        P('VKB_FN %s {' % proto(c, 'G_'))
        if queued:   # encoded outside the bridge lock (nekovk.c vkb_begin_q); done again under it if the private buffer is too small
            P('    W *w = vkb_begin_q(VKB_ID_%s);' % c.name)
            P('    do {')
            for x in enc: P('        ' + x)
            P('    } while (vkb_retry_locked(&w, VKB_ID_%s));' % c.name)
            P('    R *r = vkb_post_q(w, %d);' % (c.name in KICKED))
        else:
            P('    W *w = vkb_begin(VKB_ID_%s);' % c.name)
            for x in enc: P('    ' + x)
            P('    R *r = vkb_call(w);')
        if c.name in QUEUED: P('    VkResult ret = VK_SUCCESS;')
        elif c.returnType != 'void':
            P('    %s ret = (%s)%s;' % (c.returnType, c.returnType, rget(c)))
        for p in c.params:
            if is_out(p): P('    ' + dec_param(c, p, 1))
        P('    vkb_end_q(w, r);' if queued else '    vkb_end(r);')
        if c.returnType == 'VkResult': P('    if (r->err) ret = VK_ERROR_DEVICE_LOST;')
        if c.returnType != 'void': P('    return ret;')
        P('}')
    tab = []
    for c in cmds:
        if c.name not in GUEST_ONLY and WSI_OTHER.search(c.name): continue
        f = ('W_' if c.name in GUEST_WRAP else 'G_') + c.name
        for n in [c.name] + aliases.get(c.name, []): tab.append((n, f))
    tab.sort()
    P('static const struct vkb_gent { const char *name; PFN_vkVoidFunction fn; } vkb_gtab[] = {')
    for n, f in tab: P('    { "%s", (PFN_vkVoidFunction)%s },' % (n, f))
    P('};')
    P('#endif')
    # host
    P('#ifdef VKB_HOST')
    P('PFN_vkVoidFunction vkb_hproc(const char *names);')
    for c in cmds:
        if c.name in GUEST_ONLY: continue
        nm = '\\0'.join([c.name] + aliases.get(c.name, []))
        P('VKB_FN PFN_%s P_%s(void) { static PFN_%s f; if (!f) f = (PFN_%s)vkb_hproc("%s\\0"); return f; }' % (c.name, c.name, c.name, c.name, nm))
        if c.name in HOST_HOOK: P('static %s;' % proto(c, 'hk_'))
    for c in cmds:
        if c.name in GUEST_ONLY: continue
        P('static void H_%s(R *r, W *w) {' % c.name)
        for p in c.params:
            if p.fixedSizeArray: P('    %s *%s = NULL;' % (p.fullType, p.name))
            elif p.pointer: P('    %s %s = NULL;' % (p.fullType, p.name))
            else: P('    %s %s;' % (p.fullType, p.name))
        for p in c.params:
            x = dec_param(c, p, 0)
            if x: P('    ' + x)
        P('    if (r->err) { %s return; }' % ('w_u32(w, (uint32_t)VK_ERROR_INITIALIZATION_FAILED);' if c.returnType != 'void' else ''))
        args = ', '.join(p.name for p in c.params)
        call = ('hk_%s(%s)' % (c.name, args)) if c.name in HOST_HOOK else ('P_%s()(%s)' % (c.name, args))
        if c.returnType == 'void': P('    %s;' % call)
        else: P('    %s ret = %s; %s%s' % (c.returnType, call, rput(c), (' VKB_QRES(VKB_ID_%s, ret);' % c.name) if c.name in QUEUED else ''))
        for p in c.params:
            if is_out(p): P('    ' + enc_param(c, p, 'out'))
        P('}')
    P('static void (*const vkb_htab[VKB_NCMD])(R *, W *) = {')
    for c in cmds: P('    %s,' % ('0' if c.name in GUEST_ONLY else 'H_' + c.name))
    P('};')
    P('#endif')
    P('VKB_FN const char *const vkb_cmdname[VKB_NCMD] = { %s };' % ', '.join('"%s"' % c.name for c in cmds))

    # extensions the bridge can carry completely
    exts = []
    for e in vk.extensions.values():
        if e.protect or e.platform or e.provisional or DENY.search(e.name): continue
        if any(x.name not in supported_cmds and not (x.alias and x.alias in supported_cmds) for x in e.commands): continue
        if any(not (flat(s.name) or sup(s.name)) for s in e.structs): continue
        exts.append(e.name)
    P('VKB_FN const char *const vkb_exts[] = { %s, NULL };' % ', '.join('"%s"' % x for x in sorted(exts)))
    # The direct driver runs the host driver in the program's own address space, so pointers (also pointers to pointers) are valid there and
    # a command needs no marshalling, only its dispatchable handles unwrapped. Extensions whose commands the bridge cannot carry for that
    # reason are reported only in direct mode (nekovk.c picks vkd_exts when it goes direct; 32-bit programs always have the bridge's list).
    dcmds, dstructs, dexts = list(cmds), set(), set(exts)
    for e in vk.extensions.values():
        if e.name not in DIRECT_EXTS or e.name in exts: continue
        dexts.add(e.name)
        for x in e.commands:
            if x.alias or x.name in supported_cmds or x.protect: continue
            if any(p.type in ('VkSurfaceKHR', 'VkSwapchainKHR') for p in x.params): continue
            dcmds.append(x)
        dstructs.update(s.name for s in e.structs if not s.protect)
    P('VKB_FN const char *const vkd_exts[] = { %s, NULL };' % ', '.join('"%s"' % x for x in sorted(dexts)))
    open(OUT, 'w').write('\n'.join(o) + '\n')
    if len(sys.argv) > 2:   # direct driver calls: the same commands, for ntlayer-direct (gpu/gen_vkd.py)
        sys.path.insert(1, os.path.dirname(os.path.abspath(__file__)))
        import gen_vkd
        gen_vkd.emit(vk, dcmds, aliases, WSI, WSI_OTHER, dict(kind=kind, st=st, flat=flat, sup=sup, lenexpr=lenexpr, guest_only=GUEST_ONLY, extra_structs=dstructs), sys.argv[2])
    print('vkb_gen.h: %d commands (%d unsupported), %d structs marshalled, %d extensions' % (len(cmds), len(unsup), len(structs), len(exts)), file=sys.stderr)
    if os.environ.get('VKB_VERBOSE'): print('unsupported:', ' '.join(unsup), file=sys.stderr)

bg.SetOutputDirectory(os.path.dirname(os.path.abspath(OUT))); bg.SetOutputFileName(os.path.basename(OUT) + '.tmp')
bg.SetTargetApiName('vulkan'); bg.SetMergedApiNames(None)
g = Gen(); reg = Registry(g, bg.BaseGeneratorOptions()); reg.loadElementTree(ElementTree.parse(os.path.join(REG, 'vk.xml'))); reg.apiGen()
try: os.unlink(OUT + '.tmp')
except OSError: pass
