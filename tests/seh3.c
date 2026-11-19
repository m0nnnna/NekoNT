#include <windows.h>
#include <stdio.h>
int main(void)
{
    int caught = 0;
    __try { *(volatile int *)0 = 1; } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
    printf("seh3: null write caught=%d\n", caught);
    return 0;
}
