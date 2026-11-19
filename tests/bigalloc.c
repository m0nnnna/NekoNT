#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    size_t sz[] = {0x80000, 0x100000, 0x200000, 0x400460, 0x1000000};
    for (int i = 0; i < 5; i++) { char *c = calloc(1, sz[i]+16); printf("calloc %d\n", c != NULL); if (c) { c[sz[i]] = 1; free(c); } char *p = malloc(sz[i]); printf("malloc %#zx: %d\n", sz[i], p != NULL); if (!p) continue; memset(p, 1, sz[i]); printf(" memset ok\n"); free(p);
        char *q = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sz[i]); printf(" HeapAlloc: %d\n", q != NULL); if (q) { q[sz[i]-1] = 1; HeapFree(GetProcessHeap(), 0, q); } }
    return 0;
}
