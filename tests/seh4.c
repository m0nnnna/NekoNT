#include <windows.h>
#include <stdio.h>
int main(void)
{
    int caught = 0;
    volatile int *p = (volatile int *)0;
    __try { puts("a"); *p = 1; puts("b"); } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
    printf("seh4: null write in try caught=%d\n", caught);
    return 0;
}
