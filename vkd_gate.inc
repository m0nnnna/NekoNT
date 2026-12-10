/* vkd_gate.inc - ntlayer-direct only (NT_VKD): the one way from Windows code into the host Vulkan driver.
   The guest holds the address of a stub per driver function ("mov $id,%eax ; jmp vkd_gate"). A driver call counts as being inside ntlayer, like
   a system call: system calls are not trapped, the thread is marked out of its own code (with the registers a pauser or stack scanner reads),
   and on the way back it parks if a suspend is pending and exits if it was terminated. So a suspended thread finishes its driver call, and
   releases the call's locks, before it stops. The driver runs on a host stack of its own (Windows stacks default to 1 MB).
   No system call on the common path. 64-bit threads only: their fs is the C library's thread pointer. */
#define VKD_NSTUB 704
_Static_assert(VKD_NID <= VKD_NSTUB, "more driver functions than gate stubs");
void *vkd_gate_fn[VKD_NSTUB]; u8 vkd_gate_nstack[VKD_NSTUB];
u8 vkd_gate_light[VKD_NSTUB];   /* 1: a call that only records into host memory and never waits (vkCmd*, vkUpdateDescriptorSets): the gate's light path */
#define VKD_MAXSTACK 24                          /* stack argument slots the gate's frame has room for */
__thread u64 vkd_top;                            /* top of this thread's host stack */
__thread u64 vkd_nv[8];                          /* the caller's rbx rbp r12 r13 r14 r15 rsi rdi */
__thread volatile char vkd_in;                   /* inside a driver call (a fault now is the driver's) */
static __thread int vkd_uk;
extern u8 vkd_stubs[];
static u64 vkd_stub_addr(int id) { return (u64)(vkd_stubs + 16 * id); }

/* ---- host stacks: from a pool, because a terminated thread leaves while still standing on its stack ---- */
#define VKD_STACK (8ull << 20)
struct vkd_stk { struct vkd_stk *next; u8 *base; pid_t owner; };   /* owner: 0 = free; else retired by that thread, free once it is gone */
static struct vkd_stk *vkd_stks; static pthread_mutex_t vkd_stk_lk = PTHREAD_MUTEX_INITIALIZER;
static __thread struct vkd_stk *vkd_mystk;
static void vkd_thread_init(void)
{
    if (vkd_top) return;
    pthread_mutex_lock(&vkd_stk_lk);
    struct vkd_stk *s = vkd_stks;
    for (; s; s = s->next) {
        if (s->owner > 0 && syscall(SYS_tgkill, getpid(), s->owner, 0) && errno == ESRCH) s->owner = 0;
        if (!s->owner) break;
    }
    if (!s) {
        u8 *m = mmap(NULL, VKD_STACK + 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
        if (m != MAP_FAILED) { mprotect(m, 0x1000, PROT_NONE); s = calloc(1, sizeof *s); s->base = m; s->next = vkd_stks; vkd_stks = s; }
    }
    if (s) { s->owner = -1; vkd_mystk = s; vkd_top = (u64)(s->base + 0x1000 + VKD_STACK) & ~15ull; }
    else fprintf(stderr, "[gpu] direct: no memory for a driver stack\n");
    pthread_mutex_unlock(&vkd_stk_lk);
}
static void vkd_thread_exit(void)
{
    if (!vkd_mystk) return;
    pthread_mutex_lock(&vkd_stk_lk); vkd_mystk->owner = (pid_t)syscall(SYS_gettid); pthread_mutex_unlock(&vkd_stk_lk);
    vkd_mystk = NULL;
}

/* "I am in the driver", on every call in and out. No locked instruction here: a locked write waits until every earlier write has left the core,
   and a program recording graphics commands has writes to graphics memory (write-combined) pending at that moment: two of them per call cost
   about 200 ns, twice a whole call under Proton. As in ut_user_enter, the rare side (ut_terminate_others) issues membarrier() instead */
static inline __attribute__((target("general-regs-only"), always_inline)) void vkd_set_drv(struct uthread *u, int in)
{
    if (__builtin_expect(ut_susp_mb, 1)) { __atomic_store_n(&u->drv, in, __ATOMIC_RELAXED); __atomic_signal_fence(__ATOMIC_SEQ_CST); }
    else __atomic_store_n(&u->drv, in, __ATOMIC_SEQ_CST);
}
/* leaving the driver. A thread the process exit already counted as exited (threads.inc ut_terminate_others) ends here: it never runs the
   program's code again, and its Windows stack and TEB may be gone. Counting needs kill_req set first, so only such a thread has to ask */
static void vkd_out(void)
{
    struct uthread *u = ut_me; if (!u) return;
    vkd_set_drv(u, 0);
    if (__builtin_expect(!__atomic_load_n(&u->kill_req, __ATOMIC_SEQ_CST), 1)) return;
    pthread_mutex_lock(&vkd_exit_lk); int counted = u->drv_counted; pthread_mutex_unlock(&vkd_exit_lk);
    if (counted) { nt_tmap_self(0, 1); vkd_thread_exit(); syscall(SYS_exit, 0); }
}
/* vkd_enter and vkd_leave run around every driver call, and the gate keeps no copy of xmm6-xmm15 across them: Windows code expects them back,
   and every function behind the gate is a Windows-style one that keeps them itself. So these two use no vector registers (the target
   attribute) and call nothing but the vkd_slow_* functions, which are Windows-style too: the compiler saves the registers there.
   tests/vkd_gate_check.sh checks the built binary. */
#define VKD_FAST __attribute__((target("general-regs-only")))
static __attribute__((noinline)) MS void vkd_slow_killed(struct uthread *me) { vkd_in = 0; vkd_out(); ut_kill_check(me); }
static __attribute__((noinline)) MS void vkd_slow_park(struct uthread *me) { ut_user_enter(me); }
VKD_FAST void vkd_enter(u64 usp)
{
    struct uthread *me = ut_me; int was = -1;
    if (me) {
        was = me->in_user;
        if (was) {   /* the context first: a suspender may read it as soon as in_user drops (as ut_k_enter) */
            greg_t *d = me->dregs;
            d[REG_RBX] = (greg_t)vkd_nv[0]; d[REG_RBP] = (greg_t)vkd_nv[1]; d[REG_R12] = (greg_t)vkd_nv[2]; d[REG_R13] = (greg_t)vkd_nv[3];
            d[REG_R14] = (greg_t)vkd_nv[4]; d[REG_R15] = (greg_t)vkd_nv[5]; d[REG_RSI] = (greg_t)vkd_nv[6]; d[REG_RDI] = (greg_t)vkd_nv[7];
            d[REG_RIP] = (greg_t)*(u64 *)usp; d[REG_RSP] = (greg_t)(usp + 8); d[REG_CSGSFS] = 0x33; d[REG_EFL] = 0x202;   /* as after the call returns */
            me->regs = d;
            __atomic_store_n(&me->in_user, 0, __ATOMIC_RELEASE);
        }
    }
    vkd_uk = was;
    sud_selector = ALLOW;
    vkd_in = 1;
    if (me) {
        vkd_set_drv(me, 1);
        /* told to die while still in its own code: end now, not after a driver wait that may never end. Either the exit saw drv = 1, or we see
           kill_req here (the exit's membarrier stands in for a fence on this side) */
        if (__builtin_expect(__atomic_load_n(&me->kill_req, __ATOMIC_SEQ_CST) && !me->is_main, 0)) vkd_slow_killed(me);
    }
}
VKD_FAST void vkd_leave(void)
{
    vkd_in = 0;
    struct uthread *me = ut_me;
    if (me) {
        vkd_set_drv(me, 0);
        if (__builtin_expect(__atomic_load_n(&me->kill_req, __ATOMIC_SEQ_CST), 0)) vkd_slow_killed(me);   /* NtTerminateThread while we were in the driver */
        if (vkd_uk) {   /* back to the program's own code (as ut_user_enter); parks if a suspend is pending */
            if (__builtin_expect(ut_susp_mb, 1)) { __atomic_store_n(&me->in_user, 1, __ATOMIC_RELAXED); __atomic_signal_fence(__ATOMIC_SEQ_CST); }
            else __atomic_store_n(&me->in_user, 1, __ATOMIC_SEQ_CST);
            if (__builtin_expect(__atomic_load_n(&me->suspended, __ATOMIC_SEQ_CST), 0)) vkd_slow_park(me);
        }
    }
    sud_selector = BLOCK;
}
/* The light path (vkd_gate_light): a call that records commands and never waits, so it is over in well under a microsecond. The thread stays
   "in its own code" (in_user = 1) and writes no context: a suspender signals it until the call is over (the handler ignores a signal that lands
   with the selector at ALLOW, as it does inside ntlayer's text), then it parks in the program's own code with a real context. A terminate request
   is looked at on the way out, as in vkd_leave. The driver cannot run the program's code from inside such a call (it gets no program callbacks);
   were in_user ever found dropped, it is published again and the suspend count looked at. */
VKD_FAST void vkd_leave_light(void)
{
    vkd_in = 0;
    struct uthread *me = ut_me;
    if (me) {
        if (__builtin_expect(__atomic_load_n(&me->kill_req, __ATOMIC_SEQ_CST), 0)) vkd_slow_killed(me);
        if (__builtin_expect(!me->in_user, 0)) vkd_slow_park(me);
    }
    sud_selector = BLOCK;
}
/* A fault in a driver call, or on one of the driver's own threads: the driver (or what it was handed) broke. Not the program's exception to
   handle: say where, and end the process. Called first thing from the fault handler. */
static int vkd_faulting(u64 rip) { return vkd_in || (!ut_me && !ntk_tls_me && hostsys_has(rip)); }
static __attribute__((noreturn)) void vkd_crash(int sig, siginfo_t *si, u64 rip)
{
    sud_selector = ALLOW;
    Dl_info di = { 0 }; char b[700]; const char *lib = "?"; u64 off = rip;
    if (dladdr((void *)rip, &di) && di.dli_fname) { const char *s = strrchr(di.dli_fname, '/'); lib = s ? s + 1 : di.dli_fname; off = rip - (u64)di.dli_fbase; }
    if (rip >= (u64)&__executable_start && rip < (u64)&etext) lib = "ntlayer-direct";
    int n = snprintf(b, sizeof b, "[gpu] direct: crash in %s+%#llx, address %p (signal %d%s) [%llu %s]\n", lib, (unsigned long long)off, si->si_addr, sig,
                     vkd_in ? ", in a driver call" : ", on a driver thread", (unsigned long long)NTID(getpid()), vkd_image);
    if (n > 0 && write(2, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1)) {}
    _exit(139);
}
void vkd_no_stack(void) { sud_selector = ALLOW; fprintf(stderr, "[gpu] direct: driver call on a thread without a driver stack\n"); _exit(96); }

/* in: eax = id, rsp -> return address, Windows x64 arguments. Host frame (rsp 16-aligned):
   0..31 shadow space, 32..223 stack arguments, 240 rcx/rax-result, 248 rdx, 256 r8, 264 r9, 272 xmm0..xmm3, 336 caller rsp, 344 id.
   xmm6..xmm15, which Windows code expects back, are not saved here: see vkd_enter.
   fs first: Windows code may reload the fs selector (mov %fs,%ax ; mov %ax,%fs - harmless on Windows, where it reads 0x53), but under Linux the
   selector reads 0 and loading it clears the fs base, so a guest thread can arrive here with fs = 0 and no signal since to heal it (Wow's
   protector does this on the main thread). If rdfsbase is not a registered ntlayer TLS, look this thread's up in nt_tmap (as nt_sig_entry
   does) and wrfsbase it; unknown threads keep fs as it is. Only r10/r11 (volatile, not arguments) are touched on the fast path. */
_Static_assert(offsetof(struct uthread, kill_req) == 40 && offsetof(struct uthread, in_user) == 48, "vkd_gate's light path reads these two fields by offset");
__asm__(".text\n.p2align 4\n.globl vkd_gate\n.type vkd_gate,@function\nvkd_gate:\n"
        "  cmpb $0, nt_fsgs_ok(%rip)\n  je 8f\n  rdfsbase %r11\n  testq %r11, %r11\n  jz 7f\n  cmpb $0, vkd_gate_light(%rax)\n  jne 8f\n  movq %r11, %r10\n  shrq $12, %r10\n"
        "  imull $-1640531535, %r10d, %r10d\n  shrl $20, %r10d\n  cmpq %r11, nt_fsk(,%r10,8)\n  je 8f\n  xorl $1, %r10d\n  cmpq %r11, nt_fsk(,%r10,8)\n  je 8f\n"
        "7:\n  pushq %rax\n  pushq %rcx\n  pushq %rdx\n  pushq %rsi\n  pushq %r8\n"
        "  movl $186, %eax\n  syscall\n  movl %eax, %edx\n  andl $4095, %edx\n  movl $4096, %r8d\n"
        "6:\n  movl nt_tm_tid(,%rdx,4), %esi\n  cmpl %esi, %eax\n  je 5f\n  testl %esi, %esi\n  jz 4f\n  incl %edx\n  andl $4095, %edx\n  decl %r8d\n  jnz 6b\n  jmp 4f\n"
        "5:\n  movq nt_tm_fs(,%rdx,8), %rsi\n  testq %rsi, %rsi\n  jz 4f\n  wrfsbase %rsi\n"
        "4:\n  popq %r8\n  popq %rsi\n  popq %rdx\n  popq %rcx\n  popq %rax\n"
        "8:\n  movq %fs:vkd_top@tpoff, %r11\n  testq %r11, %r11\n  jz 9f\n"
        "  cmpb $0, vkd_gate_light(%rax)\n  jne 20f\n"
        "10:\n  movq %rbx, %fs:vkd_nv@tpoff\n  movq %rbp, %fs:vkd_nv@tpoff+8\n  movq %r12, %fs:vkd_nv@tpoff+16\n  movq %r13, %fs:vkd_nv@tpoff+24\n"
        "  movq %r14, %fs:vkd_nv@tpoff+32\n  movq %r15, %fs:vkd_nv@tpoff+40\n  movq %rsi, %fs:vkd_nv@tpoff+48\n  movq %rdi, %fs:vkd_nv@tpoff+56\n"
        "  movq %rsp, %r10\n  leaq -768(%r11), %rsp\n"
        "  movq %rcx, 240(%rsp)\n  movq %rdx, 248(%rsp)\n  movq %r8, 256(%rsp)\n  movq %r9, 264(%rsp)\n"
        "  movaps %xmm0, 272(%rsp)\n  movaps %xmm1, 288(%rsp)\n  movaps %xmm2, 304(%rsp)\n  movaps %xmm3, 320(%rsp)\n"
        "  movq %r10, 336(%rsp)\n  movl %eax, %eax\n  movq %rax, 344(%rsp)\n"
        /* the stack arguments: vkd_gate_nstack[id] slots from the caller's rsp+40 */
        "  movzbl vkd_gate_nstack(%rax), %ecx\n  xorl %r11d, %r11d\n"
        "1:\n  cmpl %ecx, %r11d\n  jae 2f\n  movq 40(%r10,%r11,8), %rdx\n  movq %rdx, 32(%rsp,%r11,8)\n  incl %r11d\n  jmp 1b\n"
        "2:\n  cld\n  movq %r10, %rdi\n  call vkd_enter\n"
        "  movq 344(%rsp), %rax\n  movq vkd_gate_fn(,%rax,8), %rax\n"
        "  movq 240(%rsp), %rcx\n  movq 248(%rsp), %rdx\n  movq 256(%rsp), %r8\n  movq 264(%rsp), %r9\n"
        "  movaps 272(%rsp), %xmm0\n  movaps 288(%rsp), %xmm1\n  movaps 304(%rsp), %xmm2\n  movaps 320(%rsp), %xmm3\n"
        "  call *%rax\n"
        "  movq %rax, 240(%rsp)\n  movaps %xmm0, 272(%rsp)\n  call vkd_leave\n"
        "  movq 240(%rsp), %rax\n  movaps 272(%rsp), %xmm0\n"
        "  movq %fs:vkd_nv@tpoff+48, %rsi\n  movq %fs:vkd_nv@tpoff+56, %rdi\n"
        "  movq 336(%rsp), %rsp\n  ret\n"
        "9:\n  andq $-16, %rsp\n  call vkd_no_stack\n  ud2\n"
        /* the light path: no C call before the driver's own, so rcx rdx r8 r9 xmm0-3 and rax (the id) stay where they are; only rsi/rdi (which the
           driver clobbers) and the stack arguments are saved/copied. Up to four stack slots go over in two 16-byte moves (the caller has the
           32 bytes of shadow space and its own frame above them, so reading four slots is safe whatever the real count); more take the loop. */
        "20:\n  movq %rsi, %fs:vkd_nv@tpoff+48\n  movq %rdi, %fs:vkd_nv@tpoff+56\n  movq %rsp, %r10\n  leaq -768(%r11), %rsp\n  movq %r10, 336(%rsp)\n"
        "  cmpb $4, vkd_gate_nstack(%rax)\n  ja 23f\n"
        "  movups 40(%r10), %xmm4\n  movups 56(%r10), %xmm5\n  movups %xmm4, 32(%rsp)\n  movups %xmm5, 48(%rsp)\n"
        "21:\n  movb $0, %fs:sud_selector@tpoff\n  movb $1, %fs:vkd_in@tpoff\n"   /* ALLOW, in a driver call */
        "  movq vkd_gate_fn(,%rax,8), %r11\n  call *%r11\n"
        /* vkd_leave_light inline: nothing to do when no kill is requested and the thread still counts as in its own code (the layout is asserted below);
           otherwise the C version does it, with rax and xmm0 kept aside */
        "  movb $0, %fs:vkd_in@tpoff\n  movq %fs:ut_me@tpoff, %r11\n  testq %r11, %r11\n  jz 25f\n"
        "  cmpl $0, 40(%r11)\n  jne 24f\n  cmpl $0, 48(%r11)\n  je 24f\n"
        "25:\n  movb $1, %fs:sud_selector@tpoff\n"   /* BLOCK */
        "26:\n  movq %fs:vkd_nv@tpoff+48, %rsi\n  movq %fs:vkd_nv@tpoff+56, %rdi\n  movq 336(%rsp), %rsp\n  ret\n"
        "24:\n  movq %rax, 240(%rsp)\n  movaps %xmm0, 272(%rsp)\n  call vkd_leave_light\n  movq 240(%rsp), %rax\n  movaps 272(%rsp), %xmm0\n  jmp 26b\n"
        "23:\n  movzbl vkd_gate_nstack(%rax), %r11d\n  addl $1, %r11d\n  andl $-2, %r11d\n  shll $3, %r11d\n"   /* slots rounded up to pairs, in bytes */
        "22:\n  movups 24(%r10,%r11), %xmm4\n  movups %xmm4, 16(%rsp,%r11)\n  subl $16, %r11d\n  jnz 22b\n  jmp 21b\n"
        ".size vkd_gate, .-vkd_gate\n"
        ".p2align 4\n.globl vkd_stubs\nvkd_stubs:\n.set vkd_i, 0\n.rept 704\n.p2align 4\n  movl $vkd_i, %eax\n  jmp vkd_gate\n.set vkd_i, vkd_i + 1\n.endr\n");
static void vkd_gate_set(int id, void *fn, int nstack)
{
    if (nstack > VKD_MAXSTACK) { fprintf(stderr, "[gpu] direct: function %d takes %d stack arguments\n", id, nstack); _exit(96); }
    vkd_gate_fn[id] = fn; vkd_gate_nstack[id] = (u8)nstack;
}

/* service 0xFEE op VKD_OP_OPEN (the guest driver asks as it loads): hand out the direct driver, or say that the bridge it is */
static NTSTATUS vkd_open(struct vkd_open *o)
{
    if (!getenv("NT_GPU") || wow64) return (NTSTATUS)0xC00000BB;   /* STATUS_NOT_SUPPORTED: 32-bit programs always use the bridge */
    if (!o || o->version != VKD_OPEN_VERSION) return ST_INVALID_PARAM;
    if (!vkd_listed(vkd_image)) return (NTSTATUS)0xC00000BB;   /* not asked for: the bridge, silently */
    struct nthread *me = ntk_tls_me; int h = me && ntk_held;
    if (h) ntk_baton_release(me);   /* loading the driver takes a while: other guest threads keep running */
    const char *why = NULL; int ok = vkd_load(&why);
    if (h) ntk_baton_acquire(me);
    static int said; if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) vkd_route(ok ? NULL : why);
    if (!ok) return (NTSTATUS)0xC00000BB;
    o->gipa = vkd_stub_addr(0);
    return ST_OK;
}
