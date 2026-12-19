/* vkd_hostsys.inc - ntlayer-direct only (NT_VKD).
   Syscall User Dispatch exempts one address range, ntlayer's own text. In the static build that holds libc too; in ntlayer-direct the C
   library, the Vulkan loader and the driver lie outside it, so a call they make while the thread's selector is BLOCK (ntlayer's own libc calls
   from win32k kernel threads, mainly) arrives as SIGSYS like a Windows system call. Those are told apart by address and run as Linux calls.
   A trap can only happen with the selector at BLOCK, so that is what every path restores. */
#include <link.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#define HOSTSYS_MAX 1024
static struct { u64 lo, hi; char name[40]; } hostsys_rg[HOSTSYS_MAX]; static int hostsys_n;
static int hostsys_phdr(struct dl_phdr_info *o, size_t sz, void *a)
{
    (void)sz; (void)a;
    for (int i = 0; i < o->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &o->dlpi_phdr[i]; if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        u64 lo = o->dlpi_addr + ph->p_vaddr, hi = lo + ph->p_memsz;
        if (lo < (u64)&etext && hi > (u64)&__executable_start) continue;   /* ourselves */
        int n = hostsys_n, known = 0; for (int k = 0; k < n; k++) if (hostsys_rg[k].lo == lo && hostsys_rg[k].hi == hi) known = 1;
        if (!known && n < HOSTSYS_MAX) { hostsys_rg[n].lo = lo; hostsys_rg[n].hi = hi; { const char *nm = o->dlpi_name && *o->dlpi_name ? o->dlpi_name : "[main]", *sl = strrchr(nm, '/'); snprintf(hostsys_rg[n].name, 40, "%s", sl ? sl + 1 : nm); } __atomic_store_n(&hostsys_n, n + 1, __ATOMIC_RELEASE); }
    }
    return 0;
}
/* entries are only ever added: a range whose library was unloaded stays, which is harmless (nothing of ours or Windows' maps over a hit) */
static pthread_mutex_t hostsys_lk = PTHREAD_MUTEX_INITIALIZER;
static void hostsys_scan(void) { pthread_mutex_lock(&hostsys_lk); dl_iterate_phdr(hostsys_phdr, NULL); pthread_mutex_unlock(&hostsys_lk); }
static int hostsys_has(u64 rip)
{
    for (int k = 0, n = __atomic_load_n(&hostsys_n, __ATOMIC_ACQUIRE); k < n; k++) if (rip >= hostsys_rg[k].lo && rip < hostsys_rg[k].hi) return 1;
    return 0;
}
static const char *sst_lib_of(u64 rip)
{
    for (int k = 0, n = __atomic_load_n(&hostsys_n, __ATOMIC_ACQUIRE); k < n; k++) if (rip >= hostsys_rg[k].lo && rip < hostsys_rg[k].hi) return hostsys_rg[k].name;
    return NULL;
}
/* Forwarding: the call is not run inside the handler. The handler points the interrupted thread at a stub in our own text,
       syscall ; jmp *<the library's next instruction>
   and returns. The call then runs with the library's own registers, stack and signal mask, and the selector still at BLOCK, so blocking and
   restarting, clone/clone3/vfork onto any stack, a library's rt_sigreturn and sigaltstack all behave as Linux has them. One 16-byte stub per
   system call site (the return address is in the stub: nothing is stored where a nested signal could overwrite it).
   rt_sigprocmask is the exception, run here: SIGSYS must never get blocked (glibc blocks everything around thread creation and posix_spawn,
   and a call trapped then kills the process), and the arguments may not be altered under the library's feet. */
#define HOSTSYS_STUBS 4096
__asm__(".text\n.p2align 12\n.globl hostsys_stubs\nhostsys_stubs:\n.skip 65536, 0xcc\n.p2align 12\n");
extern u8 hostsys_stubs[];
static u64 hostsys_site[HOSTSYS_STUBS]; static int hostsys_nsite; static volatile int hostsys_slk;
static void hostsys_init(void)
{
    if (mprotect(hostsys_stubs, 65536, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("hostsys stubs"); _exit(96); }
    hostsys_scan();
}
/* async-signal-safe; the lock is only ever taken with the selector at ALLOW, by a handler that makes no system call while holding it */
static u64 hostsys_stub_for(u64 ret)
{
    for (int k = 0, n = __atomic_load_n(&hostsys_nsite, __ATOMIC_ACQUIRE); k < n; k++) if (hostsys_site[k] == ret) return (u64)(hostsys_stubs + 16 * k);
    while (__atomic_exchange_n(&hostsys_slk, 1, __ATOMIC_ACQUIRE)) __builtin_ia32_pause();
    int k = 0, n = hostsys_nsite; while (k < n && hostsys_site[k] != ret) k++;
    if (k == n && n < HOSTSYS_STUBS) {
        u8 *s = hostsys_stubs + 16 * k; static const u8 code[8] = { 0x0f, 0x05, 0xff, 0x25, 0, 0, 0, 0 };   /* syscall ; jmp *0(%rip) */
        for (int i = 0; i < 8; i++) s[i] = code[i];
        *(u64 *)(s + 8) = ret; hostsys_site[k] = ret; __atomic_store_n(&hostsys_nsite, n + 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&hostsys_slk, 0, __ATOMIC_RELEASE);
    return k < HOSTSYS_STUBS ? (u64)(hostsys_stubs + 16 * k) : 0;
}
static long hostsys_raw(long nr, long a, long b, long c, long d)
{
    register long r10 __asm__("r10") = d; long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return ret;
}
/* called with the selector at ALLOW; the caller sets it back to BLOCK */
static void hostsys_forward(ucontext_t *uc)
{
    greg_t *r = uc->uc_mcontext.gregs; long nr = r[REG_RAX];
    if (nr == SYS_rt_sigprocmask) {   /* sigreturn puts uc_sigmask back, so the resulting mask has to go there too */
        long how = r[REG_RDI], np = r[REG_RSI], op = r[REG_RDX], sz = r[REG_R10]; u64 set = 0;
        if (np && sz == 8) { set = *(const u64 *)np; if (how != SIG_UNBLOCK) set &= ~(1ull << (SIGSYS - 1)); }
        long ret = hostsys_raw(nr, how, np && sz == 8 ? (long)&set : np, op, sz);
        if (!ret && np) hostsys_raw(SYS_rt_sigprocmask, SIG_BLOCK, 0, (long)&uc->uc_sigmask, 8);
        r[REG_RAX] = ret; return;
    }
    u64 s = hostsys_stub_for((u64)r[REG_RIP]);
    if (!s) { static const char m[] = "[hostsys] out of forwarding stubs\n"; hostsys_raw(SYS_write, 2, (long)m, sizeof m - 1, 0); hostsys_raw(SYS_exit_group, 96, 0, 0, 0); }
    r[REG_RIP] = (greg_t)s;   /* rax still holds the call number */
}
/* NT_HOSTSYS_SELFTEST=1: libc calls made while this thread's system calls are trapped, as a host library would make them. Prints the verdict
   and exits. Run once SUD is armed. */
#include <spawn.h>
#include <sys/wait.h>
static volatile int hostsys_st_got;
static void hostsys_st_sig(int s) { (void)s; hostsys_st_got = 1; }
static void *hostsys_st_thread(void *a) { *(int *)a = (getpid)() > 0;   /* the real libc call: this checks forwarding */ return NULL; }
static void hostsys_selftest(void)
{
    const char *fail = NULL; static char altmem[64 << 10]; stack_t old, mine = { altmem, 0, sizeof altmem }, back;
    sigset_t usr1, now, was; sigemptyset(&usr1); sigaddset(&usr1, SIGUSR1);
    sud_selector = BLOCK;
#define HCHECK(x) do { if (!fail && !(x)) fail = #x; } while (0)
    HCHECK((getpid)() > 0);
    { pthread_t t; int ran = 0; HCHECK(pthread_create(&t, 0, hostsys_st_thread, &ran) == 0 && pthread_join(t, 0) == 0 && ran); }
    HCHECK(sud_selector == BLOCK);                       /* creator not left unblocked */
    pthread_sigmask(SIG_SETMASK, 0, &was);
    pthread_sigmask(SIG_BLOCK, &usr1, 0); pthread_sigmask(SIG_SETMASK, 0, &now); HCHECK(sigismember(&now, SIGUSR1));
    pthread_sigmask(SIG_SETMASK, &was, 0); pthread_sigmask(SIG_SETMASK, 0, &now); HCHECK(!sigismember(&now, SIGUSR1));
    sigaltstack(0, &old); sigaltstack(&mine, 0); sigaltstack(0, &back); HCHECK(back.ss_sp == mine.ss_sp); sigaltstack(&old, 0);
    sigaltstack(0, &back); HCHECK(back.ss_sp == old.ss_sp);
    { pid_t p; int st = -1; char *av[] = { "true", NULL }; extern char **environ;
      HCHECK(posix_spawn(&p, "/bin/true", 0, 0, av, environ) == 0 && waitpid(p, &st, 0) == p && st == 0); }
    { pid_t p = fork(); int st = -1; if (p == 0) _exit(7); HCHECK(p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 7); }
    { pid_t p = vfork(); int st = -1; if (p == 0) _exit(9); HCHECK(p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 9); }
    { struct sigaction sa, osa; memset(&sa, 0, sizeof sa); sa.sa_handler = hostsys_st_sig; sigaction(SIGWINCH, &sa, &osa); hostsys_st_got = 0; raise(SIGWINCH); HCHECK(hostsys_st_got == 1); sigaction(SIGWINCH, &osa, 0); }
    HCHECK(sud_selector == BLOCK);
#undef HCHECK
    sud_selector = ALLOW;
    fprintf(stderr, "hostsys selftest: %s%s\n", fail ? "FAIL " : "PASS", fail ? fail : "");
    fflush(NULL); _exit(fail ? 1 : 0);
}
