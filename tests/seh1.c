#include <windows.h>
#include <stdio.h>
__attribute__((noinline)) static void crash_null(void) { *(volatile int *)0 = 1; }
__attribute__((noinline)) static int crash_div(volatile int *z) { return 5 / *z; }
int main(void)
{
    int caught = 0;
    __try { crash_null(); } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
    printf("seh: null write caught=%d\n", caught);
    caught = 0;
    __try { RaiseException(0xE0000001, 0, 0, NULL); } __except (GetExceptionCode() == 0xE0000001 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { caught = 1; }
    printf("seh: RaiseException caught=%d\n", caught);
    volatile int zero = 0; caught = 0;
    __try { crash_div(&zero); } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
    printf("seh: divide by zero caught=%d\n", caught);
    return 0;
}
