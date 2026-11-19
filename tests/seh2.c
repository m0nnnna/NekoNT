#include <windows.h>
#include <stdio.h>
int main(void)
{
    int caught = 0;
    __try { RaiseException(0xE0000001, 0, 0, NULL); } __except (EXCEPTION_EXECUTE_HANDLER) { caught = 1; }
    printf("seh2: RaiseException caught=%d\n", caught);
    return 0;
}
