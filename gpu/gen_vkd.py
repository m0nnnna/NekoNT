# Direct driver calls (ntlayer-direct): generate vkd_gen.h and the struct layout check from the registry model gen_vkbridge.py has loaded.
# Called by gen_vkbridge.py when it is given an output folder, so the direct route carries exactly the commands, names and extensions the
# bridge carries. Not run on its own.
#
# vkd_gen.h (included by gpu/vkd_host.inc): for each command a Windows-callable D_<cmd> with the Vulkan signature that calls the host driver
# through the handle's dispatch table, unwrapping dispatchable handles on the way in (also inside structs and arrays) and wrapping those that
# come out. Allocation callbacks become NULL, so the driver never calls back into Windows code.
import os

# the guest (nekovk.c) answers these itself; the other GUEST_ONLY commands (map, templates) have a driver function
GUEST_ANSWERS = {'vkGetInstanceProcAddr', 'vkGetDeviceProcAddr', 'vkEnumerateDeviceLayerProperties', 'vkEnumerateInstanceLayerProperties'}
# hand-written in gpu/vkd_host.inc (hd_<cmd>): they create or destroy dispatch tables, or free wrappers
HAND = {'vkCreateInstance', 'vkDestroyInstance', 'vkCreateDevice', 'vkDestroyDevice', 'vkFreeCommandBuffers'}
# commands without a handle of their own: called through the global table
GLOBAL = {'vkCreateInstance', 'vkEnumerateInstanceExtensionProperties', 'vkEnumerateInstanceVersion'}
# structs the hand-written functions unwrap themselves, because they sit in the pNext chain of a create call
HAND_CHAIN = {'VkDeviceGroupDeviceCreateInfo'}


def die(msg):
    raise SystemExit('gen_vkd: ' + msg)


def emit(vk, cmds, aliases, wsi, wsi_other, h, outdir):
    kind, st, flat, sup, lenexpr = h['kind'], h['st'], h['flat'], h['sup'], h['lenexpr']
    os.makedirs(outdir, exist_ok=True)

    # ---- which structs hold a dispatchable handle, directly or below ----
    memo = {}

    def has_dh(name):
        s = st(name)
        if s.name in memo:
            return memo[s.name]
        memo[s.name] = False
        r = any(kind(m.type) == 'dh' or (kind(m.type) == 'struct' and has_dh(m.type)) for m in s.members if m.name not in ('sType', 'pNext'))
        memo[s.name] = r
        return r

    direct = [c for c in cmds if c.name not in GUEST_ANSWERS and c.name not in wsi
              and not (c.name not in h['guest_only'] and wsi_other.search(c.name))]

    # input structs that need unwrapping, and the chain structs below them
    need = []

    def want(name):
        s = st(name)
        if s.name in need:
            return
        if s.union:
            die('union %s holds a dispatchable handle' % s.name)
        for m in s.members:
            if m.name not in ('sType', 'pNext') and kind(m.type) == 'struct' and has_dh(m.type):
                want(m.type)
        need.append(s.name)

    carried = [s for s in vk.structs.values() if not s.protect and (flat(s.name) or sup(s.name) or s.name in h['extra_structs'])]
    # a chain struct with a dispatchable handle must be one the hand-written code knows
    for s in carried:
        if s.sType and s.extends and has_dh(s.name) and s.name not in HAND_CHAIN:
            die('%s (pNext of %s) holds a dispatchable handle: handle it in gpu/vkd_host.inc' % (s.name, ', '.join(s.extends)))

    def is_out(p):
        return p.pointer and not p.const and p.type != 'VkAllocationCallbacks'

    for c in direct:
        if c.name in HAND:
            continue
        for p in c.params:
            if kind(p.type) == 'struct' and has_dh(p.type) and not is_out(p):
                want(p.type)

    def ustruct(name):
        """code of U_<name>(s): s is a private copy; replace every wrapper below it by the host handle, copying what it points at first"""
        s = st(name)
        out = ['static void U_%s(%s *s) {' % (s.name, s.name)]
        for m in s.members:
            if m.name in ('sType', 'pNext'):
                continue
            k = kind(m.type)
            if not (k == 'dh' or (k == 'struct' and has_dh(m.type))):
                continue
            names = {x.name for x in s.members}
            ptrs = {x.name for x in s.members if x.pointer}
            if m.fixedSizeArray or m.fullType.count('*') > 1:
                die('%s.%s: array form not handled' % (s.name, m.name))
            if m.pointer:
                if m.length and ',' in m.length:
                    die('%s.%s: length %s not handled' % (s.name, m.name, m.length))
                n = lenexpr(m.length, names, ptrs, 's->') if m.length else '1'
                out.append('    if (s->%s) { uint32_t n_ = (uint32_t)(%s); %s *a_ = (%s *)vkd_copy(s->%s, (size_t)n_ * sizeof *a_);' % (m.name, n, m.type, m.type, m.name))
                if k == 'dh':
                    out.append('        for (uint32_t i_ = 0; i_ < n_; i_++) a_[i_] = (%s)vkd_h(a_[i_]);' % m.type)
                else:
                    out.append('        for (uint32_t i_ = 0; i_ < n_; i_++) U_%s(&a_[i_]);' % st(m.type).name)
                out.append('        s->%s = a_; }' % m.name)
            elif k == 'dh':
                out.append('    s->%s = (%s)vkd_h(s->%s);' % (m.name, m.type, m.name))
            else:
                out.append('    U_%s(&s->%s);' % (st(m.type).name, m.name))
        out.append('}')
        return out

    def pdecl(p):
        if p.fixedSizeArray:
            return '%s %s[%s]' % (p.fullType, p.name, p.fixedSizeArray[0])
        return '%s %s' % (p.fullType, p.name)

    def sig(c):
        return ', '.join(pdecl(p) for p in c.params) or 'void'

    cid = {c.name: i + 1 for i, c in enumerate(direct)}   # 0 is gipa
    o = []
    P = o.append
    P('/* GENERATED by gpu/gen_vkd.py (through gpu/gen_vkbridge.py) from vk.xml (VK_HEADER_VERSION %s). Do not edit. */' % vk.headerVersion)
    P('#if VK_HEADER_VERSION != %s\n#error "vkd_gen.h was generated for another vulkan.h"\n#endif' % vk.headerVersion)
    P('/* the includer provides: MS, vkd_h() (wrapper -> host handle), vkd_wrap() (host handle -> wrapper with that dispatch table),')
    P('   vkd_obj_free(), vkd_copy() / vkd_alloc() / vkd_scratch_reset() (per-call scratch), vkd_global (table of the GLOBAL commands) */')
    P('enum { VKD_ID_gipa = 0, %s, VKD_NID_VK };' % ', '.join('VKD_ID_%s = %d' % (c.name, cid[c.name]) for c in direct))
    P('struct vkd_disp {')
    for c in direct:
        P('    PFN_%s %s;' % (c.name, c.name))
    P('};')
    # how to fill the table: names, tried in order (aliases), and whether the command is looked up on the device
    P('static const struct vkd_fill { uint32_t off; uint8_t dev; const char *names; } vkd_fill[] = {')
    for c in direct:
        dev = bool(c.params) and c.params[0].type in ('VkDevice', 'VkQueue', 'VkCommandBuffer')
        P('    { offsetof(struct vkd_disp, %s), %d, "%s\\0" },' % (c.name, dev, '\\0'.join([c.name] + aliases.get(c.name, []))))
    P('};')
    for c in direct:
        if c.name in HAND:
            P('static MS %s hd_%s(%s);' % (c.returnType, c.name, sig(c)))
    for n in need:
        o.extend(ustruct(n))

    for c in direct:
        if c.name in HAND:
            continue
        P('static MS %s D_%s(%s) {' % (c.returnType, c.name, sig(c)))
        first = c.params[0] if c.params else None
        if c.name in GLOBAL:
            table, start = '(&vkd_global)', 0
        else:
            if first is None or kind(first.type) != 'dh' or first.pointer:
                die('%s: no dispatchable first parameter' % c.name)
            P('    struct vkd_obj *o_ = (struct vkd_obj *)%s;' % first.name)
            table, start = 'o_->disp', 1
        args = ['(%s)o_->host' % first.type] if start else []
        pre, post = [], []
        names = {x.name for x in c.params}
        ptrs = {x.name for x in c.params if x.pointer}

        def plen(p):
            if p.fixedSizeArray:
                return p.fixedSizeArray[0]
            if not p.length:
                return '1'
            return lenexpr(p.length, names, ptrs, '')

        for i, p in enumerate(c.params):
            if i < start:
                continue
            k = kind(p.type)
            if p.type == 'VkAllocationCallbacks':
                args.append('NULL')
                continue
            if k == 'dh' and not p.pointer:
                args.append('(%s)vkd_h(%s)' % (p.type, p.name))
            elif k == 'dh' and not is_out(p):
                pre.append('    %s *%s_ = NULL; if (%s) { uint32_t n_ = (uint32_t)(%s); %s_ = (%s *)vkd_alloc((size_t)n_ * sizeof *%s_); for (uint32_t i_ = 0; i_ < n_; i_++) %s_[i_] = (%s)vkd_h(%s[i_]); }'
                           % (p.type, p.name, p.name, plen(p), p.name, p.type, p.name, p.name, p.type, p.name))
                args.append(p.name + '_')
            elif k == 'dh':   # output handles: wrapped after the call
                if c.returnType not in ('void', 'VkResult'):
                    die('%s: dispatchable output with return type %s' % (c.name, c.returnType))
                cond = 'ret_ >= 0 && ' if c.returnType == 'VkResult' else ''
                # the new objects share the parent's table (a new instance / device gets its own in hd_)
                post.append('    if (%s%s) for (uint32_t i_ = 0, n_ = (uint32_t)(%s); i_ < n_; i_++) if (%s[i_]) %s[i_] = (%s)%s((uint64_t)%s[i_], %s);'
                            % (cond, p.name, plen(p), p.name, p.name, p.type, 'vkd_wrap_queue' if p.type == 'VkQueue' else 'vkd_wrap', p.name, table))
                args.append(p.name)
            elif k == 'struct' and has_dh(p.type) and is_out(p):
                if st(p.type).name != 'VkPhysicalDeviceGroupProperties':
                    die('%s: output struct %s holds a dispatchable handle' % (c.name, p.type))
                post.append('    if (ret_ >= 0 && %s) for (uint32_t i_ = 0; i_ < (uint32_t)(%s); i_++) for (uint32_t j_ = 0; j_ < %s[i_].physicalDeviceCount; j_++)\n'
                            '        %s[i_].physicalDevices[j_] = (VkPhysicalDevice)vkd_wrap((uint64_t)%s[i_].physicalDevices[j_], %s);'
                            % (p.name, plen(p), p.name, p.name, p.name, table))
                args.append(p.name)
            elif k == 'struct' and has_dh(p.type):
                sn = st(p.type).name
                if p.pointer:
                    pre.append('    %s *%s_ = NULL; if (%s) { uint32_t n_ = (uint32_t)(%s); %s_ = (%s *)vkd_copy(%s, (size_t)n_ * sizeof *%s_); for (uint32_t i_ = 0; i_ < n_; i_++) U_%s(&%s_[i_]); }'
                               % (p.type, p.name, p.name, plen(p), p.name, p.type, p.name, p.name, sn, p.name))
                    args.append(p.name + '_')
                else:
                    die('%s: struct by value' % c.name)
            elif p.name == 'objectHandle' and any(x.type == 'VkObjectType' for x in c.params):
                t = [x.name for x in c.params if x.type == 'VkObjectType'][0]
                args.append('vkd_object(%s, %s)' % (t, p.name))
            else:
                args.append(p.name)
        scratch = any('vkd_alloc' in x or 'vkd_copy' in x for x in pre)
        o.extend(pre)
        queue = start and first.type == 'VkQueue'   # a queue is externally synchronized, and the window code submits on the program's queues too
        whole = c.name == 'vkDeviceWaitIdle'   # waits on every queue of the device
        if whole:
            P('    vkd_device_queues_enter(o_);')
        if queue:
            P('    vkd_queue_enter(o_);')
        call = '%s->%s(%s)' % (table, c.name, ', '.join(args))
        if c.returnType == 'void':
            P('    %s;' % call)
        elif post or scratch or queue or whole:
            P('    %s ret_ = %s;' % (c.returnType, call))
        if queue:
            P('    vkd_queue_leave(o_);')
        if whole:
            P('    vkd_device_queues_leave();')
        o.extend(post)
        if scratch:
            P('    vkd_scratch_reset();')
        if c.returnType != 'void':
            P('    return %s;' % ('ret_' if post or scratch or queue or whole else call))
        P('}')

    P('static const uint8_t vkd_nstack_vk[VKD_NID_VK] = { 0, %s };' % ', '.join(str(max(0, len(c.params) - 4)) for c in direct))
    P('static void *const vkd_fn_vk[VKD_NID_VK] = { 0, %s };' % ', '.join('(void *)%s%s' % ('hd_' if c.name in HAND else 'D_', c.name) for c in direct))
    # names the guest may ask for: the same set as the bridge's table (aliases included)
    tab = sorted((n, cid[c.name]) for c in direct for n in [c.name] + aliases.get(c.name, []))
    P('static const struct vkd_name { const char *name; uint32_t id; } vkd_names[] = {')
    for n, i in tab:
        P('    { "%s", %d },' % (n, i))
    P('};')
    # chain structs of the create calls that carry a callback: dropped there
    pfn = sorted(s.sType for s in carried if s.sType and set(s.extends or []) & {'VkInstanceCreateInfo', 'VkDeviceCreateInfo'}
                 and any(kind(m.type) == 'pfn' for m in s.members))
    P('static const VkStructureType vkd_callback_stypes[] = { %s };' % ', '.join(pfn + ['VK_STRUCTURE_TYPE_MAX_ENUM']))
    open(os.path.join(outdir, 'vkd_gen.h'), 'w').write('\n'.join(o) + '\n')

    # ---- layout check ----
    g = ['/* GENERATED by gpu/gen_vkd.py: prints the host layout of every carried struct as _Static_asserts for the Windows compiler. */',
         '#include <stdio.h>', '#include <stddef.h>', '#include <vulkan/vulkan.h>']
    selftest = os.environ.get('VKD_LAYOUT_SELFTEST')
    probe = 'typedef struct vkd_probe { char a; long b; } vkd_probe;'   # long is 8 bytes on Linux, 4 on Windows
    if selftest:
        g.append(probe)
    g += ['int main(void) {', '    puts("#include <stddef.h>\\n#include <vulkan/vulkan.h>");']
    if selftest:
        g.append('    puts("%s");' % probe)

    def check(type_, members):
        g.append('    printf("_Static_assert(sizeof(%s) == %%zu && _Alignof(%s) == %%zu, \\"%s size\\");\\n", sizeof(%s), (size_t)_Alignof(%s));' % (type_, type_, type_, type_, type_))
        for m in members:
            g.append('    printf("_Static_assert(offsetof(%s, %s) == %%zu, \\"%s.%s\\");\\n", offsetof(%s, %s));' % (type_, m, type_, m, type_, m))

    for s in sorted(carried, key=lambda s: s.name):
        check(s.name, [m.name for m in s.members if not m.bitFieldWidth])
    if selftest:
        check('vkd_probe', ['a', 'b'])
    g += ['    return 0;', '}']
    open(os.path.join(outdir, 'vkd_layout_gen.c'), 'w').write('\n'.join(g) + '\n')
    print('vkd_gen.h: %d direct commands, %d input structs unwrapped, %d callback structs dropped' % (len(direct), len(need), len(pfn)))
