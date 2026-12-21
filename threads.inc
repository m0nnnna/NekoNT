/* threads.inc - in-process NT user threads.
   Every NT thread is a real pthread, but they all run under the single baton that already serialises the win32k kernel threads (ntk.inc): exactly one thread executes
   NT code (user or "kernel") at a time, the others sit blocked in a syscall handler waiting for the baton. The baton changes hands in blocking waits, delays, yields, and at
   a time slice (every syscall checks how long the holder has run), so a thread that spins on memory without ever making a syscall starves the others.
   Included after ntk.inc; ut_syscall() is called first thing from do_syscall().
   Services: NtCreateThread / NtCreateThreadEx (this process), NtTerminateThread, Suspend/Resume, OpenThread, QueryInformationThread, Alert/WaitForAlertByThreadId,
   NtYieldExecution, NtDelayExecution, and real blocking NtWaitForSingleObject/MultipleObjects (events, semaphores, mutants with owners, threads) once a second thread exists. */
#include <sys/auxv.h>
struct uthread { greg_t *volatile regs; u32 tid; u8 *teb; volatile int exited; u32 status; volatile int alert; volatile int suspended; volatile int kill_req; volatile int fw; volatile int in_user; greg_t dregs[NGREG]; int is_main; struct nthread *nth; u8 *et; int et_refs, et_gone; volatile int exiting;   /* the ETHREAD ntlayer made for it (NULL: never freed), see ut_ethread_ref */
    u8 ctx[0x4d0]; u8 itcb[0x28]; volatile u32 waker;
    u8 sp_bad, sp_probe;   /* adaptive spin in ut_fw_wait: recent misses, waits since the last probe (this thread's own; no atomics) */
    volatile u32 al_n, al_from; volatile i64 al_t, aw_t0; volatile u64 kev_key; volatile int kev_rel;   /* the keyed event this thread is waiting or releasing on (0: none), for the dump */   /* alerts received (count, last alerter's tid, when) and the start of the current alert wait (0: none); for [alertwait] and the dump */
#ifdef NT_VKD
    volatile int drv;   /* direct driver calls: 1 inside; written only by the thread itself (vkd_gate.inc vkd_set_drv) */
    volatile int drv_counted;   /* process exit counted it as exited while it was inside (under vkd_exit_lk) */
#endif
    volatile int fw_sl;   /* threads in (or entering) FUTEX_WAIT on fw: ut_poke skips the wake syscall while it is 0 */
};
#define UT_MAX 1024
static struct uthread *uthreads[UT_MAX]; static int nuthreads;
static u32 ut_next_tid;
static i64 ut_slice_start;
static u32 ut_cur_tid(void) { u64 t; __asm__ volatile("movq %%gs:0x48, %0" : "=r"(t)); return (u32)t; }
/* tid -> uthread: every wake (NtAlertThreadByThreadId) and some waits look a thread up, and WoW has well over a hundred threads in the list (exited
   ones stay). Open addressing, filled where uthreads[] grows, never emptied (entries are never removed either, and tids are not reused). */
#define UT_IXN 4096
static struct uthread *volatile ut_ix[UT_IXN];
static void ut_ix_add(struct uthread *u) { for (u32 i = (u->tid >> 2) & (UT_IXN - 1);; i = (i + 1) & (UT_IXN - 1)) if (!ut_ix[i]) { __atomic_store_n(&ut_ix[i], u, __ATOMIC_RELEASE); return; } }
static struct uthread *ut_by_tid(u32 tid)
{
    for (u32 i = (tid >> 2) & (UT_IXN - 1), n = 0; n < UT_IXN; i = (i + 1) & (UT_IXN - 1), n++) { struct uthread *u = __atomic_load_n(&ut_ix[i], __ATOMIC_ACQUIRE); if (!u) break; if (u->tid == tid) return u; }
    return NULL;
}
static struct nthread *ut_nth_by_ntid(u32 tid) { struct uthread *u = ut_by_tid(tid); return u && !u->exited ? u->nth : NULL; }
static u32 ut_ntid_by_ethread(void *et, struct nthread **nth) { for (int i = 0, n = __atomic_load_n(&nuthreads, __ATOMIC_ACQUIRE); i < n; i++) { struct uthread *u = uthreads[i]; if (u->nth && u->nth->ethread == et) { if (nth) *nth = u->nth; return u->tid; } } return 0; }
static struct uthread *ut_cur(void) { return ut_by_tid(ut_cur_tid()); }
static __thread struct uthread *ws_self; static struct uthread *ws_ut(void) { if (!ws_self) ws_self = ut_cur(); return ws_self; }
static u32 ws_waker_take(void) { struct uthread *u = ws_ut(); return u ? __atomic_exchange_n(&u->waker, 0, __ATOMIC_RELAXED) : 0; }
static int ws_is_main(void) { struct uthread *u = ws_ut(); return u && u->is_main; }
static __thread struct uthread *ut_me;   /* this host thread's uthread: TLS, so valid in a signal handler whatever gs holds */
/* ---- SuspendThread of a running thread ----
   in_user = 1 while a thread is (about to be) running its own code. Every way into ntlayer clears it (ut_k_enter); every way back out goes through
   ut_user_enter, which publishes in_user = 1 and then looks at the suspend count, parking while it is non-zero. NtSuspendThread raises the count and
   then looks at in_user. One of the two must see the other's store: the suspender calls membarrier() between its two steps, which orders the
   target's side too, so the hot return path needs no fence of its own (without membarrier it uses a seq_cst store). 0 means the target cannot reach its code again without
   parking; 1 means it is running it, so it is sent UT_SUSP_SIG until in_user drops. The handler parks only when it interrupted the thread's own
   code; a signal that lands in the last few host instructions of a return is ignored and sent again. Parking never needs the baton. */
#define UT_SUSP_SIG (SIGRTMIN + 6)
static void ut_kill_check(struct uthread *u);
static void ut_park(struct uthread *u)
{
    __atomic_store_n(&u->in_user, 0, __ATOMIC_SEQ_CST);
    int held = ntk_held; if (held) ntk_baton_release(ntk_tls_me);   /* NT_SERIAL, or a callback return path that holds it */
    for (;;) {
        int seq = __atomic_load_n(&u->fw, __ATOMIC_SEQ_CST);
        ut_kill_check(u);
        if (!__atomic_load_n(&u->suspended, __ATOMIC_SEQ_CST)) break;
        __atomic_add_fetch(&u->fw_sl, 1, __ATOMIC_SEQ_CST); syscall(SYS_futex, &u->fw, FUTEX_WAIT_PRIVATE, seq, NULL, NULL, 0); __atomic_sub_fetch(&u->fw_sl, 1, __ATOMIC_RELAXED);
    }
    if (held && !ntk_held) ntk_baton_acquire(ntk_tls_me);
}
static int ut_susp_mb;   /* MEMBARRIER_CMD_PRIVATE_EXPEDITED is registered */
#ifdef NT_VKD
static pthread_mutex_t vkd_exit_lk = PTHREAD_MUTEX_INITIALIZER;   /* a thread told to die asks under it whether the exit counted it */
#endif
static void ut_user_enter(struct uthread *u)
{
    for (;;) { if (__builtin_expect(ut_susp_mb, 1)) { __atomic_store_n(&u->in_user, 1, __ATOMIC_RELAXED); __atomic_signal_fence(__ATOMIC_SEQ_CST); } else __atomic_store_n(&u->in_user, 1, __ATOMIC_SEQ_CST);
        if (__builtin_expect(!__atomic_load_n(&u->suspended, __ATOMIC_SEQ_CST), 1)) return; ut_park(u); }
}
/* into ntlayer; r (may be NULL) is the interrupted user context, which GetThreadContext reads. Returns the state ut_k_leave restores:
   1 came from user code, 0 nested inside ntlayer / kernel code, -1 not a uthread (yet) */
static int ut_k_enter(greg_t *r)
{
    struct uthread *u = ut_me; if (!u) return -1;
    int was = u->in_user; if (was) { if (r) u->regs = r; __atomic_store_n(&u->in_user, 0, __ATOMIC_RELEASE); }
    return was;
}
static void ut_k_leave(int was) { if (was && ut_me) ut_user_enter(ut_me); }   /* -1: the main thread may have registered during this call */
static void ut_cb_user_enter(void) { if (ut_me) ut_user_enter(ut_me); }
static void ut_cb_kernel_enter(void) { ut_k_enter(NULL); }
static void ut_susp_handler(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)si; struct uthread *u = ut_me; ucontext_t *uc = ctx; greg_t *r = uc->uc_mcontext.gregs; u64 rip = r[REG_RIP];
    if (!u || !u->in_user || !u->suspended || sud_selector != BLOCK) return;
    if (rip >= (u64)&__executable_start && rip < (u64)&etext) return;
    if (rip >= nt_susp_vdso_lo && rip < nt_susp_vdso_lo + 0x10000) return;
    int e = errno; sud_selector = ALLOW;
    greg_t *old = u->regs; u->regs = r;
    if ((r[REG_CSGSFS] & 0xffff) == 0x23) { u8 *cpu = wow_cpu_of(u->teb);   /* interrupted 32-bit code: Wow64GetThreadContext reads the CPU area, which is only written on the way into 64-bit */
        if (cpu) { u32 *c = (u32 *)(cpu + 4); static const struct { int off, reg; } m[] = { { 0x9c, REG_RDI }, { 0xa0, REG_RSI }, { 0xa4, REG_RBX }, { 0xa8, REG_RDX }, { 0xac, REG_RCX }, { 0xb0, REG_RAX }, { 0xb4, REG_RBP }, { 0xb8, REG_RIP }, { 0xc0, REG_EFL }, { 0xc4, REG_RSP } };
            for (int i = 0; i < 10; i++) c[m[i].off / 4] = (u32)r[m[i].reg]; } }
    ut_user_enter(u);
    u->regs = old; sud_selector = BLOCK; errno = e;
}
/* no SA_ONSTACK: nt_uret re-arms the altstack while it is still restoring from a frame on it, so a signal delivered there would overwrite that frame */
static void ut_susp_init(void)
{
    static int done; if (done) return; done = 1;
    nt_susp_vdso_lo = getauxval(AT_SYSINFO_EHDR); if (!nt_susp_vdso_lo) nt_susp_vdso_lo = ~0ull - 0x20000;
    ut_susp_mb = !syscall(SYS_membarrier, 1 << 4 /* REGISTER_PRIVATE_EXPEDITED */, 0, 0);
    nt_handlers[UT_SUSP_SIG] = ut_susp_handler;
    struct ksigaction k = { nt_sig_entry, SA_SIGINFO | SA_RESTART | 0x04000000, nt_restorer, 0 };
    syscall(SYS_rt_sigaction, UT_SUSP_SIG, &k, NULL, 8);
}
/* after raising u's suspend count (parallel mode; under NT_SERIAL the target is not running while we are): return once it is out of its own code */
static void ut_suspend_wait(struct uthread *u)
{
    if (!ntk_par()) return;
    if (ut_susp_mb) syscall(SYS_membarrier, 1 << 3 /* PRIVATE_EXPEDITED */, 0, 0);
    i64 t0 = ntk_now100(); long pause_us = 20;
    while (__atomic_load_n(&u->in_user, __ATOMIC_SEQ_CST) && !u->exited) {
        if (syscall(SYS_tgkill, getpid(), (int)u->nth->tid, UT_SUSP_SIG)) break;
        i64 s0 = ntk_now100(); while (__atomic_load_n(&u->in_user, __ATOMIC_SEQ_CST) && ntk_now100() - s0 < 200) __builtin_ia32_pause();   /* 20 us */
        if (!__atomic_load_n(&u->in_user, __ATOMIC_SEQ_CST)) break;
        if (ntk_now100() - t0 > 1000000) { static int n; if (n++ < 20) fprintf(stderr, "[ut] SuspendThread: thread %u did not stop within 100 ms\n", u->tid); break; }
        usleep(pause_us); if (pause_us < 1000) pause_us *= 2;
    }
}
static struct uthread *ut_of_handle(struct handle *h) { return h && h->type == H_THREAD && h->attrs == 0x55544852 ? (struct uthread *)h->base : NULL; }
static u32 ut_tid_of_handle(u64 hv) { struct uthread *u = ut_of_handle(h_get(hv)); return u ? u->tid : 0; }
/* guest register snapshot of each thread's current syscall (for the SIGUSR2 thread dump) */
static void ut_note_regs(greg_t *r) { static __thread struct uthread *me; if (!me) me = ut_cur(); if (me) me->regs = r; }
/* SIGUSR2: dump every NT thread's current syscall and the module addresses on its guest stack. Installed directly (not via nt_sig_entry, so fs/gs stay
   the interrupted thread's own); ntlayer's text is SUD-exempt, so sud_selector is left alone. Uses only snprintf+write (no stdio locks). */
static void ut_dump_kev(struct uthread *u, char *b, int bs); static void ut_dump_kevq(char *b, int bs); static void ut_dump_wh(u64 hv, char *b, int bs); static int ut_peek(u64 a, void *d, int n);
static void ut_dump_body(int sig, siginfo_t *si, void *ctx)
{
    char b[400]; int n; u64 off; const char *m;
    n = snprintf(b, sizeof b, "[DUMP] pid %d host tid %ld, %d threads\n", (int)getpid(), (long)syscall(SYS_gettid), nuthreads); write(2, b, n);
    if (getenv("NT_DUMPBT")) { ucontext_t *uc0 = ctx; u64 *hs = (u64 *)uc0->uc_mcontext.gregs[REG_RSP]; for (int i = 0; i < 400; i++) { u64 v; struct iovec li = { &v, 8 }, ri = { &hs[i], 8 }; if (syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) != 8) break; if (v >= 0x7b001000 && v < 0x7b400000) { n = snprintf(b, sizeof b, "[DUMP] host stack[%d] %#llx\n", i, (unsigned long long)v); write(2, b, n); } } }
    for (int i = 0; i < 4096; i++) { struct klk *l = &ntk_locks[i]; if (l->addr && (l->owner || ntk_sharers(l))) { n = snprintf(b, sizeof b, "[DUMP] klock %#llx owner pid %d tid %d excl=%d shared=%d\n", (unsigned long long)l->addr, (int)(l->owner >> 32), (int)(u32)l->owner, l->excl, ntk_sharers(l)); write(2, b, n); } }
    if (ntk_waitlk) { n = snprintf(b, sizeof b, "[DUMP] tid %ld waits for klock %#llx %s\n", (long)syscall(SYS_gettid), (unsigned long long)ntk_waitlk, ntk_waitlk_sh ? "shared" : "excl"); write(2, b, n); }
    n = snprintf(b, sizeof b, "[DUMP] baton owner host tid %d (lock=%d)\n", (int)ntk_baton.__data.__owner, (int)ntk_baton.__data.__lock); write(2, b, n);
    { ucontext_t *uc = ctx; u64 lo; const char *lm = mod_for(uc->uc_mcontext.gregs[REG_RIP], &lo); u64 *lsp = (u64 *)uc->uc_mcontext.gregs[REG_RSP];
      n = snprintf(b, sizeof b, "[DUMP] live: ut_tid %u rip=%s+%#llx rsp=%p\n", ut_cur_tid(), lm, (unsigned long long)lo, (void *)lsp); write(2, b, n);
      if (lm[0] != '?') {   /* real unwind of the interrupted guest context through .pdata */
          greg_t *r = uc->uc_mcontext.gregs; static void *lk, *vu; if (!lk) { lk = find_export(ntdll_img, "RtlLookupFunctionEntry"); vu = find_export(ntdll_img, "RtlVirtualUnwind"); }
          static __attribute__((aligned(16))) u8 cx[0x4d0]; memset(cx, 0, sizeof cx); *(u32 *)(cx + 0x30) = 0x10001f;
          static const int gmap[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
          for (int i = 0; i < 16; i++) *(u64 *)(cx + 0x78 + 8 * i) = (u64)r[gmap[i]]; *(u64 *)(cx + 0xf8) = (u64)r[REG_RIP];
          for (int f = 0; f < 32; f++) {
              u64 rip = *(u64 *)(cx + 0xf8), rsp = *(u64 *)(cx + 0x98), o3; if (!rip) break;
              const char *mm = mod_for(rip, &o3); n = snprintf(b, sizeof b, "   uw#%d %s+%#llx rbx=%#llx rsi=%#llx rdi=%#llx\n", f, mm, (unsigned long long)o3, *(unsigned long long *)(cx + 0x90), *(unsigned long long *)(cx + 0xa8), *(unsigned long long *)(cx + 0xb0)); write(2, b, n); if (mm[0] == '?') break;
              u64 ib = 0; void *fe = lk ? ((void *MS (*)(u64, u64 *, void *))lk)(rip, &ib, NULL) : NULL;
              if (!fe) { *(u64 *)(cx + 0xf8) = *(u64 *)rsp; *(u64 *)(cx + 0x98) = rsp + 8; continue; }
              void *hd = 0; u64 ef = 0; ((void *MS (*)(u32, u64, u64, void *, void *, void **, u64 *, void *))vu)(0, ib, rip, fe, cx, &hd, &ef, NULL);
              if (*(u64 *)(cx + 0x98) <= rsp) break; } }
      for (int k = 0; k < 512; k++) { u64 v, o2; struct iovec li = { &v, 8 }, ri = { &lsp[k], 8 }; if (syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) != 8) break; const char *mm = mod_for(v, &o2); if (mm && mm[0] != '?') { n = snprintf(b, sizeof b, "   live[+%#x] %s+%#llx\n", k * 8, mm, (unsigned long long)o2); write(2, b, n); } } }
    for (int i = 0; i < nuthreads; i++) {
        struct uthread *u = uthreads[i]; if (u->exited) { n = snprintf(b, sizeof b, "[DUMP] exited tid %u status %#x\n", u->tid, u->status); write(2, b, n); continue; } greg_t *r = u->regs;
        if (!r) { n = snprintf(b, sizeof b, "[DUMP] tid %u: no regs\n", u->tid); write(2, b, n); continue; }
        u32 id = (u32)r[REG_RAX]; m = mod_for(r[REG_RIP], &off);
        n = snprintf(b, sizeof b, "[DUMP] tid %u host=%d%s in %s(%#llx,%#llx,%#llx,%#llx) rip=%s+%#llx\n", u->tid, u->nth ? (int)u->nth->tid : 0, u->is_main ? " (main)" : "", id < 8192 && sysnames[id] ? sysnames[id] : "?", (unsigned long long)r[REG_R10], (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9], m, (unsigned long long)off); write(2, b, n);
        { i64 now = ntk_now100(), aw = u->aw_t0, at = u->al_t;
          n = snprintf(b, sizeof b, "   ut: susp=%d in_user=%d kill=%d alert=%d fw=%d alertwait=%.1fs alerts=%u last from %u %.1fs ago\n", u->suspended, u->in_user, u->kill_req, u->alert, u->fw,
                       aw ? (now - aw) / 1e7 : -1.0, u->al_n, u->al_from, at ? (now - at) / 1e7 : -1.0); write(2, b, n); }
        if (u->kev_key) ut_dump_kev(u, b, sizeof b);
        { const char *sn = id < 8192 && sysnames[id] ? sysnames[id] : ""; u64 hs[8]; int nh = 0;   /* what a blocked waiter waits on */
          if (!strcmp(sn, "NtWaitForSingleObject")) hs[nh++] = (u64)r[REG_R10];
          else if (!strcmp(sn, "NtWaitForMultipleObjects")) { u32 c = (u32)r[REG_R10]; if (c > 8) c = 8; for (u32 k = 0; k < c && ut_peek((u64)r[REG_RDX] + 8 * k, &hs[nh], 8); k++) nh++; }
          for (int k = 0; k < nh; k++) ut_dump_wh(hs[k], b, sizeof b); }
        u64 *sp = (u64 *)r[REG_RSP]; int hits = 0;
        for (int k = 0; k < 4096 && hits < 48; k++) { u64 tmpv; struct iovec li = { &tmpv, 8 }, ri = { &sp[k], 8 }; if (syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) != 8) break; m = mod_for(sp[k], &off); if (strcmp(m, "?")) { n = snprintf(b, sizeof b, "   [+%#x] %s+%#llx\n", k * 8, m, (unsigned long long)off); write(2, b, n); hits++; } }
        /* WoW64 thread: the i386 CONTEXT lives at TEB64.TlsSlots[WOW64_TLS_CPURESERVED=1] + 4; print eip/esp/ebp and the module addresses on the 32-bit stack */
        if (ntdll32_img && u->teb) { u64 cr = 0; struct iovec li = { &cr, 8 }, ri = { u->teb + 0x1480 + 8, 8 }; u32 cx32[0xcc / 4];
            if (syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) == 8 && cr) { struct iovec l2 = { cx32, sizeof cx32 }, r2 = { (void *)(cr + 4), sizeof cx32 };
                if (syscall(SYS_process_vm_readv, getpid(), &l2, 1, &r2, 1, 0) == sizeof cx32) { u32 eip = cx32[0xb8 / 4], esp = cx32[0xc4 / 4], ebp = cx32[0xb4 / 4]; m = mod_for(eip, &off);
                    n = snprintf(b, sizeof b, "   i386 eip=%s+%#llx esp=%#x ebp=%#x eax=%#x ecx=%#x edx=%#x\n", m, (unsigned long long)off, esp, ebp, cx32[0xb0 / 4], cx32[0xac / 4], cx32[0xa8 / 4]); write(2, b, n);
                    hits = 0; for (int k = 0; k < 8192 && hits < 40; k++) { u32 v; struct iovec l3 = { &v, 4 }, r3 = { (void *)(u64)(esp + 4 * k), 4 }; if (syscall(SYS_process_vm_readv, getpid(), &l3, 1, &r3, 1, 0) != 4) break;
                        m = mod_for(v, &off); if (strcmp(m, "?")) { n = snprintf(b, sizeof b, "   s32[+%#x] %s+%#llx\n", k * 4, m, (unsigned long long)off); write(2, b, n); hits++; } } } } }
    }
    ut_dump_kevq(b, sizeof b); segv_dump();
}
/* A thread interrupted in WoW64 code has fs = its TEB32, and the dump uses glibc: borrow this thread's own TLS base from nt_tmap for the dump.
   The selector goes in the sigcontext slot nt_restorer reloads it from, as nt_sig_entry does. */
__attribute__((no_stack_protector))
static void ut_dump_handler(int sig, siginfo_t *si, void *ctx)
{
    u16 sel; __asm__ volatile("movw %%fs, %0" : "=r"(sel)); *(u16 *)((u8 *)ctx + 188) = sel;
    u32 tid = (u32)syscall(SYS_gettid), i = tid & 4095; u64 old = 0, own = 0; syscall(SYS_arch_prctl, ARCH_GET_FS, &old);
    for (int k = 0; k < 4096 && nt_tm_tid[i]; k++, i = (i + 1) & 4095) if (nt_tm_tid[i] == tid) { own = nt_tm_fs[i]; break; }
    if (own && own != old) syscall(SYS_arch_prctl, ARCH_SET_FS, own);
    ut_dump_body(sig, si, ctx);
    if (own && own != old) syscall(SYS_arch_prctl, ARCH_SET_FS, old);
}
static void stackon_dump(const u8 *buf, u32 len)
{
    struct uthread *u = ut_cur(); greg_t *r = u ? u->regs : NULL; if (!r) return; u64 off;
    fprintf(stderr, "[STACKON] tid %u %.*s", u->tid, (int)(len < 200 ? len : 200), buf);
    /* real unwind through the guest's .pdata (ntdll RtlLookupFunctionEntry/RtlVirtualUnwind) */
    static void *lk, *vu; if (!lk) { lk = find_export(ntdll_img, "RtlLookupFunctionEntry"); vu = find_export(ntdll_img, "RtlVirtualUnwind"); }
    static __attribute__((aligned(16))) u8 cx[0x4d0]; memset(cx, 0, sizeof cx); *(u32 *)(cx + 0x30) = 0x10001f;
    static const int gmap[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
    for (int i = 0; i < 16; i++) *(u64 *)(cx + 0x78 + 8 * i) = (u64)r[gmap[i]]; *(u64 *)(cx + 0xf8) = (u64)r[REG_RIP];
    for (int f = 0; f < 48; f++) {
        u64 rip = *(u64 *)(cx + 0xf8), rsp = *(u64 *)(cx + 0x98); if (!rip) break;
        const char *m = mod_for(rip, &off); fprintf(stderr, "   #%d %s+%#llx\n", f, m, (unsigned long long)off);
        u64 ib = 0; void *fe = lk ? ((void *MS (*)(u64, u64 *, void *))lk)(rip, &ib, NULL) : NULL;
        if (!fe) { *(u64 *)(cx + 0xf8) = *(u64 *)rsp; *(u64 *)(cx + 0x98) = rsp + 8; continue; }
        void *hd = 0; u64 ef = 0; ((void *MS (*)(u32, u64, u64, void *, void *, void **, u64 *, void *))vu)(0, ib, rip, fe, cx, &hd, &ef, NULL);
        if (*(u64 *)(cx + 0x98) <= rsp) break;
    }
}
static void ut_register_main(void)
{
    if (nuthreads) return; ntk_threads_register_main(); ut_susp_init();
    struct uthread *m = calloc(1, sizeof *m); m->tid = ut_cur_tid(); m->teb = teb; m->is_main = 1; m->nth = ntk_tls_me; ut_me = m; ut_ix_add(m); uthreads[nuthreads] = m; __atomic_store_n(&nuthreads, nuthreads + 1, __ATOMIC_RELEASE); ut_alive = 1; ut_next_tid = (u32)NTID(getpid()) + 4;
    ut_slice_start = ntk_now100();
}
void ut_exit(u32 status);
static int ut_aw_log(void);
static void ntk_w32_thread_exit(void);   /* ntk.inc */
static u8 *ntk_teb_alloc(void); static int ntk_teb_free(u8 *t);
static void et_free(u8 *et); static void ut_ethread_drop(struct uthread *u);
static __thread void *ut_leave[5];   /* in ut_tramp: where this thread goes to end (__builtin_setjmp: the fortified longjmp refuses to leave the signal stack for the thread's own) */
static int ut_multi(void) { return ut_alive > 1; }
/* give the baton away for one slice; returns with the baton again (and acts on a pending kill request). Parallel mode (NtYieldExecution, Sleep(0)):
   guest code already runs without the baton, so there is no slice to hand over; Windows/Wine just yield the CPU and return in ~1 us. The old
   usleep(200) (~260 us) sat on the critical path of spin-waits (WoW's main thread: ~80/s, 2% of its wall time, plus the late reaction). */
static void ut_yield(void)
{
    static int ys = -1; if (ys < 0) ys = getenv("NT_YIELDSLEEP") != NULL;   /* NT_YIELDSLEEP=1: old behaviour */
    struct nthread *me = ntk_tls_me;
    if (ntk_par() && ntk_held && me && ntk_nthreads > 1 && !ys) { ntk_timers_poll(); ntk_baton_release(me); sched_yield(); ntk_baton_acquire(me); }
    else ntk_yield();
    ut_slice_start = ntk_now100();
    struct uthread *u = ut_cur(); if (u && u->kill_req && !u->is_main && !u->exiting) ut_exit(0xC000013A);
}
/* time slice: called from every syscall; hands the baton over after ~2 ms so busy threads do not starve their neighbours */
static void ut_preempt(void)
{
    if (ut_alive < 2) return; i64 n = ntk_now100(); if (n - ut_slice_start < 20000) return;
    if (ntk_par()) { ut_slice_start = n; ntk_timers_poll(); struct uthread *u = ut_cur(); if (u && u->kill_req && !u->is_main && !u->exiting) ut_exit(0xC000013A); return; }   /* the baton is dropped on every return to user mode: nothing to hand over */
    if (!ntk_contended()) { ut_slice_start = n; ntk_timers_poll(); return; }   /* nobody wants the baton: keep running */
    ut_yield();
}
/* block until kicked (see ntk_sleep) or for the next backoff step: 1 ms, doubling up to cap (NT_WAITCAP us, default 16 ms) and never past a deadline.
   The caller has registered what it waits on with ntk_watch*; the thread's own kill/suspend words are added here. */
static void ut_sleep_bo_nx(i64 *bo, int timed, i64 deadline, i64 cap)   /* without acting on a kill request (the caller must unlink itself first) */
{
    static i64 wcap = -1; if (wcap < 0) { const char *e = getenv("NT_WAITCAP"); wcap = e ? atoll(e) : 16000; if (wcap < 100) wcap = 100; }
    if (cap <= 0 || cap > wcap) cap = wcap;
    i64 us = *bo ? *bo : 1000; if (us > cap) us = cap; *bo = us * 2 > cap ? cap : us * 2;
    if (timed) { i64 left = (deadline - ntk_now100() + 9) / 10; if (left < us) us = left > 0 ? left : 1; }
    struct uthread *u = ut_cur(); if (u) { ntk_watch((const void *)&u->kill_req); ntk_watch((const void *)&u->suspended); }
    ntk_sleep(us); ut_slice_start = ntk_now100();
}
static void ut_sleep_bo(i64 *bo, int timed, i64 deadline, i64 cap)
{
    ut_sleep_bo_nx(bo, timed, deadline, cap);
    struct uthread *u = ut_me ? ut_me : ut_cur(); if (u && u->kill_req && !u->is_main && !u->exiting) ut_exit(0xC000013A);
}
/* user-mode preemption. ut_preempt only runs on syscalls, so guest code that spins without any (Firefox's Socket Thread at shutdown: IsNetTearingDown()
   makes DoPollIteration skip Poll(), and the loop only takes uncontended SRW locks/critical sections) keeps the baton forever and starves the thread
   that would end the spin. A host monitor thread watches the baton; when it has not changed hands for ~10 ms while guest code runs (sud_selector ==
   BLOCK), it signals the holder. The handler (installed directly, so fs/TLS are the interrupted thread's own) yields the baton only when it
   interrupted guest user code: not ntlayer text, not the vDSO, not anything running on the signal stack (syscall handlers, ntk_syscall kernel code). */
/* sys/auxv.h: included above */
#define UT_SPIN_SIG (SIGRTMIN + 5)
static volatile long ut_spin_preempts;
static void ut_spin_handler(int sig, siginfo_t *si, void *ctx)
{
    struct nthread *me = ntk_tls_me; ucontext_t *uc = ctx; u64 rip = uc->uc_mcontext.gregs[REG_RIP], rsp = uc->uc_mcontext.gregs[REG_RSP];
    (void)sig; (void)si;
    if (si && si->si_code == SI_QUEUE && si->si_value.sival_int == 0x5917) {   /* NT_SPINLOG sample */
        char b[256]; u64 off; const char *m = mod_for(rip, &off); int n = snprintf(b, sizeof b, "[SPIN] tid %ld %s baton=%d sud=%d rip=%s+%#llx\n", syscall(SYS_gettid), me ? me->name : "-", me && ntk_cur == me, (int)sud_selector, m, (unsigned long long)off); write(2, b, n);
        if (m[0] == '?' && rip >= (u64)&__executable_start && rip < (u64)&etext) { n = snprintf(b, sizeof b, "   host rip=%#llx\n", (unsigned long long)rip); write(2, b, n); }
        u64 *sp = (u64 *)rsp; int hits = 0;
        for (int k = 0; k < 8192 && hits < 40; k++) { u64 v; struct iovec li = { &v, 8 }, ri = { &sp[k], 8 }; if (syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) != 8) break;
            m = mod_for(v, &off); if (m[0] != '?') { n = snprintf(b, sizeof b, "   [+%#x] %s+%#llx\n", k * 8, m, (unsigned long long)off); write(2, b, n); hits++; }
            else if (v >= (u64)&__executable_start && v < (u64)&etext) { n = snprintf(b, sizeof b, "   [+%#x] host %#llx\n", k * 8, (unsigned long long)v); write(2, b, n); hits++; } }
        return; }
    if (!me || ntk_cur != me || sud_selector != BLOCK || ntk_nthreads < 2 || ut_alive < 2) return;
    if (strcmp(me->name, "user") && strcmp(me->name, "main")) return;
    if (rip >= (u64)&__executable_start && rip < (u64)&etext) return;
    { static u64 vdso; if (!vdso) vdso = getauxval(AT_SYSINFO_EHDR); if (vdso && rip >= vdso && rip < vdso + 0x10000) return; }
    if (alt_hi && rsp >= alt_lo && rsp < alt_hi) return;
    int e = errno; ut_spin_preempts++;
    ntk_baton_release(me); usleep(200); ntk_baton_acquire(me); ut_slice_start = ntk_now100();
    if (ut_me && ut_me->suspended) ut_user_enter(ut_me);
    errno = e;
}
static void *ut_spin_monitor(void *a)
{
    (void)a; sigset_t all; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, NULL);
    unsigned long last = 0; int same = 0; int slog = getenv("NT_SPINLOG") != NULL, stick = 0; static long lastcpu[4096];
    for (;;) {
        struct timespec ts = { 0, 5000000 }; nanosleep(&ts, NULL);
        if (slog && ++stick >= 100) {   /* every 0.5 s: sample any task that used > 80% CPU */
            stick = 0; int pid = getpid();
            for (int t = pid; t < pid + 4096; t++) { char pth[64], buf[512]; snprintf(pth, sizeof pth, "/proc/%d/task/%d/stat", pid, t); FILE *f = fopen(pth, "r"); if (!f) continue;
                size_t r = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[r] = 0; char *q = strrchr(buf, ')'); if (!q) continue; long ut = 0, st2 = 0;
                sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &ut, &st2); long c = ut + st2, d = c - lastcpu[t - pid]; lastcpu[t - pid] = c;
                if (d >= 40) { siginfo_t qi; memset(&qi, 0, sizeof qi); qi.si_signo = UT_SPIN_SIG; qi.si_code = SI_QUEUE; qi.si_pid = pid; qi.si_uid = getuid(); qi.si_value.sival_int = 0x5917;
                    fprintf(stderr, "[SPIN] task %d cpu %ld ticks/0.5s ut=%ld st=%ld\n", t, d, ut, st2); syscall(SYS_rt_tgsigqueueinfo, pid, t, UT_SPIN_SIG, &qi); } } }
        unsigned long g = ntk_baton_gen; struct nthread *c = ntk_cur;
        if (g != last || !c || sud_selector != BLOCK || ntk_nthreads < 2 || ut_alive < 2) { last = g; same = 0; continue; }
        if (++same >= 2 && ntk_contended()) { syscall(SYS_tgkill, getpid(), (int)c->tid, UT_SPIN_SIG); same = 0; }
    }
    return NULL;
}
static void ut_spin_monitor_start(void)
{
    static int started; if (started || getenv("NT_NO_SPIN_PREEMPT") || ntk_par()) return; started = 1;   /* parallel mode: spinning guest code never holds the baton */
    struct ksigaction k = { ut_spin_handler, SA_SIGINFO | SA_ONSTACK | SA_RESTART | 0x04000000, nt_restorer, 0 };
    syscall(SYS_rt_sigaction, UT_SPIN_SIG, &k, NULL, 8);
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 << 10);
    if (!pthread_create(&th, &at, ut_spin_monitor, NULL)) pthread_detach(th);
    pthread_attr_destroy(&at);
}
static void ut_finish_process(u32 status) { jobs_on_exit(); dpend_flush(); reg_save(); ntk_fb_dump(); fflush(NULL); _exit((int)status); }
void ut_exit(u32 status)
{
    struct uthread *u = ut_cur(); if (!u) ut_finish_process(status);
    if (u->is_main) {
        u->status = status; u->exited = 1; ut_alive--;
        if (trace) fprintf(stderr, "[ut] main thread %u exits status %#x (alive %d)\n", u->tid, status, ut_alive);
        if (ut_alive <= 0) ut_finish_process(status);
        ntk_kick_all(); ntk_baton_release(ntk_tls_me); for (;;) pause();   /* the main thread ended but other threads keep the process alive; it keeps its nt_tmap entry: signals can still land here */
    }
    /* the thread ends in ut_tramp, on its pthread's own stack: this may be running on the guest stack (a kill acted on in the suspend
       signal handler) or on one about to be freed, and only a return from there lets glibc reuse the host thread's stack and malloc
       arena. The baton stays held. */
    u->status = status; u->exiting = 1;
    sigset_t all; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, NULL);
    __builtin_longjmp(ut_leave, 1);
}
/* What the NT kernel frees when a thread ends: its TEB, the stacks it made itself, and the stack kernel32 / ntdll made when they ask for
   that on the way out (ExitThread and RtlExitUserThread set the TEB flag; LiberNT's PspExitThread frees TEB.DeallocationStack then).
   A WoW64 thread sets that flag in each TEB it exits through; the 32-bit stack its kernel32 made is freed by the same rule.
   A thread killed from outside keeps its stacks: other threads can still be reading them (SRW lock waiters are queued on their stacks).
   So does a stack the thread is no longer using as its own (it exits while running a fiber). */
#define TEB_FREE_STACK 0x1745   /* TEB64 byte RtlExitUserThread sets in the pinned image's ntdll */
#define TEB32_FREE_STACK 0xf75  /* the same in TEB32, set by SysWOW64\ntdll.dll */
static void ut_vm_release(u64 base) { u64 b = base, n = 0; vm_op('F', &b, &n, 0x8000 /* MEM_RELEASE */, 0, NULL); }
/* only a whole reservation: the guest may have freed it already */
static void ut_release_stack(u64 base) { for (int i = 0; i < nresv; i++) if (resvs[i].base == base) { ut_vm_release(base); return; } }
static void ut_free_memory(struct uthread *u)
{
    u8 *tb = u->teb; if (!tb) return;
    int self = !u->kill_req;
    u64 stk = *(u64 *)(tb + 0x1478), stk32 = wow64 ? *(u32 *)(tb + 0x2000 + 0xe0c) : 0;
    if (self && tb[TEB_FREE_STACK] && stk) ut_release_stack(stk);
    if (self && stk32 && tb[0x2000 + TEB32_FREE_STACK]) ut_release_stack(stk32);
    for (int i = 0; i < nresv; ) {
        u64 b = resvs[i].base;
        if (resvs[i].owner != u->tid) { i++; continue; }
        resvs[i].owner = 0;
        if (b == (u64)tb || (self && (b == stk || b == stk32))) { ut_vm_release(b); i = 0; }   /* the table was reordered */
    }
    ntk_teb_free(tb);
    u->teb = NULL;
}
/* the rest of a thread's exit, on the pthread's own stack with the signal stack armed again and the baton held; drops the baton */
static void ut_gone(struct uthread *u, const sigset_t *mask)
{
    struct nthread *me = ntk_tls_me;
    /* as PspExitThread does, for a thread that was killed too: win32k destroys what the thread still owns and forgets it. Left out,
       other threads go on sending messages to its windows. Nothing here is inside win32k: a kill is acted on at a system call or in
       an NT wait, at most from a window procedure, as ExitThread there is. It runs before the thread counts as ended. */
    if (ut_alive > 1 && ntk_w32_thread) {
        pthread_attr_t at; void *sb = NULL; size_t ssz = 0; pthread_getattr_np(pthread_self(), &at); pthread_attr_getstack(&at, &sb, &ssz); pthread_attr_destroy(&at);
        *(u64 *)(u->teb + 0x08) = (u64)sb + ssz; *(u64 *)(u->teb + 0x10) = (u64)sb;   /* win32k's exception handling checks these: we are on this stack now */
        pthread_sigmask(SIG_SETMASK, mask, NULL);   /* kernel code takes faults */
        ntk_w32_thread_exit();
        sigset_t all; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, NULL);
        ntk_w32_thread = 0;
    }
    u->exited = 1; ut_alive--;
    if (trace) fprintf(stderr, "[ut] thread %u exits status %#x (alive %d)\n", u->tid, u->status, ut_alive);
    if (ut_aw_log()) fprintf(stderr, "[thr] %.3f %u exits status %#x\n", ntk_now100() / 1e7, u->tid, u->status);
    if (ut_alive <= 0) ut_finish_process(0);
    ntk_kick_all();
    nt_tmap_self(0, 1); sud_selector = ALLOW; syscall(SYS_arch_prctl, ARCH_SET_GS, 0);
    ut_free_memory(u);
    teb = me->teb = NULL;
    u->et_gone = 1; ut_ethread_drop(u);
    if (me->efd > 0) { close(me->efd); me->efd = 0; }   /* from its turns in ntk_sleep */
    ntk_cb_free();
    ntk_nthreads--; ntk_baton_release(me);
#ifdef NT_VKD
    vkd_thread_exit();
#endif
}
struct ut_start { struct uthread *ut; struct nthread *nth; };
static void *ut_tramp(void *a)
{
    struct ut_start *st = a; struct uthread *ut = st->ut; struct nthread *me = st->nth; free(st); ntk_tls_me = me; me->tid = (u32)syscall(SYS_gettid);
    size_t asz = 8 << 20; void *as = mmap(0, asz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(as, 0x1000, PROT_NONE); as = (char *)as + 0x1000; asz -= 0x1000;   /* guard page: an altstack overflow faults instead of corrupting the mapping below */
    stack_t ss = { as, SS_AUTODISARM, asz }; sigaltstack(&ss, NULL); alt_lo = (unsigned long)as; alt_hi = alt_lo + asz; nt_dtop = (alt_lo + 0x80000) & ~0xfull;
#ifdef NT_VKD
    vkd_thread_init();
#endif
    ut_me = ut; u8 *t = ut->teb; me->teb = t; me->ethread = (u8 *)(*(u64 *)(t + 0x188));
    syscall(SYS_arch_prctl, ARCH_SET_GS, t); syscall(SYS_arch_prctl, ARCH_GET_FS, &me->fs_base); teb = t; sud_selector = ALLOW; nt_tmap_self((u64)t, 0);
    sigset_t mask; pthread_sigmask(SIG_SETMASK, NULL, &mask);
    if (__builtin_setjmp(ut_leave)) {   /* from ut_exit */
        sud_selector = ALLOW; stack_t again = { as, SS_AUTODISARM, asz }; sigaltstack(&again, NULL);   /* disarmed if we left a signal handler */
        ut_gone(ut_me, &mask);
        prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF, 0, 0, 0);
        stack_t off = { NULL, SS_DISABLE, 0 }; sigaltstack(&off, NULL); munmap((char *)as - 0x1000, asz + 0x1000); alt_lo = alt_hi = 0; nt_dtop = 0;
        return NULL;
    }
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, (unsigned long)&__executable_start, (unsigned long)((char *)&etext - (char *)&__executable_start), &sud_selector)) fprintf(stderr, "[ut] SUD enable failed: %s\n", strerror(errno));
    ntk_baton_acquire(me); ut_slice_start = ntk_now100();
    for (i64 bo = 0; ut->suspended; ) { ntk_watch_reset(); ut_sleep_bo(&bo, 0, 0, 0); }
    if (ut->kill_req) ut_exit(0xC000013A);
    if (ut_aw_log()) fprintf(stderr, "[thr] %.3f %u runs (host %ld)\n", ntk_now100() / 1e7, ut->tid, (long)syscall(SYS_gettid));
    if (trace) fprintf(stderr, "[ut] thread %u (tid %u) starts: rip=%#lx rcx=%#lx rdx=%#lx rsp=%#lx\n", ut->tid, me->tid, *(u64 *)(ut->ctx + 0xf8), *(u64 *)(ut->ctx + 0x80), *(u64 *)(ut->ctx + 0x88), *(u64 *)(ut->ctx + 0x98));
    void (*MS thunk)(void *, void *) = find_export(ntdll_img, "LdrInitializeThunk");
    u64 top = (*(u64 *)(ut->ctx + 0x98) - 0x1000) & ~0xfull; void *fnp = (void *)thunk;
    u64 fs32 = 0; if (wow64 && *(u32 *)(t + 0x180c)) { wow_set_fs32(t + 0x2000); fs32 = nt_wow_sel; }   /* WoW64: this thread's GDT TLS entry -> its TEB32 */
    nt_baton_leave(1);   /* guest user code runs without the baton */
    ut_user_enter(ut);
    sud_selector = BLOCK;
    __asm__ volatile("test %%rsi, %%rsi\n\tjz 1f\n\tmov %%esi, %%fs\n1:\n\tmov %%rsp, %%r12\n\tmov %0, %%rsp\n\tcall *%%rax\n\tmov %%r12, %%rsp" :: "r"(top), "a"(fnp), "c"((u64)ut->ctx), "d"((u64)ntdll_img), "S"(fs32) : "r12", "r8", "r9", "r10", "r11", "memory", "cc");
    syscall(SYS_arch_prctl, ARCH_SET_FS, me->fs_base); sud_selector = ALLOW; nt_baton_enter(); fprintf(stderr, "[ut] LdrInitializeThunk returned in thread %u\n", ut->tid); ut_exit(0);
    return NULL;
}
static u8 *ut_wow_stk; static u64 ut_wow_ssz; static u32 ut_wow_start, ut_wow_arg;   /* NtCreateThreadEx -> ut_create hand-off for a 32-bit thread (baton-serialised) */
static int ut_wow_ctx; static u32 ut_wow_eip, ut_wow_eax, ut_wow_ebx, ut_wow_esp, ut_wow_lo, ut_wow_hi;   /* NtCreateThread with a 32-bit context (cs 0x23): psthread.c PspCreateWow64ThreadFromContext */
/* the ETHREAD of a user thread. NT_ETGUARD=1 (diagnostic, tests/thread_gone_run.sh): each gets its own pages at ET_GUARD_BASE and
   becomes inaccessible when freed, never reused, so an access after that faults at an address that names it */
#define ET_SIZE 0x2000
#define ET_GUARD_BASE 0x6e0000000000ull
static int et_guard(void) { static int on = -1; if (on < 0) on = getenv("NT_ETGUARD") != NULL; return on; }
static u8 *et_alloc(void)
{
    if (kp_fd >= 0) return ntk_salloc(ET_SIZE);
    if (!et_guard()) return calloc(1, ET_SIZE);
    static u64 next = ET_GUARD_BASE; u8 *m = mmap((void *)next, ET_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0); next += ET_SIZE + 0x1000;
    return m == MAP_FAILED ? NULL : m;
}
static void et_free(u8 *et)
{
    if (kp_fd >= 0) { kp_free(et); return; }
    if (!et_guard()) { free(et); return; }
    mprotect(et, ET_SIZE, PROT_NONE); fprintf(stderr, "[ethread] freed %p\n", et);
}
/* As on Windows, an ETHREAD outlives its thread while it is referenced. win32k references the one of each thread it knows and lets
   go when it deletes its THREADINFO, which can be after the thread has gone (another thread held on to it). Called under the baton.
   A count that goes below zero keeps the record for good. */
static void ut_ethread_drop(struct uthread *u)
{
    if (!u->et_gone || u->et_refs || !u->et) return;
    et_free(u->et); u->et = NULL; u->nth->ethread = NULL;
}
static int ut_ethread_ref(void *o, int by)   /* 0: o is not a user thread's ETHREAD */
{
    if (!o) return 0;
    for (int i = 0; i < nuthreads; i++) { struct uthread *u = uthreads[i]; if (u->et == o) { u->et_refs += by; ut_ethread_drop(u); return 1; } }
    return 0;
}
static u64 ut_kstk;   /* NtCreateThread(Ex) -> ut_create: the 64-bit stack ntlayer itself made for the new thread */
static NTSTATUS ut_create(u64 *phandle, u64 *cid, const u8 *ctx, const u8 *itcb, int susp)
{
    ut_register_main(); if (nuthreads >= UT_MAX) return ST_NO_MEMORY;
    struct uthread *ut = calloc(1, sizeof *ut); memcpy(ut->ctx, ctx, 0x4d0); memcpy(ut->itcb, itcb, 0x28); ut->tid = ut_next_tid; ut_next_tid += 4; ut->suspended = susp; ut->nth = calloc(1, sizeof(struct nthread));
    if (getenv("NT_UTLOG")) fprintf(stderr, "[utlog] tid %u itcb %#llx %#llx %#llx %#llx %#llx rip=%#llx rcx=%#llx rsp=%#llx susp=%d\n", ut->tid, *(unsigned long long *)itcb, *(unsigned long long *)(itcb + 8), *(unsigned long long *)(itcb + 0x10), *(unsigned long long *)(itcb + 0x18), *(unsigned long long *)(itcb + 0x20), *(unsigned long long *)(ctx + 0xf8), *(unsigned long long *)(ctx + 0x80), *(unsigned long long *)(ctx + 0x98), susp);
    /* the TEB is created here, not in the new thread: kernel32's CreateRemoteThread reads TebBaseAddress right away and stores the activation-context stack pointer into it */
    u8 *tb; if (wow64) tb = wow_low(0x4000); else if ((tb = ntk_teb_alloc())) ; else { tb = mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); resv_add((u64)tb, 0x4000); } ut->teb = tb; resv_own((u64)tb, ut->tid);
    *(u64 *)(tb + 0x30) = (u64)tb; *(u64 *)(tb + 0x60) = (u64)peb; *(u64 *)(tb + 0x40) = NTID(getpid()); *(u64 *)(tb + 0x48) = ut->tid;
    *(u64 *)(tb + 0x08) = *(u64 *)(ut->itcb + 0x10); *(u64 *)(tb + 0x10) = *(u64 *)(ut->itcb + (*(u64 *)(ut->itcb + 0x20) ? 0x20 : 0x18));   /* StackLimit = the whole reservation: stacks are mapped readable/writable up front and no guard page ever moves StackLimit down, so the committed limit would make SEH reject every frame once the stack grows past it */ *(u64 *)(tb + 0x1478) = *(u64 *)(ut->itcb + 0x20);
    *(u16 *)(tb + 0x1258) = 0; *(u16 *)(tb + 0x125a) = 522; *(u64 *)(tb + 0x1260) = (u64)(tb + 0x1268);
    if (ut_kstk) { resv_own(ut_kstk, ut->tid); ut_kstk = 0; }
    if (!wow64) stkz_arm(*(u64 *)(tb + 0x10), *(u64 *)(tb + 0x08));   /* ntlayer.c: inaccessible bottom page + STATUS_STACK_OVERFLOW zone */
    ut->et = et_alloc(); *(u64 *)(tb + 0x188) = (u64)ut->et; ntk_et_ident(ut->et, ut->tid);   /* the TEB ClientId, as is: ut ids are already NT ids */
    if (wow64) {   /* TEB32 always; the CPU area (32-bit RtlUserThreadStart(eax = start, ebx = arg)) only for a 32-bit start address (psthread.c:640) */
        u8 *s32 = ut_wow_stk; u64 ssz = ut_wow_ssz;
        if (ut_wow_ctx) { wow_init_teb32(tb, (u8 *)(u64)ut_wow_lo, (u8 *)(u64)ut_wow_hi, (u32)NTID(getpid()), ut->tid); u64 top64 = *(u64 *)(tb + 0x08); wow_init_cpu(tb, &top64, ut_wow_eip, ut_wow_eax, ut_wow_ebx, ut_wow_esp); *(u64 *)(tb + 0x08) = top64; ut_wow_ctx = 0; }
        else { if (!s32) { ssz = 0x10000; s32 = wow_low(ssz); }
        resv_own((u64)s32, ut->tid);
        wow_init_teb32(tb, s32, s32 + ssz, (u32)NTID(getpid()), ut->tid); }
        if (ut_wow_stk) { u64 top64 = *(u64 *)(tb + 0x08); wow_init_cpu(tb, &top64, (u32)(u64)find_export(ntdll32_img, "RtlUserThreadStart"), ut_wow_start, ut_wow_arg, (u32)(u64)(s32 + ssz - 12)); *(u64 *)(tb + 0x08) = top64; }
        ut_wow_stk = NULL; }
    ut->nth->sel = BLOCK; snprintf(ut->nth->name, sizeof ut->nth->name, "user"); ut_ix_add(ut); uthreads[nuthreads] = ut; __atomic_store_n(&nuthreads, nuthreads + 1, __ATOMIC_RELEASE);   /* read without the baton (ut_fast) */ ut_alive++; ntk_nthreads++;
    ut_spin_monitor_start();
    struct ut_start *s = malloc(sizeof *s); s->ut = ut; s->nth = ut->nth;
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 1 << 20);
    if (pthread_create(&ut->nth->th, &at, ut_tramp, s)) { ut_alive--; ntk_nthreads--; free(s); return ST_NO_MEMORY; }
    pthread_detach(ut->nth->th);
    int hi = h_alloc(H_THREAD); htab[hi].attrs = 0x55544852; htab[hi].base = (u8 *)ut; htab[hi].ctl = -1; htab[hi].fd = -1; *phandle = I2H(hi); if (cid) { cid[0] = NTID(getpid()); cid[1] = ut->tid; }
    if (trace) fprintf(stderr, "[ut] created thread %u suspended=%d\n", ut->tid, susp);
    if (ut_aw_log()) { u64 o1, o2; const char *m1 = mod_for(*(u64 *)(ut->ctx + 0x80), &o1), *m2 = mod_for(*(u64 *)(ut->ctx + 0x88), &o2);
        fprintf(stderr, "[thr] %.3f %u creates %u start=%s+%#llx arg=%s+%#llx susp=%d\n", ntk_now100() / 1e7, ut_cur_tid(), ut->tid, m1, (unsigned long long)o1, m2, (unsigned long long)o2, susp); }
    return ST_OK;
}
/* ---- blocking waits ---- */
/* waitable timers: H_OTHER "timer" whose base is a struct ktmr shared by duplicates. Due times are kept on the monotonic clock (ntk_now100);
   an absolute DueTime is converted from system time. Timer APC routines are not delivered. */
struct ktmr { int sync, signaled, armed; i64 due, period; char name[128]; };   /* name: named timers within this process resolve to one ktmr */
static struct ktmr *ktmr_of(struct handle *h) { return h && h->type == H_OTHER && !strcmp(h->path, "timer") ? (struct ktmr *)h->base : NULL; }
static struct ktmr *ktmr_by_name(const char *nm)
{
    for (int i = 1; i < MAXH; i++) { struct ktmr *t = ktmr_of(&htab[i]); if (t && !strcmp(t->name, nm)) return t; }
    return NULL;
}
static int ktmr_poll(struct ktmr *t)
{
    /* periodic catch-up in one step: stepping period by period (a clock read each) from a due time far in the past (absolute DueTime 0 or
       any past FILETIME lands ~4e17 behind the monotonic clock) kept a Battle.net thread in this loop, baton held, for the whole startup */
    i64 now; if (t->armed && (now = ntk_now100()) >= t->due) { t->signaled = 1; if (t->period) t->due += ((now - t->due) / t->period + 1) * t->period; else t->armed = 0; }
    return t->signaled;
}
/* mutants (struct mstate in ntlayer.c) */
static int mut_owner_dead(u64 o)
{
    pid_t pid = (pid_t)(o >> 32);
    if (pid == getpid()) { struct uthread *u = ut_by_tid((u32)o); return u && u->exited; }
    if (kill(pid, 0) < 0 && errno == ESRCH) return 1;
    char p[64], b[512]; snprintf(p, sizeof p, "/proc/%d/stat", pid); int fd = open(p, O_RDONLY); if (fd < 0) return 1;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return 1; b[n] = 0; char *q = strrchr(b, ')');
    return q && q[1] == ' ' && (q[2] == 'Z' || q[2] == 'X');
}
/* dry: 1 if the caller could acquire now, 2 if that acquisition would be abandoned, 0 if owned by a live thread. !dry: acquire (0 = lost a race) */
static int mut_acquire(struct handle *h, int dry)
{
    struct mstate *m = h->ms; if (!m) return 1;
    u64 me = mut_me();
    for (;;) {
        u64 o = __atomic_load_n(&m->owner, __ATOMIC_ACQUIRE);
        if (o == me) { if (!dry) m->count++; return 1; }
        int ab = o ? mut_owner_dead(o) : 0; if (o && !ab) return 0;
        if (dry) return ab ? 2 : 1;
        if (!__atomic_compare_exchange_n(&m->owner, &o, me, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { if (dry) return 0; continue; }
        if (ab && trace) fprintf(stderr, "   mutant %s: owner %llx gone, acquired abandoned\n", h->path, (unsigned long long)o);
        m->count = 1; return ab ? 2 : 1;
    }
}
static NTSTATUS mut_release(struct handle *h, u32 *prev)
{
    struct mstate *m = h->ms; if (!m) return ST_INVALID_HANDLE;
    if (__atomic_load_n(&m->owner, __ATOMIC_ACQUIRE) != mut_me()) return (NTSTATUS)0xC0000046; /* STATUS_MUTANT_NOT_OWNED */
    if (prev) *prev = (u32)(1 - m->count);
    if (--m->count <= 0) { m->count = 0; __atomic_store_n(&m->owner, 0, __ATOMIC_RELEASE); ntk_kick(m); }
    return ST_OK;
}
/* NT timeouts: NULL = infinite, < 0 = relative 100ns, > 0 = absolute system time (FILETIME). Returns 1 and the monotonic deadline when the wait is
   bounded; an absolute time more than ~1000 years out (Wine-derived ntdll's threadpool waitqueue passes TIMEOUT_INFINITE = 0x7fffffffffffffff) is
   unbounded. Treating every absolute time as "already due" turned that waitqueue thread into a busy loop (dup 7 handles, wait, close, repeat). */
static int tmo_deadline(i64p tmo, i64 *deadline)
{
    *deadline = 0; if (!tmo) return 0;
    i64 now = ntk_now100(); if (*tmo <= 0) { *deadline = now + (-*tmo); return 1; }
    i64 delta = *tmo - (i64)filetime_now(); if (delta > (i64)315360000000000000LL) return 0;
    *deadline = now + (delta > 0 ? delta : 0); return 1;
}
static int pio_file_busy(struct handle *h);
static int ut_obj_signaled(struct handle *h, i64p tmo)
{
    { struct ktmr *t = ktmr_of(h); if (t) return ktmr_poll(t); }
    if (h->type == H_MUTANT) return mut_acquire(h, 1) != 0;
    if (h->type == H_SEMA) return h->ss && h->ss->count > 0;
    if (h->type == H_THREAD) { struct uthread *u = ut_of_handle(h); return u ? u->exited : 1; }
    if (h->type == H_EVENT) return *ev_sig(h);
    if (h->type == H_PROCESS && h != &htab[MAXH-1]) { i64 z = 0; return ctl_fd_parent_wait(h, &z); }
    if (h->type == H_FILE) return !pio_file_busy(h);
    return 1;
}
/* returns 0 if a mutant or semaphore was taken since ut_obj_signaled saw it free, 2 if the mutant was acquired abandoned, else 1 */
static int ut_obj_consume(struct handle *h)
{
    if (h->type == H_MUTANT) return mut_acquire(h, 0);
    if (h->type == H_SEMA) return sem_take(h->ss);
    if (h->type == H_EVENT && h->attrs == 1) *ev_sig(h) = 0;
    else { struct ktmr *t = ktmr_of(h); if (t && t->sync) t->signaled = 0; }
    return 1;
}
static void pio_poll(void);
static int afd_pending(void);
static NTSTATUS ut_wait(u32 cnt, u64 *hs, int any, i64p tmo)
{
    i64 deadline; int timed = tmo_deadline(tmo, &deadline);
    unsigned spin = 0; i64 bo = 0; i64 lw0 = ntk_now100(), lwn = lw0 + 50000000;   /* lw*: log a wait that has lasted >5 s (then every 30 s) */
    for (;;) {
        i64 now = ntk_now100();
        if (now >= lwn) { lwn = now + 300000000; fprintf(stderr, "[longwait] pid=%d tid=%u waited=%llds cnt=%u any=%d tmo=%lld hs:", (int)getpid(), ut_cur_tid(), (long long)((ntk_now100() - lw0) / 10000000), cnt, any, tmo ? (long long)*tmo : 0LL);
            for (u32 k = 0; k < cnt && k < 8; k++) { struct handle *h = h_get(hs[k]); fprintf(stderr, " %#llx:%s", (unsigned long long)hs[k], h ? "" : "INVALID"); if (h) fprintf(stderr, "type=%d sig=%d path=%.60s", (int)h->type, (int)h->signaled, h->path); } fputc('\n', stderr); }
        aud_poll(); pio_poll();
        int nsig = 0, first = -1;
        for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if (!h) { if (getenv("NT_WAITTRACE")) fprintf(stderr, "[wt] tid=%u INVALID %#llx\n", ut_cur_tid(), (unsigned long long)hs[k]); return ST_INVALID_HANDLE; } if (ut_obj_signaled(h, tmo)) { nsig++; if (first < 0) first = (int)k; } }
        if ((any && nsig) || (!any && nsig == (int)cnt)) {
            /* a lost mutant or semaphore race (another process acquired it in between) retries; for wait-all the objects already consumed stay consumed */
            int lost = 0, ab = -1;
            for (u32 k = 0; k < cnt; k++) if (!any || (int)k == first) { int r = ut_obj_consume(h_get(hs[k])); if (!r) lost = 1; else if (r == 2 && ab < 0) ab = (int)k; }
            if (!lost) { NTSTATUS rs = ab >= 0 ? (NTSTATUS)(0x80 + ab) : any ? (NTSTATUS)first : 0; static int wt = -1, wn; if (wt < 0) wt = getenv("NT_WAITTRACE") != NULL;
                if (wt && wn++ < 200000) { fprintf(stderr, "[wt] tid=%u ->%#x", ut_cur_tid(), rs); for (u32 k = 0; k < cnt && k < 8; k++) { struct handle *h = h_get(hs[k]); fprintf(stderr, " %#llx:%d/%x%s%s", (unsigned long long)hs[k], h ? h->type : -1, h ? h->attrs : 0, h && h->path[0] ? ":" : "", h ? h->path : ""); } fputc('\n', stderr); }
                return rs; } }
        if (apc_alertable && apc_pending(ut_cur_tid())) return (NTSTATUS)0xC0;   /* STATUS_USER_APC: sigsys_handler delivers it */
        if ((tmo && *tmo == 0) || (timed && ntk_now100() >= deadline)) { if (getenv("NT_WAITTRACE")) fprintf(stderr, "[wt] tid=%u TIMEOUT %#llx tmo=%lld\n", ut_cur_tid(), (unsigned long long)hs[0], (long long)*tmo); return (NTSTATUS)0x102; }
        if (++spin == 3000 && getenv("NT_WAITDBG")) { fprintf(stderr, "[wait] tid=%u cnt=%u any=%d tmo=%lld hs:", ut_cur_tid(), cnt, any, tmo ? (long long)*tmo : 0LL); for (u32 k = 0; k < cnt; k++) fprintf(stderr, " %#llx", (unsigned long long)hs[k]); fputc('\n', stderr); }
        /* register the signal words of what we wait on and sleep; objects another process can signal get a short cap */
        ntk_watch_reset(); i64 cap = 0, dl = timed ? deadline : 0; int dtimed = timed; if (apc_alertable) ntk_watch(&apc_kick_word);
        for (u32 k = 0; k < cnt; k++) { struct handle *h = h_get(hs[k]); if (!h) continue;
            struct ktmr *t = ktmr_of(h); if (t) { if (t->armed && (!dtimed || t->due < dl)) { dl = t->due; dtimed = 1; } ntk_watch(t); continue; }
            if (h->type == H_MUTANT) { ntk_watch(h->ms); cap = 2000; continue; }
            if (h->type == H_SEMA) { if (h->ss) ntk_watch(&h->ss->count); if (h->fd >= 0) cap = 2000; continue; }
            if (h->type == H_THREAD) { struct uthread *u = ut_of_handle(h); if (u) ntk_watch(u); continue; }
            if (h->type == H_EVENT) { ntk_watch(ev_sig(h)); if (h->base && h->fd >= 0) cap = 2000; continue; }
            if (h->type == H_PROCESS && h->ctl >= 0) { ntk_watch_fd(h->ctl); continue; }
            cap = 2000; }
        ut_sleep_bo(&bo, dtimed, dl, cap);
    }
}
/* ---- baton-free synchronisation (the hottest services: they run from sigsys_handler before the baton, see ut_fast) ----
   Every uthread has one futex word fw. Whatever should wake a thread (an alert, a keyed-event partner, NtTerminateThread) changes the state first,
   then bumps fw and FUTEX_WAKEs it (ut_poke). A waiter reads fw, checks its condition, and sleeps only while fw still holds what it read. Holding the
   baton (NT_SERIAL=1, nested entries) the same code sleeps in ut_sleep_bo_nx watching &fw instead, and a baton-holding poke also ntk_kicks &fw;
   a poke without the baton cannot kick, so such a sleeper sees it at its next backoff step (<= NT_WAITCAP). */
static void ut_poke(struct uthread *u)
{
    if (ws_on()) u->waker = ws_tid();
    /* FUTEX_WAKE only when the thread is in (or entering) the futex wait: a spinning or running target sees the bumped fw by itself, and the wake was
       a host syscall for nothing (Wine wakes only a sleeper too). Dekker on fw / fw_sl, both seq_cst: a waiter that counts itself in after our bump
       hands FUTEX_WAIT a stale seq and returns at once; one counted in before it is seen here. */
    __atomic_add_fetch(&u->fw, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&u->fw_sl, __ATOMIC_SEQ_CST)) syscall(SYS_futex, &u->fw, FUTEX_WAKE_PRIVATE, 0x7fffffff, NULL, NULL, 0);
    if (ntk_held) ntk_kick((const void *)&u->fw);
}
/* a pending NtTerminateThread of this (non-main) thread: exit now (takes the baton for ut_exit) */
static void ut_kill_check(struct uthread *u) { if (u->kill_req && !u->is_main && !u->exiting) { if (!ntk_held) nt_baton_enter(); ut_exit(0xC000013A); } }
/* NtTerminateProcess(NULL, status): RtlExitUserProcess calls it before LdrShutdownProcess so that DLL_PROCESS_DETACH runs with every other thread
   gone (a DLL joining its workers there returns at once on Windows). Kill requests go to all other non-main uthreads (they die at their next
   syscall, wait wake-up or preemption tick); then wait, baton dropped, up to 500 ms for them to exit. NT_EXITKEEP=1: old no-op. */
/* NT_VMSTK=1 (debug): log an NtFreeVirtualMemory whose range covers another live thread's stack [DeallocationStack, StackBase), with the
   caller's module chain: that thread's next stack access kills the whole process (Teams' WebView2 renderer died so, reported as c0000005). */
static void vmstk_check(u64 base, u64 size, u32 type, u64 rsp)
{
    u64 b = base & ~0xfffull, e = size ? (base + size + 0xfff) & ~0xfffull : b + 0x1000; u32 me = ut_cur_tid(); int n = __atomic_load_n(&nuthreads, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) { struct uthread *u = uthreads[i]; if (!u || u->tid == me || u->exited || !u->teb) continue;
        u64 sb = *(u64 *)(u->teb + 0x08), sd = *(u64 *)(u->teb + 0x1478); if (!sd) sd = *(u64 *)(u->teb + 0x10);
        if (!(b < sb && e > sd)) continue;
        fprintf(stderr, "[vmstk pid=%d] NtFreeVirtualMemory(%#llx,%#llx,type=%#x) by tid %u covers live thread %u stack %#llx..%#llx\n", (int)getpid(),
            (unsigned long long)base, (unsigned long long)size, type, me, u->tid, (unsigned long long)sd, (unsigned long long)sb);
        u64 *sp = (u64 *)rsp; int hits = 0;
        for (int k = 0; k < 2048 && hits < 24 && mem_readable(sp + k, 8); k++) { u64 off; const char *m = mod_for(sp[k], &off); if (strcmp(m, "?")) { fprintf(stderr, "   [rsp+%#x] %s+%#llx\n", k * 8, m, (unsigned long long)off); hits++; } } }
}
static void ut_terminate_others(u32 status)
{
    if (getenv("NT_EXITKEEP")) return;
    u32 me = ut_cur_tid(); int n = __atomic_load_n(&nuthreads, __ATOMIC_ACQUIRE), k = 0;
    for (int i = 0; i < n; i++) { struct uthread *u = uthreads[i]; if (u->tid == me || u->is_main || u->exited) continue;
        u->status = status; u->kill_req = 1; u->suspended = 0; ntk_kick((const void *)&u->kill_req); ut_poke(u); k++; }
    if (!k) return;
    i64 t0 = ntk_now100(), dl = t0 + 5000000, bo = 0; int left;
    for (;;) { left = 0; for (int i = 0; i < n; i++) { struct uthread *u = uthreads[i]; if (u->tid != me && !u->is_main && !u->exited) left++; }
        if (!left || ntk_now100() >= dl) break; ut_sleep_bo_nx(&bo, 1, dl, 2000); }
#ifdef NT_VKD
    /* ntdll then waits for every other thread to be gone (RtlExitUserProcess walks them with NtGetNextThread). One inside a direct driver call
       cannot leave until the call returns, which may be never; Windows would end it there. It will not run the program's code again (the gate
       ends it on the way out, vkd_leave), so it counts as exited now. */
    /* kill_req is set; the barrier orders it against each thread's own unfenced drv stores: one seen inside here will see kill_req on its way out */
    if (left) { if (ut_susp_mb) syscall(SYS_membarrier, 1 << 3 /* PRIVATE_EXPEDITED */, 0, 0);
        pthread_mutex_lock(&vkd_exit_lk);
        for (int i = 0; i < n; i++) { struct uthread *u = uthreads[i]; if (u->tid == me || u->is_main || u->exited) continue;
            if (!__atomic_load_n(&u->drv, __ATOMIC_SEQ_CST) || u->drv_counted) continue;   /* not (or no longer) in the driver */
            u->drv_counted = 1; u->exited = 1; ut_alive--; left--; }
        pthread_mutex_unlock(&vkd_exit_lk);
        ntk_kick_all(); }
#endif
    if (trace || getenv("NT_EXITTRACE")) fprintf(stderr, "[exit] NtTerminateProcess(NULL): killed %d threads, %d still alive after %.1f ms\n", k, left, (ntk_now100() - t0) / 1e4);
}
/* sleep while fw == seq, at most until the deadline */
static void ut_fw_wait(struct uthread *u, int seq, int timed, i64 deadline, i64 *bo)
{
    if (ntk_held) { if (!ut_multi()) { usleep(1000); return; } ntk_watch_reset(); ntk_watch((const void *)&u->fw); ut_sleep_bo_nx(bo, timed, deadline, 0); return; }
    /* spin briefly first (NT_FWSPIN=us, default 5; NT_FWSPIN=0 = off): a pairing release / alert that lands within the window skips the futex sleep and
       its wake-up latency. Only with more than one CPU. NT_FWADAPT=1, adaptive (off by default): a thread whose spins keep missing (a job system's idle
       workers, which wait far longer than the window) stops spinning after UT_SP_OFF misses in a row, and tries one spin every 16th wait; a hit takes
       4 misses off, so a thread keeps spinning while more than about one spin in five pays off. Wine does not spin here at all.
       Off by default because WoW lost frames with it (2026-12-18 Trade District, same session: 57.6 fps adaptive, 61.9 always-spin; Proton 69.9):
       the threads its main thread waits on slept more often, and the main thread waited about 1 ms longer per frame.
       NT_FWSTAT=1: every 2^18 spins, print how many hit and how many waits skipped the spin. */
    static int spin = -1, adapt = 1, stat = 0;
    if (spin < 0) { const char *e = getenv("NT_FWSPIN"), *a = getenv("NT_FWADAPT"), *st = getenv("NT_FWSTAT");
        adapt = a && atoi(a); stat = st && atoi(st); spin = sysconf(_SC_NPROCESSORS_ONLN) > 1 ? (e ? atoi(e) : 5) * 10 : 0; }
    enum { UT_SP_OFF = 8, UT_SP_MAX = UT_SP_OFF + 3 };
    if (spin) {
        static u64 n_spin, n_hit, n_skip;
        if (adapt && u->sp_bad >= UT_SP_OFF && ++u->sp_probe < 16) { if (stat) __atomic_fetch_add(&n_skip, 1, __ATOMIC_RELAXED); goto sleep; }
        u->sp_probe = 0;
        int hit = 0; i64 t0 = ntk_now100();
        for (;;) { for (int i = 0; i < 32; i++) { if (__atomic_load_n(&u->fw, __ATOMIC_ACQUIRE) != seq) { hit = 1; goto spun; } __builtin_ia32_pause(); }
            i64 t = ntk_now100(); if (t - t0 >= spin || (timed && t >= deadline)) break; }
    spun:
        if (stat && hit) { static u64 hist[12]; i64 dt = ntk_now100() - t0; __atomic_fetch_add(&hist[dt / 5 < 11 ? dt / 5 : 11], 1, __ATOMIC_RELAXED);   /* 0.5 us bins */
            if (!(n_spin & ((1 << 18) - 1)) && n_spin) { char ln[256]; int o = snprintf(ln, sizeof ln, "[fwspin] hits by time to the wake (0.5 us bins):");
                for (int k = 0; k < 12; k++) o += snprintf(ln + o, sizeof ln - o, " %llu", (unsigned long long)hist[k]); fprintf(stderr, "%s\n", ln); } }
        u->sp_bad = hit ? (u->sp_bad > 4 ? u->sp_bad - 4 : 0) : (u->sp_bad < UT_SP_MAX ? u->sp_bad + 1 : UT_SP_MAX);
        if (stat) { __atomic_fetch_add(&n_hit, hit, __ATOMIC_RELAXED);
            if (!(__atomic_add_fetch(&n_spin, 1, __ATOMIC_RELAXED) & ((1 << 18) - 1)))
                fprintf(stderr, "[fwspin] %llu spins, %.1f%% hit; %llu waits skipped the spin\n", (unsigned long long)n_spin, 100.0 * n_hit / n_spin, (unsigned long long)n_skip); }
        if (hit) return;
    }
sleep:;
    struct timespec ts, *tp = NULL;
    if (timed) { i64 left = deadline - ntk_now100(); if (left <= 0) return; ts.tv_sec = left / 10000000; ts.tv_nsec = (left % 10000000) * 100; tp = &ts; }
    __atomic_add_fetch(&u->fw_sl, 1, __ATOMIC_SEQ_CST); syscall(SYS_futex, &u->fw, FUTEX_WAIT_PRIVATE, seq, tp, NULL, 0); __atomic_sub_fetch(&u->fw_sl, 1, __ATOMIC_RELAXED);
}
/* NtWaitForAlertByThreadId: the alert is a sticky per-thread bit, consumed by the wait that sees it (KeWaitForAlertByThreadId, LiberNT ntos/ke/waitobj.c) */
/* [alertwait]: an alert wait (RtlWaitOnAddress, so also WaitOnAddress, the threadpool's worker start, ...) still unanswered after UT_AW_REPORT
   is reported once, with what this thread has been alerted with so far and the module addresses on its guest stack; and again when it ends.
   A wait that was alerted (al_n grew, al_from = the waker) but never returned would be an ntlayer lost wake; one that never got the alert
   points at the guest side (the waker never ran, or alerted another tid). NT_AWLOG=0: off. */
#define UT_AW_REPORT (15 * 10000000LL)
static int ut_aw_log(void) { static int on = -1; if (on < 0) { const char *e = getenv("NT_AWLOG"); on = !e || atoi(e); } return on; }
static void ut_aw_report(struct uthread *u, i64 now, int timed, i64 deadline)
{
    static int reports; if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) >= 200) return;
    char b[2048]; int n = 0; i64 at = __atomic_load_n(&u->al_t, __ATOMIC_RELAXED);
    n += snprintf(b + n, sizeof b - n, "[alertwait] tid %u host=%d%s no alert after %.1fs (%s%.1fs) alert=%d fw=%d susp=%d; %u alerts so far, last from %u %.1fs ago; stack:",
        u->tid, u->nth ? (int)u->nth->tid : 0, u->is_main ? " (main)" : "", (now - u->aw_t0) / 1e7, timed ? "timeout in " : "untimed", timed ? (deadline - now) / 1e7 : 0.0,
        u->alert, u->fw, u->suspended, u->al_n, u->al_from, at ? (now - at) / 1e7 : -1.0);
    greg_t *r = u->regs; u64 *sp = r ? (u64 *)r[REG_RSP] : NULL;
    for (int k = 0, hits = 0; sp && k < 1024 && hits < 16 && n < (int)sizeof b - 80; k++) { u64 v, off; struct iovec li = { &v, 8 }, ri = { &sp[k], 8 };
        if (syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) != 8) break;
        const char *m = mod_for(v, &off); if (strcmp(m, "?")) { n += snprintf(b + n, sizeof b - n, " %s+%#llx", m, (unsigned long long)off); hits++; } }
    n += snprintf(b + n, sizeof b - n, "\n"); write(2, b, n < (int)sizeof b ? n : (int)sizeof b - 1);
}
static NTSTATUS ut_wait_alert(struct uthread *u, i64p tmo)
{
    i64 deadline; int timed = tmo_deadline(tmo, &deadline);
    i64 t0 = ntk_now100(), rep = (!timed || deadline - t0 > UT_AW_REPORT) && ut_aw_log() ? t0 + UT_AW_REPORT : 0; int reported = 0; NTSTATUS st;
    __atomic_store_n(&u->aw_t0, t0, __ATOMIC_RELAXED);
    for (i64 bo = 0;;) {
        int seq = __atomic_load_n(&u->fw, __ATOMIC_SEQ_CST);
        if (__atomic_exchange_n(&u->alert, 0, __ATOMIC_SEQ_CST)) { st = ST_OK; break; }
        ut_kill_check(u);
        if (tmo && *tmo == 0) { st = (NTSTATUS)0x102; break; }
        if (timed && ntk_now100() >= deadline) { st = (NTSTATUS)0x102; break; }
        if (!ut_multi() && !timed) { st = (NTSTATUS)0x102; break; }        /* nothing could ever alert us */
        if (rep && !reported) { i64 now = ntk_now100(); if (now >= rep) { ut_aw_report(u, now, timed, deadline); reported = 1; }
            else { ut_fw_wait(u, seq, 1, timed && deadline < rep ? deadline : rep, &bo); continue; } }
        ut_fw_wait(u, seq, timed, deadline, &bo);
    }
    __atomic_store_n(&u->aw_t0, 0, __ATOMIC_RELAXED);
    if (reported) { char b[200]; int n = snprintf(b, sizeof b, "[alertwait] tid %u ends after %.1fs: %s (last alert from %u)\n", u->tid, (ntk_now100() - t0) / 1e7, st ? "timeout" : "alerted", u->al_from); write(2, b, n); }
    return st;
}
static NTSTATUS ut_alert_tid(u32 tid)
{
    struct uthread *u = ut_by_tid(tid);
    if (!u) { static int nl; if (ut_aw_log() && nl++ < 50) fprintf(stderr, "[alert] tid %u alerts unknown tid %u\n", ut_cur_tid(), tid); return (NTSTATUS)0xC000000B; }
    __atomic_store_n(&u->al_from, ut_cur_tid(), __ATOMIC_RELAXED); __atomic_store_n(&u->al_t, ntk_now100(), __ATOMIC_RELAXED); __atomic_add_fetch(&u->al_n, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&u->alert, 1, __ATOMIC_SEQ_CST); ut_poke(u); return ST_OK;
}
/* keyed events (critical sections / SRW locks under contention): not one event but a meeting place. A thread arrives naming a key and leaves as soon as
   a thread arrives from the other side naming the same key; Wait blocks until a Release pairs with it and Release blocks until a waiter is there.
   Lifted from LiberNT ntos/ex/exevent.c (ExpMeetOnKeyedEvent): hashed buckets, each with a lock and FIFO lists of waiter and releaser blocks that live
   on the arriving thread's stack. The handle is not looked at (keys are process-wide addresses, as before). */
#define KEV_NB 256
struct kwb { struct kwb *next; u64 key; struct uthread *u; volatile int done; };
static struct { pthread_mutex_t m; struct kwb *l[2]; } kev_b[KEV_NB];   /* l[0] waiters, l[1] releasers; zero = PTHREAD_MUTEX_INITIALIZER */
static int kwb_unlink(struct kwb **pp, struct kwb *w) { for (; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = w->next; return 1; } return 0; }
static NTSTATUS ut_kev_meet(struct uthread *u, u64 key, int rel, i64p tmo)
{
    i64 deadline; int timed = tmo_deadline(tmo, &deadline);
    unsigned b = (unsigned)((key >> 1) % KEV_NB);
    pthread_mutex_lock(&kev_b[b].m);
    for (struct kwb **pp = &kev_b[b].l[!rel]; *pp; pp = &(*pp)->next)
        if ((*pp)->key == key) {   /* the partner's block is on its stack: read what we need before marking it done */
            struct kwb *p = *pp; struct uthread *pu = p->u; *pp = p->next; __atomic_store_n(&p->done, 1, __ATOMIC_SEQ_CST);
            pthread_mutex_unlock(&kev_b[b].m); ut_poke(pu); return ST_OK; }
    if ((tmo && *tmo == 0) || (!ut_multi() && !timed)) { pthread_mutex_unlock(&kev_b[b].m); return (NTSTATUS)0x102; }   /* nobody could ever pair with us */
    struct kwb me = { NULL, key, u, 0 }, **tail = &kev_b[b].l[rel]; while (*tail) tail = &(*tail)->next; *tail = &me;
    u->kev_rel = rel; u->kev_key = key;
    pthread_mutex_unlock(&kev_b[b].m);
    for (i64 bo = 0;;) {
        int seq = __atomic_load_n(&u->fw, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&me.done, __ATOMIC_SEQ_CST)) { u->kev_key = 0; return ST_OK; }
        int killed = u->kill_req && !u->is_main;
        if (killed || (timed && ntk_now100() >= deadline)) {
            /* the wait ends on its own terms; the partner may have taken the block meanwhile (it marks it done under the lock) */
            pthread_mutex_lock(&kev_b[b].m); int listed = kwb_unlink(&kev_b[b].l[rel], &me); pthread_mutex_unlock(&kev_b[b].m); u->kev_key = 0;
            if (!listed) return ST_OK;
            ut_kill_check(u); return (NTSTATUS)0x102; }
        ut_fw_wait(u, seq, timed, deadline, &bo);
    }
}
/* dump: what a keyed-event waiter waits on. ntdll's critical sections meet on &cs->LockSemaphore (cs+0x18), older ones on cs itself: show both readings
   (LockCount, RecursionCount, OwningThread) and the owner's own state, so a deadlock shows as a cycle and a lost release as an owner that is gone or free */
static int ut_peek(u64 a, void *d, int n) { struct iovec li = { d, n }, ri = { (void *)a, n }; return syscall(SYS_process_vm_readv, getpid(), &li, 1, &ri, 1, 0) == n; }
static void ut_dump_kev(struct uthread *u, char *b, int bs)
{
    u64 key = u->kev_key; int n = snprintf(b, bs, "   kev: %s key=%#llx\n", u->kev_rel ? "RELEASING" : "waiting", (unsigned long long)key); write(2, b, n);
    for (int v = 0; v < 2; v++) { u64 cs = v ? key : key - 0x18; u8 c[0x28];
        if (!ut_peek(cs, c, sizeof c)) continue;
        i32 lc = *(i32 *)(c + 8), rc = *(i32 *)(c + 0xc); u64 ow = *(u64 *)(c + 0x10), sem = *(u64 *)(c + 0x18);
        n = snprintf(b, bs, "   kev: as cs@%#llx lock=%d rec=%d owner=%#llx sem=%#llx", (unsigned long long)cs, lc, rc, (unsigned long long)ow, (unsigned long long)sem); write(2, b, n);
        struct uthread *o = NULL; for (int i = 0; i < nuthreads; i++) if (ow && uthreads[i]->tid == (u32)ow) o = uthreads[i];
        if (o) { u64 off; const char *m = o->regs ? mod_for(o->regs[REG_RIP], &off) : "noregs";
            n = snprintf(b, bs, " -> owner %s%s kevkey=%#llx rip=%s+%#llx", o->exited ? "EXITED " : "", o->kev_key ? (o->kev_rel ? "releasing" : "kev-waiting") : "", (unsigned long long)o->kev_key, m, o->regs ? (unsigned long long)off : 0ull); write(2, b, n); }
        else if (ow) write(2, " -> owner not an NT thread here", 31);
        write(2, "\n", 1); }
}
static void ut_dump_wh(u64 hv, char *b, int bs)
{
    int n; u32 hi = (u32)(hv >> 2);
    if ((i64)hv < 0 || hi >= MAXH) { n = snprintf(b, bs, "   wh %#llx: pseudo/out of range\n", (unsigned long long)hv); write(2, b, n); return; }
    struct handle *h = &htab[hi]; struct uthread *t = ut_of_handle(h);
    n = snprintf(b, bs, "   wh %#llx: type=%d sig=%d ms=%p pid=%d exited=%d path=%.80s", (unsigned long long)hv, h->type, h->signaled, (void *)h->ms, h->pid, h->exited, h->path); write(2, b, n);
    { struct ktmr *k = ktmr_of(h); if (k) { n = snprintf(b, bs, " ktmr sync=%d signaled=%d armed=%d due_in=%lldms period=%lldms name=%.60s", k->sync, k->signaled, k->armed, k->armed ? (long long)((k->due - ntk_now100()) / 10000) : 0LL, (long long)(k->period / 10000), k->name); write(2, b, n); } }
    if (t) { u64 off; const char *m = t->regs ? mod_for(t->regs[REG_RIP], &off) : "noregs"; u32 tid2 = t->regs ? (u32)t->regs[REG_RAX] : 0;
        n = snprintf(b, bs, " -> thread %u %s sys=%s kev=%#llx rip=%s+%#llx", t->tid, t->exited ? "EXITED" : "live", t->regs && tid2 < 8192 && sysnames[tid2] ? sysnames[tid2] : "?", (unsigned long long)t->kev_key, m, t->regs ? (unsigned long long)off : 0ull); write(2, b, n); }
    write(2, "\n", 1);
}
static void ut_dump_kevq(char *b, int bs)
{
    for (int i = 0; i < KEV_NB; i++) for (int r = 0; r < 2; r++) for (struct kwb *p = kev_b[i].l[r]; p; p = p->next) {   /* unlocked: a dump of a hung process */
        int n = snprintf(b, bs, "[DUMP] kevq bucket %d %s key=%#llx tid %u\n", i, r ? "releaser" : "waiter", (unsigned long long)p->key, p->u ? p->u->tid : 0); write(2, b, n); }
}
/* NtQueryPerformanceCounter: CLOCK_MONOTONIC at 10 MHz (the same clock as ntk_now100 and KeQueryPerformanceCounter) */
static NTSTATUS ut_qpc(u64 *cnt, u64 *freq) { *cnt = qpc_now(); if (freq) *freq = 10000000; return ST_OK; }
/* called first thing in sigsys_handler, without the baton: returns 1 when the syscall was served. Only for registered NT threads in parallel mode,
   not holding the baton; everything else (and the first calls before any uthread exists) takes the normal path, which runs the same functions. */
static u32 ut_fid[5] = { ~0u, ~0u, ~0u, ~0u, ~0u };
static void ut_fast_init(void)
{
    static const char *nm[5] = { "NtQueryPerformanceCounter", "NtAlertThreadByThreadId", "NtWaitForAlertByThreadId", "NtWaitForKeyedEvent", "NtReleaseKeyedEvent" };
    for (u32 i = 0; i < 0x1000; i++) if (sysnames[i]) for (int k = 0; k < 5; k++) if (!strcmp(sysnames[i], nm[k])) ut_fid[k] = i;
}
static int ut_fast(u32 id, greg_t *r)
{
    static int on = -1; if (on < 0) { on = ntk_par() && !getenv("NT_NOFAST"); if (on) ut_fast_init(); }
    if (!on || ntk_held || !__atomic_load_n(&nuthreads, __ATOMIC_ACQUIRE)) return 0;
    int k = 0; while (k < 5 && ut_fid[k] != id) k++; if (k == 5) return 0;
    static __thread struct uthread *me; if (!me) me = ut_cur(); if (!me) return 0;
    u64 a0 = r[REG_R10], a1 = r[REG_RDX], a3 = r[REG_R9]; NTSTATUS st;
    ut_kill_check(me);
    switch (k) {
    case 0: st = ut_qpc((u64 *)a0, (u64 *)a1); break;
    case 1: st = ut_alert_tid((u32)a0); break;
    case 2: st = ut_wait_alert(me, (i64p)a1); break;
    default: st = ut_kev_meet(me, a1, k == 4, (i64p)a3); break;
    }
    r[REG_RAX] = (greg_t)(u32)st; return 1;
}
/* I/O completion ports: a FIFO of {Key, ApcContext, Status, Information} packets; only NtSetIoCompletion queues packets (no file I/O is ever completed through a port).
   Firefox's sandbox broker (Chromium BrokerServicesBase::Init) creates one for its job-event thread and refuses to start without it. */
struct iocp { u64 (*q)[4]; int cap, head, n; };
static struct iocp *iocp_of(struct handle *h) { return h && h->type == H_OTHER && !strcmp(h->path, "iocompletion") ? (struct iocp *)h->base : NULL; }
static void iocp_push(struct iocp *p, u64 key, u64 apc, u64 st, u64 info)
{
    if (p->n == p->cap) { int nc = p->cap ? p->cap * 2 : 64; u64 (*nq)[4] = malloc(nc * sizeof *nq); for (int i = 0; i < p->n; i++) memcpy(nq[i], p->q[(p->head + i) % p->cap], sizeof *nq); free(p->q); p->q = nq; p->cap = nc; p->head = 0; }
    u64 *e = p->q[(p->head + p->n) % p->cap]; e[0] = key; e[1] = apc; e[2] = st; e[3] = info; p->n++; ntk_kick(p);
}
/* waits for up to max packets; returns the number removed (0 = timed out) */
static int iocp_pop(struct iocp *p, u64 (*out)[4], int max, i64p tmo)
{
    i64 deadline; int timed = tmo_deadline(tmo, &deadline); i64 bo = 0;
    for (;;) {
        pio_poll();
        if (p->n) { int k = 0; while (p->n && k < max) { memcpy(out[k++], p->q[p->head], sizeof *out); p->head = (p->head + 1) % p->cap; p->n--; } return k; }
        if (tmo && *tmo == 0) return 0;
        if (timed && ntk_now100() >= deadline) return 0;
        if (ut_multi()) { ntk_watch_reset(); ntk_watch(p); ut_sleep_bo(&bo, timed, deadline, 0); } else usleep(1000);
    }
}
static NTSTATUS ut_syscall(const char *name, struct sc *c, int *handled)
{
#define UA(i) (c->a[i])
    *handled = 1;
    if (SCIS(name, "NtQuerySystemInformation") && (u32)UA(0) == 5) {
        /* SystemProcessInformation, this process only: SYSTEM_PROCESS_INFORMATION (0x100) + SYSTEM_THREAD_INFORMATION (0x50) per live thread (x64 SDK layouts).
           The loader's LdrpPropagateTlsToLiveThreads walks it (then NtOpenThread + ThreadBasicInformation) to grow every sibling's TLS vector when a DLL
           with TLS is loaded at run time; without it sibling threads index past their vector (libGLESv2 thread_local destructors on a garbage vtable). */
        u8 *buf = (u8 *)UA(1); u32 len = (u32)UA(2); u32 *ret = (u32 *)UA(3);
        static u32 tids[UT_MAX + 1]; static u64 starts[UT_MAX + 1]; int nt = 0; /* baton-serialised */
        if (!nuthreads) { tids[nt] = (u32)*(u64 *)(teb + 0x48); starts[nt++] = 0; }
        else for (int i = 0; i < nuthreads; i++) if (!uthreads[i]->exited) { tids[nt] = uthreads[i]->tid; starts[nt++] = 0; }
        u8 *pp = *(u8 **)(peb + 0x20); u16 il = pp ? *(u16 *)(pp + 0x60) : 0; u16 *iw = pp ? *(u16 **)(pp + 0x68) : NULL; u16 bo = 0;
        for (u16 k = 0; k < il / 2; k++) if (iw[k] == '\\' || iw[k] == '/') bo = k + 1;
        u32 nlen = iw ? il - bo * 2 : 0, need = 0x100 + 0x50 * nt + nlen + 2; need = (need + 7) & ~7u; u32 self_sz = need;
        /* then one thread-less entry per peer ntlayer process (pid, parent, image basename): toolhelp-based lookups of other NT pids */
        static int ppids[64], pparent[64]; static char pname[64][128]; int np = peer_procs(ppids, 64);
        for (int i = 0; i < np; i++) { char img[600] = ""; pparent[i] = 0; peer_proc_image(ppids[i], img, sizeof img, &pparent[i]); const char *b = img; for (const char *q = img; *q; q++) if (*q == '\\' || *q == '/') b = q + 1;
            snprintf(pname[i], sizeof pname[i], "%s", b); need += (0x100 + strlen(pname[i]) * 2 + 2 + 7) & ~7u;
            if (getenv("NT_PROCLOG")) fprintf(stderr, "[proclist] self=%llu peer %llu (ppid %llu) '%s'\n", (unsigned long long)NTID(getpid()), (unsigned long long)NTID(ppids[i]), (unsigned long long)NTID(pparent[i]), pname[i]); }
        if (ret) *ret = need;
        if (len < need) return ST_INFO_LEN;
        memset(buf, 0, need);
        { u8 *e = buf + self_sz, *prev = buf;
          for (int i = 0; i < np; i++) { u32 l2 = strlen(pname[i]) * 2, esz = (0x100 + l2 + 2 + 7) & ~7u; *(u32 *)prev = (u32)(e - prev); u16 *w = (u16 *)(e + 0x100);
              for (u32 k = 0; k < l2 / 2; k++) w[k] = (u8)pname[i][k]; *(u16 *)(e + 0x38) = l2; *(u16 *)(e + 0x3a) = l2 + 2; *(u64 *)(e + 0x40) = (u64)w;
              *(i32 *)(e + 0x48) = 8; *(u64 *)(e + 0x50) = NTID(ppids[i]); *(u64 *)(e + 0x58) = NTID(pparent[i]); *(u32 *)(e + 0x64) = 1; prev = e; e += esz; } }
        *(u32 *)(buf + 4) = nt; *(u32 *)(buf + 0x14) = nt;
        u8 *nm = buf + 0x100 + 0x50 * nt; if (nlen) memcpy(nm, iw + bo, nlen);
        *(u16 *)(buf + 0x38) = nlen; *(u16 *)(buf + 0x3a) = nlen + 2; *(u64 *)(buf + 0x40) = (u64)nm;
        *(i32 *)(buf + 0x48) = 8; *(u64 *)(buf + 0x50) = NTID(getpid()); *(u64 *)(buf + 0x58) = NTID(getppid()); *(u32 *)(buf + 0x64) = 1;
        for (int i = 0; i < nt; i++) { u8 *t = buf + 0x100 + 0x50 * i; *(u64 *)(t + 0x20) = starts[i]; *(u64 *)(t + 0x28) = NTID(getpid()); *(u64 *)(t + 0x30) = tids[i]; *(i32 *)(t + 0x38) = 8; *(i32 *)(t + 0x3c) = 8; *(u32 *)(t + 0x44) = 5; }
        return ST_OK;
    }
    if (SCIS(name, "NtCreateThread") || SCIS(name, "NtCreateThreadEx")) {
        int ex = SCIS(name, "NtCreateThreadEx"); struct handle *ph = h_get(ex ? UA(3) : UA(3));
        if (!ph || ph != &htab[MAXH-1]) { *handled = 0; return 0; }          /* another process: the old child-process path */
        u8 ctx[0x4d0], itcb[0x28]; memset(ctx, 0, sizeof ctx); memset(itcb, 0, sizeof itcb); u64 *cid = NULL; int susp;
        if (!ex) { cid = (u64 *)UA(4); memcpy(ctx, (void *)UA(5), 0x4d0); memcpy(itcb, (void *)UA(6), 0x28); susp = (int)(UA(7) & 0xff);
            if (wow64 && *(u16 *)(ctx + 0x38) == 0x23 && *(u64 *)(ctx + 0xf8) <= 0xffffffffull && *(u64 *)(ctx + 0x98) <= 0xffffffffull) {
                /* the 32-bit state on the caller's 32-bit stack; the native side gets its own 64-bit stack starting at 64-bit RtlUserThreadStart (LdrInitializeThunk -> Wow64LdrpInitialize takes over) */
                ut_wow_ctx = 1; ut_wow_eip = (u32)*(u64 *)(ctx + 0xf8); ut_wow_eax = (u32)*(u64 *)(ctx + 0x78); ut_wow_ebx = (u32)*(u64 *)(ctx + 0x90); ut_wow_esp = (u32)*(u64 *)(ctx + 0x98);
                ut_wow_hi = (u32)*(u64 *)(itcb + 0x10); ut_wow_lo = (u32)*(u64 *)(itcb + (*(u64 *)(itcb + 0x20) ? 0x20 : 0x18));
                u64 ssz = 1 << 20; u8 *stk = mmap(0, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (stk == MAP_FAILED) { ut_wow_ctx = 0; return ST_NO_MEMORY; } resv_add((u64)stk, ssz); ut_kstk = (u64)stk;
                memset(itcb, 0, sizeof itcb); *(u64 *)(itcb + 0x10) = (u64)stk + ssz; *(u64 *)(itcb + 0x18) = (u64)stk; *(u64 *)(itcb + 0x20) = (u64)stk;
                u64 sp = ((u64)stk + ssz - 0x1000) & ~0xfull; sp -= 0x28; *(u64 *)sp = 0; memset(ctx, 0, sizeof ctx);
                *(u32 *)(ctx + 0x30) = 0x10000f; *(u32 *)(ctx + 0x34) = 0x1f80; *(u64 *)(ctx + 0x80) = ut_wow_eax; *(u64 *)(ctx + 0x88) = ut_wow_ebx; *(u64 *)(ctx + 0xf8) = (u64)find_export(ntdll_img, "RtlUserThreadStart"); *(u64 *)(ctx + 0x98) = sp;
                if (trace) fprintf(stderr, "[ut] 32-bit NtCreateThread eip=%#x eax=%#x ebx=%#x esp=%#x stack32 %#x..%#x\n", ut_wow_eip, ut_wow_eax, ut_wow_ebx, ut_wow_esp, ut_wow_lo, ut_wow_hi); } }
        else {   /* NtCreateThreadEx(Handle, Access, OA, Process, StartRoutine, Argument, CreateFlags, ZeroBits, StackSize, MaxStackSize, AttrList): build the context and stack here */
            u64 start = UA(4), arg = UA(5); u32 flags = (u32)UA(6); susp = flags & 1; u64 ssz = UA(9);
            if (flags & ~1u) { static int nfl; if (nfl++ < 64) fprintf(stderr, "[ut] NtCreateThreadEx flags=%#x start=%#llx by tid %u\n", flags, (unsigned long long)UA(4), ut_cur_tid()); }
            if (!ssz) { ssz = 1 << 20;   /* as RtlpCreateUserStack: MaximumStackSize 0 means the image's SizeOfStackReserve, not a fixed 1 MB */
                const u8 *ib = peb ? *(const u8 * const *)(peb + 0x10) : NULL;
                if (ib && *(const u16 *)ib == 0x5a4d) { const u8 *nt = ib + *(const u32 *)(ib + 0x3c); u16 mg = *(const u16 *)(nt + 0x18);
                    u64 r = mg == 0x20b ? *(const u64 *)(nt + 0x18 + 0x48) : mg == 0x10b ? *(const u32 *)(nt + 0x18 + 0x48) : 0;
                    if (r >= (64 << 10) && r <= (256ull << 20)) ssz = r; } }
            if (ssz < (64 << 10)) ssz = 64 << 10;
            if (getenv("NT_STKLOG")) fprintf(stderr, "[stk] NtCreateThreadEx start=%#llx commit=%#llx max=%#llx -> reserve %#llx\n", (unsigned long long)start, (unsigned long long)UA(8), (unsigned long long)UA(9), (unsigned long long)ssz);
            if (UA(8) >= ssz) ssz = (UA(8) + 0xfffff) & ~0xfffffull;   /* as RtlpCreateUserStack: a commit size (CreateThread's dwStackSize without STACK_SIZE_PARAM_IS_A_RESERVATION) >= the reserve grows the reserve to it, rounded to 1 MB */ ssz = (ssz + 0xfff) & ~0xfffull;
            u8 *stk = mmap(0, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); if (stk == MAP_FAILED) return ST_NO_MEMORY; resv_add((u64)stk, ssz); ut_kstk = (u64)stk;
            *(u64 *)(itcb + 0x10) = (u64)stk + ssz; *(u64 *)(itcb + 0x18) = (u64)stk; *(u64 *)(itcb + 0x20) = (u64)stk;
            u64 *ustart = find_export(ntdll_img, "RtlUserThreadStart"); u64 sp = ((u64)stk + ssz - 0x1000) & ~0xfull; sp -= 0x28; *(u64 *)sp = 0;
            *(u32 *)(ctx + 0x30) = 0x10000f; *(u32 *)(ctx + 0x34) = 0x1f80; *(u64 *)(ctx + 0x80) = start; *(u64 *)(ctx + 0x88) = arg; *(u64 *)(ctx + 0xf8) = (u64)ustart; *(u64 *)(ctx + 0x98) = sp;
            if (wow64 && start <= 0xffffffffull) { ut_wow_ssz = ssz > 0x100000 ? ssz : 0x100000; ut_wow_stk = wow_low(ut_wow_ssz); ut_wow_start = (u32)start; ut_wow_arg = (u32)arg; } }
        u64 h = 0; NTSTATUS st = ut_create(&h, cid, ctx, itcb, susp); if (st) return st; *(u64 *)UA(0) = h; if (ex && 0) {} return ST_OK; }
    if (SCIS(name, "NtTerminateThread")) {
        struct handle *h = h_get(UA(0)); u32 status = (u32)UA(1);
        if (getenv("NT_EXITTRACE")) { struct uthread *cu = ut_cur(); fprintf(stderr, "[exit] NtTerminateThread h=%#llx status=%#x cur=%u%s\n", (unsigned long long)UA(0), status, cu ? cu->tid : 0, cu ? (cu->is_main ? " main" : "") : " NOT-UTHREAD"); }
        if (UA(0) == 0 || (h && h == &htab[MAXH-2])) { ut_register_main(); ut_exit(status); return 0; }     /* NULL and the -2 pseudo handle both mean the calling thread */
        struct uthread *u = ut_of_handle(h);
        if (u) { if (u->tid == ut_cur_tid()) ut_exit(status); if (u->exiting) return ST_OK; u->status = status; u->kill_req = 1; u->suspended = 0; ntk_kick((const void *)&u->kill_req); ut_poke(u); return ST_OK; }
        if (!nuthreads) { *handled = 0; return 0; }                         /* single-threaded old behaviour */
        return ST_INVALID_HANDLE; }
    if (SCIS(name, "NtResumeThread") || SCIS(name, "NtSuspendThread")) {
        struct handle *th = h_get(UA(0)); if (th == &htab[MAXH-2]) ut_register_main();   /* SuspendThread(GetCurrentThread()) */
        struct uthread *u = th == &htab[MAXH-2] ? ut_cur() : ut_of_handle(th); if (!u) { *handled = 0; return 0; }
        /* NT keeps a suspend COUNT and returns the previous one. A boolean let Wow_loader's anti-debug sweep (suspend all, GetContext,
           resume all) release worker threads that were created suspended (1 -> 2 -> 1 must stay suspended): they ran ahead of the
           main thread's init and AV'd on a not-yet-written global (Wow_loader+0xb1dbaa reading [Wow.exe+0x4bf2358]). */
        int prev = u->suspended, sus = SCIS(name, "NtSuspendThread");
        if (sus && prev >= 127) return 0xC000004A;                          /* STATUS_SUSPEND_COUNT_EXCEEDED */
        if (UA(1)) *(u32 *)UA(1) = (u32)prev;
        __atomic_store_n(&u->suspended, sus ? prev + 1 : (prev > 0 ? prev - 1 : 0), __ATOMIC_SEQ_CST); ntk_kick((const void *)&u->suspended);
        if (!sus) { if (prev == 1) ut_poke(u); }
        else if (u->tid != ut_cur_tid()) ut_suspend_wait(u);   /* suspending itself: parks on the way back to user code */
        return ST_OK; }
    if (SCIS(name, "NtDuplicateObject") && UA(3) && h_get(UA(1)) == &htab[MAXH-2] && h_get(UA(2)) == &htab[MAXH-1]) {
        /* DuplicateHandle(GetCurrentThread()) -> a real handle to the CALLING thread. The generic path made a bare H_THREAD that no uthread backs,
           so a later wait on it returned at once ("thread exited") while the thread still ran: its owner freed what the thread was using
           (Wow.exe use-after-free in a worker thread, 0xFEEEFEEE under heap free checking / ASCII-overwritten pointers without). */
        ut_register_main(); struct uthread *u = ut_cur(); if (!u) { *handled = 0; return 0; }
        int hi = h_alloc(H_THREAD); if (!hi) return (NTSTATUS)0xC000009A; htab[hi].attrs = 0x55544852; htab[hi].base = (u8 *)u; htab[hi].ctl = -1; htab[hi].fd = -1;
        htab[hi].inherit = ((u32)UA(5) & 2) ? 1 : 0; *(u64 *)UA(3) = I2H(hi); return ST_OK; }
    if (SCIS(name, "NtQueueApcThread") || SCIS(name, "NtQueueApcThreadEx")) {
        /* NtQueueApcThread(Thread, ApcRoutine, Arg1, Arg2, Arg3); ...Ex(Thread, ReserveHandle|UserApcFlags, ApcRoutine, Arg1, Arg2, Arg3).
           x64 QueueUserAPC passes kernel32's dispatch wrapper as ApcRoutine; KiUserApcDispatcher calls it as Routine(Arg1, Arg2, Arg3, Context). */
        int ex = name[16] == 'E'; struct handle *h = h_get(UA(0)); u32 tid;
        if (UA(0) == (u64)-2 || h == &htab[MAXH-2]) tid = ut_cur_tid();
        else { struct uthread *u = ut_of_handle(h); if (!h || h->type != H_THREAD) return ST_INVALID_HANDLE;
            if (!u) { if (nuthreads) return (NTSTATUS)0xC0000008; tid = ut_cur_tid(); }   /* single-threaded: a bare thread handle is this thread */
            else { if (u->exited) return (NTSTATUS)0xC000004B; tid = u->tid; } }
        u64 rt = ex ? UA(2) : UA(1); if (!rt) return ST_INVALID_PARAM;
        apc_queue(tid, rt, ex ? UA(3) : UA(2), ex ? UA(4) : UA(3), ex ? UA(5) : UA(4));
        if (trace) fprintf(stderr, "[apc] queued %#llx for tid %u (caller %u)\n", (unsigned long long)rt, tid, ut_cur_tid());
        return ST_OK; }
    if (SCIS(name, "NtGetNextThread")) {
        /* NtGetNextThread(Process, Thread, Access, HandleAttributes, Flags, *NewThread): this process's threads in creation order */
        struct handle *ph = h_get(UA(0)); if (UA(0) != (u64)-1 && ph != &htab[MAXH-1]) return (NTSTATUS)0x8000001A;
        ut_register_main(); int start = 0;
        if (UA(1)) { struct handle *th = h_get(UA(1)); struct uthread *cu = th == &htab[MAXH-2] ? ut_cur() : ut_of_handle(th); if (!cu) return ST_INVALID_HANDLE;
            int i = 0; while (i < nuthreads && uthreads[i] != cu) i++; start = i + 1; }
        for (int i = start; i < nuthreads; i++) { struct uthread *u = uthreads[i]; if (u->exited) continue;
            int hi = h_alloc(H_THREAD); if (!hi) return (NTSTATUS)0xC000009A; htab[hi].attrs = 0x55544852; htab[hi].base = (u8 *)u; htab[hi].ctl = -1; htab[hi].fd = -1;
            htab[hi].inherit = ((u32)UA(3) & 2) ? 1 : 0; *(u64 *)UA(5) = I2H(hi); return ST_OK; }
        return (NTSTATUS)0x8000001A; }
    if (SCIS(name, "NtGetContextThread") || SCIS(name, "NtSetContextThread")) {
        /* NtGetContextThread(Thread, CONTEXT*). It used to return success without touching the buffer, so the caller read its own stack
           garbage back: Dr0-Dr3 non-zero (= hardware breakpoints set by a debugger) and a Rip/Rsp in no module. Wow's anti-tamper sweep
           (suspend each thread, GetContext, check) then raised Security Crash 0xC00000E5 / 0x906 from its watchdog thread.
           Fill what ContextFlags asks for from the target's last syscall frame (self: this one), and report no debug registers. */
        struct handle *h = h_get(UA(0)); u8 *cx = (u8 *)UA(1); if (!cx) return (NTSTATUS)0xC0000005;
        struct uthread *u = ut_of_handle(h); greg_t *r = NULL;
        if (UA(0) == (u64)-2 || h == &htab[MAXH-2] || (u && u->tid == ut_cur_tid())) r = c->r;
        else if (u) { if (u->exited) return (NTSTATUS)0xC000004B; r = u->regs; }
        else if (!h || h->type != H_THREAD) return ST_INVALID_HANDLE;
        else r = c->r;                                                                   /* a bare thread handle no uthread backs: this thread */
        u32 fl = *(u32 *)(cx + 0x30);
        if (name[2] == 'S') return ST_OK;                                                /* debug-register / context writes are accepted and dropped */
        if (!r && u) {                                                                   /* never entered the kernel yet (created suspended): its initial CONTEXT */
            u8 *ic = u->ctx;
            if ((fl & 0x100001) == 0x100001) { memcpy(cx + 0x38, ic + 0x38, 2); memcpy(cx + 0x42, ic + 0x42, 6); memcpy(cx + 0x98, ic + 0x98, 16); memcpy(cx + 0xf8, ic + 0xf8, 8);
                if (!*(u16 *)(cx + 0x38)) *(u16 *)(cx + 0x38) = 0x33; if (!*(u16 *)(cx + 0x42)) *(u16 *)(cx + 0x42) = 0x2b; if (!*(u32 *)(cx + 0x44)) *(u32 *)(cx + 0x44) = 0x200; }
            if ((fl & 0x100002) == 0x100002) { memcpy(cx + 0x78, ic + 0x78, 0x20); memcpy(cx + 0xa8, ic + 0xa8, 0x50); }
            fl &= ~3u; }
        if ((fl & 0x100001) == 0x100001) {                                                /* CONTEXT_CONTROL */
            *(u16 *)(cx + 0x38) = 0x33; *(u16 *)(cx + 0x42) = 0x2b;
            if (r) { *(u32 *)(cx + 0x44) = (u32)r[REG_EFL] & ~0x100u; *(u64 *)(cx + 0x98) = r[REG_RSP]; *(u64 *)(cx + 0xa0) = r[REG_RBP]; *(u64 *)(cx + 0xf8) = r[REG_RIP]; } }
        if ((fl & 0x100002) == 0x100002 && r) {                                           /* CONTEXT_INTEGER */
            *(u64 *)(cx + 0x78) = r[REG_RAX]; *(u64 *)(cx + 0x80) = r[REG_RCX]; *(u64 *)(cx + 0x88) = r[REG_RDX]; *(u64 *)(cx + 0x90) = r[REG_RBX];
            *(u64 *)(cx + 0xa8) = r[REG_RSI]; *(u64 *)(cx + 0xb0) = r[REG_RDI];
            *(u64 *)(cx + 0xb8) = r[REG_R8]; *(u64 *)(cx + 0xc0) = r[REG_R9]; *(u64 *)(cx + 0xc8) = r[REG_R10]; *(u64 *)(cx + 0xd0) = r[REG_R11];
            *(u64 *)(cx + 0xd8) = r[REG_R12]; *(u64 *)(cx + 0xe0) = r[REG_R13]; *(u64 *)(cx + 0xe8) = r[REG_R14]; *(u64 *)(cx + 0xf0) = r[REG_R15]; }
        if ((fl & 0x100004) == 0x100004) { *(u16 *)(cx + 0x3a) = 0x2b; *(u16 *)(cx + 0x3c) = 0x2b; *(u16 *)(cx + 0x3e) = 0x53; *(u16 *)(cx + 0x40) = 0x2b; }   /* CONTEXT_SEGMENTS */
        if ((fl & 0x100008) == 0x100008) { *(u32 *)(cx + 0x34) = 0x1f80; *(u16 *)(cx + 0x100) = 0x27f; *(u32 *)(cx + 0x118) = 0x1f80; *(u32 *)(cx + 0x11c) = 0xffff; }   /* CONTEXT_FLOATING_POINT: MxCsr + the XSAVE legacy header */
        if ((fl & 0x100010) == 0x100010) memset(cx + 0x48, 0, 0x30);                         /* CONTEXT_DEBUG_REGISTERS: Dr0-3, Dr6, Dr7 all clear */
        if (getenv("NT_CTXTRACE")) fprintf(stderr, "[ctx] GetContext h=%#llx tgt=%u flags=%#x rip=%#llx rsp=%#llx\n", (unsigned long long)UA(0), u ? u->tid : ut_cur_tid(), fl, r ? (unsigned long long)r[REG_RIP] : 0ULL, r ? (unsigned long long)r[REG_RSP] : 0ULL);
        return ST_OK; }
    if (SCIS(name, "NtOpenThread")) {
        struct objattr *dummy = (struct objattr *)UA(2); (void)dummy; u64 *cid = (u64 *)UA(3); if (!cid || !nuthreads) { *handled = 0; return 0; }
        struct uthread *u = ut_by_tid((u32)cid[1]); if (!u) return (NTSTATUS)0xC000000B; int hi = h_alloc(H_THREAD); htab[hi].attrs = 0x55544852; htab[hi].base = (u8 *)u; htab[hi].ctl = -1; htab[hi].fd = -1; *(u64 *)UA(0) = I2H(hi); return ST_OK; }
    if ((SCIS(name, "NtQueryInformationThread") || SCIS(name, "NtSetInformationThread")) && (u32)UA(1) == 0x1d && wow64) {   /* ThreadWow64Context: the WOW64_CONTEXT in the CPU area (TlsSlots[1] + 4) */
        struct handle *h = h_get(UA(0)); struct uthread *u = ut_of_handle(h); u8 *tb = u ? u->teb : h == &htab[MAXH-2] ? teb : NULL; u8 *cpu = wow_cpu_of(tb);
        if (!cpu) return (NTSTATUS)0xC0000008; u8 *buf = (u8 *)UA(2); u32 len = (u32)UA(3); if (len < 0x2cc) return ST_INFO_LEN;
        if (name[2] == 'Q') { memcpy(buf, cpu + 4, 0x2cc); if (UA(4)) *(u32 *)UA(4) = 0x2cc; }
        else { memcpy(cpu + 4, buf, 0x2cc); *(u16 *)cpu |= 1; }   /* WOW64_CPURESERVED_FLAG_RESET_STATE: wow64cpu reloads the whole context on the way back to 32-bit */
        return ST_OK; }
    if (SCIS(name, "NtQueryInformationThread") && (u32)UA(1) == 12 /*ThreadAmILastThread*/) { u8 *b = (u8 *)UA(2); if ((u32)UA(3) < 4) return ST_INFO_LEN; *(u32 *)b = (!nuthreads || ut_alive <= 1) ? 1 : 0; if (UA(4)) *(u32 *)UA(4) = 4; return ST_OK; }
    if (SCIS(name, "NtQueryInformationThread")) {
        struct handle *h = h_get(UA(0)); u32 cls = (u32)UA(1); u8 *buf = (u8 *)UA(2); u32 len = (u32)UA(3); u32 *ret = (u32 *)UA(4); struct uthread *u = ut_of_handle(h);
        if (!u && !(h == &htab[MAXH-2] && nuthreads)) { *handled = 0; return 0; }
        if (!u) u = ut_cur();
        if (cls == 0) { if (len < 48) return ST_INFO_LEN; memset(buf, 0, 48); *(u32 *)buf = u && u->exited ? u->status : 0x103; *(u64 *)(buf + 8) = u ? (u64)u->teb : 0; *(u64 *)(buf + 16) = NTID(getpid()); *(u64 *)(buf + 24) = u ? u->tid : 0; *(u64 *)(buf + 0x20) = topo_mask(); if (ret) *ret = 48; return ST_OK; }
        *handled = 0; return 0; }
    /* the hot synchronisation services: normally served by ut_fast before the baton; this is the same code for the calls that come here
       (NT_SERIAL=1, a thread holding the baton, threads not registered yet) */
    if (SCIS(name, "NtAlertThreadByThreadId")) { ut_register_main(); return ut_alert_tid((u32)UA(0)); }
    if (SCIS(name, "NtWaitForAlertByThreadId")) { ut_register_main(); struct uthread *u = ut_cur(); if (!u) return ST_OK; return ut_wait_alert(u, (i64p)UA(1)); }
    if (SCIS(name, "NtCreateKeyedEvent") || SCIS(name, "NtOpenKeyedEvent")) { int i = h_alloc(H_OTHER); htab[i].fd = -1; snprintf(htab[i].path, sizeof htab[i].path, "keyedevent"); *(u64 *)UA(0) = I2H(i); return ST_OK; }
    if (SCIS(name, "NtWaitForKeyedEvent") || SCIS(name, "NtReleaseKeyedEvent")) {
        int rel = SCIS(name, "NtReleaseKeyedEvent"); ut_register_main(); struct uthread *u = ut_cur();
        if (trace) fprintf(stderr, "[ut] keyed %s key=%#lx tmo=%s%ld multi=%d\n", rel ? "release" : "wait", (unsigned long)UA(1), UA(3) ? "" : "null ", UA(3) ? (long)*(i64p)UA(3) : 0L, ut_multi());
        if (!u) { static struct uthread anon; anon.is_main = 1; u = &anon; }   /* not an NT thread: no kill request can reach it; shares one wake word */
        return ut_kev_meet(u, UA(1), rel, (i64p)UA(3)); }
    if (SCIS(name, "NtYieldExecution")) { if (ut_multi()) ut_yield(); return ST_OK; }
    if (SCIS(name, "NtDelayExecution")) {
        if (!ut_multi()) { *handled = 0; return 0; }
        i64p tmo = (i64p)UA(1); i64 deadline; int timed = tmo_deadline(tmo, &deadline);
        static int nl = -1; if (nl < 0) nl = getenv("NT_NANOLOG") != NULL;
        if (nl && tmo && *tmo != 0) { i64 t0 = ntk_now100(); NTSTATUS rs = ST_OK; if (timed && deadline <= t0) ut_yield();
            else for (i64 bo = 0; !timed || ntk_now100() < deadline; ) { if (apc_alertable && apc_pending(ut_cur_tid())) { rs = (NTSTATUS)0xC0; break; }
                aud_poll(); ntk_watch_reset(); if (apc_alertable) ntk_watch(&apc_kick_word); bo = 1000000; ut_sleep_bo(&bo, timed, deadline, 0); }
            fprintf(stderr, "[nano] delay tid=%ld req=%lld elapsed=%lld st=%#x\n", (long)syscall(SYS_gettid), (long long)*tmo, (long long)(ntk_now100() - t0), rs); return rs; }
        if (timed && deadline <= ntk_now100()) { ut_yield(); return ST_OK; }           /* Sleep(0) */
        for (i64 bo = 0; !timed || ntk_now100() < deadline; ) { if (apc_alertable) pio_poll(); if (apc_alertable && apc_pending(ut_cur_tid())) return (NTSTATUS)0xC0;
            aud_poll(); ntk_watch_reset(); if (apc_alertable) ntk_watch(&apc_kick_word); bo = 1000000; ut_sleep_bo(&bo, timed, deadline, 0); } return ST_OK; }
    if (SCIS(name, "NtWaitForSingleObject") || SCIS(name, "NtWaitForMultipleObjects")) {
        int multi = SCIS(name, "NtWaitForMultipleObjects");
        if (!ut_multi()) { u32 n = multi ? (u32)UA(0) : 1; u64 *hs = multi ? (u64 *)UA(1) : &UA(0); int need = 0; for (u32 k = 0; k < n; k++) { struct handle *h = h_get(hs[k]); if (h && (h->type == H_MUTANT || (h->type == H_THREAD && h->attrs == 0x55544852) || ktmr_of(h) || (h->type == H_FILE && pio_file_busy(h)))) need = 1; } if (afd_pending()) need = 1; if (!need) { *handled = 0; return 0; } }
        u32 cnt = multi ? (u32)UA(0) : 1; u64 *hs = multi ? (u64 *)UA(1) : &UA(0); int any = multi ? ((u32)UA(2) == 1) : 1; i64p tmo = (i64p)(multi ? UA(4) : UA(2));
        return ut_wait(cnt, hs, any, tmo); }
    if (SCIS(name, "NtCreateTimer")) {   /* NtCreateTimer(PHANDLE, Access, OA, TimerType 0=notification 1=synchronization); NtCreateTimer2 stays unimplemented (kernelbase falls back to this) */
        /* a named timer created twice (or created by one component and opened by another) must be one object: two private ktmrs left WoW's
           loader thread waiting forever on a timer that was set through the other handle, while it held the loader lock */
        char nm[128] = ""; if (UA(2)) get_objname((struct objattr *)UA(2), nm, sizeof nm);
        struct ktmr *t = nm[0] ? ktmr_by_name(nm) : NULL; NTSTATUS st = t ? (NTSTATUS)0x40000000 : ST_OK;   /* STATUS_OBJECT_NAME_EXISTS */
        int i = h_alloc(H_OTHER); if (!i) return ST_NO_MEMORY; snprintf(htab[i].path, sizeof htab[i].path, "timer");
        if (!t) { t = calloc(1, sizeof *t); t->sync = (u32)UA(3) == 1; snprintf(t->name, sizeof t->name, "%s", nm); }
        htab[i].base = (u8 *)t; *(u64 *)UA(0) = I2H(i);
        if (nm[0]) { static int nl; if (nl++ < 32) fprintf(stderr, "[timer] create %#llx name=%s sync=%d%s\n", (unsigned long long)I2H(i), nm, t->sync, st ? " (exists)" : ""); }
        return st; }
    if (SCIS(name, "NtOpenTimer")) {
        char nm[128] = ""; if (UA(2)) get_objname((struct objattr *)UA(2), nm, sizeof nm); struct ktmr *t = nm[0] ? ktmr_by_name(nm) : NULL;
        { static int nl; if (nl++ < 32) fprintf(stderr, "[timer] open name=%s -> %s\n", nm, t ? "found" : "not found"); }
        if (!t) return (NTSTATUS)0xC0000034;
        int i = h_alloc(H_OTHER); if (!i) return ST_NO_MEMORY; snprintf(htab[i].path, sizeof htab[i].path, "timer"); htab[i].base = (u8 *)t; *(u64 *)UA(0) = I2H(i); return ST_OK; }
    if (SCIS(name, "NtSetTimer") || SCIS(name, "NtSetTimerEx")) {
        /* NtSetTimer(H, PLARGE_INTEGER Due, Apc, ApcCtx, BOOLEAN Resume, LONG PeriodMs, PBOOLEAN Prev); NtSetTimerEx(H, Class, Info, Len): class 0 = TimerSetCoalescableTimer {LARGE_INTEGER Due; Apc; Ctx; WakeContext; ULONG Period, TolerableDelay; PBOOLEAN PreviousState} */
        struct ktmr *t = ktmr_of(h_get(UA(0))); if (!t) return ST_INVALID_HANDLE; i64 due; i64 per;
        if (SCIS(name, "NtSetTimerEx")) { if ((u32)UA(1) != 0) return ST_INVALID_PARAM; u8 *in = (u8 *)UA(2); due = *(i64 *)in; per = (i64)*(u32 *)(in + 0x20) * 10000; if (*(u64 *)(in + 0x28)) *(u8 *)*(u64 *)(in + 0x28) = (u8)t->signaled; }
        else { due = *(i64 *)UA(1); per = (i64)(i32)UA(5) * 10000; if (UA(6)) *(u8 *)UA(6) = (u8)t->signaled; }
        i64 now = ntk_now100(); t->due = due < 0 ? now - due : now + (due - (i64)filetime_now()); if (t->due < now) t->due = now; t->period = per > 0 ? per : 0; t->signaled = 0; t->armed = 1; ktmr_poll(t); ntk_kick(t); return ST_OK; }
    if (SCIS(name, "NtCancelTimer")) {
        struct ktmr *t = ktmr_of(h_get(UA(0))); if (!t) return ST_INVALID_HANDLE; if (UA(1)) *(u8 *)UA(1) = (u8)ktmr_poll(t); t->armed = 0; return ST_OK; }
    if (SCIS(name, "NtQueryTimer")) {   /* TimerBasicInformation {LARGE_INTEGER RemainingTime; BOOLEAN TimerState} */
        struct ktmr *t = ktmr_of(h_get(UA(0))); if (!t) return ST_INVALID_HANDLE; if ((u32)UA(1) != 0) return ST_INVALID_PARAM; if ((u32)UA(3) < 16) return ST_INFO_LEN;
        i64 rem = t->armed ? t->due - ntk_now100() : 0; ((i64 *)UA(2))[0] = rem > 0 ? rem : 0; ((u64 *)UA(2))[1] = (u8)ktmr_poll(t); if (UA(4)) *(u32 *)UA(4) = 16; return ST_OK; }
    if (SCIS(name, "NtCreateIoCompletion") || SCIS(name, "NtOpenIoCompletion")) {
        if (SCIS(name, "NtOpenIoCompletion")) return (NTSTATUS)0xC0000034;
        int i = h_alloc(H_OTHER); if (!i) return ST_NO_MEMORY; snprintf(htab[i].path, sizeof htab[i].path, "iocompletion"); htab[i].base = (u8 *)calloc(1, sizeof(struct iocp)); *(u64 *)UA(0) = I2H(i); return ST_OK; }
    if (SCIS(name, "NtSetIoCompletion") || SCIS(name, "NtSetIoCompletionEx")) {
        int ex = SCIS(name, "NtSetIoCompletionEx"); struct iocp *p = iocp_of(h_get(UA(0))); if (!p) return ST_INVALID_HANDLE;
        iocp_push(p, UA(ex + 1), UA(ex + 2), (u32)UA(ex + 3), UA(ex + 4)); return ST_OK; }
    if (SCIS(name, "NtRemoveIoCompletion")) {
        struct iocp *p = iocp_of(h_get(UA(0))); if (!p) return ST_INVALID_HANDLE; u64 e[1][4];
        if (!iocp_pop(p, e, 1, (i64p)UA(4))) return (NTSTATUS)0x102;
        if (UA(1)) *(u64 *)UA(1) = e[0][0]; if (UA(2)) *(u64 *)UA(2) = e[0][1]; if (UA(3)) { *(u64 *)UA(3) = (u32)e[0][2]; ((u64 *)UA(3))[1] = e[0][3]; } return ST_OK; }
    if (SCIS(name, "NtRemoveIoCompletionEx")) {   /* (Handle, FILE_IO_COMPLETION_INFORMATION[Count], Count, *Removed, Timeout, Alertable) */
        struct iocp *p = iocp_of(h_get(UA(0))); if (!p) return ST_INVALID_HANDLE; u32 cnt = (u32)UA(2); if (!cnt) return ST_INVALID_PARAM; if (cnt > 64) cnt = 64; u64 e[64][4];
        int k = iocp_pop(p, e, (int)cnt, (i64p)UA(4)); if (UA(3)) *(u32 *)UA(3) = (u32)k; if (!k) return (NTSTATUS)0x102;
        u64 *o = (u64 *)UA(1); for (int j = 0; j < k; j++) { o[4 * j] = e[j][0]; o[4 * j + 1] = e[j][1]; o[4 * j + 2] = (u32)e[j][2]; o[4 * j + 3] = e[j][3]; } return ST_OK; }
    if (SCIS(name, "NtQueryIoCompletion")) {
        struct iocp *p = iocp_of(h_get(UA(0))); if (!p) return ST_INVALID_HANDLE; if ((u32)UA(3) < 4) return ST_INFO_LEN; *(u32 *)UA(2) = (u32)p->n; if (UA(4)) *(u32 *)UA(4) = 4; return ST_OK; }
    *handled = 0; return 0;
#undef UA
}

/* Asynchronous named-pipe I/O: reads on overlapped pipe handles with no data pending are queued and completed from pio_poll (called in every wait loop);
   completions signal the OVERLAPPED event and post a packet to the handle's linked I/O completion port. */
struct pio { int used, fd; struct handle *h; u64 evt, ctx, iosb; u8 *buf; u32 len; int accept; u64 apc, uiosb; u32 tid; };
/* apc: the I/O's ApcRoutine (ReadFileEx / WriteFileEx): on completion it is queued as a user APC to the thread that issued the I/O,
   ApcRoutine(ApcContext, IoStatusBlock, 0), as NT's I/O manager does. Without it a completion-routine reader (Teams' native-module
   pipes) never learns its read finished and never reads again. */
static u64 pio_next_apc;
static void pio_apc(struct pio *p) { if (p->apc) apc_queue(p->tid, p->apc, p->ctx, p->uiosb, 0); }   /* accept: a pending FSCTL_PIPE_LISTEN on a cross-process instance (xpl) */
static struct pio pios[64];
/* A file object is unsignaled while an I/O issued on it without an event is pending (NT resets it at I/O start, sets it on completion).
   kernel32 ReadFile on an overlapped handle with lpOverlapped = NULL gets STATUS_PENDING and then waits on the file handle before reading
   the IOSB; returning at once left the IOSB holding garbage (under WoW64 the 32-bit block is untouched until completion): Chromium's mojo
   broker read in the CEF children got a bogus byte count -> "Invalid broker message" CHECK (libcef+0x35b4bd). */
static int pio_file_busy(struct handle *h)
{
    for (int i = 0; i < 64; i++) if (pios[i].used && !pios[i].evt && pios[i].fd == h->fd && pios[i].h->fd == pios[i].fd) return 1;
    return 0;
}
static void pio_complete(struct handle *h, u64 evt, u64 ctx, NTSTATUS st, u64 info)
{
    struct handle *e = evt ? h_get(evt) : NULL; if (e && e->type == H_EVENT) { *ev_sig(e) = 1; ntk_kick(ev_sig(e)); }
    if (h->iocp && h->async && !(evt & 1)) { struct iocp *p = iocp_of(h_get(h->iocp)); if (p) iocp_push(p, h->iocp_key, ctx, (u32)st, info); }
}
static int pio_mkaccept;
static int pio_queue(struct handle *h, u64 evt, u64 ctx, u64 iosb, u8 *buf, u32 len)
{
    for (int i = 0; i < 64; i++) if (!pios[i].used) {
        iosb = iosb_async(iosb); u64 uiosb = iosb & ~IOSB32_TAG;   /* the APC gets the caller's block (WoW64: its IO_STATUS_BLOCK32, which Wow64ApcRoutine passes on as is) */ pios[i] = (struct pio){ 1, h->fd, h, evt, ctx, iosb, buf, len, pio_mkaccept, pio_next_apc, uiosb, apc_cur_tid() }; pio_next_apc = 0;
        struct handle *e = evt ? h_get(evt) : NULL; if (e && e->type == H_EVENT) *ev_sig(e) = 0;
        put_iosb(iosb, 0x103, 0); pio_dirty = 1; ntk_kick_poller(); return 0x103; }
    return ST_NO_MEMORY;
}
static int pio_queue_accept(struct handle *h, u64 evt, u64 ctx, u64 iosb)
{
    pio_mkaccept = 1; int r = pio_queue(h, evt, ctx, iosb, NULL, 0); pio_mkaccept = 0; return r;
}
static void pio_accept_done(struct pio *p)
{
    PTR("pio listen done %s iocp=%#llx evt=%#llx\n", p->h->path, (unsigned long long)p->h->iocp, (unsigned long long)p->evt);
    put_iosb(p->iosb, 0, 0); p->used = 0; pio_complete(p->h, p->evt, p->ctx, 0, 0); pio_apc(p);
}
/* a local client took instance h's in-process end: its pending listen completes */
static void pio_listen_done(struct handle *h)
{
    for (int i = 0; i < 64; i++) if (pios[i].used && pios[i].accept && pios[i].h == h) pio_accept_done(&pios[i]);
}
/* NtClose / NtCancelIoFile[Ex]: like Windows, every pending read on the handle (or just the one whose IO_STATUS_BLOCK is iosb) completes with STATUS_CANCELLED,
   signalling its event and posting its packet. Chromium's ChannelWin::Close closes the pipe and then blocks in GetQueuedCompletionStatus until the pending
   read reports back; silently dropping the request left Firefox children stuck there forever (orphaned after the parent exited). */
static int pio_cancel(struct handle *h, u64 iosb)
{
    int n = 0;
    for (int i = 0; i < 64; i++) if (pios[i].used && pios[i].h == h && pios[i].fd == h->fd && (!iosb || iosb_same(pios[i].iosb, iosb))) {
        struct pio *p = &pios[i]; p->used = 0; n++;
        PTR("pio cancel fd=%d iocp=%#llx evt=%#llx\n", p->fd, (unsigned long long)h->iocp, (unsigned long long)p->evt);
        put_iosb(p->iosb, (NTSTATUS)0xC0000120, 0); pio_complete(h, p->evt, p->ctx, (NTSTATUS)0xC0000120, 0); pio_apc(p); }
    return n;
}
/* the fds of the queued reads, for ntk_sleep's poller */
static int pio_pollfds(struct pollfd *pf, int max)
{
    int n = 0; for (int i = 0; i < 64 && n < max; i++) if (pios[i].used) pf[n++] = (struct pollfd){ pios[i].accept && pios[i].h->xpl > 0 && pios[i].h->xpl <= 64 ? xpls[pios[i].h->xpl - 1].lfd : pios[i].fd, POLLIN, 0 };
    return n;
}
/* with a poller watching the queued reads' fds (ntk_sleep), only poll them when it saw one ready, a read was queued, or on a coarse tick */
static void pio_poll(void)
{
    afd_poll();
    { static i64 last; i64 now = ntk_now100(); if (ntk_nthreads >= 2 && !pio_dirty && now - last < 200000) return; pio_dirty = 0; last = now; }
    struct pollfd pf[64]; int idx[64], n = 0;
    for (int i = 0; i < 64; i++) if (pios[i].used) {
        struct pio *p = &pios[i];
        if (p->h->type != H_FILE || p->h->fd != p->fd) { p->used = 0; continue; }
        if (p->accept) { if (p->h->xpl <= 0 || p->h->xpl > 64 || !xpls[p->h->xpl - 1].used) { p->used = 0; continue; }
            if (xpl_slot((int)(p->h - htab)) < 0 || xpl_take(p->h)) { pio_accept_done(p); continue; }
            pf[n] = (struct pollfd){ xpls[p->h->xpl - 1].lfd, POLLIN, 0 }; idx[n++] = i; continue; }
        pf[n] = (struct pollfd){ p->fd, POLLIN, 0 }; idx[n++] = i; }
    if (!n || poll(pf, n, 0) <= 0) return;
    for (int k = 0; k < n; k++) if (pf[k].revents) {
        struct pio *p = &pios[idx[k]]; if (!p->used || p->h->type != H_FILE || p->h->fd != p->fd) continue;
        if (p->accept) { if (xpl_take(p->h)) pio_accept_done(p); continue; }
        NTSTATUS mst = 0; ssize_t n = pipe_ismsg(p->fd) ? pmsg_read(p->h, p->fd, p->buf, p->len, &mst) : read(p->fd, p->buf, p->len); NTSTATUS st = n > 0 ? mst : (NTSTATUS)0xC000014B;
        PTR("pio done fd=%d len=%u n=%zd async=%d iocp=%#llx evt=%#llx\n", p->fd, p->len, n, p->h->async, (unsigned long long)p->h->iocp, (unsigned long long)p->evt);
        put_iosb(p->iosb, st, n > 0 ? n : 0); p->used = 0; pio_complete(p->h, p->evt, p->ctx, st, n > 0 ? n : 0); pio_apc(p);
    }
}
