/* NtQueryPerformanceCounter through the SIGSYS trap path, the way WoW calls it after restoring ntdll's syscall stub: a private copy of the stub
   (`mov r10,rcx; mov eax,ID; syscall; ret`, ID read from ntdll's export) in our own page, so ntlayer's direct-call patch is bypassed.
   Checks: frequency 10 MHz; per-thread and cross-thread monotonic (4 threads, a later call never returns less than an earlier one); the rate
   over ~5 s matches NtQuerySystemTime (CLOCK_REALTIME) within 200 ppm; prints FIRST/LAST raw values (100 ns units of CLOCK_MONOTONIC) so the
   caller can bracket them with its own CLOCK_MONOTONIC readings. Also times us/call for the trap path and for kernel32 QueryPerformanceCounter.
   Build: x86_64-w64-mingw32-gcc -O2 -o qpcchk.exe qpcchk.c */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef LONG (NTAPI *qpc_fn)(LARGE_INTEGER *, LARGE_INTEGER *);
typedef LONG (NTAPI *qst_fn)(LARGE_INTEGER *);
static qpc_fn raw;
static volatile LONG64 gmax; static volatile LONG bad, stop;

/* register preservation across the trap: every GPR except rax (status), rcx/r11 (syscall clobbers), all 16 ymm (full 256 bits), MXCSR
   (rounding mode changed to toward-zero) and the x87 control word must come back as they were. regt(id, in, out): in/out hold
   16 GPR slots then 16 x 32-byte ymm then mxcsr, fpucw. */
struct rs { unsigned long long g[16]; unsigned char y[16][32]; unsigned int mxcsr; unsigned short fcw; } __attribute__((aligned(32)));
extern void regt(unsigned id, struct rs *in, struct rs *out, LARGE_INTEGER *cnt, LARGE_INTEGER *freq);
__asm__(".text\n.globl regt\nregt:\n"
 " pushq %rbx\n pushq %rbp\n pushq %rsi\n pushq %rdi\n pushq %r12\n pushq %r13\n pushq %r14\n pushq %r15\n subq $232, %rsp\n"
 " movdqu %xmm6, 0(%rsp)\n movdqu %xmm7, 16(%rsp)\n movdqu %xmm8, 32(%rsp)\n movdqu %xmm9, 48(%rsp)\n movdqu %xmm10, 64(%rsp)\n"
 " movdqu %xmm11, 80(%rsp)\n movdqu %xmm12, 96(%rsp)\n movdqu %xmm13, 112(%rsp)\n movdqu %xmm14, 128(%rsp)\n movdqu %xmm15, 144(%rsp)\n"
 " movq %rdx, 160(%rsp)\n movq %r8, 168(%rsp)\n movq %r9, 176(%rsp)\n movq 336(%rsp), %rax\n movq %rax, 184(%rsp)\n movl %ecx, 192(%rsp)\n"
 " ldmxcsr 640(%rdx)\n fldcw 644(%rdx)\n"
 " vmovdqu 128(%rdx), %ymm0\n vmovdqu 160(%rdx), %ymm1\n vmovdqu 192(%rdx), %ymm2\n vmovdqu 224(%rdx), %ymm3\n vmovdqu 256(%rdx), %ymm4\n vmovdqu 288(%rdx), %ymm5\n vmovdqu 320(%rdx), %ymm6\n vmovdqu 352(%rdx), %ymm7\n"
 " vmovdqu 384(%rdx), %ymm8\n vmovdqu 416(%rdx), %ymm9\n vmovdqu 448(%rdx), %ymm10\n vmovdqu 480(%rdx), %ymm11\n vmovdqu 512(%rdx), %ymm12\n vmovdqu 544(%rdx), %ymm13\n vmovdqu 576(%rdx), %ymm14\n vmovdqu 608(%rdx), %ymm15\n"
 " movq 3*8(%rdx), %rbx\n movq 5*8(%rdx), %rbp\n movq 6*8(%rdx), %rsi\n movq 7*8(%rdx), %rdi\n"
 " movq 8*8(%rdx), %r8\n movq 9*8(%rdx), %r9\n movq 12*8(%rdx), %r12\n movq 13*8(%rdx), %r13\n movq 14*8(%rdx), %r14\n movq 15*8(%rdx), %r15\n"
 " movl 192(%rsp), %eax\n movq 176(%rsp), %r10\n movq 184(%rsp), %rdx\n"   /* r10 = cnt, rdx = freq (the service's two arguments) */
 " syscall\n"
 " movq %rdx, 200(%rsp)\n movq 168(%rsp), %rdx\n"   /* rdx -> out */
 " movq %rax, 0(%rdx)\n movq %rbx, 3*8(%rdx)\n movq %rbp, 5*8(%rdx)\n movq %rsi, 6*8(%rdx)\n movq %rdi, 7*8(%rdx)\n movq %r8, 8*8(%rdx)\n movq %r9, 9*8(%rdx)\n"
 " movq %r10, 10*8(%rdx)\n movq %r12, 12*8(%rdx)\n movq %r13, 13*8(%rdx)\n movq %r14, 14*8(%rdx)\n movq %r15, 15*8(%rdx)\n movq 200(%rsp), %rax\n movq %rax, 2*8(%rdx)\n"
 " vmovdqu %ymm0, 128(%rdx)\n vmovdqu %ymm1, 160(%rdx)\n vmovdqu %ymm2, 192(%rdx)\n vmovdqu %ymm3, 224(%rdx)\n vmovdqu %ymm4, 256(%rdx)\n vmovdqu %ymm5, 288(%rdx)\n vmovdqu %ymm6, 320(%rdx)\n vmovdqu %ymm7, 352(%rdx)\n"
 " vmovdqu %ymm8, 384(%rdx)\n vmovdqu %ymm9, 416(%rdx)\n vmovdqu %ymm10, 448(%rdx)\n vmovdqu %ymm11, 480(%rdx)\n vmovdqu %ymm12, 512(%rdx)\n vmovdqu %ymm13, 544(%rdx)\n vmovdqu %ymm14, 576(%rdx)\n vmovdqu %ymm15, 608(%rdx)\n"
 " stmxcsr 640(%rdx)\n fnstcw 644(%rdx)\n movl $0x1f80, 208(%rsp)\n ldmxcsr 208(%rsp)\n movw $0x27f, 208(%rsp)\n fldcw 208(%rsp)\n vzeroupper\n"
 " movdqu 0(%rsp), %xmm6\n movdqu 16(%rsp), %xmm7\n movdqu 32(%rsp), %xmm8\n movdqu 48(%rsp), %xmm9\n movdqu 64(%rsp), %xmm10\n"
 " movdqu 80(%rsp), %xmm11\n movdqu 96(%rsp), %xmm12\n movdqu 112(%rsp), %xmm13\n movdqu 128(%rsp), %xmm14\n movdqu 144(%rsp), %xmm15\n"
 " addq $232, %rsp\n popq %r15\n popq %r14\n popq %r13\n popq %r12\n popq %rdi\n popq %rsi\n popq %rbp\n popq %rbx\n ret\n");
static int regcheck(DWORD id)
{
    static struct rs in, out; LARGE_INTEGER c, f; int bad = 0;
    for (int i = 0; i < 16; i++) in.g[i] = 0x1111111111111111ull * (i + 1) ^ 0x8000000000000001ull;
    for (int i = 0; i < 16; i++) for (int j = 0; j < 32; j++) in.y[i][j] = (unsigned char)(i * 37 + j * 11 + 5);
    in.mxcsr = 0x7f80; in.fcw = 0x0e7f;   /* MXCSR RC = toward zero; x87 RC = toward zero, PC = 64-bit */
    memset(&out, 0, sizeof out); c.QuadPart = 0; f.QuadPart = 0;
    regt(id, &in, &out, &c, &f);
    static const int keep[] = { 3, 5, 6, 7, 8, 9, 12, 13, 14, 15 };   /* rbx rbp rsi rdi r8 r9 r12-r15 */
    for (unsigned k = 0; k < sizeof keep / sizeof *keep; k++) if (out.g[keep[k]] != in.g[keep[k]]) { printf("  reg %d %llx != %llx\n", keep[k], out.g[keep[k]], in.g[keep[k]]); bad++; }
    if (out.g[0] != 0) { printf("  status %llx\n", out.g[0]); bad++; }
    if (out.g[2] != (unsigned long long)&f) { printf("  rdx changed\n"); bad++; }
    for (int i = 0; i < 16; i++) if (memcmp(out.y[i], in.y[i], 32)) { printf("  ymm%d changed\n", i); bad++; }
    if (out.mxcsr != in.mxcsr) { printf("  mxcsr %x != %x\n", out.mxcsr, in.mxcsr); bad++; }
    if (out.fcw != in.fcw) { printf("  fpucw %x != %x\n", out.fcw, in.fcw); bad++; }
    if (c.QuadPart <= 0 || f.QuadPart != 10000000) { printf("  results %lld %lld\n", c.QuadPart, f.QuadPart); bad++; }
    return bad;
}

static HANDLE quit;
static DWORD WINAPI idle(void *p) { (void)p; WaitForSingleObject(quit, INFINITE); return 0; }   /* a second thread: WoW has dozens */
static DWORD WINAPI mono(void *p)
{
    (void)p; LONG64 last = 0;
    for (int i = 0; i < 300000; i++) {
        LONG64 seen = gmax; LARGE_INTEGER c; raw(&c, NULL);
        if (c.QuadPart < last || c.QuadPart < seen) InterlockedIncrement(&bad);
        last = c.QuadPart;
        for (LONG64 m = gmax; c.QuadPart > m; m = gmax) if (InterlockedCompareExchange64(&gmax, c.QuadPart, m) == m) break;
    }
    return 0;
}

int main(void)
{
    HMODULE nt = GetModuleHandleA("ntdll.dll"); unsigned char *s = (unsigned char *)GetProcAddress(nt, "NtQueryPerformanceCounter");
    qst_fn qst = (qst_fn)GetProcAddress(nt, "NtQuerySystemTime");
    if (!s || !qst || s[0] != 0x4c || s[1] != 0x8b || s[2] != 0xd1 || s[3] != 0xb8) { printf("FAIL no stub\n"); return 1; }
    DWORD id = *(DWORD *)(s + 4);
    unsigned char *p = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    unsigned char st[12] = { 0x4c, 0x8b, 0xd1, 0xb8, 0, 0, 0, 0, 0x0f, 0x05, 0xc3 }; memcpy(st + 4, &id, 4); memcpy(p, st, 11); raw = (qpc_fn)p;
    LARGE_INTEGER c0, f, c1, t0, t1; LONG r = raw(&c0, &f);
    printf("id=%#lx status=%#lx freq=%lld FIRST=%lld\n", id, r, f.QuadPart, c0.QuadPart);
    int fail = r != 0 || f.QuadPart != 10000000;
    quit = CreateEventA(NULL, TRUE, FALSE, NULL); HANDLE ih = CreateThread(NULL, 0, idle, NULL, 0, NULL); Sleep(50);
    { int rb = 0; for (int i = 0; i < 1000 && !rb; i++) rb = regcheck(id); printf("registers: %s\n", rb ? "CHANGED" : "preserved (GPRs, ymm0-15, MXCSR, x87 CW) x1000"); fail |= rb != 0; }
    /* cost */
    const int N = 200000; LARGE_INTEGER a, b, x;
    raw(&a, NULL); for (int i = 0; i < N; i++) raw(&x, NULL); raw(&b, NULL);
    printf("trap-path NtQueryPerformanceCounter: %.3f us/call\n", (b.QuadPart - a.QuadPart) / 10.0 / N);
    raw(&a, NULL); for (int i = 0; i < N; i++) QueryPerformanceCounter(&x); raw(&b, NULL);
    printf("kernel32 QueryPerformanceCounter: %.3f us/call\n", (b.QuadPart - a.QuadPart) / 10.0 / N);
    /* monotonic, 4 threads */
    HANDLE h[4]; for (int i = 0; i < 4; i++) h[i] = CreateThread(NULL, 0, mono, NULL, 0, NULL);
    WaitForMultipleObjects(4, h, TRUE, INFINITE);
    printf("monotonic: %ld violations in 4x300000\n", bad); fail |= bad != 0;
    /* rate against NtQuerySystemTime over ~5 s */
    raw(&c0, NULL); qst(&t0); Sleep(5000); raw(&c1, NULL); qst(&t1);
    double dq = (double)(c1.QuadPart - c0.QuadPart), dt = (double)(t1.QuadPart - t0.QuadPart), ppm = (dq - dt) / dt * 1e6;
    printf("5s: qpc %.0f vs systime %.0f (100ns): %+.1f ppm\n", dq, dt, ppm); fail |= ppm > 200 || ppm < -200;
    SetEvent(quit); WaitForSingleObject(ih, INFINITE);
    LARGE_INTEGER cl; raw(&cl, NULL); printf("LAST=%lld\n", cl.QuadPart);
    printf("%s\n", fail ? "FAIL" : "PASS"); return fail;
}
