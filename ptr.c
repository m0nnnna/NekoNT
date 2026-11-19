#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <sys/personality.h>
#include <errno.h>
int main(int argc, char **argv)
{
    pid_t pid = fork();
    if (!pid) { ptrace(PTRACE_TRACEME, 0, 0, 0); personality(ADDR_NO_RANDOMIZE); execv(argv[1], argv + 1); _exit(127); }
    int st; siginfo_t si, last; struct user_regs_struct lr; int have = 0; unsigned long ls[64];
    waitpid(pid, &st, 0);
    ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_EXITKILL);
    int sig = 0; int stepmode = 0, fs0 = 0; long nsteps = 0; unsigned long long steprip = 0;
    for (;;) {
        if (stepmode) ptrace(PTRACE_SINGLESTEP, pid, 0, sig); else ptrace(PTRACE_CONT, pid, 0, sig);
        waitpid(pid, &st, 0);
        if (stepmode && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTRAP) {
            struct user_regs_struct q; ptrace(PTRACE_GETREGS, pid, 0, &q); sig = 0;
            if (q.fs_base == 0) { fprintf(stderr, "[ptr] FS ZEROED after step %ld: rip=%#llx prev_rip=%#llx prev_insn=%#lx\n", nsteps, q.rip, steprip, ptrace(PTRACE_PEEKDATA, pid, steprip, 0)); stepmode = 0; fs0 = 1; }
            steprip = q.rip; nsteps++; if (nsteps > 3000000) stepmode = 0;
            continue;
        }
        if (WIFEXITED(st)) { fprintf(stderr, "[ptr] exited %d\n", WEXITSTATUS(st)); break; }
        if (WIFSIGNALED(st)) { fprintf(stderr, "[ptr] killed by signal %d\n", WTERMSIG(st)); break; }
        sig = WSTOPSIG(st);
        if (sig == SIGSYS && !fs0) { struct user_regs_struct q; ptrace(PTRACE_GETREGS, pid, 0, &q); stepmode = (q.rax == 0x2a); nsteps = 0; }
        { static struct user_regs_struct prev; static int havep, reported; static int nstop;
          nstop++;
          struct user_regs_struct rr; if (ptrace(PTRACE_GETREGS, pid, 0, &rr) == 0) {
            if (!reported && rr.fs_base == 0 && havep) { reported = 1; fprintf(stderr, "[ptr] FS BASE ZERO at stop sig=%d rip=%#llx rax=%#llx fs=%llu; previous stop: rip=%#llx rax=%#llx fs_base=%#llx stopno=%d\n", sig, rr.rip, rr.rax, rr.fs, prev.rip, prev.rax, prev.fs_base, nstop); }
            if (getenv("STEP_AT") && nstop == atoi(getenv("STEP_AT")) + 1) { /* single-step from the sigreturn onward */ }
            prev = rr; havep = 1; } }
        if (sig == SIGSEGV || sig == SIGILL || sig == SIGBUS) {
            ptrace(PTRACE_GETSIGINFO, pid, 0, &si); ptrace(PTRACE_GETREGS, pid, 0, &lr); last = si; have = 1;
            for (int i = 0; i < 64; i++) { errno = 0; ls[i] = ptrace(PTRACE_PEEKDATA, pid, lr.rsp + 8 * i, 0); }
            unsigned long ib = ptrace(PTRACE_PEEKDATA, pid, lr.rip, 0);
            fprintf(stderr, "[ptr] sig=%d code=%d addr=%p rip=%#llx rsp=%#llx rax=%#llx rcx=%#llx rdx=%#llx insn=%#lx\n", sig, si.si_code, si.si_addr,
                    lr.rip, lr.rsp, lr.rax, lr.rcx, lr.rdx, ib);
        }
    }
    if (have) { fprintf(stderr, "[ptr] last fault: sig code=%d addr=%p rip=%#llx rsp=%#llx\n", last.si_code, last.si_addr, lr.rip, lr.rsp); for (int i = 0; i < 64; i++) fprintf(stderr, "  [rsp+%#x]=%#lx\n", i * 8, ls[i]); }
    return 0;
}
