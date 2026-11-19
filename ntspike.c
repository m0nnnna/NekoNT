#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <asm/prctl.h>
#include <linux/prctl.h>

#ifndef PR_SET_SYSCALL_USER_DISPATCH
#define PR_SET_SYSCALL_USER_DISPATCH 59
#define PR_SYS_DISPATCH_ON 1
#endif
#define SYSCALL_DISPATCH_FILTER_ALLOW 0
#define SYSCALL_DISPATCH_FILTER_BLOCK 1

#define MS __attribute__((ms_abi))

static volatile char sud_selector = SYSCALL_DISPATCH_FILTER_ALLOW;
static int syscall_count;

static uint8_t *map_pe(const char *path, uint64_t *base_out)
{
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { perror(path); exit(1); }
    uint8_t *file = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    uint32_t pe = *(uint32_t *)(file + 0x3c);
    uint8_t *nt = file + pe;
    if (memcmp(nt, "PE\0\0", 4)) { fprintf(stderr, "not PE\n"); exit(1); }
    uint16_t nsec = *(uint16_t *)(nt + 6);
    uint16_t optsz = *(uint16_t *)(nt + 20);
    uint8_t *opt = nt + 24;
    uint64_t base = *(uint64_t *)(opt + 24);
    uint32_t imgsz = *(uint32_t *)(opt + 56);
    uint32_t hdrsz = *(uint32_t *)(opt + 60);
    void *m = mmap((void *)base, imgsz, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m != (void *)base) { fprintf(stderr, "cannot map at %#lx\n", base); exit(1); }
    memcpy(m, file, hdrsz);
    uint8_t *sec = opt + optsz;
    for (int i = 0; i < nsec; i++, sec += 40) {
        uint32_t vsz = *(uint32_t *)(sec + 8), va = *(uint32_t *)(sec + 12);
        uint32_t rsz = *(uint32_t *)(sec + 16), ro = *(uint32_t *)(sec + 20);
        memcpy((uint8_t *)m + va, file + ro, rsz < vsz ? rsz : vsz);
    }
    *base_out = base;
    return m;
}

static void *find_export(uint8_t *img, const char *name)
{
    uint32_t pe = *(uint32_t *)(img + 0x3c);
    uint8_t *opt = img + pe + 24;
    uint32_t erva = *(uint32_t *)(opt + 112);
    uint8_t *ed = img + erva;
    uint32_t n = *(uint32_t *)(ed + 24);
    uint32_t *fn = (uint32_t *)(img + *(uint32_t *)(ed + 28));
    uint32_t *nm = (uint32_t *)(img + *(uint32_t *)(ed + 32));
    uint16_t *ord = (uint16_t *)(img + *(uint32_t *)(ed + 36));
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp((char *)img + nm[i], name)) return img + fn[ord[i]];
    return NULL;
}

extern void nt_restorer(void);
__asm__(".text\n.globl nt_restorer\n.type nt_restorer,@function\nnt_restorer:\n"
        "  movl $15, %eax\n  syscall\n.size nt_restorer, .-nt_restorer\n");

struct ksigaction { void *handler; unsigned long flags; void *restorer; uint64_t mask; };

static void sigsys_handler(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    greg_t *r = uc->uc_mcontext.gregs;
    sud_selector = SYSCALL_DISPATCH_FILTER_ALLOW;
    syscall_count++;
    fprintf(stderr, "[nt syscall] id=%#llx a1=%#llx a2=%#llx a3=%#llx a4=%#llx -> STATUS_INVALID_HANDLE\n",
            (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_R10],
            (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_R8],
            (unsigned long long)r[REG_R9]);
    r[REG_RAX] = (greg_t)0xC0000008ull;
    sud_selector = SYSCALL_DISPATCH_FILTER_BLOCK;
}

#define CALL_NT(expr) ({ sud_selector = SYSCALL_DISPATCH_FILTER_BLOCK; \
    __typeof__(expr) _r = (expr); sud_selector = SYSCALL_DISPATCH_FILTER_ALLOW; _r; })

int main(int argc, char **argv)
{
    const char *ntdll_path = argc > 1 ? argv[1] : "ntdll.dll";
    uint64_t base;
    uint8_t *ntdll = map_pe(ntdll_path, &base);
    printf("ntdll mapped at %#lx\n", base);

    uint8_t *teb = mmap(0, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *peb = teb + 0x1000;
    *(void **)(teb + 0x30) = teb;
    *(void **)(teb + 0x60) = peb;
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, teb)) { perror("ARCH_SET_GS"); return 1; }

    struct ksigaction ka = { sigsys_handler, SA_SIGINFO | SA_NODEFER | 0x04000000 /*SA_RESTORER*/, nt_restorer, 0 };
    if (syscall(SYS_rt_sigaction, SIGSYS, &ka, NULL, 8)) { perror("rt_sigaction"); return 1; }
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, (unsigned long)nt_restorer, 16, &sud_selector)) {
        perror("PR_SET_SYSCALL_USER_DISPATCH"); return 1;
    }

    MS uint32_t (*RtlNtStatusToDosError)(uint32_t) = find_export(ntdll, "RtlNtStatusToDosError");
    MS int32_t (*NtClose)(void *) = find_export(ntdll, "NtClose");
    MS int32_t (*NtQueryPerformanceCounter)(void *, void *) = find_export(ntdll, "NtQueryPerformanceCounter");
    printf("exports: RtlNtStatusToDosError=%p NtClose=%p\n", (void *)RtlNtStatusToDosError, (void *)NtClose);

    uint32_t e = CALL_NT(RtlNtStatusToDosError(0xC0000022));
    printf("pure ntdll call: RtlNtStatusToDosError(STATUS_ACCESS_DENIED) = %u (expect 5)\n", e);
    int32_t st = CALL_NT(NtClose((void *)0x1234));
    printf("NtClose(0x1234) via trapped syscall = %#x (expect 0xc0000008)\n", (uint32_t)st);
    (void)NtQueryPerformanceCounter;
    printf("trapped syscalls: %d\n", syscall_count);
    return (e == 5 && st == (int32_t)0xC0000008 && syscall_count == 1) ? 0 : 2;
}
